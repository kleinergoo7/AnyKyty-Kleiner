#!/usr/bin/env python3
"""Offline tests for shader_catalog.py (stdlib unittest, no Vulkan)."""
import unittest

from shader_catalog import (LARGE_SPIRV_WORDS, Catalog, CatalogEntry,
                            classify_invalidation, evaluate_gate, schedule_aot,
                            xxh3_hex)

BASE = dict(scope_title="GAME00000_01.002.001", stage="ps",
            guest_hash="00400240e33f3b05", variant="sb=-,-,-,-,st:16383",
            pipeline="cc=1 c0=R8G8B8A8Unorm m0=f", float_modes="c0.0.1",
            device_digest="dev-a", compiler_stamp="stamp-a",
            spirv_words=1200, code_words=900, source="manifest",
            referenced_by_pipeline=True, use_rank=3)


def entry(**kw):
    return CatalogEntry(**{**BASE, **kw})


class KeyTests(unittest.TestCase):
    def test_key_stable_and_field_order_independent(self):
        self.assertEqual(entry().catalog_key(), entry().catalog_key())
        self.assertEqual(len(entry().catalog_key()), 16)  # xxh3-64 hex
        self.assertEqual(len(entry().catalog_key("sha256")), 64)

    def test_xxh3_known_vectors(self):
        # From the in-tree 3rdparty/xxHash v0.8.3 XXH3_64bits.
        self.assertEqual(xxh3_hex(b""), "2d06800538d394c2")
        self.assertEqual(xxh3_hex(b"abc"), "78af5f94892f3950")
        self.assertEqual(xxh3_hex(b"hello world"), "d447b1ea40e6988b")
        pat = bytes(((i * 31 + 7) & 0xFF) for i in range(1024))
        self.assertEqual(xxh3_hex(pat), "23bc880ebf0d29c6")

    def test_sha256_compat_and_stamp_scope(self):
        # Legacy sha256 keys (pre-XXH3 vectors.json entry, PPSA scope).
        e = entry(scope_title="GAME00000_01.002.001")
        self.assertEqual(e.module_key("sha256"),
                         "6920654795ca1b34fb1c6f7ca4dd28570fa4012260c4cbea00d527d055a03be6")
        # In xxh3 mode usability stamps move only the catalog key.
        other = entry(device_digest="dev-b")
        self.assertEqual(e.module_key(), entry(scope_title="GAME00000_01.002.001",
                                               device_digest="dev-b").module_key())
        self.assertNotEqual(e.catalog_key(), other.catalog_key())

    def test_variant_changes_module_and_catalog_key(self):
        other = entry(variant="sb=st:1")
        self.assertNotEqual(entry().module_key(), other.module_key())
        self.assertNotEqual(entry().catalog_key(), other.catalog_key())

    def test_pipeline_state_changes_pipeline_key_not_module_key(self):
        other = entry(pipeline="cc=1 c0=R8G8B8A8Srgb m0=f")
        self.assertEqual(entry().module_key(), other.module_key())
        self.assertNotEqual(entry().pipeline_key(), other.pipeline_key())
        self.assertNotEqual(entry().catalog_key(), other.catalog_key())

    def test_guest_back_hash_changes_module_key(self):
        self.assertNotEqual(entry().module_key(),
                            entry(guest_back_hash="00a1ceea7ec0b871").module_key())


class CatalogTests(unittest.TestCase):
    def test_dedupe_and_conflict(self):
        cat = Catalog()
        cat.add(entry())
        cat.add(entry())  # identical: dedupe
        self.assertEqual(len(cat), 1)
        with self.assertRaises(ValueError):
            cat.add(entry(state="verified"))  # same key, different payload

    def test_lookup_and_covered_requires_saved_state(self):
        cat = Catalog()
        cat.add(entry())  # discovered
        self.assertIsNotNone(cat.lookup(entry()))
        self.assertFalse(cat.covered(entry()))
        saved = Catalog()
        saved.add(entry(state="binary_saved"))
        self.assertTrue(saved.covered(entry()))

    def test_invalid_entry_rejected(self):
        with self.assertRaises(ValueError):
            Catalog().add(entry(guest_hash="xyz"))
        with self.assertRaises(ValueError):
            Catalog().add(entry(scope_title=""))

    def test_persistence_roundtrip_and_corruption(self):
        cat = Catalog()
        cat.add(entry())
        cat.add(entry(stage="vs", guest_hash="00a6a9cdd9190000", pipeline=""))
        text = cat.dumps()
        again = Catalog.loads(text)
        self.assertEqual(len(again), 2)
        self.assertIsNotNone(again.lookup(entry()))
        with self.assertRaisesRegex(ValueError, "checksum|count mismatch"):
            Catalog.loads(text.replace("R8G8B8A8Unorm", "X8G8B8A8Unorm"))


