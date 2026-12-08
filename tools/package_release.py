import argparse
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from datetime import datetime, timezone
from pathlib import Path

import package_headers

ROOT = Path(__file__).resolve().parent.parent
WEB_FILES = ("index.html", "app.css", "app.mjs", "archive.mjs", "batch.mjs", "failure-report.mjs", "i18n.mjs", "output-directory.mjs", "worker.mjs",
             "native/relinker_wasm.mjs", "native/relinker_wasm.wasm")


def resolve_release_path(path):
    path = Path(path)
    try:
        resolved = Path(os.path.realpath(path))
    except OSError as error:
        raise ValueError(str(error)) from error
    if resolved.is_symlink():
        try:
            resolved.stat()
        except OSError as error:
            raise ValueError(f"{path}: release path is a symbolic link loop: {error}") from error
        raise ValueError(f"{path}: release path is a symbolic link loop")
    return resolved


def windows_runtime(build):
    cache = build / "CMakeCache.txt"
    if not cache.is_file():
        raise RuntimeError(f"Missing CMakeCache.txt in build directory: {build}")
    lines = cache.read_text(encoding="utf-8-sig").split("\n")
    for key in ("CMAKE_CXX_COMPILER", "ANYPS5_KYTY_DLL_CXX_COMPILER", "ANYPS5_KYTY_CXX_COMPILER", "CMAKE_ASM_COMPILER"):
        compiler = next((line.partition("=")[2] for line in lines if line.startswith(key + ":")), "")
        if compiler and not compiler.endswith("-NOTFOUND"):
            if Path(compiler).parent == Path("."):
                found = shutil.which(compiler)
                if not found:
                    raise RuntimeError(f"{key} {compiler} in {cache} is not on PATH")
                compiler = os.path.abspath(found)
            runtime = Path(compiler).parent
            # llvm-mingw installs the target DLLs under
            # <prefix>/<triple>/bin, while the prefixed driver lives in
            # <prefix>/bin.  Pick the directory matching the compiler's triple
            # first; a multi-arch install also carries aarch64/armv7/i686.
            name = Path(compiler).name
            triple = ""
            for marker in ("-clang++", "-clang", "-g++", "-gcc"):
                if marker in name:
                    triple = name.split(marker, 1)[0]
                    break
            candidates = []
            prefix = runtime.parent
            if triple:
                candidates.append(prefix / triple / "bin")
            candidates.append(runtime)
            candidates.extend(sorted(prefix.glob("*-w64-mingw32/bin")))
            runtime_names = ("libc++.dll", "libunwind.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll")
            for candidate in candidates:
                if any((candidate / name).is_file() for name in runtime_names):
                    return candidate
            return runtime
    raise RuntimeError(f"CMAKE_CXX_COMPILER is not configured in {cache}")


