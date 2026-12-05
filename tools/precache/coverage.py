#!/usr/bin/env python3
"""CPU-only coverage report for Kyty pipeline manifests.

Compares a recorded (source) .kpm manifest against one or more warmed manifests and
reports modules/pipelines that the warmed set does not contain. It only reads text
manifests; it never loads a shader store, starts the emulator or touches Vulkan.
"""
import argparse
import hashlib
import json
import sys
from pathlib import Path

HEADER = "# kyty pipeline manifest v1"


def parse_manifest(path):
    modules = {}
    pipelines = []
    layouts = set()
    with path.open(encoding="utf-8") as stream:
        first = stream.readline().rstrip("\n")
        if first != HEADER:
            raise ValueError(f"{path}: not a kyty pipeline manifest")
        for line in stream:
            line = line.rstrip("\n")
            if not line:
                continue
            kind, *tokens = line.split()
            if kind == "M" and tokens:
                identity, stage, *words = tokens
                code = ""
                for word in words:
                    if word.startswith("code="):
                        code = word[5:]
                        break
                modules[identity] = {"stage": stage, "code": code}
            elif kind == "P":
                pipelines.append(line)
            elif kind == "L":
                layouts.add(line)
    return {"modules": modules, "pipelines": pipelines, "layouts": layouts}


def compare(source, covered):
    covered_modules = set()
    covered_pipelines = set()
    for manifest in covered:
        covered_modules.update(manifest["modules"])
        covered_pipelines.update(manifest["pipelines"])
    missing_modules = {
        identity: info for identity, info in source["modules"].items()
        if identity not in covered_modules
    }
    missing_pipelines = [line for line in source["pipelines"] if line not in covered_pipelines]
    return {
        "source": {
            "modules": len(source["modules"]),
            "pipelines": len(source["pipelines"]),
            "layouts": len(source["layouts"]),
        },
        "covered": {
            "modules": len(covered_modules.intersection(source["modules"])),
            "pipelines": len(covered_pipelines.intersection(source["pipelines"])),
        },
        "missing": {
            "modules": len(missing_modules),
            "pipelines": len(missing_pipelines),
            "module_ids": sorted(missing_modules),
            "module_info": {key: missing_modules[key] for key in sorted(missing_modules)},
            "pipeline_lines": missing_pipelines,
        },
    }


def pipeline_digest(line):
    return hashlib.sha256(line.encode("utf-8")).hexdigest()


def make_plan(source_path, source, report, batch_size, state_path=None):
    modules = source["modules"]
    missing = report["missing"]["pipeline_lines"]
    done = set()
    done_hashes = {}
    if state_path is not None and state_path.is_file():
        state = json.loads(state_path.read_text(encoding="utf-8"))
        for entry in state.get("done", []):
            if isinstance(entry, dict):
                done.add(entry["id"])
                if entry.get("sha256"):
                    done_hashes[entry["id"]] = entry["sha256"]
            else:
                done.add(entry)
        done_hashes.update(state.get("done_hashes", {}))
    batches = []
    effective_done = set()
    effective_hashes = {}
    for index in range(0, len(missing), batch_size):
        lines = missing[index:index + batch_size]
        referenced = set()
        for line in lines:
            for token in line.split():
                _, _, value = token.partition("=")
                if value in modules:
                    referenced.add(value)
        batch_id = f"{len(batches) + 1:04d}"
        digest = hashlib.sha256("\n".join(lines).encode("utf-8")).hexdigest()
        # A done id is only trusted if the recorded digest still matches this batch;
        # otherwise changed manifests would silently skip different work.
        recorded = done_hashes.get(batch_id)
        is_done = batch_id in done and recorded == digest
        if is_done:
            effective_done.add(batch_id)
            effective_hashes[batch_id] = digest
        batches.append({
            "id": batch_id,
            "status": "done" if is_done else "pending",
            "pipelines": lines,
            "modules": sorted(referenced),
            "sha256": digest,
        })
    return {
        "format": "kyty-coverage-plan 1",
        "source": str(source_path),
        "batch_size": batch_size,
        "missing": {"modules": report["missing"]["modules"],
                    "pipelines": report["missing"]["pipelines"]},
        "batches": batches,
        "done": sorted(effective_done),
        "done_hashes": {key: effective_hashes[key] for key in sorted(effective_hashes)},
        "next_batch": next((batch["id"] for batch in batches if batch["status"] == "pending"), None),
    }


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="recorded .kpm manifest")
    parser.add_argument("--covered", type=Path, action="append", default=[],
                        help="warmed .kpm manifest (repeatable)")
    parser.add_argument("--json", type=Path, help="write the full report as JSON")
    parser.add_argument("--plan", type=Path, help="write a bounded warm-up plan JSON")
    parser.add_argument("--batch-size", type=int, default=64,
                        help="pipelines per warm-up batch (default 64)")
    parser.add_argument("--state", type=Path,
                        help="JSON state with a done batch-id list for resumable planning")
    parser.add_argument("--limit", type=int, default=20,
                        help="maximum missing pipelines printed (default 20; 0 = none)")
    args = parser.parse_args(argv)
    if args.batch_size <= 0:
        parser.error("--batch-size must be positive")

    source = parse_manifest(args.source)
    covered = [parse_manifest(path) for path in args.covered]
    report = compare(source, covered)
    missing = report["missing"]

    print(f"source : {args.source} ({report['source']['modules']} modules, "
          f"{report['source']['pipelines']} pipelines)")
    print(f"covered: {len(args.covered)} manifest(s) ({report['covered']['modules']} modules, "
          f"{report['covered']['pipelines']} pipelines)")
    print(f"missing: {missing['modules']} modules, {missing['pipelines']} pipelines")
    if missing["module_ids"]:
        print("missing module ids: " + " ".join(missing["module_ids"][:40]))
    if args.limit:
        for line in missing["pipeline_lines"][:args.limit]:
            print("  " + line)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.json}")
    if args.plan:
        plan = make_plan(args.source, source, report, args.batch_size, args.state)
        args.plan.parent.mkdir(parents=True, exist_ok=True)
        args.plan.write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        print(f"plan: {len(plan['batches'])} batch(es), next={plan['next_batch']}, wrote {args.plan}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
