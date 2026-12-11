#!/usr/bin/env python3
"""Offline freshness-gate tests for tools/frame-profile.py and
scripts/seed_merge.py (their --fresh-after EPOCH gates).

Stdlib-only, tempfile-only: every fixture is synthetic and built under a
TemporaryDirectory; no repo or live data is read or written, and neither
tool is built or run against a game/GPU. Each tool is invoked as a
subprocess with sys.executable.

Run:  python3 scripts/test_tool_freshness.py
Exit: 0 = all checks pass, 1 = at least one check failed (details printed).

Coverage
--------
frame-profile.py:
  * fresh evidence, flag omitted            -> normal verdict, no stale field
  * fresh evidence, --fresh-after in past   -> normal verdict, no stale field
  * evidence older than a future epoch      -> exit 0, first stdout line
    "STALE: ...", "rendering: stale ..." verdict, summary.json gains a
    "stale" object and rendering.status == "stale" (observed kept)
  * old evidence, flag omitted              -> legacy behavior (no STALE)
  * rotated predecessor frames.1.jsonl counts as evidence, and the tool's
    own fresh outputs (summary.json etc.) do NOT mask staleness
  * boundary: mtime == --fresh-after is fresh
  * --check with a stale dir prints STALE and writes nothing
  * --fresh-after nan is a usage error (exit 2)
seed_merge.py:
  * fresh source merges (exit 0): merged kpm/.use and the compute-v1 /
    linked-v1 unions land in the output; identity files come from base;
    inputs byte-unchanged. Source identity files (.bin/.code/
    .renderer.bin) are OLD here — they are excluded from the freshness
    set, so this also proves the exclusion in the permissive direction.
    (Newest run-generated mtime == --fresh-after exactly: boundary case.)
  * stale source (all run-generated mtimes old) with --fresh-after now
    -> exit 3, nothing written. Identity files are FRESH here, proving
    the exclusion in the rejecting direction.
  * stale source with --skip-incomplete-sources -> loud skip (stderr
    warning + SKIPPED summary line), exit 0; with a second fresh source
    the merge still succeeds and contains only the fresh source's lines.
  * stale source with the flag omitted merges (gate is opt-in)
  * duplicate source, and base-also-as-source -> exit 4 (duplicate/aliased)
  * --fresh-after nan is a usage error (exit 5)
  * kpm-less source (no .kpm) merges validated .use/files only, fabricates
    no M/P/T lines (output kpm == base), is still --fresh-after gated, and
    a kpm-less base is refused

Minimal-layout notes (learned from the tools' parsers):
  frame-profile: one v3 meta line {version, counts, stages, threads,
  render_failure_accounting} + one complete frame line carrying every
  COMMON_KEYS+V3_KEYS key with empty failure lists and ops=[].
  seed_merge: <stem>.kpm/.code/.use + <title>.bin/<title>.renderer.bin
  (compute-v1/linked-v1 dirs optional at discovery), a KTYCODE1 store
  tiling exactly two records whose hashes match the M lines' code=
  values, kpm header "# kyty pipeline manifest v1". compute-v1 blobs
  follow the 84 B header + 48 B records + blobs layout and linked-v1
  files are <u64 XXH3(payload)><payload>; checksums are computed with
  libxxhash via ctypes when present (the tool verifies them only then;
  when absent both sides skip verification identically).
"""

from __future__ import annotations

import ctypes
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
FRAME_PROFILE = REPO / "tools" / "frame-profile.py"
SEED_MERGE = REPO / "scripts" / "seed_merge.py"

# --- tiny check framework (no assert: report every failure, exit non-zero) ---

RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    RESULTS.append((name, bool(cond), detail))
    print(f"{'PASS' if cond else 'FAIL'}  {name}" + (f"  -- {detail}" if detail and not cond else ""))


def section(title: str) -> None:
    print(f"\n== {title} ==")


def run_tool(script: Path, args: list[str]) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(
            [sys.executable, str(script), *args],
            capture_output=True, text=True, timeout=120,
        )
    except subprocess.TimeoutExpired as e:  # failure, not a hang
        return subprocess.CompletedProcess(args, -99,
                                           (e.stdout or b"").decode("utf-8", "replace") if e.stdout else "",
                                           f"TIMEOUT: {(e.stderr or b'').decode('utf-8', 'replace') if e.stderr else ''}")


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def snapshot(root: Path) -> dict[str, str]:
    return {str(p.relative_to(root)): sha256(p) for p in sorted(root.rglob("*")) if p.is_file()}


