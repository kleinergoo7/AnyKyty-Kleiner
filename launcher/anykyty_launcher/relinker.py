"""Executable preparation: stream the chosen executable, unwrap if needed,
and run the project's relinker.

The launcher never runs the emulator.  The only child processes started here
are the relinker and, when a container must be unwrapped, the project's
``tools/unwrap_self.py`` helper.  Tests inject fakes for both.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable

from .pkgstream import PkgStreamError, PackageScan, detect_magic
from .util import UtilError, ensure_dir, split_words

LineCallback = Callable[[str], None]
ProgressCallback = Callable[[float, str], None]


class PrepareError(RuntimeError):
    """Preparation can continue only after the user changes a setting."""


@dataclass
class PrepareOptions:
    relinker: str
    output_elf: Path
    workdir: Path
    helper: str = ""
    to_intel: bool = False
    skip_modules: bool = False
    registry: bool = False
    extra_relinker_args: Iterable[str] = ()


@dataclass
class PrepareResult:
    app_elf: str
    modules: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    log_lines: list[str] = field(default_factory=list)
    command: list[str] = field(default_factory=list)


@dataclass
class FolderInputs:
    """Plain-ELF inputs staged from an already extracted game folder."""

    executable: Path
    modules: list[str] = field(default_factory=list)
    module_dirs: list[str] = field(default_factory=list)
    source_root: Path = field(default_factory=Path)
    source_executable: Path = field(default_factory=Path)


def _which(candidates: Iterable[str]) -> str:
    for candidate in candidates:
        if candidate:
            path = Path(candidate).expanduser()
            if path.is_file():
                return str(path)
            found = shutil.which(str(candidate))
            if found:
                return found
    return ""


def find_relinker(explicit: str = "", source_root: str = "",
                  env: dict[str, str] | None = None) -> str:
    environment = os.environ if env is None else env
    candidates: list[str] = [
        explicit,
        environment.get("ANYKYTY_RELINKER", ""),
    ]
    if source_root:
        root = Path(source_root).expanduser()
        candidates.extend([
            str(root / "build" / "core" / "relinker" / "relinker"),
            str(root / "build" / "core" / "relinker" / "relinker.exe"),
            str(root / "core" / "relinker" / "relinker"),
        ])
    candidates.append("relinker")
    return _which(candidates)


def find_unwrap_helper(explicit: str = "", source_root: str = "",
                       launcher_root: str = "",
                       env: dict[str, str] | None = None) -> str:
    environment = os.environ if env is None else env
    candidates: list[str] = [
        explicit,
        environment.get("ANYKYTY_UNWRAP_SELF", ""),
    ]
    if source_root:
        candidates.append(str(Path(source_root).expanduser() / "tools" / "unwrap_self.py"))
    if launcher_root:
        candidates.append(str(Path(launcher_root).expanduser() / "tools" / "unwrap_self.py"))
    candidates.append("unwrap_self.py")
    return _which(candidates)


def find_libraries(explicit: str = "", source_root: str = "",
                   env: dict[str, str] | None = None) -> str:
    environment = os.environ if env is None else env
    candidates: list[str] = [explicit, environment.get("ANYKYTY_LIBS", "")]
    if source_root:
        root = Path(source_root).expanduser()
        candidates.extend([
            str(root / "build" / "core" / "libs" / "libs"),
            str(root / "runtime" / "libs"),
            str(root / "libs"),
        ])
    for candidate in candidates:
        if candidate and Path(candidate).expanduser().is_dir():
            return str(Path(candidate).expanduser())
    return ""


def _safe_relative(path: str) -> bool:
    """Reject empty, parent, separator and drive-prefix components."""
    return bool(path) and all(
        part and part not in (".", "..") and ":" not in part
        for part in path.replace("\\", "/").split("/")
    )


def is_elf_file(path: str | Path) -> bool:
    try:
        with Path(path).open("rb") as handle:
            return detect_magic(handle.read(4)) == "elf"
    except OSError:
        return False


def is_self_file(path: str | Path) -> bool:
    try:
        with Path(path).open("rb") as handle:
            return detect_magic(handle.read(4)) in ("self", "self-kernel")
    except OSError:
        return False


def _unwrap(helper: str, source: Path, destination: Path, log: LineCallback | None = None) -> None:
    if not helper:
        raise PrepareError(
            "The executable or module is a SELF/fSELF container. The relinker needs a plain "
            "ELF. Set the 'Unwrap helper' path to the project's tools/unwrap_self.py in "
            "Advanced settings, or place that helper in the source tree. No files were removed.")
    command = [sys.executable, helper, str(source), str(destination)]
    if log:
        log(f"Streaming helper: {' '.join(command)}")
    try:
        completed = subprocess.run(command, capture_output=True, text=True, errors="replace",
                                   check=False)
    except OSError as error:
        raise PrepareError(f"Could not start the SELF unwrap helper {helper}: {error}") from error
    for line in (completed.stdout + completed.stderr).splitlines():
        if log:
            log(line)
    if completed.returncode != 0 or not is_elf_file(destination):
        raise PrepareError(
            "The SELF unwrap helper did not produce a plain ELF. Confirm that the "
            f"executable or module is decrypted and that {helper} is the matching helper. "
            "The partial staged file remains in the work directory for inspection.")


GUEST_EXECUTABLE_NAMES = ("eboot.bin", "eboot.elf", "app.elf")
MODULE_DIR_NAMES = ("sce_module", "sce_modules", "prx", "Media/Modules", "Media/Plugins")


def _path_magic(path: str | Path) -> str:
    try:
        with Path(path).open("rb") as handle:
            return detect_magic(handle.read(4))
    except OSError:
        return "unknown"


def find_folder_executable(folder: str | Path) -> Path:
    """Find the guest executable in an extracted game folder."""
    folder = Path(folder).expanduser()
    if not folder.is_dir():
        raise PrepareError(f"The game folder does not exist or is not a directory: {folder}")
    for root in (folder, folder / "app0"):
        for name in GUEST_EXECUTABLE_NAMES:
            candidate = root / name
            if candidate.is_file():
                return candidate.resolve()
    # A user may drop the extracted title folder on the launcher instead of
    # opening it.  Look one level down, but never walk the whole game tree.
    ignored = {"app0", "sce_module", "sce_modules", "prx", "sce_sys", "media",
               "libs", "work", "python", "tools", "docs", "launcher"}
    try:
        children = sorted(child for child in folder.iterdir() if child.is_dir())
    except OSError:
        children = []
    for child in children:
        if child.name.casefold() in ignored:
            continue
        for name in GUEST_EXECUTABLE_NAMES:
            candidate = child / name
            if candidate.is_file():
                return candidate.resolve()
        for name in GUEST_EXECUTABLE_NAMES:
            candidate = child / "app0" / name
            if candidate.is_file():
                return candidate.resolve()
    raise PrepareError(
        f"No eboot.bin, eboot.elf or app.elf was found in {folder} or in a title folder "
        "directly below it.  Select the folder that contains eboot.bin and sce_module.")


def _folder_source_root(folder: Path, executable: Path) -> Path:
    if executable.parent.name.casefold() == "app0":
        return executable.parent
    app0 = folder / "app0"
    if app0.is_dir():
        try:
            if any(app0.iterdir()):
                return app0
        except OSError:
            pass
    return executable.parent


def find_module_dirs(folder: str | Path, executable: str | Path) -> list[tuple[str, Path]]:
    """Return (relative path, source directory) for every module directory."""
    folder = Path(folder).expanduser()
    executable = Path(executable).expanduser()
    bases: list[Path] = []
    for base in (executable.parent, folder, folder / "app0"):
        try:
            resolved = base.resolve()
        except OSError:
            resolved = base
        if resolved.is_dir() and resolved not in bases:
            bases.append(resolved)
    found: dict[str, tuple[str, Path]] = {}
    for base in bases:
        for relative in MODULE_DIR_NAMES:
            source = base / relative
            if source.is_dir() and relative.casefold() not in found:
                found[relative.casefold()] = (relative, source)
    return list(found.values())


def stage_inputs_folder(folder: str | Path, helper: str, inputs: str | Path,
                        log: LineCallback | None = None) -> FolderInputs:
    """Copy an extracted game's executable and modules into ``inputs`` as ELF.

    The user's game folder is read-only from this function's point of view: every
    SELF container is unwrapped into the staging directory, never in place.
    """
    folder = Path(folder).expanduser().resolve()
    source_executable = find_folder_executable(folder)
    source_root = _folder_source_root(folder, source_executable)
    inputs = Path(inputs)
    if inputs.exists():
        try:
            shutil.rmtree(inputs)
        except OSError as error:
            raise PrepareError(f"Could not clear the old input directory {inputs}: {error}") from error
    ensure_dir(inputs)

    staged = inputs / "eboot.bin"
    shutil.copy2(source_executable, staged)
    magic = _path_magic(staged)
    if log:
        log(f"folder executable={source_executable} magic={magic} size={staged.stat().st_size}")
    if magic == "elf":
        executable = inputs / "eboot.elf"
        os.replace(staged, executable)
    elif magic in ("self", "self-kernel"):
        if not helper:
            raise PrepareError(
                f"The executable {source_executable} is a SELF/fSELF container. The relinker "
                "needs a plain ELF. Set the unwrap helper to tools/unwrap_self.py.")
        executable = inputs / "eboot.elf"
        if log:
            log(f"unwrapping SELF executable {source_executable} -> {executable}")
        try:
            _unwrap(helper, staged, executable, log)
        except PrepareError as error:
            raise PrepareError(f"{source_executable}: {error}") from error
        try:
            staged.unlink()
        except OSError:
            pass
    else:
        raise PrepareError(
            f"The executable {source_executable} is neither ELF nor SELF (magic {magic}). "
            "Extract a decrypted copy of the game first.")

    modules: list[str] = []
    module_dirs: list[str] = []
    for relative_dir, source_dir in find_module_dirs(folder, source_executable):
        module_dirs.append(relative_dir)
        if log:
            log(f"module dir {relative_dir} <- {source_dir}")
        for path in sorted(source_dir.rglob("*")):
            if not path.is_file():
                continue
            relative = (Path(relative_dir) / path.relative_to(source_dir)).as_posix()
            destination = inputs / relative
            ensure_dir(destination.parent)
            if destination.exists():
                raise PrepareError(f"Two module files map to the same staged path: {relative}")
            shutil.copy2(path, destination)
            module_magic = _path_magic(destination)
            if module_magic in ("self", "self-kernel"):
                if not helper:
                    raise PrepareError(
                        f"The module {path} is a SELF/fSELF container. The relinker needs a "
                        "plain ELF. Set the unwrap helper to tools/unwrap_self.py.")
                unwrapped = destination.with_name(destination.name + ".unwrapped")
                if log:
                    log(f"unwrapping SELF module {relative} -> {unwrapped.name}")
                try:
                    _unwrap(helper, destination, unwrapped, log)
                except PrepareError as error:
                    raise PrepareError(f"{path}: {error}") from error
                os.replace(unwrapped, destination)
            elif module_magic != "elf" and log:
                log(f"module {relative} has magic {module_magic}; keeping it unchanged")
            modules.append(relative)
    if log:
        log(f"staged {len(modules)} module file(s) from {len(module_dirs)} module dir(s)")
    return FolderInputs(executable=executable, modules=modules, module_dirs=module_dirs,
                        source_root=source_root, source_executable=source_executable)


def stage_inputs(stream: Any, scan: PackageScan, options: PrepareOptions,
                 log: LineCallback | None = None,
                 progress: ProgressCallback | None = None) -> tuple[Path, list[str]]:
    """Stream only the chosen executable and bundled modules into workdir."""
    work = ensure_dir(Path(options.workdir))
    inputs = ensure_dir(work / "inputs")
    return stage_inputs_stream(stream, scan, options, inputs, log, progress)


def build_relinker_command(relinker: str, input_elf: str | Path, output_elf: str | Path,
                           module_root: str | Path, *,
                           to_intel: bool = False, skip_modules: bool = False,
                           registry: bool = False,
                           extra_args: Iterable[str] = ()) -> list[str]:
    if not relinker:
        raise PrepareError("The relinker path is empty.")
    command = [str(relinker)]
    if skip_modules:
        command.append("--skip-sce-module")
    else:
        command.extend(["--sce-module-path", str(module_root)])
    if to_intel:
        command.append("--to-intel")
    if registry:
        command.append("--registry")
    command.extend(list(extra_args))
    command.extend(["--", str(input_elf), str(output_elf)])
    return command


def _hint_for_failure(lines: list[str]) -> str:
    text = "\n".join(lines[-40:]).casefold()
    if "none of the standard module directories" in text or "sce_module" in text and "error" in text:
        return (" The package's module directory was not found; check the advanced module "
                "settings or use a package with a standard sce_module directory.")
    if "glibc" in text or "glibcxx" in text:
        return (" The relinker or the host system libraries are older than this build "
                "requires. Use the statically linked relinker from this release.")
    if "self" in text:
        return (" A SELF container reached the relinker. Verify the unwrap helper path.")
    if "permission" in text:
        return " Check execute permission and write access to the profile work directory."
    return ""


def run_relinker(command: list[str], cwd: str | Path, env: dict[str, str] | None = None,
                 log: LineCallback | None = None) -> tuple[int, list[str]]:
    lines: list[str] = []
    try:
        process = subprocess.Popen(command, cwd=str(cwd), env=env, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   errors="replace", bufsize=1)
    except FileNotFoundError as error:
        raise PrepareError(
            f"The relinker was not found at {command[0]}. Set the correct path in Advanced "
            "settings or build the relinker with ANYPS5_RELINKER_ONLY=ON.") from error
    except OSError as error:
        raise PrepareError(f"Could not start the relinker {command[0]}: {error}") from error
    assert process.stdout is not None
    try:
        for raw in process.stdout:
            line = raw.rstrip("\r\n")
            lines.append(line)
            if log:
                log(line)
    finally:
        process.stdout.close()
    returncode = process.wait()
    if returncode != 0:
        raise PrepareError(
            f"The relinker failed with exit code {returncode}.{_hint_for_failure(lines)} "
            "The full output is in the launcher log.")
    return returncode, lines


def prepare_executable(stream: Any, scan: PackageScan, options: PrepareOptions,
                       environment: dict[str, str] | None = None,
                       log: LineCallback | None = None,
                       progress: ProgressCallback | None = None) -> PrepareResult:
    if not options.relinker or not Path(options.relinker).is_file():
        raise PrepareError(
            "The relinker was not found. Set its path in Advanced settings, or build it "
            "with ANYPS5_RELINKER_ONLY=ON. No files were changed.")
    work = ensure_dir(Path(options.workdir))
    for stale in ("inputs", "app0"):
        target = work / stale
        if target.is_symlink() or target.is_file():
            target.unlink()
        elif target.is_dir():
            shutil.rmtree(target)
    inputs = ensure_dir(work / "inputs")
    executable, modules = stage_inputs_stream(stream, scan, options, inputs, log, progress)
    output = work / "app.elf.new"
    # A stale failed output is ours, not a user file; replace it.
    if output.exists():
        try:
            output.unlink()
        except OSError:
            pass
    command = build_relinker_command(
        options.relinker, executable, output, inputs,
        to_intel=options.to_intel, skip_modules=options.skip_modules,
        registry=options.registry, extra_args=options.extra_relinker_args)
    if log:
        log("Relinker command: " + " ".join(command))
    if progress:
        progress(75.0, "Relinking the executable")
    _, lines = run_relinker(command, work, environment, log)
    if not output.is_file() or output.stat().st_size <= 0 or not is_elf_file(output):
        raise PrepareError(
            "The relinker completed without producing a native ELF executable. "
            "See the log for its output.")
    final = Path(options.output_elf)
    ensure_dir(final.parent)
    os.replace(output, final)
    try:
        os.chmod(final, 0o755)
    except OSError:
        pass
    if progress:
        progress(100.0, "Executable ready")
    return PrepareResult(app_elf=str(final), modules=modules, warnings=[], log_lines=lines,
                         command=command)


def stage_inputs_stream(stream: Any, scan: PackageScan, options: PrepareOptions,
                        inputs: Path, log: LineCallback | None = None,
                        progress: ProgressCallback | None = None) -> tuple[Path, list[str]]:
    """Same as stage_inputs, with an explicit input directory for tests and reuse."""
    if not scan.selected:
        raise PrepareError("No executable was found in the package.")
    raw = inputs / "eboot.raw"
    executable = inputs / "eboot.elf"
    modules: list[str] = []
    if log:
        log(f"Streaming {scan.selected} from the FPKG (no full extraction).")
    last = [0.0]

    def executable_progress(done: int, total: int) -> None:
        if progress:
            share = (done / total * 55.0) if total else 55.0
            if share - last[0] >= 0.5 or done == total:
                last[0] = share
                progress(share, f"Streaming executable: {done / (1024 * 1024):.1f} MiB")

    stream.extract(scan.selected, raw, progress=executable_progress)
    with raw.open("rb") as handle:
        magic = detect_magic(handle.read(4))
    if magic == "elf":
        os.replace(raw, executable)
    elif magic in ("self", "self-kernel"):
        if log:
            log("The streamed executable is a SELF/fSELF container; unwrapping it.")
        _unwrap(options.helper, raw, executable, log)
        try:
            raw.unlink()
        except OSError:
            pass
    else:
        raise PrepareError(
            f"The streamed executable {scan.selected} is neither ELF nor SELF. "
            "The package may be encrypted or use an unsupported layout.")

    total_modules = len(scan.modules)
    executable_parent = scan.selected.rsplit("/", 1)[0] if "/" in scan.selected else ""
    parent_prefix = executable_parent + "/" if executable_parent else ""
    for index, module in enumerate(scan.modules, 1):
        relative = module.path[len(parent_prefix):] if parent_prefix and module.path.startswith(parent_prefix) else module.path
        if not _safe_relative(relative):
            raise PrepareError(f"The module path is not safe to stage: {module.path}")
        destination = inputs / relative
        if log:
            log(f"Streaming module {index}/{total_modules}: {module.path}")
        stream.extract(module.path, destination)
        if module.magic in ("self", "self-kernel"):
            unwrapped = destination.with_name(destination.name + ".elf")
            _unwrap(options.helper, destination, unwrapped, log)
            os.replace(unwrapped, destination)
        modules.append(str(destination.relative_to(inputs)))
        if progress and total_modules:
            progress(55.0 + 15.0 * index / total_modules,
                     f"Streaming modules: {index}/{total_modules}")
    if progress:
        progress(72.0, "Inputs streamed; preparing the relinker command")
    return executable, modules


def parse_extra_relinker_args(text: str) -> list[str]:
    try:
        words = split_words(text)
    except UtilError as error:
        raise PrepareError(f"cannot parse relinker arguments: {error}") from error
    for word in words:
        if "\x00" in word:
            raise PrepareError("relinker arguments cannot contain NUL")
    return words
