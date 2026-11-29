import argparse
import collections
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


VALIDATION = re.compile(r"Validation (?:Error|(?:Performance )?Warning):\s*\[\s*(?P<id>[^]\r\n]+?)\s*\]")
LEGACY = re.compile(r"(?P<id>(?:VUID-|SYNC-HAZARD-|UNASSIGNED-)[A-Za-z0-9_-]+)\s*\((?:ERROR|WARNING|PERFORMANCE WARNING)\s*/")
VULKAN_MESSAGE = re.compile(r"\[Vulkan\]\[[EW]\]\[[^]]+\]:\s*(?P<text>.*)")
PLAIN_IDENTIFIER = re.compile(r"\b(VUID-[A-Za-z0-9_-]+|SYNC-HAZARD-[A-Za-z0-9_-]+|UNASSIGNED-[A-Za-z0-9_-]+)")
KNOWN_IDENTIFIER = re.compile(r"[A-Za-z0-9][A-Za-z0-9 _.-]*")
LAYER_INSERTION = re.compile(r'^\s*(?:\d+:\s*)?(?:\[Vulkan Loader\].*\bLAYER\s*:|INFO\s*\|\s*LAYER\s*:)\s*Insert instance layer "?VK_LAYER_KHRONOS_validation"?(?=\s|\(|$)')
MISSING_LAYER = "was not found but was requested by env var VK_INSTANCE_LAYERS"
TRUNCATED_OUTPUT = "This part of the test output was removed since it exceeds the threshold"


def known_entries(path):
    if not path:
        return {}
    entries = {}
    for number, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        parts = [part.strip() for part in line.split("\t", 2)]
        if len(parts) == 2:
            name, reason = parts
            identifier = ""
        elif len(parts) == 3:
            name, identifier, reason = parts
        else:
            raise ValueError(f"{path}:{number}: expected test, message id and reason")
        if not name or not reason or (identifier and not KNOWN_IDENTIFIER.fullmatch(identifier)):
            raise ValueError(f"{path}:{number}: invalid known validation entry")
        key = (name, identifier)
        if key in entries:
            raise ValueError(f"{path}:{number}: duplicate known validation entry")
        entries[key] = reason
    return entries


def diagnostic_id(line):
    match = VALIDATION.search(line) or LEGACY.search(line)
    if match:
        return match.group("id").strip()
    match = VULKAN_MESSAGE.search(line)
    if match:
        found = VALIDATION.search(match.group("text"))
        if found:
            return found.group("id").strip()
        found = PLAIN_IDENTIFIER.search(match.group("text"))
        if found:
            return found.group(1)
    return None