def cmake_option(build, name):
    cache = build / "CMakeCache.txt"
    if not cache.is_file():
        return False
    lines = cache.read_text(encoding="utf-8-sig").split("\n")
    value = next((line.partition("=")[2].upper() for line in lines if line.startswith(name + ":")), "OFF")
    return value not in ("", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND") and not value.endswith("-NOTFOUND")


def tracy_runtime(platform, build):
    if not cmake_option(build, "APS5_ENABLE_TRACY"):
        return []
    pattern = {"windows": "libTracyClient.dll", "linux": "libTracyClient.so.*", "macos": "libTracyClient.*.dylib"}[platform]
    directory = build / "core/libs/libs"
    clients = sorted(directory.glob(pattern))
    if len(clients) != 1 or not clients[0].is_file() or clients[0].stat().st_size == 0:
        raise RuntimeError(f"Missing or ambiguous Tracy runtime for APS5_ENABLE_TRACY: {directory / pattern}")
    return clients


def native_auxiliary_runtimes(platform, build):
    names = {"linux": ("libmimalloc.so",), "windows": ("mimalloc.dll", "mimalloc-redirect.dll"), "macos": ("libmimalloc.dylib",)}[platform]
    if platform == "linux" and any(cmake_option(build, name) for name in ("ANYPS5_ENABLE_ASAN", "ANYPS5_ENABLE_TSAN")):
        names = ()
    return [build / "core/libs/libs" / name for name in names] + tracy_runtime(platform, build)


def linux_cxx_runtimes():
    """Redistributable C++ runtime libraries for libc++-built Linux releases.

    Resolves the SONAME symlinks to their real files so the archive carries
    working libraries. glibc, libm and the dynamic loader stay system
    dependencies (floor: Ubuntu 24.04, glibc 2.39).
    """
    runtimes = []
    configured = os.environ.get("ANYKYTY_CXX_RUNTIME_DIR", "")
    directories = ([configured] if configured else []) + [
        "/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64", "/usr/lib64"
    ]
    for name in ("libc++.so.1", "libc++abi.so.1", "libunwind.so.1", "libgcc_s.so.1"):
        for directory in directories:
            candidate = Path(directory) / name
            if candidate.is_file():
                runtimes.append((Path(os.path.realpath(candidate)), "libs/" + name))
                break
        else:
            raise RuntimeError(f"Missing redistributable runtime library: {name}")
    return runtimes


def find_objcopy(objcopy):
    if objcopy:
        if not (Path(objcopy).is_file() if os.path.isabs(objcopy) else shutil.which(objcopy)):
            raise RuntimeError(f"objcopy not found: {objcopy}")
        return objcopy
    for name in ("llvm-objcopy", "llvm-objcopy-20", "objcopy"):
        found = shutil.which(name)
        if found:
            return found
    raise RuntimeError("No objcopy found on PATH (need llvm-objcopy); pass --objcopy explicitly")


def split_debug_symbols(tree, debug_tree, objcopy):
    """Move debug info out of tree into debug_tree (<arcname>.dbg files).

    Strips debug sections from the staged release files and records a GNU
    debug link in each, so debuggers resolve the separate symbols.  Both ELF
    and PE/COFF files are supported; llvm-objcopy handles MinGW DWARF.
    """
    objcopy = find_objcopy(objcopy)
    for path in sorted(tree.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        with path.open("rb") as stream:
            magic = stream.read(4)
        if magic != b"\x7fELF" and magic[:2] != b"MZ":
            continue
        relative = path.relative_to(tree).as_posix()
        target = debug_tree / (relative + ".dbg")
        target.parent.mkdir(parents=True, exist_ok=True)
        local_dbg = path.parent / (path.name + ".dbg")
        subprocess.run([objcopy, "--only-keep-debug", path.name, local_dbg.name], cwd=str(path.parent), check=True)
        try:
            subprocess.run([objcopy, "--strip-debug", "--add-gnu-debuglink=" + local_dbg.name, path.name], cwd=str(path.parent), check=True)
        finally:
            local_dbg.replace(target)


def tree_entries(tree):
    return sorted(((path, path.relative_to(tree).as_posix()) for path in tree.rglob("*") if path.is_file() and not path.is_symlink()), key=lambda item: item[1])


def write_zip(staging, stem, entries, compression):
    with zipfile.ZipFile(staging / (stem + ".zip"), "w", compression=zipfile.ZIP_DEFLATED, compresslevel=compression, strict_timestamps=False) as archive:
        for source, destination in entries:
            archive.write(source, arcname=destination)


def write_tar_gz(staging, stem, entries, compression):
    with tarfile.open(staging / (stem + ".tar.gz"), "w:gz", compresslevel=compression, dereference=True) as archive:
        for source, destination in entries:
            archive.add(source, arcname=destination)


def write_tar_zst(staging, stem, entries, compression):
    tar_path = staging / (stem + ".tar")
    with tarfile.open(tar_path, "w", dereference=True) as archive:
        for source, destination in entries:
            archive.add(source, arcname=destination)
    zstd = shutil.which("zstd")
    if not zstd:
        raise RuntimeError("zstd not found on PATH (need zstd for tar.zst)")
    level = min(19, 2 * compression + 1)
    subprocess.run([zstd, "-T0", f"-{level}", "--rm", "-f", "-q", str(tar_path)], check=True)


def build_manifest(platform, build, version, stem):
    def cache(name):
        cache_file = build / "CMakeCache.txt"
        if not cache_file.is_file():
            return ""
        for line in cache_file.read_text(encoding="utf-8-sig").split("\n"):
            if line.startswith(name + ":"):
                return line.partition("=")[2]
        return ""

    def tool_version(command):
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=60)
            return result.stdout.splitlines()[0] if result.returncode == 0 and result.stdout else ""
        except (OSError, subprocess.SubprocessError):
            return ""

    compiler = cache("CMAKE_CXX_COMPILER") or cache("ANYPS5_KYTY_DLL_CXX_COMPILER") or cache("ANYPS5_KYTY_CXX_COMPILER") or cache("CMAKE_ASM_COMPILER")
    manifest = {
        "project": "AnyKyty",
        "version": version,
        "archive": stem,
        "platform": platform,
        "arch": "x86-64",
        "march": cache("ANYPS5_MARCH"),
        "mtune": cache("ANYPS5_MTUNE"),
        "build_type": cache("CMAKE_BUILD_TYPE"),
        "compiler": compiler,
        "compiler_version": tool_version([compiler, "--version"]) if compiler else "",
        "options": {
            "ANYPS5_LTO": cache("ANYPS5_LTO"),
            "ANYPS5_PGO": cache("ANYPS5_PGO"),
            "ANYPS5_PGO_PROFILE": cache("ANYPS5_PGO_PROFILE"),
            "ANYPS5_USE_LIBCXX": cache("ANYPS5_USE_LIBCXX"),
            "ANYPS5_USE_LLD": cache("ANYPS5_USE_LLD"),
            "ANYPS5_KYTY_THIN_LTO": cache("ANYPS5_KYTY_THIN_LTO"),
            "ANYPS5_KYTY_PGO": cache("ANYPS5_KYTY_PGO"),
            "ANYPS5_KYTY_DLL": cache("ANYPS5_KYTY_DLL"),
            "ANYPS5_KYTY_DLL_PGO": cache("ANYPS5_KYTY_DLL_PGO"),
        },
        "system_requirements": (
            {"os": "Windows 10 or newer (x64)", "cpu": "x86-64-v3"}
            if platform == "windows"
            else {"os": "Ubuntu 24.04 or newer", "glibc": ">= 2.39", "cpu": "x86-64-v3"}
        ),
        "built_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    try:
        manifest["git_revision"] = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True, timeout=60).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(ROOT), "status", "--porcelain", "--ignore-submodules=dirty"], capture_output=True, text=True, timeout=60).stdout.strip()
        manifest["git_dirty"] = bool(dirty)
    except (OSError, subprocess.SubprocessError):
        pass
    return manifest


