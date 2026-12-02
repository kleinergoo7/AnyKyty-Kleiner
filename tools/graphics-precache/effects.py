import argparse
import itertools
import json
import sys
from collections import Counter, defaultdict
from pathlib import Path

from bundle import read_bundles, read_embedded_bundles
from catalog import creation_headers, store_index, xxhash
from interfaces import EXPORT_FORMATS, STAGE_CURSOR, mesh_shapes, semantic, vertex_fetch


HEADER = "# kyty pipeline manifest v1"
PIXEL, VERTEX = 1, 2
D3D_FACTORS = {1: 0, 2: 1, 3: 2, 4: 3, 5: 4, 6: 5, 7: 6, 8: 7, 9: 8, 10: 9, 11: 10, 14: 13, 15: 14,
               16: 15, 17: 16, 18: 17, 19: 18}
D3D_OPS = {1: 0, 2: 1, 3: 4, 4: 2, 5: 3}
DUAL_SOURCE = {16, 17, 18, 19}
WIDE_EXPORTS = {1, 2, 3, 7, 9}
POLYGON_MODES = {2: "Line"}
DEFAULT_BLEND = dict(alpha_to_coverage=0, independent_blend=0,
                     targets=[dict(enable=0, source=2, destination=1, op=1, source_alpha=2, destination_alpha=1,
                                   op_alpha=1, write_mask=15)] * 8)


def user_sgprs(rsrc):
    return (rsrc >> 1 & 31) | ((rsrc >> 27 & 1) << 5)


def float_mode(rsrc1):
    return f"{rsrc1 >> 12 & 255:x}.{rsrc1 >> 23 & 1}.{rsrc1 >> 21 & 1}"


def interpolator(word, vertex_outputs):
    location = word & 255
    if vertex_outputs is None:
        value = location
    else:
        match = [output for output in vertex_outputs if output & 255 == location]
        value = (match[0] >> 8 & 255) if match else 0x20 | ((word >> 28 & 3) << 8)
    if word >> 22 & 1:
        value |= 0x400
    half = word >> 20 & 3
    if half:
        value |= 0x80000 | ((half & 1) << 24) | ((half & 2) << 24) | (0 if half & 2 else 0x100000)
    return value


def pixel_static(record):
    _, cx, sh, _, scratch, inputs, _, _, _ = record
    cx, sh = dict(cx), dict(sh)
    if not {0x8f, 0x1b3, 0x1b4, 0x1b6, 0x1b8, 0x1c5, 0x203} <= cx.keys() or 0xb not in sh or 0xa not in sh:
        return None
    active = cx[0x1b3] & cx[0x1b4]
    control = cx[0x1b6]
    count = control & 63
    if cx[0x1b3] != cx[0x1b4] or active & ~0xffff or count > 32 or count > len(inputs):
        return None
    rsrc2 = sh[0xb]
    fields = {"ud": user_sgprs(rsrc2), "cur": STAGE_CURSOR["ps"], "gg": ""}
    if control & 0x8000:
        fields["wave"] = 32
    if scratch:
        fields["scratch"] = scratch
    if rsrc2 >> 8 & 255:
        fields["lds"] = (rsrc2 >> 8 & 255) * 128
    fields["sysbase"] = 2 * (cx[0x1b4] & 0x77).bit_count() + 3 * bool(cx[0x1b4] & 8) + bool(cx[0x1b4] & 128)
    if active & 1:
        fields["sample"] = 0
    if active & 2:
        fields["center"] = 2 if active & 1 else 0
    if active & 4:
        fields["centroid"] = 2 * (active & 3).bit_count()
    custom = sum(1 << i for i, word in enumerate(inputs[:count]) if word >> 24 & 1 and not word >> 20 & 3)
    if custom:
        fields["custom"] = f"{custom:x}"
    fields["smask"] = f"{cx[0x8f]:x}"
    modes = [cx[0x1c5] >> (4 * i) & 15 for i in range(8)]
    if any(mode >= len(EXPORT_FORMATS) for mode in modes):
        return None
    for present, name in ((active & 0x100, "posx"), (active & 0x200, "posy"), (active & 0x400, "posz"),
                          (active & 0x800, "posw"), (active & 0x1000, "face"), (cx[0x1b8] & 1 << 24, "faceall"),
                          (active & 0x2000, "anc"), (active & 0x20, "noper"), (active & 0x11, "sshade")):
        if present:
            fields[name] = ""
    db = cx[0x203]
    for present, name in ((db & 64, "kill"), (db & 1, "zexp"), (db & 256, "mexp")):
        if present:
            fields[name] = ""
    early = db >> 4 & 3 == 1 and not db & 0x141
    return dict(fields=fields, modes=modes, inputs=list(inputs[:count]), early=early,
                alpha_to_mask_disable=bool(db & 1 << 11), z_format=cx.get(0x1c4, 0),
                float_mode=float_mode(sh[0xa]))


