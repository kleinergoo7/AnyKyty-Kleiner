import argparse
from collections import defaultdict
import json
from pathlib import Path
import re
import sys


BUILD = "[kyty-variant] build "
FIELD = re.compile(r"([a-z_]+)=([^\s]+)")
INDEXED = re.compile(r"(\d+):([0-9a-fA-F]+)")
KEY_FIELDS = ("push_start", "push_cursor", "buffers", "samplers", "linked_code", "table")


def parse_indexed(value, width, name, number):
    if not value.startswith("[") or not value.endswith("]"):
        raise ValueError(f"line {number}: {name} requires KYTY_SHADER_VARIANT_LOG=2")
    entries = []
    for item in value[1:-1].split(",") if value != "[]" else ():
        match = INDEXED.fullmatch(item)
        if match is None or len(match[2]) != width:
            raise ValueError(f"line {number}: malformed {name} entry {item!r}")
        entries.append((int(match[1]), match[2].lower()))
    indexes = [index for index, _ in entries]
    if indexes != list(range(len(entries))):
        raise ValueError(f"line {number}: {name} indexes are not consecutive from zero")
    return tuple(entries)


def parse_build(line, number):
    if BUILD not in line:
        return None
    fields = {}
    for name, value in FIELD.findall(line.split(BUILD, 1)[1]):
        if name in fields:
            raise ValueError(f"line {number}: duplicate {name} field")
        fields[name] = value
    required = ("stage", "shader", "user_data_count", "static_words", "image_keys", *KEY_FIELDS)
    missing = [name for name in required if name not in fields]
    if missing:
        raise ValueError(f"line {number}: missing {', '.join(missing)}; capture with KYTY_SHADER_VARIANT_LOG=2")
    if not re.fullmatch(r"[0-9a-fA-F]{16}", fields["shader"]):
        raise ValueError(f"line {number}: malformed shader hash")
    try:
        user_data_count = int(fields["user_data_count"])
    except ValueError as error:
        raise ValueError(f"line {number}: malformed user_data_count") from error
    if user_data_count < 0:
        raise ValueError(f"line {number}: negative user_data_count")
    identity = (fields["stage"], fields["shader"].lower(), user_data_count)
    variant = (
        parse_indexed(fields["static_words"], 8, "static_words", number),
        parse_indexed(fields["image_keys"], 16, "image_keys", number),
        tuple((name, fields[name].lower() if name in ("buffers", "samplers", "linked_code") else fields[name])
              for name in KEY_FIELDS),
    )
    return identity, variant


def read_builds(path):
    groups = defaultdict(set)
    lines = 0
    with path.open(encoding="utf-8", errors="replace") as stream:
        for number, line in enumerate(stream, 1):
            record = parse_build(line, number)
            if record is None:
                continue
            identity, variant = record
            groups[identity].add(variant)
            lines += 1
    return groups, lines


def indexed_diff(before, after):
    first = dict(before)
    second = dict(after)
    return [dict(index=index, before=first.get(index), after=second.get(index))
            for index in sorted(first.keys() | second.keys()) if first.get(index) != second.get(index)]


def field_diff(before, after):
    first = dict(before)
    second = dict(after)
    return [dict(field=name, before=first[name], after=second[name])
            for name in KEY_FIELDS if first[name] != second[name]]


def describe(variant):
    static_words, image_keys, key_fields = variant
    return dict(static_words=dict(static_words), image_keys=dict(image_keys), key_fields=dict(key_fields))


def compare(before, after):
    first, first_lines = read_builds(before)
    second, second_lines = read_builds(after)
    groups = []
    for stage, shader, user_data_count in sorted(first.keys() | second.keys()):
        identity = (stage, shader, user_data_count)
        first_set = first.get(identity, set())
        second_set = second.get(identity, set())
        common = first_set & second_set
        first_only = sorted(first_set - common)
        second_only = sorted(second_set - common)
        row = dict(stage=stage, shader=shader, user_data_count=user_data_count,
                   before_variants=len(first_set), after_variants=len(second_set), matched_variants=len(common))
        if not first_only and not second_only:
            row["status"] = "same"
        elif len(first_only) == len(second_only) == 1:
            row["status"] = "different"
            row["static_words"] = indexed_diff(first_only[0][0], second_only[0][0])
            row["image_keys"] = indexed_diff(first_only[0][1], second_only[0][1])
            row["other_key_fields"] = field_diff(first_only[0][2], second_only[0][2])
        else:
            row["status"] = "unobserved" if not first_set or not second_set or not first_only or not second_only else "unpaired"
            row["before_only"] = [describe(variant) for variant in first_only]
            row["after_only"] = [describe(variant) for variant in second_only]
        groups.append(row)
    return dict(before_build_lines=first_lines, after_build_lines=second_lines,
                before_unique_variants=sum(map(len, first.values())),
                after_unique_variants=sum(map(len, second.values())), groups=groups)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Compare observed Kyty shader build keys from two detail-level logs.")
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    args = parser.parse_args(argv)
    try:
        report = compare(args.before, args.after)
    except (OSError, ValueError) as error:
        print(f"kyty_variant_diff: {error}", file=sys.stderr)
        return 2
    print(json.dumps(report, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
