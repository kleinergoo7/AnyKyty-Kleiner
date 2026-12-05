#!/usr/bin/env python3
"""Apply the public redaction rules to files added after the history filter.

Usage: post_scrub.py PATH [PATH ...]
Directories are walked recursively.  Binary files are skipped.  The rules use
the same syntax as git-filter-repo's --replace-text.
"""
import re
import sys
from pathlib import Path

RULES = Path(__file__).resolve().with_name("redactions.txt")

def load_rules():
    literals, regexes = [], []
    for line in RULES.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        old, new = line.split("==>", 1)
        if old.startswith("regex:"):
            regexes.append((re.compile(old[6:]), new))
        else:
            literals.append((old, new))
    return literals, regexes

def scrub(path: Path, literals, regexes) -> bool:
    try:
        data = path.read_bytes()
    except OSError:
        return False
    if b"\0" in data[:8192]:
        return False
    text = data.decode("utf-8", errors="surrogateescape")
    original = text
    for old, new in literals:
        text = text.replace(old, new)
    for pattern, new in regexes:
        text = pattern.sub(new, text)
    if text != original:
        path.write_bytes(text.encode("utf-8", errors="surrogateescape"))
        return True
    return False

def main(argv):
    if len(argv) < 2:
        print("usage: post_scrub.py PATH [PATH ...]", file=sys.stderr)
        return 2
    literals, regexes = load_rules()
    changed = 0
    for arg in argv[1:]:
        root = Path(arg)
        files = [root] if root.is_file() else [p for p in root.rglob("*") if p.is_file()]
        for path in files:
            if path.name == "redactions.txt":
                continue
            if scrub(path, literals, regexes):
                changed += 1
                print(f"post-scrub: {path}")
    return 0 if changed >= 0 else 1

if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
