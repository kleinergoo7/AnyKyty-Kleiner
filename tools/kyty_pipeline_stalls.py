import argparse
from dataclasses import dataclass
import io
import json
from pathlib import Path
import re
import sys

from benchmark_compare import MAX_FILE_BYTES, benchmark_integer
from videoout_flip_compare import read_videoout_flip_samples


MAX_GAPS = 100
MAX_TICK = (1 << 63) - 1
CLOCK_NS = 1_000_000_000
SHADER = r"0x(?P<shader>[0-9a-fA-F]{16})"
END = r" @(?P<end>[0-9]{1,19})"
PIPELINE_ROWS = {
    "stall": re.compile(r"(?P<duration>[0-9]{1,10}\.[0-9]{3}) s (?P<stall_type>\S+) "
                        + SHADER + r"(?: (?P<route>.*?))?" + END),
    "translate": re.compile(r"(?P<duration>[0-9]{1,10}\.[0-9]{3}) s " + SHADER
                            + r"(?: cause=(?P<cause>\S+))?(?: variant=(?P<variant>[0-9a-f]{16}))?" + END),
    "compute-driver": re.compile(r"(?P<duration>[0-9]{1,10}\.[0-9]{6}) s " + SHADER
                                 + r" module=(?P<module>[0-9]{1,20}) spirv_words=(?P<spirv_words>[0-9]{1,10})"
                                 + r" mode=(?P<mode>lookup|create) result=(?P<result>\S(?:.*\S)?)" + END),
}
LABELS = {"stall": "Pipeline wait", "translate": "Translation",
          "compute-create": "Compute creation", "compute-lookup": "Compute lookup"}
NOTES = [
    "Supply both inputs from one run of a build that uses the nanosecond steady clock for both logs.",
    "The flip gap length uses process_us and the overlap uses the nearby telemetry emission timestamp t_ns.",
    "Recorded overlaps show timing evidence. Background work and execute waits can overlap.",
    "The stall threshold and unfinished calls limit coverage. Wait and translation durations are rounded to milliseconds.",
]


@dataclass(frozen=True, slots=True)
class PipelineEvent:
    kind: str
    shader: str
    end_ns: int
    duration_ns: int
    details: dict


def read_kyty_pipeline_events(path):
    if not path.is_file():
        raise ValueError(f"{path}: input must be a regular file")
    with path.open("rb") as stream:
        data = stream.read(MAX_FILE_BYTES + 1)
    if len(data) > MAX_FILE_BYTES:
        raise ValueError(f"{path}: input exceeds {MAX_FILE_BYTES} bytes")
    if data and not data.endswith(b"\n"):
        raise ValueError(f"{path}: incomplete final log line")

    events = []
    session_headers = 0
    for number, raw in enumerate(io.BytesIO(data), 1):
        line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
        location = f"{path}:{number}"
        if line.startswith(("--- Session ", "--- Relaunched ")):
            session_headers += 1
            if session_headers > 1:
                raise ValueError(f"{location}: multiple Kyty sessions; use a new log for the measured run")
        _, _, row = line.partition("[kyty-gpl] ")
        kind, _, payload = row.partition(" ")
        if kind not in PIPELINE_ROWS:
            continue
        match = PIPELINE_ROWS[kind].fullmatch(payload) if len(payload) <= 4096 else None
        if match is None:
            raise ValueError(f"{location}: malformed Kyty {kind} record")
        fields = match.groupdict()
        end = benchmark_integer(int(fields.pop("end")), f"{location} pipeline timestamp", MAX_TICK)
        whole, fraction = fields.pop("duration").split(".")
        duration = int(whole) * CLOCK_NS + int(fraction) * 10 ** (9 - len(fraction))
        if duration > end:
            raise ValueError(f"{location}: pipeline duration exceeds its end timestamp")
        shader = fields.pop("shader").lower()

        if kind == "stall":
            fields["route"] = fields["route"] or ""
        elif kind == "translate":
            fields = {name: value for name, value in fields.items() if value is not None}
        elif kind == "compute-driver":
            fields["module"] = benchmark_integer(int(fields["module"]), f"{location} module")
            fields["spirv_words"] = benchmark_integer(int(fields["spirv_words"]), f"{location} spirv_words", (1 << 32) - 1)
            kind = f"compute-{fields['mode']}"
        events.append(PipelineEvent(kind, shader, end, duration, fields))
    return events


def pipeline_overlap(event, start_ns, end_ns):
    if event.duration_ns == 0:
        return 0 if start_ns < event.end_ns <= end_ns else None
    overlap = min(end_ns, event.end_ns) - max(start_ns, event.end_ns - event.duration_ns)
    return overlap if overlap > 0 else None