def set_mtime(path: Path, epoch_int: int) -> None:
    ns = epoch_int * 1_000_000_000
    os.utime(path, ns=(ns, ns))


# --- optional XXH3 (mirrors seed_merge.py: verify only when libxxhash loads) ---

try:
    _lib = ctypes.CDLL("libxxhash.so.0")
    _lib.XXH3_64bits.restype = ctypes.c_ulonglong
    _lib.XXH3_64bits.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    HAVE_XXH3 = True
except OSError:
    HAVE_XXH3 = False


def xxh3(data: bytes) -> int:
    return _lib.XXH3_64bits(data, len(data)) if HAVE_XXH3 else 0


# --- frame-profile fixtures -----------------------------------------------------

def frame_line() -> dict:
    return {
        "frame": 1, "t": 1.0, "wall_ms": 10.0, "stage_thread": "main",
        "threads": {"main": 5.0, "compile_wait": 0.0},
        "stages": {"draw": 10.0, "idle": 0.0},
        "counts": {"draws": 1}, "gpu_ms": None, "paths": {"main draw": 1.0},
        "compiles": {}, "game": {}, "memory": {},
        "stalls": [], "stalls_more": 0, "stall_ms": 0.0,
        "skipped": [], "skipped_more": 0, "fallbacks": [], "fallbacks_more": 0,
        "by_thread": {"main": {"n": 1, "cpu": 5.0, "wall": {"draw": 10.0}}},
        "waits": {}, "submits_by": {}, "gpu": None,
        "null_images": [], "null_images_more": 0,
        "ops": [],
    }


META_LINE = {"meta": {"version": 3, "counts": ["draws"], "stages": ["draw", "idle"],
                      "threads": ["main"], "render_failure_accounting": True}}


def make_profile_dir(root: Path, *, rotated: bool = False) -> Path:
    root.mkdir(parents=True)
    text = json.dumps(META_LINE) + "\n" + json.dumps(frame_line()) + "\n"
    (root / "frames.jsonl").write_text(text, encoding="utf-8")
    if rotated:
        (root / "frames.1.jsonl").write_text(text, encoding="utf-8")
    return root


