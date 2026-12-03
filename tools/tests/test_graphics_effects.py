import hashlib
import sys
import tempfile
import unittest
from pathlib import Path


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "graphics-precache"))
import effects
import generic


VS = "00000000000000aa"
PS = "00000000000000bb"


def hash64(raw, size):
    return int.from_bytes(hashlib.sha256(bytes(raw[:size])).digest()[:8], "little")


def pixel_header(color_format=0x14, mask=0x1f, control=0x1010, inputs=(0x0, 0x300005, 0x400006)):
    cx = [(0x8f, mask), (0x1b3, 0x302), (0x1b4, 0x302), (0x1b6, len(inputs)), (0x1b8, 1 << 24), (0x1c4, 0),
          (0x1c5, color_format), (0x203, control)]
    sh = [(0xa, 0x22c0311), (0xb, 0x20c)]
    return [effects.PIXEL, cx, sh, None, 0, list(inputs), [], None, []]


def vertex_header(outputs=(0x0, 0x505, 0x606)):
    cx = [(0x207, 0)]
    sh = [(0x8a, 0x22c0000), (0x8b, 0x8)]
    return [effects.VERTEX, cx, sh, 0, 0, [], list(outputs), [0xffff] * 11, []]


def blend_state(**target):
    base = dict(enable=0, source=2, destination=1, op=1, source_alpha=2, destination_alpha=1, op_alpha=1, write_mask=15)
    base.update(target)
    return dict(alpha_to_coverage=0, independent_blend=0, targets=[base] * 8)


def bundles(blend=None):
    states = {"blend": 0} if blend else {}
    effect = dict(rasterizer=[], depth_stencil=[], blend=[blend] if blend else [],
                  passes=[dict(shaders={"vs": {"code": VS}, "ps": {"code": PS}}, states=states)])
    return [dict(effects=[effect])]


def modules(builder, stage):
    return sorted(text for text in builder.modules.values() if text.startswith(stage + " "))