def promote_native_assets(staging, output):
    files = sorted(staging.iterdir())
    backups = Path(tempfile.mkdtemp(prefix=".release-backup-", dir=output))
    try:
        for file in files:
            destination = output / file.name
            if os.path.lexists(destination):
                destination.replace(backups / file.name)
            file.replace(destination)
    except BaseException as error:
        failures = []
        for file in reversed(files):
            try:
                previous = backups / file.name
                if os.path.lexists(previous):
                    previous.replace(output / file.name)
                elif not file.exists():
                    (output / file.name).unlink()
            except OSError as recovery_error:
                failures.append(f"{file.name}: {recovery_error}")
        if failures:
            raise RuntimeError(f"Native release promotion failed: {error}; rollback failed: {'; '.join(failures)}; recovery files retained at {backups}") from error
        try:
            backups.rmdir()
        except OSError as cleanup_error:
            raise RuntimeError(f"Native release promotion failed: {error}; rollback completed but backup cleanup failed at {backups}: {cleanup_error}") from error
        raise
    shutil.rmtree(backups)


def package(platform, build, output, version, *, formats=("zip", "tar.gz"), compression=9, bundle=False, stem=None, split_debug=False, objcopy=None):
    if not re.fullmatch(r"v[0-9A-Za-z][0-9A-Za-z._-]*", version) or version.endswith("."):
        raise ValueError(f"Invalid release tag for asset filenames: {version}")
    libraries = sorted((build / "core/libs/libs").glob("*.prx"))
    expected = {f"{directory.name}.prx" for directory in (ROOT / "core/libs/prx").iterdir() if directory.is_dir() and not directory.name.startswith(".")}
    missing = expected - {library.name for library in libraries}
    if missing:
        raise RuntimeError(f"Missing patched libraries: {', '.join(sorted(missing))}")
    executable = "relinker.exe" if platform == "windows" else "relinker"
    files = [library for library in libraries if library.name in expected]
    licenses = []
    if "libharfbuzz.prx" in expected:
        licenses.append((ROOT / "3rdparty/harfbuzz/COPYING", "libs/licenses/harfbuzz.txt"))
        licenses.append((ROOT / "3rdparty/harfbuzz/src/ms-use/COPYING", "libs/licenses/harfbuzz-ms-use.txt"))
    if "libcairo.prx" in expected:
        licenses.append((ROOT / "3rdparty/cairo/COPYING", "libs/licenses/cairo.txt"))
        licenses.append((ROOT / "3rdparty/cairo/COPYING-LGPL-2.1", "libs/licenses/cairo-lgpl-2.1.txt"))
        licenses.append((ROOT / "3rdparty/cairo/COPYING-MPL-1.1", "libs/licenses/cairo-mpl-1.1.txt"))
        licenses.append((ROOT / "3rdparty/pixman/COPYING", "libs/licenses/pixman.txt"))
        licenses.append((ROOT / "3rdparty/libpng/LICENSE", "libs/licenses/libpng.txt"))
    if "libwebrtc.prx" in expected:
        licenses.append((ROOT / "3rdparty/libfvad/LICENSE", "libs/licenses/libfvad.txt"))
        licenses.append((ROOT / "3rdparty/libfvad/PATENTS", "libs/licenses/libfvad-patents.txt"))
        licenses.append((ROOT / "3rdparty/libyuv/LICENSE", "libs/licenses/libyuv.txt"))
        licenses.append((ROOT / "3rdparty/libyuv/PATENTS", "libs/licenses/libyuv-patents.txt"))
    if "libSceAjm.native.prx" in expected:
        licenses.append((ROOT / "3rdparty/vgmstream/COPYING", "libs/licenses/vgmstream.txt"))
    if "libSceVorbisDec.prx" in expected:
        licenses.append((ROOT / "3rdparty/ogg/COPYING", "libs/licenses/ogg.txt"))
        licenses.append((ROOT / "3rdparty/vorbis/COPYING", "libs/licenses/vorbis.txt"))
    if expected & {"libSceOpusDec.prx", "libSceOpusCeltDec.prx"}:
        licenses.append((ROOT / "3rdparty/opus/COPYING", "libs/licenses/opus.txt"))
    if "libSceNKWebKitRequirements.prx" in expected:
        licenses.append((ROOT / "3rdparty/sqlite/LICENSE.md", "libs/licenses/sqlite.txt"))
        licenses.append((ROOT / "3rdparty/libwpe/COPYING", "libs/licenses/libwpe.txt"))
    if "libfontconfig.prx" in expected:
        licenses.append((ROOT / "3rdparty/fontconfig/COPYING", "libs/licenses/fontconfig.txt"))
        licenses.append((ROOT / "core/libs/prx/libfontconfig/Unicode-LICENSE.txt", "libs/licenses/fontconfig-unicode.txt"))
    if platform == "windows":
        runtime = windows_runtime(build)
        # winlibs (MinGW GCC) and llvm-mingw ship different runtimes; pick
        # whichever set the build compiler provides.
        for candidates in (("libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll"),
                           ("libc++.dll", "libunwind.dll", "libwinpthread-1.dll")):
            if all((runtime / name).is_file() for name in candidates):
                files.extend(runtime / name for name in candidates)
                break
        else:
            raise RuntimeError(f"Cannot locate Windows C++ runtime DLLs in: {runtime}")
    licenses.append((ROOT / "3rdparty/mimalloc/LICENSE", "libs/licenses/mimalloc.txt"))
    if expected & {"libSceAjm.native.prx", "libSceAudiodec.prx", "libSceAvPlayer.prx", "libSceVdecCore.prx", "libSceVideodec2.prx"}:
        ffmpeg_manifest = build / "release-ffmpeg-notices.txt"
        if not ffmpeg_manifest.is_file():
            raise RuntimeError(f"Missing FFmpeg notice manifest: {ffmpeg_manifest}; reconfigure the build")
        ffmpeg_notices = Path(ffmpeg_manifest.read_text(encoding="utf-8").removesuffix("\n"))
        if not ffmpeg_notices.is_absolute():
            raise RuntimeError(f"Invalid FFmpeg notice directory in: {ffmpeg_manifest}")
        licenses.extend((ffmpeg_notices / name, "libs/licenses/ffmpeg/" + name) for name in ("copyright", "SOURCE.txt"))
    files.extend(native_auxiliary_runtimes(platform, build))
    unpatched = [(build / "core/libs/libs/unpatched" / name, "libs/" + name) for name in sorted(expected)]
    unpatched.extend((file, "libs/" + file.name) for file in files if file.suffix != ".prx")
    if platform == "windows":
        manifest = build / "core/libs/release-implibs.txt"
        imports = {}
        directory = (build / "core/libs/libs/implib").resolve()
        for line in manifest.read_text(encoding="utf-8").splitlines():
            name, separator, value = line.partition("=")
            if not separator or not value or name in imports:
                raise RuntimeError(f"Invalid import library manifest: {manifest}")
            path = Path(value)
            if not path.is_absolute() or path.resolve().parent != directory or path.suffix != ".a":
                raise RuntimeError(f"Invalid import library path: {value}")
            imports[name] = path
        if set(imports) != {Path(name).stem for name in expected} or len({path.name for path in imports.values()}) != len(imports):
            raise RuntimeError("Import library manifest does not match release libraries")
        unpatched.extend((imports[name], "libs/implib/" + imports[name].name) for name in sorted(imports))
    binary = build / "core/relinker" / executable
    needs_freetype_notices = bool(expected & {"libharfbuzz.prx", "libSceFreeType.prx", "libSceFreeTypeOt.prx", "libSceFontFt.prx"})
    if needs_freetype_notices:
        for source, name in (("LICENSE.TXT", "freetype-licenses.txt"), ("docs/FTL.TXT", "freetype-ftl.txt"), ("src/bdf/README", "freetype-bdf.txt"), ("src/pcf/README", "freetype-pcf.txt")):
            licenses.append((ROOT / "3rdparty/freetype" / source, "libs/licenses/" + name))
    for file in [*files, binary, *(source for source, _ in licenses), *(source for source, _ in unpatched)]:
        if not file.is_file() or file.stat().st_size == 0:
            raise RuntimeError(f"Missing or empty release file: {file}")
    asset = f"relinker-{version}.exe" if platform == "windows" else f"relinker-{version}"
    archives = {
        f"prx-{platform}-{version}": [(file, "libs/" + file.name) for file in files],
        f"prx-{platform}-unpatched-{version}": unpatched,
    }
    if bundle:
        pkgstream = build / "pkgstream" / ("libpkgstream.dll" if platform == "windows" else "libpkgstream.so")
        if not pkgstream.is_file() or not pkgstream.stat().st_size:
            raise RuntimeError(f"Missing pkgstream runtime: {pkgstream}")
        entries = [(file, "libs/" + file.name) for file in files]
        entries.extend(((binary, executable), (pkgstream, "libs/" + pkgstream.name)))
        kyty_gpu = build / "core/libs/libs/kyty_gpu.prx"
        if platform == "windows" and kyty_gpu.is_file():
            entries.append((kyty_gpu, "libs/kyty_gpu.prx"))
        for directory in ("launcher", "docs"):
            entries.extend(
                (path, path.relative_to(ROOT).as_posix())
                for path in sorted((ROOT / directory).rglob("*"))
                if path.is_file() and "__pycache__" not in path.parts and path.suffix != ".pyc"
            )
        if platform == "linux":
            helper = ROOT / "build-rust" / "anykyty-tool"
            if not helper.is_file():
                raise RuntimeError(
                    "Missing launcher helper build-rust/anykyty-tool; "
                    "run scripts/ci/build-rust-linux.sh first")
            entries.append((helper, "launcher/anykyty-tool"))
        if platform == "linux":
            entries.extend(linux_cxx_runtimes())
        if stem is not None:
            archives = {stem: entries}
        else:
            archives = {f"AnyKyty-{version}-{platform}-x86_64": entries}
    names = [stem + "." + fmt for stem in archives for fmt in formats] + ([] if bundle else [asset])
    if bundle and split_debug:
        names.extend(stem + "-debug-symbols." + fmt for stem in archives for fmt in formats)
    for name in names:
        destination = output / name
        if destination.exists() and not destination.is_file():
            raise RuntimeError(f"Release destination is not a file: {destination}")
        if os.name == "nt" and os.path.lexists(destination):
            attributes = destination.lstat().st_file_attributes
            if attributes & stat.FILE_ATTRIBUTE_DIRECTORY:
                raise RuntimeError(f"Release destination is not a file: {destination}")
            if attributes & stat.FILE_ATTRIBUTE_READONLY:
                raise RuntimeError(f"Release destination is read-only: {destination}")
    output.mkdir(parents=True, exist_ok=True)
    writers = {"zip": write_zip, "tar.gz": write_tar_gz, "tar.zst": write_tar_zst}
    with tempfile.TemporaryDirectory(prefix=".release-", dir=output) as temporary:
        staging = Path(temporary)
        if needs_freetype_notices:
            attribution = staging / "freetype-attribution.txt"
            with attribution.open("w", encoding="utf-8", newline="\n") as notice:
                notice.write("This software is based in part on the work of the FreeType Team.\nhttps://freetype.org/\n")
            licenses.append((attribution, "libs/licenses/freetype-attribution.txt"))
        for stem, entries in archives.items():
            tree = staging / ("tree-" + stem)
            for source, destination in entries + licenses:
                target = tree / destination
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source, target)
            if bundle:
                manifest = build_manifest(platform, build, version, stem)
                (tree / "build-info.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            debug_entries = None
            if split_debug:
                debug_tree = staging / ("tree-" + stem + "-debug-symbols")
                split_debug_symbols(tree, debug_tree, objcopy)
                debug_entries = tree_entries(debug_tree)
                for fmt in formats:
                    writers[fmt](staging, stem + "-debug-symbols", debug_entries, compression)
                shutil.rmtree(debug_tree)
            for fmt in formats:
                writers[fmt](staging, stem, tree_entries(tree), compression)
            shutil.rmtree(tree)
        if not bundle:
            shutil.copy2(binary, staging / asset)
        if needs_freetype_notices:
            attribution.unlink()
        promote_native_assets(staging, output)


def collect_docs(source, output):
    if not source.is_dir():
        raise RuntimeError(f"Documentation source is not a directory: {source}")
    documents = sorted(document for document in source.rglob("*.md") if document.is_file())
    if not documents:
        raise RuntimeError(f"No Markdown documents found in {source}")
    names = {file.name.casefold() for file in output.iterdir()} if output.exists() else set()
    for document in documents:
        if document.name.casefold() in names:
            raise RuntimeError(f"Duplicate release asset name: {document.name}")
        names.add(document.name.casefold())
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".docs-", dir=output) as temporary:
        staging = Path(temporary)
        for document in documents:
            shutil.copy2(document, staging / document.name)
        try:
            for document in documents:
                (staging / document.name).replace(output / document.name)
        except BaseException as error:
            failures = []
            for document in reversed(documents):
                staged = staging / document.name
                if staged.exists():
                    continue
                published = output / document.name
                try:
                    published.replace(staged)
                except OSError as recovery_error:
                    failures.append(f"{published}: {recovery_error}")
            if failures:
                raise RuntimeError(f"Documentation promotion failed: {error}; rollback failed: {'; '.join(failures)}; remaining published documents require recovery") from error
            raise


