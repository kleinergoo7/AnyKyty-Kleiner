import argparse
import tempfile
from collections import Counter
from pathlib import Path

from bind import RESOURCES
from catalog import xxhash
from interfaces import STAGE_CURSOR
from recipe_coverage import remap_pipeline
from session import pipeline_modules, read_manifest, subset_store


def effect_states(paths, shapes, codes):
    pipelines = []
    for path in paths:
        with path.open() as source:
            if source.readline().rstrip() != "# kyty pipeline manifest v1":
                raise ValueError(f"unsupported effect state manifest {path}")
        modules, rows = read_manifest(path)
        for ident, (stage, fields, line) in modules.items():
            if stage not in STAGE_CURSOR or "gg" not in fields or "code" not in fields:
                raise ValueError(f"{path}: effect module {ident} is not a generic graphics stage")
            if shapes.setdefault(ident, line.split(maxsplit=2)[2]) != line.split(maxsplit=2)[2]:
                raise ValueError(f"{path}: effect module identifier collision {ident}")
            codes.add(fields["code"])
        for line in rows:
            if not set(pipeline_modules(line)) <= modules.keys():
                raise ValueError(f"{path}: pipeline state refers to a missing module")
            pipelines.append(line)
    return pipelines


def pre_rasterization_request(line):
    return "prlib" in line.split()[1:]


def prepare_graphics(store, signatures, output, effects=()):
    if store.suffix != ".code":
        raise ValueError("expected a .code shader store")
    if signatures is None and not effects:
        raise ValueError("expected recorded signatures or effect states")
    hash64 = xxhash()
    mapping = {}
    shapes = {}
    codes = set()
    effect_pipelines = effect_states(effects, shapes, codes)
    requests = sorted({line for line in effect_pipelines if pre_rasterization_request(line)})
    effect_pipelines = [line for line in effect_pipelines if not pre_rasterization_request(line)]
    if signatures is None:
        modules, pipelines = {}, []
    else:
        with signatures.open() as source:
            if source.readline().rstrip() != "# kyty pipeline manifest v1":
                raise ValueError("unsupported pipeline manifest")
        modules, pipelines = read_manifest(signatures)
    for ident, (stage, fields, _) in modules.items():
        if stage not in STAGE_CURSOR:
            continue
        common = [f"code={fields['code']}"]
        codes.add(fields["code"])
        if "back" in fields:
            common.append(f"back={fields['back']}")
            codes.add(fields["back"])
        if "ud" in fields:
            common.append(f"ud={fields['ud']}")
        common.extend((f"cur={STAGE_CURSOR[stage]}", "gg"))
        static = [f"{k}={v}" if v else k for k, v in fields.items()
                  if k not in (*RESOURCES, "code", "back", "ud", "cur", "attr", "vbuf")]
        shape = " ".join([stage, *common, *sorted(static)])
        raw = shape.encode()
        new_id = f"{hash64(raw, len(raw)) >> 16:012x}"
        if shapes.setdefault(new_id, shape) != shape:
            raise ValueError("generic module identifier collision")
        mapping[ident] = new_id
    if not shapes:
        raise ValueError("no graphics module recipes")
    ready = {}
    unsupported = 0
    for line in pipelines:
        stages = pipeline_modules(line)
        if not stages or any(s not in mapping for s in stages):
            unsupported += 1
            continue
        remapped = remap_pipeline(line, mapping)
        signature = tuple(sorted(remapped.split()[1:]))
        ready.setdefault(signature, remapped)
    if output.exists():
        raise FileExistsError(output)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        root = Path(tmp) / "prepared"
        cache = root / "_PipelineCache"
        cache.mkdir(parents=True)
        subset_store(store, cache / store.name, codes)
        with (cache / (store.stem + ".graphics.kpm")).open("x") as manifest:
            print("# kyty pipeline manifest v1", file=manifest)
            for ident, shape in sorted(shapes.items()):
                print("M", ident, shape, file=manifest)
            for line in sorted(ready.values()):
                print(line, file=manifest)
            for line in requests:
                print(line, file=manifest)
        root.rename(output)
    stages = Counter(shape.split(maxsplit=1)[0] for shape in shapes.values())
    pre_rasterization = stages["vs"] + stages["mesh"]
    fragment = 2 * stages["ps"]
    print(f"{len(mapping)} stage requests, {len(shapes)} generic modules, "
          f"{len(pipelines) - unsupported} pipeline requests, {len(effect_pipelines)} effect pipeline states left out, "
          f"{len(ready)} signatures, {unsupported} unsupported or unlinked pipelines")
    print(f"stage libraries per chosen state: pr {pre_rasterization} ({stages['vs']} vs, {stages['mesh']} mesh), "
          f"fs {fragment} ({stages['ps']} ps with their plain variant), total {pre_rasterization + fragment}")
    print(f"rect-list pre-rasterization requests: {len(requests)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("store", type=Path)
    parser.add_argument("signatures", type=Path, nargs="?")
    parser.add_argument("output", type=Path)
    parser.add_argument("--effects", type=Path, action="append", default=[],
                        help="effect state manifest written by effects.py")
    args = parser.parse_args()
    prepare_graphics(args.store, args.signatures, args.output, args.effects)
