#!/usr/bin/env python3
import argparse
import itertools
import re
from collections import Counter, defaultdict

GRAPHICS = ("vs", "ps", "mesh")
STAGE_KEYS = ("v", "h", "d", "p")
SKIPPED_PIPELINE_FIELDS = ("fv", "fh", "fd", "fp", "plain")
VARIATION_FIELDS = ("sb", "si", "ss", "gg", "fn", "cur")
REFUSED = re.compile(r"\[kyty-startup\] generic_refused stage=\d+ program=([0-9a-fA-F]{16}) variant=\S+ reason=(\S+)")


def parse_fields(tokens):
    fields = {}
    for token in tokens:
        key, _, value = token.partition("=")
        fields[key] = value
    return fields


def read_manifest(path):
    modules, pipelines = {}, []
    with open(path, encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if line.startswith("M "):
                tokens = line.split()
                if len(tokens) < 3:
                    continue
                fields = parse_fields(tokens[3:])
                code = fields.get("code", "").lower()
                program = (tokens[2], code) + tuple(sorted((k, v) for k, v in fields.items()
                                                           if k not in VARIATION_FIELDS and k != "code"))
                modules[tokens[1]] = (tokens[2], code, "gg" in fields, program)
            elif line.startswith("P "):
                fields = parse_fields(line.split()[1:])
                stages = {key: fields.pop(key) for key in STAGE_KEYS if key in fields}
                for key in SKIPPED_PIPELINE_FIELDS:
                    fields.pop(key, None)
                pipelines.append((stages, tuple(sorted(fields.items()))))
    return modules, pipelines


def read_refusals(paths):
    refused = {}
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as stream:
            for line in stream:
                if match := REFUSED.search(line):
                    refused.setdefault(match[1].lower(), match[2])
    return refused


def main():
    parser = argparse.ArgumentParser(
        description="Count the stage-form combinations a draw can ask for on every recorded render state "
                    "that the startup does not prepare.")
    parser.add_argument("manifest", help="pipeline manifest (text form)")
    parser.add_argument("--refusals", nargs="*", default=[], help="session logs whose generic_refused lines apply")
    parser.add_argument("--mixed", action="store_true", help="the startup also projects one stage of a pair")
    parser.add_argument("--accept", nargs="*", default=[], help="programs whose generic form is no longer refused")
    parser.add_argument("--list", type=int, default=0, help="print this many uncovered combinations")
    args = parser.parse_args()

    modules, pipelines = read_manifest(args.manifest)
    refused = read_refusals(args.refusals)
    for program in args.accept:
        refused.pop(program.lower(), None)

    def form(ident, generic):
        stage, code, gg, program = modules[ident]
        if stage in GRAPHICS and (generic or gg):
            return ("generic",) + program
        return ("exact", ident)

    def generic_ok(ident):
        stage, code, _, _ = modules[ident]
        return stage in GRAPHICS and code not in refused

    prepared = set()
    recorded = []
    for stages, state in pipelines:
        if any(ident not in modules for ident in stages.values()):
            continue
        keys = [key for key in STAGE_KEYS if key in stages]
        own = tuple(form(stages[key], False) for key in keys)
        recorded.append((keys, stages, state))
        prepared.add((tuple(keys), own, state))
        capable = [key for key in keys if generic_ok(stages[key])]
        subsets = [capable] if len(keys) > 2 or not args.mixed else [
            list(subset) for count in range(1, len(capable) + 1) for subset in itertools.combinations(capable, count)]
        for subset in subsets:
            if len(keys) > 2 or not args.mixed:
                if len(capable) != len(keys):
                    continue
            candidate = tuple(form(stages[key], key in subset) for key in keys)
            if any(part[0] == "generic" and not generic_ok(stages[key]) for key, part in zip(keys, candidate)):
                continue
            prepared.add((tuple(keys), candidate, state))

    reachable = set()
    for keys, stages, state in recorded:
        choices = []
        for key in keys:
            ident = stages[key]
            options = [form(ident, False)]
            if generic_ok(ident) and form(ident, True) not in options:
                options.append(form(ident, True))
            if modules[ident][2] and not generic_ok(ident):
                options = []
            choices.append(options)
        for combination in itertools.product(*choices):
            reachable.add((tuple(keys), combination, state))

    missing = reachable - prepared
    kinds = Counter()
    programs = defaultdict(set)
    for keys, combination, state in missing:
        generic = sum(part[0] == "generic" for part in combination)
        kind = "all-generic" if generic == len(combination) else "mixed" if generic else "exact"
        kinds[kind] += 1
        for part in combination:
            if part[0] == "generic":
                programs[kind].add(part[2])
    refused_pipelines = sum(1 for keys, stages, _ in recorded
                            if any(modules[stages[key]][1] in refused for key in keys))
    print(f"recorded pipelines {len(recorded)}, refused generic programs {len(refused)}, "
          f"pipelines with a refused stage {refused_pipelines}")
    print(f"reachable stage-form combinations {len(reachable)}, prepared {len(reachable & prepared)}, "
          f"not prepared {len(missing)}")
    for kind, count in sorted(kinds.items()):
        print(f"  {kind:12s} {count:6d} combinations over {len(programs[kind])} generic programs")
    for keys, combination, state in sorted(missing)[:args.list]:
        print("  ", " ".join(f"{key}={part[0][0]}:{part[1] if part[0] == 'exact' else part[2]}"
                             for key, part in zip(keys, combination)))


if __name__ == "__main__":
    main()