def vertex_static(record):
    _, cx, sh, enable, scratch, inputs, outputs, direct, special = record
    cx, sh = dict(cx), dict(sh)
    rsrc = sh.get(0x8b)
    if rsrc is None or enable is None or 0x207 not in cx or 0x8a not in sh:
        return []
    mesh = bool(enable & 32 or rsrc >> 19 & 255)
    wave = 32 if enable & 0x400000 else 64
    base = {"cur": STAGE_CURSOR["mesh" if mesh else "vs"], "gg": ""}
    if cx[0x207]:
        base["vsout"] = f"{cx[0x207]:x}"
    found = []
    if mesh:
        if not {0x1ff, 0x2ce, 0x2d3} <= cx.keys():
            return []
        for shape in mesh_shapes(cx, sh, enable, special, wave, scratch):
            fields = dict(base, ud=user_sgprs(rsrc) + 8)
            fields.update(shape)
            found.append(("mesh", fields))
    else:
        fetch = vertex_fetch(direct, [semantic(word) for word in inputs])
        if fetch is None:
            return []
        fields = dict(base)
        if fetch["attribute_sgpr"] is not None:
            fields["dyn"] = ""
            for name, key in (("fa", "attribute_sgpr"), ("fb", "buffer_sgpr")):
                if fetch[key]:
                    fields[name] = fetch[key]
        if wave != 64:
            fields["wave"] = wave
        if scratch:
            fields["scratch"] = scratch
        if user_sgprs(rsrc):
            fields["ud"] = user_sgprs(rsrc)
        found.append(("vs", fields))
    return [dict(stage=stage, fields=fields, outputs=list(outputs), float_mode=float_mode(sh[0x8a]),
                 fetch_from_draw="dyn" in fields) for stage, fields in found]


def module_text(stage, code, fields):
    words = [stage, f"code={code}"]
    words.extend(f"{key}={value}" if value != "" else key for key, value in sorted(fields.items()))
    return " ".join(words)


def blend_targets(blend):
    targets = blend["targets"]
    return [targets[index if blend["independent_blend"] == 1 else 0] for index in range(8)]


def blend_word(target):
    if not target["enable"]:
        return None
    factors = (target["source"], target["destination"], target["source_alpha"], target["destination_alpha"])
    if any(factor not in D3D_FACTORS for factor in factors) or any(op not in D3D_OPS for op in (target["op"], target["op_alpha"])):
        return False
    values = [1, D3D_FACTORS[target["source"]], D3D_OPS[target["op"]], D3D_FACTORS[target["destination"]], 1,
              D3D_FACTORS[target["source_alpha"]], D3D_OPS[target["op_alpha"]], D3D_FACTORS[target["destination_alpha"]]]
    while values and values[-1] == 0:
        values.pop()
    return ".".join(map(str, values))


def dual_source(target):
    return bool(target["enable"]) and any(target[key] in DUAL_SOURCE for key in
                                          ("source", "destination", "source_alpha", "destination_alpha"))


