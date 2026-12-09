#!/usr/bin/env python3
"""Native-vs-reference frame gate for the RAGE-native backend (offline, read-only).

Compares paired reference/candidate frame images (PPM/PNG/raw), computes
windowed SSIM (RGB, 11x11 Gaussian, sigma=1.5) plus max channel difference
(all channels, matching AgcDriver::CompareFramePixels), enforces the Phase 2
PoC gate (SSIM >= 0.99, max channel diff <= 2 by default), separates
cold/warm/steady runs, and rejects loading/presentation FPS presented as
gameplay evidence. Emits a one-page Markdown report and optional JSON.

It never launches the title or a replay: feed it images captured by the
existing FrameRecorder/replay path or window-targeted screenshots. See
docs/dev/experimental/VALIDATION_PROTOCOL.md.

Exit codes: 0 = PASS, 1 = gate FAIL or INCONCLUSIVE, 2 = INVALID evidence.
"""
import argparse
import json
import math
import sys
from pathlib import Path

STATES = ("cold", "warm", "steady")
SCENE_KINDS = ("gameplay", "composite", "loading", "presentation", "menu",
               "early_frame", "unknown")
NON_GAMEPLAY_SCENES = {"loading", "presentation", "menu", "early_frame"}
DEFAULT_MIN_SSIM = 0.99
DEFAULT_MAX_DIFF = 2

LIMITATIONS = (
    "SSIM is computed over RGB only; alpha participates in max-diff/identical fractions.",
    "A single compared frame does not establish temporal or every-frame correctness.",
    "Image metrics do not prove zero late compiles, stability, or absence of skipped work; "
    "record late_compiles/duration_s in the manifest when known (nonzero late compiles fail).",
    "Replay throughput (frame_replay_report) is captured-work throughput, not title/gameplay FPS.",
    "Driver/OS thread caches and GPU clocks are not controlled by this tool.",
)