def summary_text(value):
    return value.replace("|", "/").replace("\r", " ").replace("\n", " ")[:240]


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("junit", type=Path)
    parser.add_argument("log", type=Path)
    parser.add_argument("--known", type=Path)
    parser.add_argument("--layer-smoke", type=Path, required=True)
    parser.add_argument("--summary", type=Path, required=True)
    args = parser.parse_args(argv)
    problems = []
    try:
        known = known_entries(args.known)
    except (OSError, ValueError) as error:
        known = {}
        problems.append(f"known validation list: {error}")

    findings = {}
    junit_diagnostics = collections.Counter()
    passed = skipped = failed = layer_test_count = 0
    try:
        root = ET.parse(args.junit).getroot()
        if root.tag not in ("testsuite", "testsuites"):
            raise ValueError("expected JUnit testsuite or testsuites")
        cases = list(root.iter("testcase"))
        if not cases:
            problems.append("JUnit report contains no testcases")
        for case in cases:
            name = case.get("name") or "(unnamed)"
            output = "\n".join(case.findtext(channel) or "" for channel in ("system-out", "system-err"))
            case_skipped = case.find("skipped") is not None or case.get("status") in ("disabled", "notrun")
            if TRUNCATED_OUTPUT in output:
                problems.append(f"{name}: JUnit output was truncated")
            if not case_skipped and any(LAYER_INSERTION.search(line) for line in output.splitlines()):
                layer_test_count += 1
            ids = set()
            for line in output.splitlines():
                identifier = diagnostic_id(line)
                if identifier:
                    findings.setdefault((name, identifier), line.strip())
                    junit_diagnostics[line.strip()] += 1
                    ids.add(identifier)
                elif VULKAN_MESSAGE.search(line):
                    problems.append(f"{name}: Vulkan diagnostic lacks message id: {summary_text(line.strip())}")
                if MISSING_LAYER in line:
                    problems.append(f"{name}: validation layer missing: {summary_text(line.strip())}")
            case_failed = (case.find("failure") is not None or case.find("error") is not None
                           or case.get("status") == "fail")
            if case_failed:
                failed += 1
                problems.append(f"{name}: CTest testcase failed")
                if not ids:
                    detail = case.findtext("failure") or case.findtext("error") or (output.strip().splitlines()[-1] if output.strip() else "test failed")
                    findings.setdefault((name, ""), detail)
            elif case_skipped:
                skipped += 1
            else:
                passed += 1
        if not layer_test_count:
            problems.append("JUnit testcase output lacks Vulkan loader insertion")
    except (OSError, ET.ParseError, ValueError) as error:
        problems.append(f"JUnit report: {error}")

    warnings = collections.Counter()
    try:
        for line in args.log.read_text(encoding="utf-8", errors="replace").splitlines():
            if MISSING_LAYER in line:
                problems.append(f"validation log: validation layer missing: {summary_text(line.strip())}")
            match = VULKAN_MESSAGE.search(line)
            identifier = diagnostic_id(line)
            if identifier:
                if junit_diagnostics[line.strip()]:
                    junit_diagnostics[line.strip()] -= 1
                else:
                    problems.append(f"validation log: {identifier}: {summary_text(line.strip())}")
            elif match:
                problems.append(f"validation log: Vulkan diagnostic lacks message id: {summary_text(line.strip())}")
            if match and "[Vulkan][W]" in line:
                found = PLAIN_IDENTIFIER.search(match.group("text"))
                warnings[found.group(1) if found else match.group("text")[:90]] += 1
    except OSError as error:
        problems.append(f"validation log: {error}")

    try:
        smoke = args.layer_smoke.read_text(encoding="utf-8", errors="replace")
        if not any(LAYER_INSERTION.search(line) for line in smoke.splitlines()):
            problems.append("validation layer smoke log lacks Vulkan loader insertion")
        for line in smoke.splitlines():
            if MISSING_LAYER in line:
                problems.append(f"validation layer smoke log: validation layer missing: {summary_text(line.strip())}")
            identifier = diagnostic_id(line)
            if identifier:
                problems.append(f"validation layer smoke log: {identifier}: {summary_text(line.strip())}")
            elif VULKAN_MESSAGE.search(line):
                problems.append(f"validation layer smoke log: Vulkan diagnostic lacks message id: {summary_text(line.strip())}")
    except OSError as error:
        problems.append(f"validation layer smoke log: {error}")

    unknown = [(key, message) for key, message in findings.items() if key not in known]
    lines = ["### lavapipe: validation layer result", "",
             f"{passed} tests passed, {skipped} skipped, {failed} failed under the Khronos validation layer with synchronization validation.",
             f"{len(findings)} findings ({len(findings) - len(unknown)} known), {len(problems)} gate problems.", ""]
    if findings:
        lines += ["| test | message id | message |", "|---|---|---|"]
        for (name, identifier), message in findings.items():
            lines.append(f"| `{summary_text(name)}`{' (known)' if (name, identifier) in known else ''} | `{identifier}` | {summary_text(message)} |")
        lines.append("")
    if problems:
        lines += ["Gate problems:", ""] + [f"- {summary_text(item)}" for item in problems] + [""]
    if warnings:
        lines += ["Warnings by message id:", ""] + [f"- `{key}` x{count}" for key, count in warnings.most_common(10)] + [""]
    args.summary.write_text("\n".join(lines) + "\n", encoding="utf-8")
    for (name, identifier), message in unknown:
        print(f"error: {name} fails under the validation layer: {identifier} {summary_text(message)}")
    for problem in problems:
        print(f"error: {problem}")
    return 1 if unknown or problems else 0


if __name__ == "__main__":
    sys.exit(main())