def export_slots(mask):
    return [slot for slot in range(8) if mask >> (4 * slot) & 15]


def parameters_alias(settings, custom):
    flats = {}
    for index, value in enumerate(settings):
        flat = bool(value & 0x400) and not custom >> index & 1
        if flats.setdefault(value & 0x1f, flat) != flat:
            return True
    return False


def uint_candidates(modes, slots, targets, enabled):
    if not enabled:
        return [0]
    wide = [index for index, mode in enumerate(modes)
            if mode in WIDE_EXPORTS and index < len(slots) and not targets[slots[index]]["enable"]][:3]
    return sorted({sum(1 << index for index in chosen)
                   for size in range(len(wide) + 1) for chosen in itertools.combinations(wide, size)})


class Builder:
    def __init__(self, hash64, candidates):
        self.hash64 = hash64
        self.candidates = candidates
        self.modules = {}
        self.pipelines = set()
        self.pre_rasterization = set()
        self.inventory = {}
        self.counts = Counter()

    def module(self, stage, code, fields):
        text = module_text(stage, code, fields)
        raw = text.encode()
        ident = f"{self.hash64(raw, len(raw)) >> 16:012x}"
        if self.modules.setdefault(ident, text) != text:
            raise ValueError("effect module identifier collision")
        return ident

    def vertex_variants(self, code, vertex):
        fields = vertex["fields"]
        variants = [dict(fields)]
        if self.candidates and vertex["stage"] == "mesh":
            variants.append(dict(fields, idraw=""))
        return [self.module(vertex["stage"], code, variant) for variant in variants]

    def pixel_variants(self, code, pixel, vertex, blend, rectangle_possible, blend_declared=True):
        targets = blend_targets(blend)
        slots = export_slots(int(pixel["fields"]["smask"], 16))
        fields = dict(pixel["fields"])
        settings = []
        if pixel["inputs"]:
            outputs = vertex["outputs"] if vertex is not None else None
            settings = [interpolator(word, outputs) for word in pixel["inputs"]]
            fields["in"] = ",".join(f"{value:x}" for value in settings)
        alias = parameters_alias(settings, int(fields.get("custom", "0"), 16))
        a2c = bool(blend["alpha_to_coverage"])
        if pixel["early"] and not (a2c and not pixel["alpha_to_mask_disable"]):
            fields["early"] = ""
        duals = [dual_source(targets[0])]
        exports = sum(mode != 0 for mode in pixel["modes"])
        first, second = pixel["modes"][:2]
        two_like = first and second == first and exports == 2
        if self.candidates and not blend_declared and not duals[0] and first and \
                (two_like or (not second and len(slots) > exports)):
            duals.append(True)
        params = [None]
        if rectangle_possible and self.candidates:
            params.append("Rectangle")
        found = []
        for dual in duals:
            modes = list(pixel["modes"])
            shape = dict(fields)
            if dual:
                shape["dual"] = ""
                modes[1] = modes[0]
            while modes and modes[-1] == 0:
                modes.pop()
            if modes:
                shape["omode"] = ",".join(map(str, modes))
            uints = [0] if dual else uint_candidates(pixel["modes"], slots, targets, self.candidates)
            for param, uint in itertools.product(params, uints):
                variant = dict(shape)
                if param and alias:
                    variant["param"] = param
                if uint:
                    variant["uint"] = f"{uint:x}"
                found.append((param, self.module("ps", code, variant)))
        return found

    def pipeline(self, vertex_ident, vertex, pixel_ident, pixel, raster, blend, rectangle):
        words = [f"v={vertex_ident}", f"fv={vertex['float_mode']}"]
        if pixel_ident is not None:
            words += [f"p={pixel_ident}", f"fp={pixel['float_mode']}"]
        if rectangle:
            words += ["topo=PatchList", "pcp=3"]
        if raster is not None:
            if raster["depth_clip_enable"] == 0:
                words.append("noclip")
            if raster["fill_mode"] in POLYGON_MODES:
                words.append(f"poly={POLYGON_MODES[raster['fill_mode']]}")
        if rectangle and pixel_ident is not None:
            self.pre_rasterization.add("P " + " ".join([*words, "prlib"]))
        if blend["alpha_to_coverage"]:
            words.append("a2c")
        bound = set(export_slots(int(pixel["fields"]["smask"], 16))) if pixel is not None else set()
        for index, target in enumerate(blend_targets(blend)):
            if index not in bound:
                continue
            word = blend_word(target)
            if word:
                words.append(f"b{index}={word}")
            if target["write_mask"] & 15:
                words.append(f"m{index}={target['write_mask'] & 15:x}")
        self.pipelines.add("P " + " ".join(words))


