#!/usr/bin/env python3
"""CPU-only validator/consumer for kyty-coverage-plan 1 files.

Never touches Vulkan, the emulator or a GPU-backed precompiler. It verifies batch
hashes, module references and resume state, prints the next pending batch, and can
advance a state file.
"""
import argparse
import hashlib
import json
import os
import tempfile
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import coverage  # noqa: E402

FORMAT = "kyty-coverage-plan 1"


def load_plan(path):
    plan = json.loads(path.read_text(encoding="utf-8"))
    if plan.get("format") != FORMAT:
        raise ValueError(f"{path}: expected format {FORMAT!r}")
    return plan


def referenced_modules(line, known):
    found = []
    for token in line.split():
        _, _, value = token.partition("=")
        if value in known and value not in found:
            found.append(value)
    return sorted(found)


def verify(plan, source_path=None):
    errors = []
    batches = plan.get("batches")
    if not isinstance(batches, list):
        return ["batches must be a list"]
    if plan.get("batch_size", 0) <= 0:
        errors.append("batch_size must be positive")
    known = {}
    if source_path is not None:
        known = coverage.parse_manifest(source_path)["modules"]
    ids = set()
    seen = set()
    expected_next = None
    for index, batch in enumerate(batches):
        ident = batch.get("id")
        if ident != f"{index + 1:04d}":
            errors.append(f"batch {index}: id {ident!r} is not sequential")
        if ident in ids:
            errors.append(f"batch {ident}: duplicate id")
        ids.add(ident)
        pipelines = batch.get("pipelines")
        if not isinstance(pipelines, list):
            errors.append(f"batch {ident}: pipelines must be a list")
            continue
        if plan.get("batch_size", 0) > 0 and len(pipelines) > plan["batch_size"]:
            errors.append(f"batch {ident}: {len(pipelines)} pipelines exceeds batch_size")
        digest = hashlib.sha256("\n".join(pipelines).encode("utf-8")).hexdigest()
        if digest != batch.get("sha256"):
            errors.append(f"batch {ident}: sha256 mismatch")
        for line in pipelines:
            if line in seen:
                errors.append(f"batch {ident}: duplicate pipeline")
            seen.add(line)
        if known:
            expected = sorted({module for line in pipelines for module in referenced_modules(line, known)})
            if expected != sorted(batch.get("modules", [])):
                errors.append(f"batch {ident}: module reference list mismatch")
            for module in batch.get("modules", []):
                if module not in known:
                    errors.append(f"batch {ident}: unknown module {module}")
        if batch.get("status") == "pending" and expected_next is None:
            expected_next = ident
    if any(batch.get("status") not in {"pending", "done"} for batch in batches):
        errors.append("invalid batch status")
    if sum(len(batch.get("pipelines", [])) for batch in batches) != plan.get("missing", {}).get("pipelines"):
        errors.append("pipeline count mismatch")
    if plan.get("next_batch") != expected_next:
        errors.append(f"next_batch {plan.get('next_batch')!r} is not {expected_next!r}")
    done = plan.get("done", [])
    hashes = plan.get("done_hashes", {})
    if not isinstance(done, list):
        errors.append("done must be a list")
    else:
        by_id = {batch.get("id"): batch.get("sha256") for batch in batches}
        for ident in done:
            if ident not in ids:
                errors.append(f"done contains unknown batch {ident!r}")
            elif hashes.get(ident) != by_id.get(ident):
                errors.append(f"done batch {ident!r} hash does not match the plan")
    if isinstance(done, list) and set(done) != {batch["id"] for batch in batches if batch.get("status") == "done"}:
        errors.append("done list disagrees with batch status")
    return errors


def next_pending(plan):
    return next((batch for batch in plan["batches"] if batch.get("status") == "pending"), None)


def advance(plan, state_path, ident):
    if ident not in {batch.get("id") for batch in plan["batches"]}:
        raise ValueError(f"unknown batch {ident!r}")
    state = {"done": [], "done_hashes": {}}
    if state_path.is_file():
        state = json.loads(state_path.read_text(encoding="utf-8"))
    batches = {batch.get("id"): batch for batch in plan["batches"]}
    done_hashes = state.get("done_hashes", {})
    # Never certify old progress against a new batch without executing it.
    done = sorted({key for key in state.get("done", [])
                   if key in batches and done_hashes.get(key) == batches[key]["sha256"]}
                  | {ident})
    done_hashes = {key: batches[key]["sha256"] for key in done}
    state["done"] = done
    state["done_hashes"] = {key: done_hashes[key] for key in sorted(done_hashes) if key in done}
    state_path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=state_path.name + ".", dir=state_path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            stream.write(json.dumps(state, indent=2) + "\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, state_path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    return state


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    verify_parser = commands.add_parser("verify", help="validate a plan")
    verify_parser.add_argument("plan", type=Path)
    verify_parser.add_argument("--source", type=Path, help="recorded .kpm manifest for module refs")
    next_parser = commands.add_parser("next", help="print the next pending batch")
    next_parser.add_argument("plan", type=Path)
    done_parser = commands.add_parser("done", help="mark a batch done in a state file")
    done_parser.add_argument("plan", type=Path)
    done_parser.add_argument("--state", type=Path, required=True)
    done_parser.add_argument("--mark", required=True)
    args = parser.parse_args(argv)

    try:
        plan = load_plan(args.plan)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"coverage_plan: {error}", file=sys.stderr)
        return 1

    errors = verify(plan, getattr(args, "source", None))
    if errors:
        for error in errors:
            print(f"FAIL: {error}")
        return 1
    if args.command == "verify":
        print(f"OK: {len(plan['batches'])} batch(es), {plan['missing']['pipelines']} pipelines, "
              f"next={plan['next_batch']}")
        return 0
    if args.command == "next":
        batch = next_pending(plan)
        if batch is None:
            print("no pending batches")
            return 0
        print(f"next {batch['id']} ({len(batch['pipelines'])} pipelines, {len(batch['modules'])} modules)")
        for line in batch["pipelines"]:
            print(line)
        return 0
    try:
        state = advance(plan, args.state, args.mark)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"coverage_plan: {error}", file=sys.stderr)
        return 1
    print(f"done={','.join(state['done'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