# ---------------------------------------------------------------- images
def _load_ppm(path):
    data = Path(path).read_bytes()
    # Parse P6/P3 header: magic, width, height, maxval, single whitespace.
    tokens, i = [], 0
    while len(tokens) < 4:
        while i < len(data) and data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while i < len(data) and data[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while j < len(data) and not data[j:j + 1].isspace():
            j += 1
        tokens.append(data[i:j]); i = j
    if tokens[0] == b"P6":
        i += 1  # exactly one whitespace byte after maxval
        w, h, maxval = int(tokens[1]), int(tokens[2]), int(tokens[3])
        if maxval != 255:
            raise ValueError(f"{path}: unsupported PPM maxval {maxval} (need 255)")
        raw = data[i:i + w * h * 3]
        if len(raw) != w * h * 3:
            raise ValueError(f"{path}: truncated P6 payload")
        return w, h, 3, raw
    if tokens[0] == b"P3":
        w, h = int(tokens[1]), int(tokens[2])
        vals = [int(t) for t in data.split()[4:4 + w * h * 3]]
        if len(vals) != w * h * 3 or any(v < 0 or v > 255 for v in vals):
            raise ValueError(f"{path}: malformed P3 payload")
        return w, h, 3, bytes(vals)
    raise ValueError(f"{path}: not a PPM (P6/P3) file")


def load_image(path, fmt="auto", width=None, height=None):
    """Return (w, h, channels, bytes) with channels in {3,4}, row-major."""
    p = Path(path)
    if not p.is_file():
        raise ValueError(f"image not found: {p}")
    suffix = p.suffix.lower()
    if fmt == "auto":
        fmt = "ppm" if suffix == ".ppm" else "png" if suffix == ".png" else "raw"
    if fmt == "ppm":
        return _load_ppm(p)
    if fmt == "png":
        try:
            from PIL import Image
        except ImportError as error:
            raise ValueError("PNG input needs Pillow (pip install Pillow); "
                             "or convert to PPM") from error
        with Image.open(p) as im:
            im.load()
            mode = {1: 1, "L": 1, "RGB": 3, "RGBA": 4}.get(im.mode)
            if mode is None:
                im = im.convert("RGBA"); mode = 4
            data = im.tobytes()
            return im.width, im.height, mode, data
    if fmt in ("rgba", "rgb"):
        ch = 4 if fmt == "rgba" else 3
        if not width or not height:
            raise ValueError(f"raw {fmt} input needs --width and --height")
        data = p.read_bytes()
        if len(data) != width * height * ch:
            raise ValueError(f"{p}: raw {fmt} is {len(data)} bytes, "
                             f"expected {width * height * ch}")
        return width, height, ch, data
    raise ValueError(f"unsupported image format: {fmt}")


def to_rgba(image):
    w, h, ch, data = image
    if ch == 4:
        return w, h, data
    out = bytearray(w * h * 4)
    for px in range(w * h):
        out[px * 4:px * 4 + 3] = data[px * 3:px * 3 + 3]
        out[px * 4 + 3] = 255
    return w, h, bytes(out)


# ---------------------------------------------------------------- metrics
def _gaussian_kernel(size=11, sigma=1.5):
    ax = [math.exp(-((i - size // 2) ** 2) / (2 * sigma * sigma)) for i in range(size)]
    total = sum(ax)
    return [v / total for v in ax]


def _ssim_numpy(ref, cand):
    import numpy as np
    k = np.array(_gaussian_kernel(), dtype=np.float64)
    r = k.size // 2

    def blur(x):
        x = np.pad(x, ((r, r), (r, r)), mode="edge")
        tmp = sum(k[t] * x[t:t + x.shape[0] - 2 * r, :] for t in range(k.size))
        return sum(k[t] * tmp[:, t:t + tmp.shape[1] - 2 * r] for t in range(k.size))

    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    scores = []
    for ch in range(3):
        x = ref[:, :, ch].astype(np.float64); y = cand[:, :, ch].astype(np.float64)
        mx, my = blur(x), blur(y)
        vx = blur(x * x) - mx * mx; vy = blur(y * y) - my * my
        cov = blur(x * y) - mx * my
        ssim_map = ((2 * mx * my + c1) * (2 * cov + c2)) / ((mx * mx + my * my + c1) * (vx + vy + c2))
        scores.append(float(ssim_map.mean()))
    return sum(scores) / len(scores)


def _ssim_python(ref, cand, w, h):
    """Pure-python windowed SSIM on small images only (no numpy installed)."""
    if w * h > 262144:
        raise ValueError(f"{w}x{h} image needs numpy for SSIM (pip install numpy) "
                         "or compare a smaller/cropper frame")
    k = _gaussian_kernel(); r = len(k) // 2

    def plane(data, ch):
        return [[float(data[(y * w + x) * 4 + ch]) for x in range(w)] for y in range(h)]

    def blur(p):
        rows = []
        for y in range(h):
            row = []
            for x in range(w):
                acc = 0.0
                for dy in range(-r, r + 1):
                    yy = min(h - 1, max(0, y + dy)); prow = p[yy]
                    for dx in range(-r, r + 1):
                        xx = min(w - 1, max(0, x + dx))
                        acc += k[dy + r] * k[dx + r] * prow[xx]
                row.append(acc)
            rows.append(row)
        return rows

    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    scores = []
    for ch in range(3):
        x, y = plane(ref, ch), plane(cand, ch)
        mx, my = blur(x), blur(y)
        xx = [[x[yy][xx_] ** 2 for xx_ in range(w)] for yy in range(h)]
        yy2 = [[y[yy][xx_] ** 2 for xx_ in range(w)] for yy in range(h)]
        xy = [[x[yy][xx_] * y[yy][xx_] for xx_ in range(w)] for yy in range(h)]
        bxx, byy, bxy = blur(xx), blur(yy2), blur(xy)
        total = 0.0
        for yy in range(h):
            for xx_ in range(w):
                vx = bxx[yy][xx_] - mx[yy][xx_] ** 2; vy = byy[yy][xx_] - my[yy][xx_] ** 2
                cov = bxy[yy][xx_] - mx[yy][xx_] * my[yy][xx_]
                total += ((2 * mx[yy][xx_] * my[yy][xx_] + c1) * (2 * cov + c2)) / \
                         ((mx[yy][xx_] ** 2 + my[yy][xx_] ** 2 + c1) * (vx + vy + c2))
        scores.append(total / (w * h))
    return sum(scores) / len(scores)


def compare_images(ref_img, cand_img, diff_path=None):
    rw, rh, rdata = to_rgba(ref_img); cw, chh, cdata = to_rgba(cand_img)
    if (rw, rh) != (cw, chh):
        raise ValueError(f"dimension mismatch: reference {rw}x{rh} vs candidate {cw}x{chh}")
    pixels = rw * rh
    max_diff, identical, abs_sum = 0, 0, 0
    for px in range(pixels):
        base = px * 4; same = True
        for ch in range(4):
            d = abs(rdata[base + ch] - cdata[base + ch])
            if d > max_diff:
                max_diff = d
            if ch < 3:
                abs_sum += d
            same = same and d == 0
        identical += 1 if same else 0
    try:
        import numpy as np
        ref = np.frombuffer(rdata, dtype=np.uint8).reshape(rh, rw, 4)
        cand = np.frombuffer(cdata, dtype=np.uint8).reshape(chh, cw, 4)
        ssim = _ssim_numpy(ref, cand)
        if diff_path:
            diff = np.clip(np.abs(ref.astype(int) - cand.astype(int)) * 8, 0, 255).astype(np.uint8)
            _write_ppm(diff_path, rw, rh, diff[:, :, :3].tobytes())
    except ImportError:
        ssim = _ssim_python(rdata, cdata, rw, rh)
        if diff_path:
            out = bytearray(rw * rh * 3)
            for i in range(pixels):
                for ch in range(3):
                    out[i * 3 + ch] = min(255, abs(rdata[i * 4 + ch] - cdata[i * 4 + ch]) * 8)
            _write_ppm(diff_path, rw, rh, bytes(out))
    return {"width": rw, "height": rh, "ssim": ssim, "max_channel_diff": max_diff,
            "identical_fraction": identical / pixels if pixels else 0.0,
            "mean_abs_diff_rgb": abs_sum / (pixels * 3) if pixels else 0.0}


def _write_ppm(path, w, h, rgb):
    Path(path).write_bytes(f"P6\n{w} {h}\n255\n".encode() + rgb)


# ---------------------------------------------------------------- evidence
def assess_run(run, min_ssim, max_diff):
    """Return verdict/issues for one run dict (metrics may already be present)."""
    issues = []
    state = run.get("state")
    scene = run.get("scene_kind", "unknown")
    claim = run.get("claim", "correctness")
    if state not in STATES:
        issues.append(f"state must be one of {STATES}, got {state!r} "
                      "(cold/warm/steady must be reported separately)")
    if scene not in SCENE_KINDS:
        issues.append(f"scene_kind must be one of {SCENE_KINDS}, got {scene!r}")
    gameplay_claim = claim == "gameplay" or run.get("fps_kind") == "gameplay"
    if gameplay_claim and scene in NON_GAMEPLAY_SCENES:
        issues.append(f"REJECTED: {scene} scene presented as gameplay evidence; "
                      "loading/presentation FPS is not gameplay FPS")
    if gameplay_claim:
        if scene != "gameplay":
            issues.append("gameplay claim requires scene_kind=gameplay")
        if not run.get("input_evidence"):
            issues.append("gameplay claim requires input evidence "
                          "(e.g. pad timeline / focused XTEST log tied to the run)")
        if not run.get("window_targeted"):
            issues.append("gameplay claim requires window-targeted screenshots")
    if run.get("fps") is not None and run.get("fps_kind") == "gameplay" and scene in NON_GAMEPLAY_SCENES:
        issues.append("REJECTED: loading/presentation FPS labelled as gameplay FPS")
    invalid = bool(issues and any(
        "REJECTED" in i or "must be" in i or "requires" in i for i in issues))

    metrics = run.get("metrics") or {}
    ssim, mdiff = metrics.get("ssim"), metrics.get("max_channel_diff")
    if run.get("type") == "replay_json":
        rd = metrics
        if not rd.get("frames_compared"):
            issues.append("replay compared no display reference")
        if ssim is None:
            issues.append("replay JSON has max_channel_diff/pixels_identical but no SSIM; "
                          "Phase 2 gate is INCONCLUSIVE without image SSIM")
    if ssim is None and run.get("type") != "replay_json":
        issues.append("SSIM unavailable")
    elif ssim is not None and ssim < min_ssim:
        issues.append(f"SSIM {ssim:.4f} < gate {min_ssim}")
    if mdiff is not None and mdiff > max_diff:
        issues.append(f"max channel diff {mdiff} > gate {max_diff}")
    late = run.get("late_compiles")
    if late is not None and (not isinstance(late, int) or isinstance(late, bool) or late < 0):
        issues.append("late_compiles must be a nonnegative integer when recorded")
    elif late:
        issues.append(f"{late} late compile(s); covered passes require zero in seeded runs")

    if invalid:
        verdict = "INVALID"
    elif ssim is None or any("INCONCLUSIVE" in i or "no SSIM" in i or "compared no" in i for i in issues):
        verdict = "INCONCLUSIVE"
    elif issues:
        verdict = "FAIL"
    else:
        verdict = "PASS"
    return {"verdict": verdict, "issues": issues}


def _replay_json_metrics(path):
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    native = data.get("native", data)  # accept frame_replay_report wrapper or raw result
    if not isinstance(native, dict):
        raise ValueError(f"{path}: replay JSON has no native result object")
    return {"ssim": None,
            "max_channel_diff": native.get("max_channel_diff"),
            "identical_fraction": native.get("pixels_identical"),
            "frames_compared": native.get("frames_compared"),
            "fps": native.get("fps"), "fps_kind": "replay_throughput"}


def build_run(entry, base_dir, min_ssim, max_diff):
    run = dict(entry)
    base = Path(base_dir)
    def resolve(key):
        return str(base / run[key]) if run.get(key) else None
    if run.get("type") == "replay_json":
        src = run.get("replay_json") or run.get("candidate")
        if not src:
            raise ValueError("replay_json run needs replay_json/candidate path")
        run["metrics"] = _replay_json_metrics(base / src)
        run.setdefault("fps", run["metrics"].get("fps"))
        run.setdefault("fps_kind", "replay_throughput")
    else:
        fmt = run.get("format", "auto")
        ref = load_image(base / run["reference"], fmt,
                         run.get("width"), run.get("height"))
        cand = load_image(base / run["candidate"], fmt,
                          run.get("width"), run.get("height"))
        diff = resolve("diff_out")
        run["metrics"] = compare_images(ref, cand, diff_path=diff)
    run.update(assess_run(run, min_ssim, max_diff))
    return run


def overall_exit(runs):
    verdicts = {r["verdict"] for r in runs}
    if "INVALID" in verdicts:
        return 2
    if verdicts - {"PASS"}:
        return 1
    return 0


def _fmt(value, spec=".4f"):
    return "n/a" if value is None else format(value, spec)


def render_report(label, runs, min_ssim, max_diff):
    verdict = {0: "PASS", 1: "FAIL/INCONCLUSIVE", 2: "INVALID"}[overall_exit(runs)]
    lines = [f"# RAGE-native validation — {label}", "",
             f"**Verdict: {verdict}** · gate SSIM ≥ {min_ssim}, max diff ≤ {max_diff} · "
             f"{len(runs)} run(s)", "",
             "| State | Scene | Claim | SSIM | MaxDiff | Identical | FPS (kind) | Late compiles | Verdict |",
             "|---|---|---|---|---|---|---|---|---|"]
    for r in runs:
        m = r.get("metrics", {})
        fps = "n/a" if r.get("fps") is None else f"{r['fps']:g} ({r.get('fps_kind', '?')})"
        lines.append(f"| {r.get('state')} | {r.get('scene_kind', 'unknown')} | {r.get('claim', 'correctness')} "
                     f"| {_fmt(m.get('ssim'))} | {_fmt(m.get('max_channel_diff'), 'd')} "
                     f"| {_fmt(m.get('identical_fraction'))} | {fps} | {_fmt(r.get('late_compiles'), 'd')} "
                     f"| {r['verdict']} |")
    # Per-state separation summary (never pooled across states).
    lines += ["", "## Per-state summary (not pooled)", "",
              "| State | Runs | Pass | Fail/Inconclusive | Invalid | Worst SSIM | Worst max diff |",
              "|---|---|---|---|---|---|---|"]
    for state in STATES:
        sub = [r for r in runs if r.get("state") == state]
        if not sub:
            continue
        ssims = [r["metrics"]["ssim"] for r in sub if r.get("metrics", {}).get("ssim") is not None]
        diffs = [r["metrics"]["max_channel_diff"] for r in sub
                 if r.get("metrics", {}).get("max_channel_diff") is not None]
        lines.append(f"| {state} | {len(sub)} | {sum(r['verdict']=='PASS' for r in sub)} "
                     f"| {sum(r['verdict'] in ('FAIL','INCONCLUSIVE') for r in sub)} "
                     f"| {sum(r['verdict']=='INVALID' for r in sub)} "
                     f"| {_fmt(min(ssims) if ssims else None)} | {_fmt(max(diffs) if diffs else None, 'd')} |")
    flagged = [(i, r) for i, r in enumerate(runs) if r.get("issues")]
    if flagged:
        lines += ["", "## Issues"]
        for i, r in flagged:
            for issue in r["issues"]:
                lines.append(f"- run {i} ({r.get('state')}/{r.get('scene_kind', '?')}): {issue}")
    lines += ["", "## Limits"]
    lines += [f"- {note}" for note in LIMITATIONS]
    lines.append("- Loading/presentation FPS is never gameplay evidence; gameplay requires "
                 "player-controlled 3D frames + input evidence + window-targeted screenshots.")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- cli
def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--reference", help="reference frame (PPM/PNG/raw RGBA)")
    p.add_argument("--candidate", help="candidate/native frame (same format/size)")
    p.add_argument("--replay-json", help="native replay-result JSON instead of images "
                                          "(SSIM unavailable -> INCONCLUSIVE)")
    p.add_argument("--manifest", help="JSON {label, runs:[...]}; paths relative to manifest")
    p.add_argument("--state", choices=STATES, help="cache state of this run (required w/o manifest)")
    p.add_argument("--scene-kind", default="unknown", choices=SCENE_KINDS)
    p.add_argument("--claim", default="correctness", choices=("correctness", "gameplay", "perf", "none"))
    p.add_argument("--input-evidence", help="description/path of input evidence for gameplay claims")
    p.add_argument("--window-targeted", action="store_true", help="screenshots are window-targeted")
    p.add_argument("--fps", type=float)
    p.add_argument("--fps-kind", choices=("gameplay", "loading", "presentation",
                                          "replay_throughput", "early_frame"))
    p.add_argument("--late-compiles", type=int)
    p.add_argument("--duration-s", type=float)
    p.add_argument("--format", default="auto", choices=("auto", "ppm", "png", "rgba", "rgb"))
    p.add_argument("--width", type=int); p.add_argument("--height", type=int)
    p.add_argument("--diff-out", help="write amplified-diff PPM here")
    p.add_argument("--min-ssim", type=float, default=DEFAULT_MIN_SSIM)
    p.add_argument("--max-diff", type=int, default=DEFAULT_MAX_DIFF)
    p.add_argument("--label", default="native-backend frame comparison")
    p.add_argument("--report-out", type=Path)
    p.add_argument("--json-out", type=Path)
    args = p.parse_args(argv)
    if not (0.0 <= args.min_ssim <= 1.0) or args.max_diff < 0 or args.max_diff > 255:
        p.error("--min-ssim must be in [0,1] and --max-diff in [0,255]")
    # Loosening the PoC gate is visible in the report, never silent.
    gate_note = "" if (args.min_ssim, args.max_diff) == (DEFAULT_MIN_SSIM, DEFAULT_MAX_DIFF) \
        else f" (non-default gate requested: SSIM>={args.min_ssim}, maxdiff<={args.max_diff})"
    try:
        if args.manifest:
            doc = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
            if not isinstance(doc, dict) or not isinstance(doc.get("runs"), list) or not doc["runs"]:
                raise ValueError("manifest must be {label?, runs:[nonempty]}")
            base = Path(args.manifest).resolve().parent
            runs = [build_run(e, base, args.min_ssim, args.max_diff) for e in doc["runs"]]
            label = doc.get("label", args.label)
        elif args.replay_json:
            entry = {"type": "replay_json", "replay_json": args.replay_json,
                     "state": args.state, "scene_kind": args.scene_kind, "claim": args.claim,
                     "input_evidence": args.input_evidence, "window_targeted": args.window_targeted,
                     "fps": args.fps, "fps_kind": args.fps_kind,
                     "late_compiles": args.late_compiles, "duration_s": args.duration_s}
            runs = [build_run(entry, Path.cwd(), args.min_ssim, args.max_diff)]
            label = args.label
        elif args.reference and args.candidate:
            entry = {"reference": args.reference, "candidate": args.candidate,
                     "format": args.format, "width": args.width, "height": args.height,
                     "state": args.state, "scene_kind": args.scene_kind, "claim": args.claim,
                     "input_evidence": args.input_evidence, "window_targeted": args.window_targeted,
                     "fps": args.fps, "fps_kind": args.fps_kind,
                     "late_compiles": args.late_compiles, "duration_s": args.duration_s,
                     "diff_out": args.diff_out}
            runs = [build_run(entry, Path.cwd(), args.min_ssim, args.max_diff)]
            label = args.label
        else:
            p.error("give --manifest, --replay-json, or --reference/--candidate")
    except (ValueError, OSError, KeyError) as error:
        print(f"rage_compare: {error}", file=sys.stderr)
        return 2
    report = render_report(label, runs, args.min_ssim, args.max_diff) + gate_note + "\n"
    if args.report_out:
        args.report_out.write_text(report, encoding="utf-8")
    print(report, end="")
    if args.json_out:
        payload = {"label": label, "gate": {"min_ssim": args.min_ssim, "max_diff": args.max_diff},
                   "exit_code": overall_exit(runs), "runs": runs}
        args.json_out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return overall_exit(runs)


if __name__ == "__main__":
    raise SystemExit(main())