def package_web(build, output, version, revision):
    if not re.fullmatch(r"v[0-9A-Za-z][0-9A-Za-z._-]*", version) or version.endswith("."):
        raise ValueError(f"Invalid release tag for asset filenames: {version}")
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise ValueError("Web release revision must be a full commit SHA")
    source = build / "web"
    for name in WEB_FILES:
        file = source / name
        if not file.is_file() or file.stat().st_size == 0:
            raise RuntimeError(f"Missing or empty web release file: {file}")
    name = f"web-{version}.zip"
    destination = output / name
    if destination.exists() and not destination.is_file():
        raise RuntimeError(f"Release destination is not a file: {destination}")
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".release-", dir=output) as temporary:
        asset = Path(temporary) / name
        with zipfile.ZipFile(asset, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9, strict_timestamps=False) as archive:
            for file in WEB_FILES:
                archive.write(source / file, arcname=file)
            archive.writestr("web-release.json", json.dumps({"tag": version, "revision": revision}) + "\n")
        asset.replace(destination)


def main(argv=None):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="backslashreplace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--platform", choices=("linux", "windows", "web", "headers"))
    parser.add_argument("--build", type=Path)
    parser.add_argument("--version")
    parser.add_argument("--revision")
    parser.add_argument("--docs", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--format", choices=("zip", "tar.gz", "tar.zst"), action="append", dest="formats")
    parser.add_argument("--compression-level", type=int, choices=range(1, 10), default=9)
    parser.add_argument("--bundle", action="store_true", help="Package the complete patched runtime, launcher and docs once")
    parser.add_argument("--stem", help="Override the bundle archive stem (requires --bundle)")
    parser.add_argument("--split-debug", action="store_true", help="Produce separate debug-symbol archives (requires --bundle)")
    parser.add_argument("--objcopy", help="objcopy binary for --split-debug (default: llvm-objcopy from PATH)")
    args = parser.parse_args(argv)
    try:
        output = resolve_release_path(args.output)
        if args.docs is not None:
            if args.platform is not None or args.build is not None or args.version is not None or args.revision is not None:
                parser.error("--docs cannot be combined with --platform, --build, --version or --revision")
            collect_docs(resolve_release_path(args.docs), output)
        elif args.platform == "headers":
            if args.version is None or args.build is not None or args.revision is not None:
                parser.error("--platform headers requires --version and does not accept --build or --revision")
            package_headers.package(ROOT, output, args.version)
        else:
            if args.platform is None or args.build is None or args.version is None:
                parser.error("--platform, --build and --version are required when --docs is not specified")
            build = resolve_release_path(args.build)
            if args.platform == "web":
                if args.revision is None:
                    parser.error("--revision is required for --platform web")
                package_web(build, output, args.version, args.revision)
            else:
                if args.revision is not None:
                    parser.error("--revision requires --platform web")
                if args.stem is not None and not args.bundle:
                    parser.error("--stem requires --bundle")
                if args.split_debug and not args.bundle:
                    parser.error("--split-debug requires --bundle")
                package(args.platform, build, output, args.version, formats=tuple(dict.fromkeys(args.formats or ("zip", "tar.gz"))), compression=args.compression_level, bundle=args.bundle,
                        stem=args.stem, split_debug=args.split_debug, objcopy=args.objcopy)
    except (RuntimeError, ValueError, OSError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    sys.exit(main())