def load_headers(paths, store, hash64):
    index = store_index(store)
    headers = defaultdict(set)
    for path in paths:
        for code, record in creation_headers(path, index, hash64, metadata=True):
            headers[code].add(json.dumps(record))
    return {code: [json.loads(row) for row in sorted(rows)] for code, rows in headers.items()}


def graphics_passes(bundles):
    for bundle in bundles:
        for effect in bundle["effects"]:
            for row in effect["passes"]:
                shaders = row["shaders"]
                if "vs" not in shaders or set(shaders) - {"vs", "ps"}:
                    continue
                states = {name: effect[name][index] for name, index in row["states"].items()}
                yield shaders["vs"]["code"], shaders.get("ps", {}).get("code"), states


def build(bundles, headers, hash64, candidates, headers_only):
    builder = Builder(hash64, candidates)
    vertex_of = {code: [v for record in rows if record[0] == VERTEX for v in vertex_static(record)]
                 for code, rows in headers.items()}
    pixel_of = {code: [p for record in rows if record[0] == PIXEL if (p := pixel_static(record))]
                for code, rows in headers.items()}
    if headers_only:
        for code, vertices in vertex_of.items():
            for vertex in vertices:
                builder.vertex_variants(code, vertex)
        for code, pixels in pixel_of.items():
            for pixel in pixels:
                builder.pixel_variants(code, pixel, None, DEFAULT_BLEND, True, False)
        builder.counts["vertex_programs"] = sum(bool(v) for v in vertex_of.values())
        builder.counts["pixel_programs"] = sum(bool(p) for p in pixel_of.values())
        return builder
    signatures = set()
    for vs, ps, states in graphics_passes(bundles):
        signature = json.dumps([vs, ps, states], sort_keys=True)
        if signature in signatures:
            continue
        signatures.add(signature)
        builder.counts["signatures"] += 1
        vertices = vertex_of.get(vs, [])
        pixels = pixel_of.get(ps, []) if ps else [None]
        if not vertices:
            builder.counts["vertex_without_header"] += 1
            continue
        if not pixels:
            builder.counts["pixel_without_header"] += 1
            continue
        blend = states.get("blend", DEFAULT_BLEND)
        raster = states.get("rasterizer")
        for vertex, pixel in itertools.product(vertices, pixels):
            vertex_idents = builder.vertex_variants(vs, vertex)
            rectangle_possible = vertex["stage"] == "vs"
            pixel_idents = [(None, None)] if pixel is None else \
                builder.pixel_variants(ps, pixel, vertex, blend, rectangle_possible, "blend" in states)
            if not pixel_idents:
                builder.counts["pixel_unlinked"] += 1
                continue
            for vertex_ident, (param, pixel_ident) in itertools.product(vertex_idents, pixel_idents):
                builder.pipeline(vertex_ident, vertex, pixel_ident, pixel, raster, blend, param == "Rectangle")
            key = (vs, ps)
            entry = builder.inventory.setdefault(key, dict(vs=vs, ps=ps, vertex_stage=vertex["stage"], states=[]))
            targets = blend_targets(blend)
            exports = []
            if pixel is not None:
                slots = export_slots(int(pixel["fields"]["smask"], 16))
                for index, mode in enumerate(pixel["modes"]):
                    if mode:
                        slot = slots[index] if index < len(slots) else None
                        exports.append(dict(index=index, format=EXPORT_FORMATS[mode], target=slot,
                                            blend=blend_word(targets[slot]) if slot is not None else None,
                                            write_mask=targets[slot]["write_mask"] if slot is not None else None))
            state = dict(exports=exports, depth_export_format=pixel["z_format"] if pixel else None,
                         alpha_to_coverage=bool(blend["alpha_to_coverage"]),
                         dual_source=dual_source(targets[0]),
                         rasterizer=raster, depth_stencil=states.get("depth_stencil"),
                         vertex_fetch_from_draw=vertex["fetch_from_draw"],
                         attachment_formats=None)
            if state not in entry["states"]:
                entry["states"].append(state)
    builder.counts["stage_pairs"] = len(builder.inventory)
    return builder


