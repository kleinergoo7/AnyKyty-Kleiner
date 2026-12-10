#!/usr/bin/env python3
"""Config-gated, validated, atomic merge of kyty pipeline-cache seed dirs.

Formalizes the manual seed-base-9 merge: kpm line-union across
``bench-*/PipelineCache.run`` manifests, ``.use`` from the largest source,
compute-v1/linked-v1 file union, ``.bin``/``.code`` unchanged (identical).

Usage:
    seed_merge.py BASE_SEED OUT_SEED SOURCE1 [SOURCE2...] [--dry-run]
                  [--skip-incomplete-sources]
                  [--file-conflict-policy refuse|first-wins|majority-wins]

Exit codes (distinct, script-friendly):
    0  success (with --skip-incomplete-sources: success, skipped sources
       are reported in the summary and on stderr)
    2  fingerprint refusal (format/header/.bin/.code identity mismatch
       across base and sources; nothing is written)
    3  validation failure (unparseable/truncated kpm or .use, unresolved
       pipeline->module references, missing code-store entries, corrupt
       linked-v1 checksums, same-name differing files, incomplete source
       without --skip-incomplete-sources; nothing is written)
    4  I/O error (missing/unreadable path, out-seed exists, disk errors,
       failed atomic rename; a partial temp dir is removed)
    5  usage error (bad command line)

Atomicity: the output is built in a sibling temp dir ``OUT_SEED.tmp.<pid>``
on the same filesystem, every file is fsynced, the temp dir is fsynced,
then ``os.rename`` atomically publishes it. OUT_SEED must not exist.
Inputs are only ever read, never modified. See
docs/dev/experimental/SEED_MERGE.md for the full design.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import os
import re
import shutil
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

EXIT_OK = 0
EXIT_FINGERPRINT = 2
EXIT_VALIDATION = 3
EXIT_IO = 4
EXIT_USAGE = 5

KPM_HEADER_RE = re.compile(r"^# kyty pipeline manifest v(\d+)$")
EXPECTED_KPM_FORMAT = 1  # ManifestFormat in pipelineManifest.h
USE_HEADER = "# kyty shader use order v1"
CODE_MAGIC = b"KTYCODE1"
HEADER_BYTES = 64  # fingerprint header window for .bin / .renderer.bin
MAX_LINKED_BYTES = 64 << 20  # mirrors linkedComputeCache.cpp MaxLinkedBytes

M_ID_RE = re.compile(r"^[0-9a-f]{12}$")
T_KEY_RE = re.compile(r"^[0-9a-f]{16}$")
HEX16_RE = re.compile(r"^[0-9a-f]{16}$")
STAGE_RE = re.compile(r"^(vs|ps|cs|mesh|ls|hs|tes)$")
TOKEN_RE = re.compile(r"^[\x21-\x7e]+$")  # printable, no control chars
COMPUTE_NAME_RE = re.compile(r"^[0-9a-f]{16}-[0-9a-f]{16}\.bin$")
LINKED_NAME_RE = re.compile(r"^[0-9a-f]{16}\.bin$")

P_STAGE_KEYS = ("v", "h", "d", "p")

# compute-v1 internal format (shaders.cpp): header 84 B = magic(8) +
# device key (u32 size + 32 B) + pipeline key (u32 + 32 B) + u32 count;
# records 48 B = key(36 B) + u32 size + u64 XXH3 checksum; then blobs.
CB_MAGIC = b"KYTYCB1\x00"
CB_KEY_BYTES = 32
CB_HEADER_SIZE = 84
CB_RECORD_SIZE = 48
CB_MAX_COUNT = 16
CB_MAX_BLOB_BYTES = 32 << 20


class FingerprintRefusal(Exception):
    pass


class ValidationFailure(Exception):
    pass


def sha256_stream(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# --- optional XXH3 (linked-v1 checksum) via system libxxhash ---------------
_xxh3 = None
try:
    _lib = ctypes.CDLL("libxxhash.so.0")
    _lib.XXH3_64bits.restype = ctypes.c_ulonglong
    _lib.XXH3_64bits.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    _xxh3 = _lib.XXH3_64bits
except OSError:
    _xxh3 = None


def xxh3_64(data: bytes) -> int | None:
    if _xxh3 is None:
        return None
    return _xxh3(data, len(data))


# --- seed discovery ----------------------------------------------------------

@dataclass
class SeedFiles:
    root: Path
    stem: str  # e.g. PPSA38500_01.002.001
    title: str  # e.g. PPSA38500
    kpm: Path | None = None
    code: Path | None = None
    use: Path | None = None
    bin: Path | None = None
    renderer_bin: Path | None = None
    compute_dir: Path | None = None
    linked_dir: Path | None = None
    unclean_markers: list[str] = field(default_factory=list)


def discover_seed(root: Path, label: str) -> SeedFiles:
    """Locate the seed file set in *root*.

    Recognizes both a plain seed dir (seed-base-N) and a bench
    PipelineCache.run dir (same seed names plus .shaders/.unclean extras,
    which are ignored apart from the unclean-marker report).
    """
    if not root.is_dir():
        raise ValidationFailure(f"{label}: not a directory: {root}")
    names = {p.name: p for p in root.iterdir()}

    code_files = [n for n in names if n.endswith(".code")]
    if len(code_files) != 1:
        stems = sorted(n[: -len(".code")] for n in code_files)
        raise ValidationFailure(
            f"{label}: expected exactly one *.code store in {root}, "
            f"found {len(code_files)} {stems or '(none)'} — incomplete seed dir"
        )
    stem = code_files[0][: -len(".code")]

    bin_files = [n for n in names if n.endswith(".bin") and not n.endswith(".renderer.bin")]
    if len(bin_files) != 1:
        raise ValidationFailure(
            f"{label}: expected exactly one driver-cache *.bin in {root}, "
            f"found {len(bin_files)} {sorted(bin_files) or '(none)'} — incomplete seed dir"
        )
    title = bin_files[0][: -len(".bin")]

    def pick(cond: str, required: bool) -> Path | None:
        p = names.get(cond)
        if p is None and required:
            raise ValidationFailure(f"{label}: missing required seed file {cond} in {root}")
        return p

    seeds = SeedFiles(
        root=root,
        stem=stem,
        title=title,
        kpm=pick(stem + ".kpm", required=True),
        code=names[stem + ".code"],
        use=pick(stem + ".use", required=True),
        bin=names[title + ".bin"],
        renderer_bin=pick(title + ".renderer.bin", required=True),
        compute_dir=names.get(stem + ".compute-v1"),
        linked_dir=names.get(title + ".linked-v1"),
    )
    for sub in (seeds.compute_dir, seeds.linked_dir):
        if sub is not None and not sub.is_dir():
            raise ValidationFailure(f"{label}: {sub} is not a directory")
    seeds.unclean_markers = sorted(n for n in names if n.endswith(".unclean"))
    return seeds


# --- fingerprint --------------------------------------------------------------

@dataclass
class Fingerprint:
    stem: str
    title: str
    kpm_header: str
    kpm_format: int | None
    code_magic: bytes
    code_size: int
    bin_size: int
    bin_header_sha256: str
    renderer_size: int
    renderer_header_sha256: str
    use_header: str


def _head(path: Path, n: int) -> bytes:
    with open(path, "rb") as fh:
        return fh.read(n)


def read_fingerprint(seeds: SeedFiles, label: str) -> Fingerprint:
    assert seeds.kpm and seeds.code and seeds.bin and seeds.renderer_bin and seeds.use
    kpm_header = _head(seeds.kpm, 4096).split(b"\n", 1)[0].decode("ascii", "replace")
    m = KPM_HEADER_RE.match(kpm_header)
    code_size = seeds.code.stat().st_size
    return Fingerprint(
        stem=seeds.stem,
        title=seeds.title,
        kpm_header=kpm_header,
        kpm_format=int(m.group(1)) if m else None,
        code_magic=_head(seeds.code, len(CODE_MAGIC)),
        code_size=code_size,
        bin_size=seeds.bin.stat().st_size,
        bin_header_sha256=hashlib.sha256(_head(seeds.bin, HEADER_BYTES)).hexdigest(),
        renderer_size=seeds.renderer_bin.stat().st_size,
        renderer_header_sha256=hashlib.sha256(_head(seeds.renderer_bin, HEADER_BYTES)).hexdigest(),
        use_header=_head(seeds.use, 4096).split(b"\n", 1)[0].decode("ascii", "replace"),
    )


def check_fingerprints(base_fp: Fingerprint, others: list[tuple[str, Fingerprint]]) -> None:
    """Refuse (exit 2) on any identity mismatch against the base."""

    def diff(fp: Fingerprint) -> list[str]:
        out = []
        if fp.stem != base_fp.stem:
            out.append(f"stem {fp.stem!r} != base {base_fp.stem!r}")
        if fp.title != base_fp.title:
            out.append(f"title {fp.title!r} != base {base_fp.title!r}")
        if fp.kpm_header != base_fp.kpm_header:
            out.append(f"kpm header {fp.kpm_header!r} != base {base_fp.kpm_header!r}")
        if fp.kpm_format != EXPECTED_KPM_FORMAT:
            out.append(f"kpm format v{fp.kpm_format} != supported v{EXPECTED_KPM_FORMAT}")
        if fp.code_magic != CODE_MAGIC:
            out.append(f".code magic {fp.code_magic!r} != {CODE_MAGIC!r}")
        if fp.code_size != base_fp.code_size:
            out.append(f".code size {fp.code_size} != base {base_fp.code_size}")
        if fp.bin_size != base_fp.bin_size or fp.bin_header_sha256 != base_fp.bin_header_sha256:
            out.append(
                f".bin identity differs (size {fp.bin_size} vs {base_fp.bin_size}, "
                f"header64 sha256 {fp.bin_header_sha256[:16]} vs {base_fp.bin_header_sha256[:16]})"
            )
        if (
            fp.renderer_size != base_fp.renderer_size
            or fp.renderer_header_sha256 != base_fp.renderer_header_sha256
        ):
            out.append(
                f".renderer.bin identity differs (size {fp.renderer_size} vs "
                f"{base_fp.renderer_size}, header64 sha256 "
                f"{fp.renderer_header_sha256[:16]} vs {base_fp.renderer_header_sha256[:16]})"
            )
        if fp.use_header != base_fp.use_header:
            out.append(f".use header {fp.use_header!r} != base {base_fp.use_header!r}")
        return out

    problems = []
    if base_fp.kpm_format != EXPECTED_KPM_FORMAT:
        problems.append(f"base: unsupported kpm format v{base_fp.kpm_format}")
    if base_fp.code_magic != CODE_MAGIC:
        problems.append(f"base: bad .code magic {base_fp.code_magic!r}")
    for label, fp in others:
        for d in diff(fp):
            problems.append(f"{label}: {d}")
    if problems:
        raise FingerprintRefusal(
            "seed fingerprint mismatch — refusing to merge across identities:\n  "
            + "\n  ".join(problems)
        )


# --- .code store sanity ---------------------------------------------------------

def scan_code_store(path: Path, label: str) -> set[int]:
    """Tile the KTYCODE1 record chain; return the set of shader hashes.

    Mirrors IndexCachedShaderCode in RtProbeCache.cpp: 8-byte magic, then
    records of (u64 hash, u32 words, u32 compressedBytes) + payload.
    Any truncation/zero-size record is a validation failure.
    """
    size = path.stat().st_size
    hashes: set[int] = set()
    with open(path, "rb") as fh:
        magic = fh.read(len(CODE_MAGIC))
        if magic != CODE_MAGIC:
            raise ValidationFailure(f"{label}: .code magic {magic!r} != {CODE_MAGIC!r}")
        remaining = size - len(CODE_MAGIC)
        while remaining:
            if remaining < 16:
                raise ValidationFailure(f"{label}: truncated .code record header ({remaining} B left)")
            hdr = fh.read(16)
            if len(hdr) < 16:
                raise ValidationFailure(f"{label}: truncated .code record header")
            h, words, comp = struct.unpack("<QII", hdr)
            remaining -= 16
            if words == 0 or comp == 0:
                raise ValidationFailure(f"{label}: .code record with words={words} compressed={comp}")
            if comp > remaining:
                raise ValidationFailure(f"{label}: truncated .code payload (need {comp}, have {remaining})")
            if h != 0:
                hashes.add(h)
            fh.seek(comp, os.SEEK_CUR)
            remaining -= comp
    return hashes


# --- kpm parsing ------------------------------------------------------------------

@dataclass
class KpmData:
    header: str
    modules: dict[str, str]  # M id -> full line (first-wins)
    pipelines: dict[str, str]  # full line -> full line (identical-line dedupe)
    layouts: dict[str, str]  # T key -> full line (first-wins)
    code_hashes: set[int] = field(default_factory=set)


def _check_tokens(tokens: list[str], where: str) -> dict[str, str]:
    """Validate tokens; return key->value map (flags map to '')."""
    seen: dict[str, str] = {}
    for tok in tokens:
        if not TOKEN_RE.match(tok):
            raise ValidationFailure(f"{where}: non-printable/whitespace token {tok!r}")
        key, eq, val = tok.partition("=")
        if key in seen:
            raise ValidationFailure(f"{where}: duplicate key {key!r} in line")
        seen[key] = val if eq else ""
    return seen


def parse_kpm(path: Path, label: str) -> KpmData:
    raw = path.read_bytes()
    if not raw.endswith(b"\n"):
        raise ValidationFailure(f"{label}: kpm does not end with newline — truncated file?")
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as e:
        raise ValidationFailure(f"{label}: kpm is not ASCII ({e})") from e
    lines = text.split("\n")[:-1]  # drop trailing empty from final \n
    if not lines:
        raise ValidationFailure(f"{label}: empty kpm")
    header = lines[0]
    if not KPM_HEADER_RE.match(header):
        raise ValidationFailure(f"{label}: bad kpm header {header!r}")
    data = KpmData(header=header, modules={}, pipelines={}, layouts={})
    for lineno, line in enumerate(lines[1:], start=2):
        where = f"{label} kpm line {lineno}"
        if not line:
            raise ValidationFailure(f"{where}: blank line")
        if "\r" in line:
            raise ValidationFailure(f"{where}: CR character (expected LF-only)")
        if line.startswith("#"):
            continue  # comments tolerated, as in the loader
        toks = line.split(" ")
        if any(t == "" for t in toks):
            raise ValidationFailure(f"{where}: empty token (double space?)")
        kind = toks[0]
        if kind == "M":
            if len(toks) < 4 or not M_ID_RE.match(toks[1]) or not STAGE_RE.match(toks[2]):
                raise ValidationFailure(f"{where}: malformed M line: {line[:120]!r}")
            fields = _check_tokens(toks[3:], where)
            code = fields.get("code")
            if code is None or not HEX16_RE.match(code):
                raise ValidationFailure(f"{where}: M line without valid code=<16hex>")
            data.code_hashes.add(int(code, 16))
            mid = toks[1]
            prev = data.modules.get(mid)
            if prev is None:
                data.modules[mid] = line
            elif prev != line:
                raise ValidationFailure(
                    f"{where}: conflicting M id {mid} (same key, differing text) — "
                    "first-wins dedupe would silently drop one; treating as corruption"
                )
        elif kind == "P":
            if len(toks) < 2:
                raise ValidationFailure(f"{where}: malformed P line")
            fields = _check_tokens(toks[1:], where)
            for key in P_STAGE_KEYS:
                if key in fields and not M_ID_RE.match(fields[key]):
                    raise ValidationFailure(f"{where}: P stage {key}= not a 12-hex module id")
            if not any(k in fields for k in P_STAGE_KEYS):
                raise ValidationFailure(f"{where}: P line without any stage reference")
            data.pipelines[line] = line
        elif kind == "T":
            if len(toks) < 2 or not T_KEY_RE.match(toks[1]):
                raise ValidationFailure(f"{where}: malformed T line: {line[:120]!r}")
            _check_tokens(toks[2:], where)
            prev = data.layouts.get(toks[1])
            if prev is None:
                data.layouts[toks[1]] = line
            elif prev != line:
                raise ValidationFailure(f"{where}: conflicting T key {toks[1]} (differing text)")
        else:
            raise ValidationFailure(f"{where}: unknown line kind {kind!r} (loader would ignore/drop it)")
    return data


def pipeline_refs(line: str) -> list[str]:
    refs = []
    for tok in line.split(" ")[1:]:
        k, eq, v = tok.partition("=")
        if eq and k in P_STAGE_KEYS:
            refs.append(v)
    return refs


# --- .use parsing -------------------------------------------------------------------

@dataclass
class UseData:
    entries: int  # non-marker, non-header lines == total count used for max pick
    size: int


def parse_use(path: Path, label: str) -> UseData:
    raw = path.read_bytes()
    if not raw.endswith(b"\n"):
        raise ValidationFailure(f"{label}: .use does not end with newline — truncated file?")
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as e:
        raise ValidationFailure(f"{label}: .use is not ASCII ({e})") from e
    lines = text.split("\n")[:-1]
    if not lines or lines[0] != USE_HEADER:
        raise ValidationFailure(f"{label}: bad .use header {lines[0] if lines else ''!r}")
    entries = 0
    for lineno, line in enumerate(lines[1:], start=2):
        if not line:
            raise ValidationFailure(f"{label}: .use line {lineno}: blank line")
        if re.fullmatch(r"[A-Z]", line):
            continue  # section markers S/T/W/...
        if not HEX16_RE.match(line):
            raise ValidationFailure(f"{label}: .use line {lineno}: malformed entry {line[:40]!r}")
        entries += 1
    return UseData(entries=entries, size=len(raw))


# --- per-source load ------------------------------------------------------------------

@dataclass
class LoadedSeed:
    label: str
    seeds: SeedFiles
    fp: Fingerprint
    kpm: KpmData
    use: UseData
    code_hashes: set[int]
    bin_sha256: str
    renderer_sha256: str
    code_sha256: str


def load_seed(root: Path, label: str) -> LoadedSeed:
    seeds = discover_seed(root, label)
    assert seeds.kpm and seeds.use and seeds.code and seeds.bin and seeds.renderer_bin
    fp = read_fingerprint(seeds, label)
    kpm = parse_kpm(seeds.kpm, label)
    use = parse_use(seeds.use, label)
    code_hashes = scan_code_store(seeds.code, label)
    # per-source reference integrity: P refs resolve inside this source,
    # every M code= hash is present in its .code store.
    for line in kpm.pipelines:
        for ref in pipeline_refs(line):
            if ref not in kpm.modules:
                raise ValidationFailure(
                    f"{label}: P line references M {ref} not present in its own kpm — "
                    "incomplete/truncated source?"
                )
    missing = kpm.code_hashes - code_hashes
    if missing:
        raise ValidationFailure(
            f"{label}: {len(missing)} M code= hashes absent from .code store "
            f"(e.g. {sorted(hex(x) for x in missing)[:3]})"
        )
    return LoadedSeed(
        label=label,
        seeds=seeds,
        fp=fp,
        kpm=kpm,
        use=use,
        code_hashes=code_hashes,
        bin_sha256=sha256_stream(seeds.bin),
        renderer_sha256=sha256_stream(seeds.renderer_bin),
        code_sha256=sha256_stream(seeds.code),
    )


# --- dir file-union ---------------------------------------------------------------------

@dataclass
class FileConflict:
    dirname: str
    name: str
    variants: list[str]  # human-readable per-variant summary
    chosen: str  # label of the source the kept variant came from


@dataclass
class DirUnion:
    """Plan for one file-union dir: name -> source path to copy from."""

    plan: dict[str, Path] = field(default_factory=dict)
    added_per_source: dict[str, int] = field(default_factory=dict)
    identical_per_source: dict[str, int] = field(default_factory=dict)
    dropped_per_source: dict[str, int] = field(default_factory=dict)
    conflicts: list[FileConflict] = field(default_factory=list)


def _validate_compute_blob(data: bytes, path: Path, label: str) -> None:
    """Internal format check mirroring RestorePipelineBinary (shaders.cpp):
    magic, filename hashes == XXH3(device/pipeline keys), records tile the
    file exactly, per-record XXH3(blob) == stored checksum."""
    where = f"{label}: {path.name}"
    if len(data) < CB_HEADER_SIZE:
        raise ValidationFailure(f"{where}: compute-v1 size {len(data)} < header {CB_HEADER_SIZE}")
    if data[:8] != CB_MAGIC:
        raise ValidationFailure(f"{where}: bad compute-v1 magic {data[:8]!r}")
    dev_size, pipe_size, count = struct.unpack_from("<I", data, 8)[0], struct.unpack_from("<I", data, 44)[0], struct.unpack_from("<I", data, 80)[0]
    dev = data[12 : 12 + CB_KEY_BYTES]
    pipe = data[48 : 48 + CB_KEY_BYTES]
    if not (1 <= dev_size <= CB_KEY_BYTES and 1 <= pipe_size <= CB_KEY_BYTES):
        raise ValidationFailure(f"{where}: invalid key sizes dev={dev_size} pipe={pipe_size}")
    if count > CB_MAX_COUNT:
        raise ValidationFailure(f"{where}: record count {count} > {CB_MAX_COUNT}")
    if _xxh3 is not None:
        want_dev, want_pipe = path.name.split("-")
        want_dev, want_pipe = want_dev.strip(), want_pipe[:-4]
        if f"{xxh3_64(dev[:dev_size]):016x}" != want_dev or f"{xxh3_64(pipe[:pipe_size]):016x}" != want_pipe:
            raise ValidationFailure(f"{where}: header keys do not hash to the file name")
    # Layout (WriteComputeBinaryFile): header, all records, then all blobs.
    rec_end = CB_HEADER_SIZE + count * CB_RECORD_SIZE
    if rec_end > len(data):
        raise ValidationFailure(f"{where}: truncated records block")
    records = []
    for i in range(count):
        off = CB_HEADER_SIZE + i * CB_RECORD_SIZE
        rkey_size = struct.unpack_from("<I", data, off)[0]
        rsize = struct.unpack_from("<I", data, off + 36)[0]
        rsum = struct.unpack_from("<Q", data, off + 40)[0]
        if not (1 <= rkey_size <= CB_KEY_BYTES) or rsize == 0:
            raise ValidationFailure(f"{where}: record {i} invalid key/size")
        records.append((rsize, rsum))
    off = rec_end
    total = 0
    for i, (rsize, rsum) in enumerate(records):
        total += rsize
        if total > CB_MAX_BLOB_BYTES or off + rsize > len(data):
            raise ValidationFailure(f"{where}: record {i} overruns file")
        if _xxh3 is not None and xxh3_64(data[off : off + rsize]) != rsum:
            raise ValidationFailure(f"{where}: record {i} XXH3 checksum mismatch — corrupt/truncated")
        off += rsize
    if off != len(data):
        raise ValidationFailure(f"{where}: records end at {off}, file is {len(data)} bytes (trailing/truncated)")


def _read_and_validate(path: Path, which: str, label: str) -> str:
    """Validate one union file internally; return its SHA-256."""
    data = path.read_bytes()
    if not data:
        raise ValidationFailure(f"{label}: zero-length file {path.name}")
    if which == "linked":
        if len(data) <= 8 or len(data) > MAX_LINKED_BYTES:
            raise ValidationFailure(f"{label}: {path.name}: linked-v1 size {len(data)} out of range")
        if _xxh3 is not None:
            stored = struct.unpack("<Q", data[:8])[0]
            if xxh3_64(data[8:]) != stored:
                raise ValidationFailure(f"{label}: {path.name}: linked-v1 XXH3 checksum mismatch — corrupt/truncated")
    else:
        _validate_compute_blob(data, path, label)
    return hashlib.sha256(data).hexdigest()


def plan_dir_union(
    loaded: list[LoadedSeed],
    which: str,  # "compute" or "linked"
    policy: str,  # refuse | first-wins | majority-wins
) -> DirUnion:
    union = DirUnion()
    dirname_of = lambda s: (s.seeds.compute_dir or s.seeds.linked_dir)
    name_re = COMPUTE_NAME_RE if which == "compute" else LINKED_NAME_RE
    # name -> sha256 -> {"path", "count", "first_idx", "labels"}
    variants: dict[str, dict[str, dict]] = {}
    order: dict[str, int] = {s.label: i for i, s in enumerate(loaded)}
    for idx, seed in enumerate(loaded):
        d = seed.seeds.compute_dir if which == "compute" else seed.seeds.linked_dir
        union.added_per_source[seed.label] = 0
        union.identical_per_source[seed.label] = 0
        union.dropped_per_source[seed.label] = 0
        if d is None:
            continue
        for path in sorted(d.iterdir()):
            if not path.is_file():
                raise ValidationFailure(f"{seed.label}: {path} is not a regular file")
            if not name_re.match(path.name):
                raise ValidationFailure(f"{seed.label}: unexpected file name {path.name!r} in {d.name}")
            h = _read_and_validate(path, which, f"{seed.label} {d.name}")
            by_sha = variants.setdefault(path.name, {})
            v = by_sha.setdefault(h, {"path": path, "count": 0, "first_idx": idx, "labels": []})
            v["count"] += 1
            v["labels"].append(seed.label)
    # Resolve every name to one kept variant.
    all_conflicts: list[FileConflict] = []
    for name in sorted(variants):
        by_sha = variants[name]
        # which label introduced this name first (for added counts):
        intro_idx = min(v["first_idx"] for v in by_sha.values())
        union.added_per_source[loaded[intro_idx].label] += 1
        if len(by_sha) == 1:
            v = next(iter(by_sha.values()))
            union.plan[name] = v["path"]
            for lab in v["labels"][1:]:
                union.identical_per_source[lab] += 1
            continue
        # differing same-name variants
        summary = [
            f"sha256={h[:12]}… size={v['path'].stat().st_size} from {v['labels']} ({v['path']})"
            for h, v in sorted(by_sha.items(), key=lambda kv: kv[1]["first_idx"])
        ]
        if policy == "refuse":
            all_conflicts.append(FileConflict(dirname_of(loaded[0]).name, name, summary, ""))
            continue
        if policy == "first-wins":
            chosen_sha = min(by_sha, key=lambda h: by_sha[h]["first_idx"])
        else:  # majority-wins: most occurrences, tie -> earliest source
            chosen_sha = max(by_sha, key=lambda h: (by_sha[h]["count"], -by_sha[h]["first_idx"]))
        chosen = by_sha[chosen_sha]
        union.plan[name] = chosen["path"]
        for h, v in by_sha.items():
            for lab in v["labels"]:
                if h == chosen_sha:
                    if lab != chosen["labels"][0] or v["labels"].index(lab) > 0:
                        union.identical_per_source[lab] += 1
                else:
                    union.dropped_per_source[lab] += 1
        all_conflicts.append(
            FileConflict(dirname_of(loaded[0]).name, name, summary, chosen["labels"][0])
        )
    if all_conflicts and policy == "refuse":
        detail = "\n  ".join(
            f"{c.dirname}/{c.name}: " + "; ".join(c.variants) for c in all_conflicts[:10]
        )
        more = f"\n  … and {len(all_conflicts) - 10} more" if len(all_conflicts) > 10 else ""
        raise ValidationFailure(
            f"{len(all_conflicts)} same-name differing file(s) in file union — refusing to overwrite:\n  {detail}{more}\n"
            "hint: re-run with --file-conflict-policy first-wins|majority-wins to keep one "
            "validated variant per name (conflicts are then reported, never silent)"
        )
    union.conflicts = all_conflicts
    return union


# --- copy / atomic publish --------------------------------------------------------------

def fsync_dir(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def copy_file_fsync(src: Path, dst: Path) -> None:
    with open(src, "rb") as fin, open(dst, "wb") as fout:
        shutil.copyfileobj(fin, fout, length=1 << 20)
        fout.flush()
        os.fsync(fout.fileno())


def build_output(
    tmp: Path,
    base: LoadedSeed,
    merged_kpm: str,
    use_seed: LoadedSeed,
    comp: DirUnion,
    linked: DirUnion,
) -> None:
    tmp.mkdir(parents=True)
    s = base.seeds
    assert s.code and s.bin and s.renderer_bin and s.use
    # .bin/.code/.renderer.bin: byte-identical copies from the base seed.
    copy_file_fsync(s.bin, tmp / s.bin.name)
    copy_file_fsync(s.renderer_bin, tmp / s.renderer_bin.name)
    copy_file_fsync(s.code, tmp / s.code.name)
    # merged manifest
    kpm_path = tmp / (s.stem + ".kpm")
    with open(kpm_path, "w", encoding="ascii", newline="\n") as fh:
        fh.write(merged_kpm)
        fh.flush()
        os.fsync(fh.fileno())
    # .use from the chosen source
    copy_file_fsync(use_seed.seeds.use, tmp / (s.stem + ".use"))
    for union, dirname in ((comp, s.stem + ".compute-v1"), (linked, s.title + ".linked-v1")):
        sub = tmp / dirname
        sub.mkdir()
        for name in sorted(union.plan):
            copy_file_fsync(union.plan[name], sub / name)
        fsync_dir(sub)
    fsync_dir(tmp)


# --- main merge ---------------------------------------------------------------------------

def render_merged_kpm(header: str, modules: dict[str, str], pipelines: dict[str, str], layouts: dict[str, str]) -> str:
    """Deterministic order matching SaveManifest's grouping (and seed-base-9):
    M lines sorted lexicographically (== by id), then P lines sorted, then T
    by key. The loader is order-insensitive except M first-wins, which the
    dedupe policy already resolved."""
    parts = [header]
    parts.extend(modules[k] for k in sorted(modules))
    parts.extend(sorted(pipelines))
    parts.extend(layouts[k] for k in sorted(layouts))
    return "\n".join(parts) + "\n"


def run(args: argparse.Namespace) -> int:
    base_root = Path(args.base_seed)
    out_root = Path(args.out_seed)
    source_roots = [Path(p) for p in args.sources]

    if out_root.exists():
        print(f"io: output seed already exists: {out_root} (refusing to overwrite)", file=sys.stderr)
        return EXIT_IO
    if out_root.resolve() in {base_root.resolve(), *[r.resolve() for r in source_roots]}:
        print("io: OUT_SEED aliases an input seed", file=sys.stderr)
        return EXIT_IO

    # Load base (always required complete).
    try:
        base = load_seed(base_root, "base")
    except ValidationFailure as e:
        print(f"validation: base seed unusable: {e}", file=sys.stderr)
        return EXIT_VALIDATION
    except OSError as e:
        print(f"io: reading base seed: {e}", file=sys.stderr)
        return EXIT_IO

    # Load sources; incomplete ones are fatal unless --skip-incomplete-sources.
    loaded_sources: list[LoadedSeed] = []
    skipped: list[str] = []
    for root in source_roots:
        label = f"source {root}"
        try:
            loaded_sources.append(load_seed(root, label))
        except ValidationFailure as e:
            msg = f"incomplete/invalid source skipped: {root}: {e}"
            if args.skip_incomplete_sources:
                print(f"warning: {msg}", file=sys.stderr)
                skipped.append(msg)
            else:
                print(f"validation: {e}", file=sys.stderr)
                print("hint: re-run with --skip-incomplete-sources to merge the complete sources only",
                      file=sys.stderr)
                return EXIT_VALIDATION
        except OSError as e:
            print(f"io: reading source {root}: {e}", file=sys.stderr)
            return EXIT_IO

    # Fingerprint gate (base vs each loaded source).
    try:
        check_fingerprints(base.fp, [(s.label, s.fp) for s in loaded_sources])
        for s in loaded_sources:
            if s.bin_sha256 != base.bin_sha256:
                raise FingerprintRefusal(f"{s.label}: .bin content differs from base (sha256)")
            if s.renderer_sha256 != base.renderer_sha256:
                raise FingerprintRefusal(f"{s.label}: .renderer.bin content differs from base (sha256)")
            if s.code_sha256 != base.code_sha256:
                raise FingerprintRefusal(f"{s.label}: .code content differs from base (sha256)")
    except FingerprintRefusal as e:
        print(f"fingerprint-refusal: {e}", file=sys.stderr)
        return EXIT_FINGERPRINT

    # Merge kpm (first-wins per M id / T key, identical-line union for P).
    modules: dict[str, str] = dict(base.kpm.modules)
    pipelines: dict[str, str] = dict(base.kpm.pipelines)
    layouts: dict[str, str] = dict(base.kpm.layouts)
    all_loaded = [base, *loaded_sources]
    added_kpm: dict[str, dict[str, int]] = {}
    for seed in all_loaded:
        a_m = a_p = a_t = 0
        for mid, line in seed.kpm.modules.items():
            if mid not in modules:
                modules[mid] = line
                a_m += 1
            elif modules[mid] != line:
                print(f"validation: conflicting M id {mid} from {seed.label}", file=sys.stderr)
                return EXIT_VALIDATION
        for line in seed.kpm.pipelines:
            if line not in pipelines:
                pipelines[line] = line
                a_p += 1
        for key, line in seed.kpm.layouts.items():
            if key not in layouts:
                layouts[key] = line
                a_t += 1
            elif layouts[key] != line:
                print(f"validation: conflicting T key {key} from {seed.label}", file=sys.stderr)
                return EXIT_VALIDATION
        added_kpm[seed.label] = {"M": a_m, "P": a_p, "T": a_t}

    # Post-merge validation: P refs resolve, M code hashes in base .code store.
    for line in pipelines:
        for ref in pipeline_refs(line):
            if ref not in modules:
                print(f"validation: merged P references missing M {ref}", file=sys.stderr)
                return EXIT_VALIDATION
    merged_codes = set(base.kpm.code_hashes)
    for s in loaded_sources:
        merged_codes |= s.kpm.code_hashes
    if merged_codes - base.code_hashes:
        print(
            f"validation: {len(merged_codes - base.code_hashes)} merged M code= hashes "
            "absent from base .code store",
            file=sys.stderr,
        )
        return EXIT_VALIDATION

    # .use from the source with max total entries (tie: larger file, then base-first order).
    use_seed = max(all_loaded, key=lambda s: (s.use.entries, s.use.size))

    # File unions (internal validation + conflict policy applied here).
    try:
        comp = plan_dir_union(all_loaded, "compute", args.file_conflict_policy)
        linked = plan_dir_union(all_loaded, "linked", args.file_conflict_policy)
    except ValidationFailure as e:
        print(f"validation: {e}", file=sys.stderr)
        return EXIT_VALIDATION
    except OSError as e:
        print(f"io: scanning file-union dirs: {e}", file=sys.stderr)
        return EXIT_IO

    merged_kpm = render_merged_kpm(base.kpm.header, modules, pipelines, layouts)

    def report() -> None:
        print(f"base: {base_root}  stem={base.seeds.stem} title={base.seeds.title}")
        print(f"out:  {out_root}  ({'dry-run, nothing written' if args.dry_run else 'candidate'})")
        print(
            f"fingerprint: kpm={base.fp.kpm_header!r} code_magic={base.fp.code_magic!r} "
            f"code_size={base.fp.code_size} bin_size={base.fp.bin_size} "
            f"bin_header64_sha256={base.fp.bin_header_sha256[:16]}…"
        )
        print("identical .bin/.code/.renderer.bin verified (sha256) against base for all merged sources")
        if _xxh3 is None:
            print("warning: libxxhash unavailable — linked-v1 XXH3 checksums NOT verified", file=sys.stderr)
        for seed in all_loaded:
            a = added_kpm[seed.label]
            print(
                f"  {seed.label}: kpm M={len(seed.kpm.modules)} P={len(seed.kpm.pipelines)} "
                f"T={len(seed.kpm.layouts)} use_entries={seed.use.entries} "
                f"| added M+{a['M']} P+{a['P']} T+{a['T']} "
                f"| compute new+{comp.added_per_source[seed.label]} identical={comp.identical_per_source[seed.label]} dropped={comp.dropped_per_source[seed.label]} "
                f"| linked new+{linked.added_per_source[seed.label]} identical={linked.identical_per_source[seed.label]} dropped={linked.dropped_per_source[seed.label]}"
                + (f" | unclean markers present: {seed.seeds.unclean_markers}" if seed.seeds.unclean_markers else "")
            )
        print(
            f"merged kpm: M={len(modules)} P={len(pipelines)} T={len(layouts)} "
            f"lines={len(modules) + len(pipelines) + len(layouts) + 1} bytes={len(merged_kpm.encode())} "
            "(+header)"
        )
        print(
            f"merged dirs: compute-v1={len(comp.plan)} files, linked-v1={len(linked.plan)} files"
        )
        for c in (*comp.conflicts, *linked.conflicts):
            print(
                f"FILE CONFLICT ({args.file_conflict_policy}): {c.dirname}/{c.name} "
                f"kept variant from {c.chosen}; variants: " + "; ".join(c.variants),
                file=sys.stderr,
            )
        if comp.conflicts or linked.conflicts:
            print(
                f"file conflicts resolved by policy {args.file_conflict_policy}: "
                f"compute={len(comp.conflicts)} linked={len(linked.conflicts)} (see stderr)"
            )
        print(f".use from: {use_seed.label} ({use_seed.use.entries} entries, {use_seed.use.size} bytes) — max-total policy")
        for msg in skipped:
            print(f"SKIPPED: {msg}")

    report()
    if args.dry_run:
        print("dry-run: validation passed; no output written")
        return EXIT_OK

    tmp_root = out_root.with_name(out_root.name + f".tmp.{os.getpid()}")
    if tmp_root.exists():
        print(f"io: temp dir already exists: {tmp_root}", file=sys.stderr)
        return EXIT_IO
    try:
        build_output(tmp_root, base, merged_kpm, use_seed, comp, linked)
        os.rename(tmp_root, out_root)
        fsync_dir(out_root.parent)
    except OSError as e:
        print(f"io: writing output seed: {e}", file=sys.stderr)
        shutil.rmtree(tmp_root, ignore_errors=True)
        return EXIT_IO
    print(f"wrote {out_root} (atomic rename from {tmp_root.name})")
    return EXIT_OK


class Parser(argparse.ArgumentParser):
    def error(self, message: str) -> None:  # noqa: D401 - argparse hook
        self.print_usage(sys.stderr)
        print(f"seed_merge: error: {message}", file=sys.stderr)
        raise SystemExit(EXIT_USAGE)


def main(argv: list[str] | None = None) -> int:
    p = Parser(description="Validated, atomic merge of kyty pipeline seed dirs.")
    p.add_argument("base_seed", help="base seed dir (authoritative .bin/.code/.renderer.bin)")
    p.add_argument("out_seed", help="output seed dir (must not exist)")
    p.add_argument("sources", nargs="+", help="source seed / PipelineCache.run dirs to merge in")
    p.add_argument("--dry-run", action="store_true", help="validate and report only; write nothing")
    p.add_argument(
        "--file-conflict-policy",
        choices=("refuse", "first-wins", "majority-wins"),
        default="refuse",
        help="same-name differing compute-v1/linked-v1 files: refuse (default, exit 3), "
        "or keep the earliest source's variant / the most-replicated variant "
        "(all conflicting variants are internally validated and reported)",
    )
    p.add_argument(
        "--skip-incomplete-sources",
        action="store_true",
        help="skip sources that fail completeness/validation (loudly reported) instead of failing the merge",
    )
    args = p.parse_args(argv)
    return run(args)


if __name__ == "__main__":
    raise SystemExit(main())