class InvalidationTests(unittest.TestCase):
    def test_no_change_no_invalidation(self):
        self.assertEqual(classify_invalidation(entry(), entry()), [])

    def test_device_and_compiler_stamp_invalidate(self):
        self.assertTrue(any("device" in r for r in
                            classify_invalidation(entry(), entry(device_digest="dev-b"))))
        self.assertTrue(any("compiler" in r for r in
                            classify_invalidation(entry(), entry(compiler_stamp="stamp-b"))))

    def test_scope_change_invalidates(self):
        why = classify_invalidation(entry(), entry(scope_title="GAME00000_01.003.000"))
        self.assertTrue(any("scope" in r for r in why))


class ScheduleTests(unittest.TestCase):
    def test_referenced_and_mesh_first_then_rank_then_size(self):
        unref = entry(guest_hash="0000000000000001", referenced_by_pipeline=False, use_rank=0)
        mesh = entry(guest_hash="0000000000000002", stage="ms", referenced_by_pipeline=False,
                     mesh_as_compute=True, use_rank=99)
        big = entry(guest_hash="0000000000000003", use_rank=1, code_words=5000)
        gfx, large = schedule_aot([unref, mesh, big])
        self.assertEqual([e.guest_hash for e in gfx],
                         [big.guest_hash, mesh.guest_hash, unref.guest_hash])
        self.assertEqual(large, [])

    def test_large_compute_goes_to_fifo_not_graphics_queue(self):
        big_cs = entry(stage="cs", guest_hash="0000000000000010",
                       spirv_words=LARGE_SPIRV_WORDS + 1)
        small_cs = entry(stage="cs", guest_hash="0000000000000011", spirv_words=100)
        gfx, large = schedule_aot([entry(), big_cs, small_cs])
        self.assertEqual([e.guest_hash for e in large], ["0000000000000010"])
        self.assertNotIn(big_cs, gfx)
        self.assertIn(small_cs, gfx)  # small compute scheduled after graphics

    def test_word_budget_skips_oversize_but_keeps_smaller(self):
        huge = entry(guest_hash="0000000000000020", use_rank=0, code_words=10_000)
        small = entry(guest_hash="0000000000000021", use_rank=1, code_words=10)
        gfx, _ = schedule_aot([huge, small], max_code_words=100)
        self.assertEqual([e.guest_hash for e in gfx], ["0000000000000021"])


class GateTests(unittest.TestCase):
    def test_six_late_pixel_compiles_fail_gate(self):
        # input38 shape: six late pixel-only graphics compiles on a covered pass
        events = [{"kind": "graphics_compile", "late": True, "pass_id": "pass-a",
                   "foreground": False, "spirv_words": 5000} for _ in range(6)]
        rep = evaluate_gate(set(), events, {"pass-a"})
        self.assertEqual(rep.late_graphics_compiles, 6)
        self.assertFalse(rep.ok)

    def test_clean_covered_pass_passes(self):
        events = [{"kind": "graphics_compile", "late": False, "pass_id": "pass-a"}]
        rep = evaluate_gate(set(), events, {"pass-a"})
        self.assertTrue(rep.ok)

    def test_foreground_large_compute_is_a_violation(self):
        events = [{"kind": "compute_compile", "late": True, "pass_id": "pass-a",
                   "foreground": True, "spirv_words": LARGE_SPIRV_WORDS + 1}]
        rep = evaluate_gate(set(), events, {"pass-a"})
        self.assertEqual(rep.foreground_large_compute, 1)
        self.assertFalse(rep.ok)

    def test_uncovered_pass_is_reported_not_passed(self):
        events = [{"kind": "translate", "late": True, "pass_id": "mystery"}]
        rep = evaluate_gate(set(), events, {"pass-a"})
        self.assertEqual(rep.uncovered_passes, ["mystery"])
        self.assertFalse(rep.ok)


if __name__ == "__main__":
    unittest.main(verbosity=2)