def write_manifest(path, builder, pipelines=True):
    with path.open("x", encoding="utf-8") as stream:
        stream.write(HEADER + "\n")
        for ident, text in sorted(builder.modules.items()):
            stream.write(f"M {ident} {text}\n")
        for line in sorted(builder.pipelines if pipelines else builder.pre_rasterization):
            stream.write(line + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description="Derive run-time graphics stage and pipeline states from shipped effects")
    parser.add_argument("store", type=Path, help="portable .code store of the title")
    parser.add_argument("asset", nargs="?", type=Path, help="shader archive with SGD5 effect bundles")
    parser.add_argument("--embedded-image", action="append", default=[], type=Path,
                        help="executable with embedded effects and detached creation headers")
    parser.add_argument("--manifest", type=Path, required=True, help="new .kpm with generic stage modules and pipeline states")
    parser.add_argument("--pipelines", type=Path, help="new JSON lines inventory, one stage pair per line")
    parser.add_argument("--exact-only", action="store_true",
                        help="emit only states the title data fixes, without draw-time candidates")
    parser.add_argument("--headers-only", action="store_true",
                        help="ignore the effects: one module per program header, no pipeline state")
    parser.add_argument("--stage-libraries", action="store_true",
                        help="stage modules only, for the pr and fs stage libraries: no pipeline state line but the "
                             "rect-list pre-rasterization requests (prlib); with --headers-only, no draw-time "
                             "candidate either (the plain module of each header)")
    args = parser.parse_args(argv)
    if args.asset is None and not args.embedded_image:
        parser.error("provide an asset or at least one --embedded-image")
    try:
        hash64 = xxhash()
        sources = ([args.asset] if args.asset else []) + args.embedded_image
        bundles = list(read_bundles(args.asset, hash64)) if args.asset else []
        for image in args.embedded_image:
            bundles.extend(read_embedded_bundles(image, hash64))
        headers = load_headers(sources, args.store, hash64)
        candidates = not args.exact_only and not (args.stage_libraries and args.headers_only)
        builder = build(bundles, headers, hash64, candidates, args.headers_only)
        write_manifest(args.manifest, builder, not args.stage_libraries)
        if args.pipelines and not args.headers_only:
            with args.pipelines.open("x", encoding="utf-8") as stream:
                for _, entry in sorted(builder.inventory.items(), key=lambda item: (item[0][0], item[0][1] or "")):
                    stream.write(json.dumps(entry, sort_keys=True, separators=(",", ":")) + "\n")
        stages = Counter(text.split()[0] for text in builder.modules.values())
        print(json.dumps(dict(builder.counts, bundles=len(bundles), headers=len(headers), modules=dict(stages),
                              pipelines=0 if args.stage_libraries else len(builder.pipelines),
                              pre_rasterization=len(builder.pre_rasterization) if args.stage_libraries else 0),
                         sort_keys=True))
    except (KeyError, OSError, ValueError) as error:
        print(f"effects: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