def correlate_kyty_pipeline_stalls(videoout_path, session_path, limit=10):
    benchmark_integer(limit, "top gap count", MAX_GAPS)
    if limit == 0:
        raise ValueError("top gap count must be positive")
    if videoout_path.samefile(session_path):
        raise ValueError("supply separate VideoOut and Kyty log files from the same run")

    window, samples = read_videoout_flip_samples(videoout_path)
    first = window["first_flip"]
    for offset, (_, timestamp) in enumerate(samples):
        benchmark_integer(timestamp, f"{videoout_path} t_ns for flip {first + offset}", MAX_TICK)
        if offset and timestamp <= samples[offset - 1][1]:
            raise ValueError(f"{videoout_path}: t_ns must increase between completed flips")

    events = read_kyty_pipeline_events(session_path)
    in_window = [event for event in events if pipeline_overlap(event, samples[0][1], samples[-1][1]) is not None]
    gap_lengths = (right[0] - left[0] for left, right in zip(samples, samples[1:]))
    gaps = sorted(enumerate(gap_lengths), key=lambda gap: gap[1], reverse=True)[:limit]

    report_gaps = []
    for offset, duration_us in gaps:
        start_ns, end_ns = samples[offset][1], samples[offset + 1][1]
        overlaps = {}
        for event in in_window:
            overlap = pipeline_overlap(event, start_ns, end_ns)
            if overlap is None:
                continue
            count, largest, largest_overlap = overlaps.get(event.kind, (0, event, -1))
            if overlap > largest_overlap:
                largest, largest_overlap = event, overlap
            overlaps[event.kind] = (count + 1, largest, largest_overlap)

        report_gaps.append({
            "from_flip": first + offset,
            "to_flip": first + offset + 1,
            "frame_ms": duration_us / 1000,
            "overlaps": {
                kind: {"count": count, "largest": {
                    "shader": event.shader, "duration_ms": event.duration_ns / 1_000_000,
                    "overlap_ms": overlap / 1_000_000, **event.details,
                }}
                for kind, (count, event, overlap) in overlaps.items()
            },
        })

    return {
        "format": "aps5-kyty-pipeline-stalls/1",
        "window": window,
        "pipeline_events": len(events),
        "pipeline_events_in_window": len(in_window),
        "gaps": report_gaps,
        "notes": NOTES,
    }


def rank_kyty_compute_creates(session_path, limit=20):
    benchmark_integer(limit, "top creation count", MAX_GAPS)
    if limit == 0:
        raise ValueError("top creation count must be positive")

    creates = [event for event in read_kyty_pipeline_events(session_path)
               if event.kind == "compute-create" and event.details["result"] == "Success"]
    ranked = sorted(creates, key=lambda event: (-event.duration_ns, event.end_ns,
                                                event.shader, event.details["module"]))[:limit]
    return {
        "format": "aps5-kyty-compute-creates/1",
        "recorded_successful_create_calls": len(creates),
        "summed_create_call_ms": sum(event.duration_ns for event in creates) / 1_000_000,
        "top_calls": [
            {"shader": event.shader, "module": event.details["module"],
             "spirv_words": event.details["spirv_words"], "duration_ms": event.duration_ns / 1_000_000,
             "end_ns": event.end_ns}
            for event in ranked
        ],
        "notes": [
            "Only recorded compute-driver mode=create result=Success calls are counted; set KYTY_PIPELINE_STALL_LOG_MS=0 for full coverage.",
            "The sum is concurrent creation call time, not elapsed wall time or isolated driver compilation time.",
        ],
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description="Correlate Kyty pipeline events with flips or rank compute creation calls from a session log.")
    parser.add_argument("inputs", nargs="+", type=Path, help="videoout.jsonl and session log, or only the session log with --compute-creates")
    parser.add_argument("--compute-creates", action="store_true", help="rank successful compute creation calls without flip telemetry")
    parser.add_argument("--top", type=int, help="number of longest gaps or calls to report (1-100; defaults: 10 gaps, 20 calls)")
    parser.add_argument("--json", action="store_true", help="print a machine-readable report")
    args = parser.parse_args(argv)
    if len(args.inputs) != (1 if args.compute_creates else 2):
        parser.error("--compute-creates requires one session log; gap mode requires videoout.jsonl and a session log")
    try:
        if args.compute_creates:
            report = rank_kyty_compute_creates(args.inputs[0], limit=20 if args.top is None else args.top)
        else:
            report = correlate_kyty_pipeline_stalls(*args.inputs, limit=10 if args.top is None else args.top)
    except (OSError, ValueError) as error:
        print(f"kyty_pipeline_stalls: {error}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2, allow_nan=False))
        return 0

    if args.compute_creates:
        print(f"{report['recorded_successful_create_calls']} recorded successful compute creation calls; "
              f"summed creation call time {report['summed_create_call_ms']:.3f} ms "
              "(concurrent call time, not wall time).")
        print()
        print("| Rank | Shader hash | Module | SPIR-V words | Creation call ms |")
        print("| ---: | --- | ---: | ---: | ---: |")
        for rank, call in enumerate(report["top_calls"], 1):
            print(f"| {rank} | 0x{call['shader']} | {call['module']} | {call['spirv_words']} | "
                  f"{call['duration_ms']:.3f} |")
        print()
        for note in report["notes"]:
            print(f"- {note}")
        return 0

    window = report["window"]
    print(f"Build {window['commit']}, {window['flip_count']} flips from {window['first_flip']}, "
          f"{report['pipeline_events_in_window']}/{report['pipeline_events']} recorded pipeline events in the window.")
    print()
    print("| Flips | Gap ms | " + " | ".join(LABELS.values()) + " |")
    print("| --- | ---: | --- | --- | --- | --- |")
    for gap in report["gaps"]:
        cells = [f"{gap['from_flip']}-{gap['to_flip']}", f"{gap['frame_ms']:.3f}"]
        for kind in LABELS:
            group = gap["overlaps"].get(kind)
            if group is None:
                cells.append("-")
                continue
            event = group["largest"]
            cells.append(f"{group['count']} / 0x{event['shader']} / {event['overlap_ms']:.3f} ms")
        print("| " + " | ".join(cells) + " |")
    print()
    for note in report["notes"]:
        print(f"- {note}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