def load_summary(run_dir: Path) -> dict | None:
    p = run_dir / "summary.json"
    if not p.exists():
        return None
    try:
        return json.loads(p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None


def is_normal(run: subprocess.CompletedProcess, summary: dict | None) -> bool:
    return (run.returncode == 0
            and not run.stdout.startswith("STALE")
            and "rendering: no skipped operations" in run.stdout
            and summary is not None
            and summary.get("rendering", {}).get("status") == "no_failures_observed"
            and "stale" not in summary)


def test_frame_profile(td: Path) -> None:
    section("frame-profile.py --fresh-after")
    now = int(time.time())

    # fp1: fresh dir, flag omitted (legacy path on fresh data)
    d = make_profile_dir(td / "fp-fresh-legacy")
    r = run_tool(FRAME_PROFILE, [str(d)])
    s = load_summary(d)
    check("fp1 fresh+omitted flag: exit 0, normal verdict, no stale field",
          is_normal(r, s), f"rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")
    check("fp1 outputs written (summary/report/flame)",
          all((d / n).exists() for n in ("summary.json", "report.md", "flame.svg")))

    # fp2: fresh dir, --fresh-after in the past
    d = make_profile_dir(td / "fp-fresh-flag")
    r = run_tool(FRAME_PROFILE, [str(d), "--fresh-after", str(now - 60)])
    check("fp2 fresh+past epoch: exit 0, normal verdict, no stale field",
          is_normal(r, load_summary(d)), f"rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")

    # fp3: same fresh dir shape, --fresh-after in the future -> STALE
    d = make_profile_dir(td / "fp-stale-future")
    before = sha256(d / "frames.jsonl")
    mtime_before = (d / "frames.jsonl").stat().st_mtime
    future = now + 60
    r = run_tool(FRAME_PROFILE, [str(d), "--fresh-after", str(future)])
    s = load_summary(d)
    first = r.stdout.splitlines()[0] if r.stdout.splitlines() else ""
    check("fp3 stale(exit unchanged=0): first line is STALE verdict",
          r.returncode == 0 and first.startswith("STALE:") and "verdict: stale" in first,
          f"rc={r.returncode} first={first!r} err={r.stderr[:200]!r}")
    check("fp3 stale: rendering line replaced with stale verdict",
          "rendering: stale" in r.stdout, f"out={r.stdout[:400]!r}")
    stale = (s or {}).get("stale") or {}
    check("fp3 stale: summary.json gains stale field + rendering.status=stale",
          s is not None and s.get("rendering", {}).get("status") == "stale"
          and s.get("rendering", {}).get("observed_status") == "no_failures_observed"
          and stale.get("fresh_after") == future
          and abs(stale.get("newest_evidence_mtime", -1) - mtime_before) < 1.0
          and len(stale.get("evidence_files") or []) == 1
          and str(stale["evidence_files"][0]).endswith("frames.jsonl"),
          f"summary={s!r}")
    check("fp3 evidence file untouched by the run", sha256(d / "frames.jsonl") == before)
    report = (d / "report.md").read_text(encoding="utf-8") if (d / "report.md").exists() else ""
    check("fp3 report.md also opens with STALE", "STALE:" in report[:200], f"report head={report[:200]!r}")

    # fp4: old evidence, flag omitted -> legacy behavior (no STALE at all)
    d = make_profile_dir(td / "fp-old-legacy")
    set_mtime(d / "frames.jsonl", now - 3600)
    r = run_tool(FRAME_PROFILE, [str(d)])
    check("fp4 old evidence + omitted flag: legacy normal verdict",
          is_normal(r, load_summary(d)), f"rc={r.returncode} out={r.stdout[:200]!r}")

    # fp5: rotated predecessor is evidence; tool's own fresh outputs must not mask staleness
    d = make_profile_dir(td / "fp-stale-rotated", rotated=True)
    old = now - 3600
    set_mtime(d / "frames.jsonl", old)
    set_mtime(d / "frames.1.jsonl", old)
    r1 = run_tool(FRAME_PROFILE, [str(d)])  # legacy run: writes fresh summary.json etc.
    check("fp5 rotated legacy run succeeds and writes outputs",
          r1.returncode == 0 and (d / "summary.json").exists(), f"rc={r1.returncode} err={r1.stderr[:200]!r}")
    # threshold between evidence mtime (old) and output mtimes (~now)
    r2 = run_tool(FRAME_PROFILE, [str(d), "--fresh-after", str(now - 1800)])
    s2 = load_summary(d)
    ev = ((s2 or {}).get("stale") or {}).get("evidence_files") or []
    check("fp5 rerun STALE despite fresh outputs; both evidence files listed",
          r2.returncode == 0 and r2.stdout.startswith("STALE:")
          and len(ev) == 2 and any(e.endswith("frames.1.jsonl") for e in ev),
          f"rc={r2.returncode} out={r2.stdout[:300]!r} ev={ev!r}")

    # fp6: boundary — mtime exactly == --fresh-after is fresh
    d = make_profile_dir(td / "fp-boundary")
    boundary = now - 100
    set_mtime(d / "frames.jsonl", boundary)
    r = run_tool(FRAME_PROFILE, [str(d), "--fresh-after", str(boundary)])
    check("fp6 boundary mtime==epoch: fresh, normal verdict",
          is_normal(r, load_summary(d)), f"rc={r.returncode} out={r.stdout[:200]!r}")

    # fp7: --check on a stale dir prints STALE, validates, writes nothing
    d = make_profile_dir(td / "fp-check-stale")
    r = run_tool(FRAME_PROFILE, [str(d), "--check", "--fresh-after", str(now + 60)])
    check("fp7 --check stale: exit 0, STALE first line, no summary written",
          r.returncode == 0 and r.stdout.startswith("STALE:") and "lines valid" in r.stdout
          and not (d / "summary.json").exists(),
          f"rc={r.returncode} out={r.stdout[:300]!r} err={r.stderr[:200]!r}")

    # fp8: invalid epoch is a usage error
    d = make_profile_dir(td / "fp-bad-epoch")
    r = run_tool(FRAME_PROFILE, [str(d), "--fresh-after", "nan"])
    check("fp8 --fresh-after nan: exit 2, no summary written",
          r.returncode == 2 and not (d / "summary.json").exists(),
          f"rc={r.returncode} out={r.stdout[:200]!r} err={r.stderr[:200]!r}")


# --- seed_merge fixtures ----------------------------------------------------------

STEM = "SEEDSTEM01"
TITLE = "TITLE001"
CODE_STORE = (b"KTYCODE1"
              + struct.pack("<QII", 0x1111111111111111, 1, 4) + b"\x00" * 4
              + struct.pack("<QII", 0x2222222222222222, 1, 4) + b"\x01" * 4)
BASE_KPM = ("# kyty pipeline manifest v1\n"
            "M 000000000001 vs code=1111111111111111\n"
            "P v=000000000001\n")
SOURCE_KPM = ("# kyty pipeline manifest v1\n"
              "M 000000000001 vs code=1111111111111111\n"
              "M 000000000002 ps code=2222222222222222\n"
              "P v=000000000001\n"
              "P p=000000000002\n")
BASE_USE = "# kyty shader use order v1\n1111111111111111\n"
SOURCE_USE = "# kyty shader use order v1\n1111111111111111\n2222222222222222\n"


def compute_blob() -> tuple[str, bytes]:
    dev, pipe, blob = b"devkey", b"pipekey", b"blob-one"
    header = (b"KYTYCB1\x00" + struct.pack("<I", len(dev)) + dev.ljust(32, b"\x00")
              + struct.pack("<I", len(pipe)) + pipe.ljust(32, b"\x00") + struct.pack("<I", 1))
    record = (struct.pack("<I", len(b"reckey")) + b"reckey".ljust(32, b"\x00")
              + struct.pack("<I", len(blob)) + struct.pack("<Q", xxh3(blob)))
    name = f"{xxh3(dev):016x}-{xxh3(pipe):016x}.bin"
    return name, header + record + blob


def linked_blob(payload: bytes = b"linked-payload") -> bytes:
    return struct.pack("<Q", xxh3(payload)) + payload


def make_seed(root: Path, *, is_source: bool, run_mtime: int, identity_mtime: int,
              kpm_less: bool = False) -> Path:
    """Minimal valid seed dir; sources also carry one compute-v1 and one
    linked-v1 file. run_mtime applies to .kpm/.use/union files (the
    freshness set); identity_mtime to .bin/.code/.renderer.bin.
    kpm_less omits .kpm entirely (fatal-exit run shape)."""
    root.mkdir(parents=True)
    (root / f"{STEM}.code").write_bytes(CODE_STORE)
    (root / f"{TITLE}.bin").write_bytes(b"B" * 128)
    (root / f"{TITLE}.renderer.bin").write_bytes(b"R" * 128)
    if not kpm_less:
        (root / f"{STEM}.kpm").write_text(SOURCE_KPM if is_source else BASE_KPM, encoding="ascii")
    (root / f"{STEM}.use").write_text(SOURCE_USE if is_source else BASE_USE, encoding="ascii")
    if is_source:
        cdir = root / f"{STEM}.compute-v1"
        cdir.mkdir()
        name, data = compute_blob()
        (cdir / name).write_bytes(data)
        ldir = root / f"{TITLE}.linked-v1"
        ldir.mkdir()
        (ldir / "aaaaaaaaaaaaaaaa.bin").write_bytes(linked_blob())
    for p in (root / f"{STEM}.kpm", root / f"{STEM}.use"):
        if p.exists():
            set_mtime(p, run_mtime)
    for sub in (root / f"{STEM}.compute-v1", root / f"{TITLE}.linked-v1"):
        if sub.is_dir():
            for p in sub.iterdir():
                set_mtime(p, run_mtime)
    for p in (root / f"{STEM}.code", root / f"{TITLE}.bin", root / f"{TITLE}.renderer.bin"):
        set_mtime(p, identity_mtime)
    return root


def merge(*args: str) -> subprocess.CompletedProcess:
    return run_tool(SEED_MERGE, list(args))


def leftover_tmps(parent: Path) -> list[str]:
    return sorted(p.name for p in parent.glob("*.tmp.*"))


def test_seed_merge(td: Path) -> None:
    section("seed_merge.py --fresh-after")
    now = int(time.time())
    old = now - 7200

    # sm1: fresh source merges. Identity files old (excluded from freshness
    # set); newest run-generated mtime == epoch exactly (boundary = fresh).
    case = td / "sm1"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=now, identity_mtime=old)
    out = case / "out"
    snaps = {str(base): snapshot(base), str(src): snapshot(src)}
    r = merge(str(base), str(out), str(src), "--fresh-after", str(now))
    kpm = (out / f"{STEM}.kpm").read_text(encoding="ascii") if (out / f"{STEM}.kpm").exists() else ""
    cname, cdata = compute_blob()
    check("sm1 fresh source merges: exit 0, output published, no tmp leftovers",
          r.returncode == 0 and out.is_dir() and not leftover_tmps(case),
          f"rc={r.returncode} err={r.stderr[:300]!r}")
    check("sm1 merged kpm has source M/P lines; .use is source's (max entries)",
          "M 000000000002 ps code=2222222222222222" in kpm and "P p=000000000002" in kpm
          and (out / f"{STEM}.use").read_bytes() == (src / f"{STEM}.use").read_bytes(),
          f"kpm={kpm!r}")
    check("sm1 compute-v1/linked-v1 union files copied byte-identical",
          (out / f"{STEM}.compute-v1" / cname).read_bytes() == cdata
          and (out / f"{TITLE}.linked-v1" / "aaaaaaaaaaaaaaaa.bin").read_bytes() == linked_blob())
    check("sm1 identity files in output equal base bytes",
          all((out / n).read_bytes() == (base / n).read_bytes()
              for n in (f"{STEM}.code", f"{TITLE}.bin", f"{TITLE}.renderer.bin")))
    check("sm1 inputs byte-unchanged",
          snapshot(base) == snaps[str(base)] and snapshot(src) == snaps[str(src)])

    # sm2: stale source refused (exit 3) even though identity files are fresh
    case = td / "sm2"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=old, identity_mtime=now)
    out = case / "out"
    r = merge(str(base), str(out), str(src), "--fresh-after", str(now))
    check("sm2 stale source: exit 3, loud message, nothing written",
          r.returncode == 3 and not out.exists() and not leftover_tmps(case)
          and "stale source" in r.stderr and "predates --fresh-after" in r.stderr,
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm3: stale source loudly skipped with --skip-incomplete-sources (only source)
    case = td / "sm3"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=old, identity_mtime=old)
    out = case / "out"
    r = merge(str(base), str(out), str(src), "--fresh-after", str(now), "--skip-incomplete-sources")
    kpm = (out / f"{STEM}.kpm").read_text(encoding="ascii") if (out / f"{STEM}.kpm").exists() else ""
    check("sm3 stale+skip: exit 0, SKIPPED reported, stale lines absent",
          r.returncode == 0 and "SKIPPED:" in r.stdout and "stale source" in r.stderr
          and "warning:" in r.stderr and "000000000002" not in kpm and out.is_dir(),
          f"rc={r.returncode} out={r.stdout[:300]!r} err={r.stderr[:300]!r}")

    # sm4: stale skipped, fresh second source still merges
    case = td / "sm4"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    stale_src = make_seed(case / "src-stale", is_source=True, run_mtime=old, identity_mtime=old)
    fresh_src = make_seed(case / "src-fresh", is_source=True, run_mtime=now, identity_mtime=old)
    out = case / "out"
    r = merge(str(base), str(out), str(stale_src), str(fresh_src),
              "--fresh-after", str(now), "--skip-incomplete-sources")
    kpm = (out / f"{STEM}.kpm").read_text(encoding="ascii") if (out / f"{STEM}.kpm").exists() else ""
    check("sm4 stale skipped + fresh merges: exit 0, fresh lines present, stale named in SKIPPED",
          r.returncode == 0 and "M 000000000002" in kpm
          and "SKIPPED:" in r.stdout and str(stale_src) in (r.stdout + r.stderr),
          f"rc={r.returncode} out={r.stdout[:300]!r} err={r.stderr[:300]!r}")

    # sm5: stale source, flag omitted -> legacy merge (gate is opt-in)
    case = td / "sm5"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=old, identity_mtime=old)
    out = case / "out"
    r = merge(str(base), str(out), str(src))
    kpm = (out / f"{STEM}.kpm").read_text(encoding="ascii") if (out / f"{STEM}.kpm").exists() else ""
    check("sm5 stale + omitted flag: merges (legacy), exit 0",
          r.returncode == 0 and out.is_dir() and "M 000000000002" in kpm,
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm6: same source twice -> duplicate-input refusal (exit 4)
    case = td / "sm6"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=now, identity_mtime=now)
    out = case / "out"
    r = merge(str(base), str(out), str(src), str(src), "--fresh-after", str(now))
    check("sm6 duplicate source twice: exit 4, nothing written",
          r.returncode == 4 and not out.exists() and "duplicate/aliased" in r.stderr,
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm7: base also passed as a source -> exit 4
    case = td / "sm7"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    out = case / "out"
    r = merge(str(base), str(out), str(base))
    check("sm7 base-as-source: exit 4, nothing written",
          r.returncode == 4 and not out.exists() and "duplicate/aliased" in r.stderr,
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm8: invalid epoch is a usage error (seed_merge Parser exits 5)
    case = td / "sm8"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=now, identity_mtime=now)
    out = case / "out"
    r = merge(str(base), str(out), str(src), "--fresh-after", "nan")
    check("sm8 --fresh-after nan: exit 5, nothing written",
          r.returncode == 5 and not out.exists(),
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm9: kpm-less fresh source merges files+.use only; NO fabricated M/P/T.
    # Output kpm must equal base kpm exactly; compute/linked files present;
    # .use still wins the max-total pick; refusal loudly reported.
    case = td / "sm9"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=now, identity_mtime=old, kpm_less=True)
    out = case / "out"
    r = merge(str(base), str(out), str(src), "--fresh-after", str(now))
    kpm = (out / f"{STEM}.kpm").read_text(encoding="ascii") if (out / f"{STEM}.kpm").exists() else ""
    cname, cdata = compute_blob()
    check("sm9 kpm-less source: exit 0, KPM-LESS refusal reported, no fabricated lines",
          r.returncode == 0 and out.is_dir() and "KPM-LESS" in r.stdout
          and "REFUSED" in r.stdout and "000000000002" not in kpm and kpm == BASE_KPM,
          f"rc={r.returncode} out={r.stdout[:400]!r} err={r.stderr[:300]!r} kpm={kpm!r}")
    check("sm9 kpm-less: validated compute/linked files copied, .use max pick wins",
          (out / f"{STEM}.compute-v1" / cname).read_bytes() == cdata
          and (out / f"{TITLE}.linked-v1" / "aaaaaaaaaaaaaaaa.bin").read_bytes() == linked_blob()
          and (out / f"{STEM}.use").read_bytes() == (src / f"{STEM}.use").read_bytes(),
          f"out={r.stdout[:400]!r}")

    # sm10: kpm-less stale source still refused by --fresh-after (exit 3):
    # freshness set is .use/compute/linked when .kpm is absent.
    case = td / "sm10"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old)
    src = make_seed(case / "src", is_source=True, run_mtime=old, identity_mtime=now, kpm_less=True)
    out = case / "out"
    r = merge(str(base), str(out), str(src), "--fresh-after", str(now))
    check("sm10 kpm-less stale source: exit 3, nothing written",
          r.returncode == 3 and not out.exists() and "stale source" in r.stderr,
          f"rc={r.returncode} err={r.stderr[:300]!r}")

    # sm11: kpm-less BASE is refused (base always requires .kpm) — exit 3.
    case = td / "sm11"; case.mkdir()
    base = make_seed(case / "base", is_source=False, run_mtime=old, identity_mtime=old, kpm_less=True)
    src = make_seed(case / "src", is_source=True, run_mtime=now, identity_mtime=now)
    out = case / "out"
    r = merge(str(base), str(out), str(src))
    check("sm11 kpm-less base: exit 3, nothing written",
          r.returncode == 3 and not out.exists() and ".kpm" in r.stderr,
          f"rc={r.returncode} err={r.stderr[:300]!r}")


def main() -> int:
    print(f"repo: {REPO}")
    print(f"libxxhash present: {HAVE_XXH3} (compute/linked checksums "
          f"{'verified by the tool' if HAVE_XXH3 else 'skipped by the tool, crafted with zero checksums'})")
    for script in (FRAME_PROFILE, SEED_MERGE):
        if not script.exists():
            print(f"FAIL  tool missing: {script}")
            return 1
    with tempfile.TemporaryDirectory(prefix="tool-freshness-test-") as td:
        root = Path(td)
        test_frame_profile(root)
        test_seed_merge(root)
    failed = [r for r in RESULTS if not r[1]]
    print(f"\n{len(RESULTS) - len(failed)}/{len(RESULTS)} checks passed, {len(failed)} failed")
    for name, _, detail in failed:
        print(f"  FAILED: {name}" + (f" -- {detail}" if detail else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