class EffectStates(unittest.TestCase):
    def test_pixel_state_comes_from_the_creation_header_and_the_pair(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        builder = effects.build(bundles(), headers, hash64, False, False)
        pixel, = modules(builder, "ps")
        fields = pixel.split()[2:]
        self.assertIn("omode=4,1", fields)
        self.assertIn("smask=1f", fields)
        self.assertIn("early", fields)
        self.assertIn("ud=6", fields)
        self.assertIn("in=0,3080005,406", fields)
        self.assertEqual(modules(builder, "vs"), [f"vs code={VS} cur=33 gg ud=4"])
        self.assertEqual(len(builder.pipelines), 1)

    def test_interpolators_follow_semantics_without_the_vertex_stage(self):
        headers = {PS: [pixel_header(inputs=(0x100003, 0x7))]}
        builder = effects.build([], headers, hash64, False, True)
        pixel, = modules(builder, "ps")
        self.assertIn("in=1180003,7", pixel.split())
        self.assertFalse(builder.pipelines)

    def test_unwritten_semantic_takes_the_default_slot(self):
        self.assertEqual(effects.interpolator(0x10000009, [0x0, 0x101]), 0x120)

    def test_draw_time_candidates(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        builder = effects.build(bundles(), headers, hash64, True, False)
        pixels = modules(builder, "ps")
        self.assertEqual(sum("param=Rectangle" in text for text in pixels), 0)
        self.assertEqual(sum("uint=2" in text for text in pixels), 1)
        self.assertEqual(len(modules(builder, "vs")), 1)
        self.assertEqual(sum("topo=PatchList pcp=3" in line for line in builder.pipelines), 2)

    def test_rectangle_parameters_keep_a_module_only_for_aliased_inputs(self):
        headers = {VS: [vertex_header()], PS: [pixel_header(inputs=(0x0, 0x400000))]}
        builder = effects.build(bundles(), headers, hash64, True, False)
        pixels = modules(builder, "ps")
        self.assertIn("in=0,400", pixels[0].split())
        self.assertEqual(sum("param=Rectangle" in text for text in pixels), 2)
        self.assertTrue(effects.parameters_alias([0x0, 0x400], 0))
        self.assertFalse(effects.parameters_alias([0x0, 0x400], 2))
        self.assertFalse(effects.parameters_alias([0x0, 0x405], 0))

    def test_blended_wide_export_is_not_an_integer_candidate(self):
        self.assertEqual(effects.uint_candidates([4, 1], [0, 1], [dict(enable=0), dict(enable=1)], True), [0])
        self.assertEqual(effects.uint_candidates([1, 4, 1], [0, 1, 2], [dict(enable=0)] * 3, True), [0, 1, 4, 5])
        self.assertEqual(effects.uint_candidates([7, 4], [0, 1], [dict(enable=0)] * 2, True), [0, 1])

    def test_uint16_export_emits_uint_candidate(self):
        headers = {VS: [vertex_header()], PS: [pixel_header(color_format=0x47, mask=0xff)]}
        builder = effects.build(bundles(), headers, hash64, True, False)
        pixels = modules(builder, "ps")
        self.assertEqual(sum("uint=1" in text.split() for text in pixels), 1)

    def test_dual_source_blend_duplicates_the_first_export(self):
        headers = {VS: [vertex_header()], PS: [pixel_header(color_format=0x4, mask=0xf)]}
        builder = effects.build(bundles(blend_state(enable=1, source=5, destination=19)), headers, hash64, False, False)
        pixel, = modules(builder, "ps")
        self.assertIn("dual", pixel.split())
        self.assertIn("omode=4,4", pixel.split())
        line, = builder.pipelines
        self.assertIn("b0=1.4.0.18.1.1", line.split())

    def test_second_target_without_export_is_a_dual_source_candidate(self):
        headers = {VS: [vertex_header()], PS: [pixel_header(color_format=0x4, mask=0xff)]}
        exact = effects.build(bundles(), headers, hash64, False, False)
        self.assertFalse(any("dual" in text.split() for text in modules(exact, "ps")))
        candidates = effects.build(bundles(), headers, hash64, True, False)
        duals = [text for text in modules(candidates, "ps") if "dual" in text.split()]
        self.assertEqual(len(duals), 1)
        self.assertTrue(all("omode=4,4" in text.split() for text in duals))
        declared = effects.build(bundles(blend_state()), headers, hash64, True, False)
        self.assertFalse(any("dual" in text.split() for text in modules(declared, "ps")))
        headers[PS] = [pixel_header(color_format=0x44, mask=0xff)]
        pair = effects.build(bundles(), headers, hash64, True, False)
        self.assertEqual(sum("dual" in text.split() for text in modules(pair, "ps")), 1)

    def test_alpha_to_coverage_turns_early_tests_off(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        blend = dict(blend_state(), alpha_to_coverage=1)
        builder = effects.build(bundles(blend), headers, hash64, False, False)
        pixel, = modules(builder, "ps")
        self.assertNotIn("early", pixel.split())
        line, = builder.pipelines
        self.assertIn("a2c", line.split())

    def test_prepare_graphics_takes_effect_states(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        builder = effects.build(bundles(), headers, hash64, False, False)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = root / "fixture_1.effects.kpm"
            effects.write_manifest(manifest, builder)
            store = root / "fixture_1.code"
            records = b"".join(int(code, 16).to_bytes(8, "little") + (1).to_bytes(4, "little") +
                               (1).to_bytes(4, "little") + b"\0" for code in (VS, PS))
            store.write_bytes((0x3145444F4359544B).to_bytes(8, "little") + records)
            output = root / "prepared"
            generic.prepare_graphics(store, None, output, [manifest])
            lines = (output / "_PipelineCache" / "fixture_1.graphics.kpm").read_text().splitlines()
            self.assertEqual(lines[0], "# kyty pipeline manifest v1")
            self.assertEqual(sum(line.startswith("M ") for line in lines), 2)
            self.assertFalse(any(line.startswith("P ") for line in lines))
            self.assertEqual((output / "_PipelineCache" / "fixture_1.code").read_bytes(), store.read_bytes())

    def test_stage_libraries_from_the_code_alone_are_plain(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        builder = effects.build([], headers, hash64, False, True)
        self.assertEqual(len(modules(builder, "vs")), 1)
        pixel, = modules(builder, "ps")
        self.assertFalse({"param=Rectangle", "uint=2", "dual", "idraw"} & set(pixel.split()))

    def test_stage_library_manifest_keeps_only_rect_list_requests(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        builder = effects.build(bundles(), headers, hash64, True, False)
        self.assertTrue(builder.pipelines)
        with tempfile.TemporaryDirectory() as tmp:
            manifest = Path(tmp) / "stages.kpm"
            effects.write_manifest(manifest, builder, False)
            lines = manifest.read_text().splitlines()
        self.assertEqual(sum(line.startswith("M ") for line in lines), len(builder.modules))
        requests = [line.split() for line in lines if line.startswith("P ")]
        self.assertEqual(len(requests), 2)
        for words in requests:
            self.assertEqual(words[-1], "prlib")
            self.assertIn("pcp=3", words)
            self.assertIn("topo=PatchList", words)
            self.assertTrue(any(word.startswith("p=") for word in words))
            self.assertFalse(any(word.startswith(("b0=", "m0=")) or word == "a2c" for word in words))

    def test_rect_list_request_needs_a_pixel_stage(self):
        builder = effects.Builder(hash64, True)
        vertex = dict(float_mode="c0.0.1")
        builder.pipeline("000000000001", vertex, None, None, None, blend_state(), True)
        self.assertFalse(builder.pre_rasterization)

    def test_prepare_graphics_dedupes_code_and_effect_modules(self):
        headers = {VS: [vertex_header()], PS: [pixel_header()]}
        code = effects.build([], headers, hash64, False, True)
        passes = effects.build(bundles(), headers, hash64, True, False)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            paths = []
            for name, builder in (("code", code), ("effects", passes)):
                paths.append(root / f"{name}.kpm")
                effects.write_manifest(paths[-1], builder, False)
            store = root / "fixture_1.code"
            records = b"".join(int(c, 16).to_bytes(8, "little") + (1).to_bytes(4, "little") +
                               (1).to_bytes(4, "little") + b"\0" for c in (VS, PS))
            store.write_bytes((0x3145444F4359544B).to_bytes(8, "little") + records)
            output = root / "prepared"
            generic.prepare_graphics(store, None, output, paths)
            lines = (output / "_PipelineCache" / "fixture_1.graphics.kpm").read_text().splitlines()
        shapes = {line.split(maxsplit=2)[2] for line in lines if line.startswith("M ")}
        self.assertEqual(shapes, set(code.modules.values()) | set(passes.modules.values()))
        self.assertEqual(len(shapes), sum(line.startswith("M ") for line in lines))
        requests = [line for line in lines if line.startswith("P ")]
        self.assertEqual(sorted(requests), sorted(passes.pre_rasterization))
        modules = {line.split()[1] for line in lines if line.startswith("M ")}
        for line in requests:
            self.assertTrue(set(generic.pipeline_modules(line)) <= modules)


if __name__ == "__main__":
    unittest.main()
