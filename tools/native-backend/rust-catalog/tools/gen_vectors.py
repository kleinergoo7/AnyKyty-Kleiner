#!/usr/bin/env python3
import hashlib
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(ROOT / "tools" / "native-backend"))

from shader_catalog import (LARGE_SPIRV_WORDS, Catalog, CatalogEntry,
                            classify_invalidation, evaluate_gate, schedule_aot)

BASE = dict(scope_title="GAME00000_01.002.001", stage="ps",
            guest_hash="00400240e33f3b05", variant="sb=-,-,-,-,st:16383",
            pipeline="cc=1 c0=R8G8B8A8Unorm m0=f", float_modes="c0.0.1",
            device_digest="dev-a", compiler_stamp="stamp-a",
            spirv_words=1200, code_words=900, source="manifest",
            referenced_by_pipeline=True, use_rank=3)


def entry(**kw):
    return CatalogEntry(**{**BASE, **kw})


ENTRIES = [
    entry(),
    entry(guest_back_hash="00a1ceea7ec0b871"),
    entry(variant="sb=st:1"),
    entry(pipeline="cc=1 c0=R8G8B8A8Srgb m0=f"),
    entry(stage="vs", guest_hash="00a6a9cdd9190000", pipeline=""),
    entry(stage="cs", guest_hash="0000000000000010",
          spirv_words=LARGE_SPIRV_WORDS + 1, code_words=4000, pipeline=""),
    entry(stage="cs", guest_hash="0000000000000011", spirv_words=100,
          code_words=50, pipeline=""),
    entry(stage="ms", guest_hash="0000000000000002", referenced_by_pipeline=False,
          mesh_as_compute=True, use_rank=99),
    entry(guest_hash="0000000000000009", state="verified",
          binary_ref="compute-v1/0000000000000009.bin", pass_id="pass-a"),
    entry(guest_hash="000000000000000a", plain_pixel=True,
          pre_rasterization_library=True, user_data_count=4,
          push_data_cursor=2, source="capture"),
    entry(guest_hash="000000000000000b", variant="v=\"é\\/\x7f\x01😀\n\t■\"",
          pipeline="pü=\"x\"", float_modes="f■"),
    entry(guest_hash="000000000000000c", device_digest="dev-b",
          compiler_stamp="stamp-b", state="binary_saved",
          source="runtime", pass_id="pass-b"),
]

subset_cat = Catalog()
subset_cat.add(entry())
subset_cat.add(entry(stage="vs", guest_hash="00a6a9cdd9190000", pipeline=""))

sched_entries = [
    entry(guest_hash="0000000000000001", referenced_by_pipeline=False, use_rank=0),
    entry(guest_hash="0000000000000002", stage="ms", referenced_by_pipeline=False,
          mesh_as_compute=True, use_rank=99),
    entry(guest_hash="0000000000000003", use_rank=1, code_words=5000),
    entry(stage="cs", guest_hash="0000000000000010",
          spirv_words=LARGE_SPIRV_WORDS + 1),
    entry(stage="cs", guest_hash="0000000000000011", spirv_words=100),
    entry(),
]
gfx, large = schedule_aot(sched_entries)
budget_gfx, _ = schedule_aot(
    [entry(guest_hash="0000000000000020", use_rank=0, code_words=10_000),
     entry(guest_hash="0000000000000021", use_rank=1, code_words=10)],
    max_code_words=100)


def gate(events, covered):
    rep = evaluate_gate(set(), events, set(covered))
    return {"late_translations": rep.late_translations,
            "late_graphics_compiles": rep.late_graphics_compiles,
            "late_compute_compiles": rep.late_compute_compiles,
            "foreground_large_compute": rep.foreground_large_compute,
            "uncovered_passes": rep.uncovered_passes,
            "ok": rep.ok}


GATES = [
    {"events": [{"kind": "graphics_compile", "late": True, "pass_id": "pass-a",
                 "foreground": False, "spirv_words": 5000} for _ in range(6)],
     "covered": ["pass-a"]},
    {"events": [{"kind": "graphics_compile", "late": False, "pass_id": "pass-a"}],
     "covered": ["pass-a"]},
    {"events": [{"kind": "compute_compile", "late": True, "pass_id": "pass-a",
                 "foreground": True, "spirv_words": LARGE_SPIRV_WORDS + 1}],
     "covered": ["pass-a"]},
    {"events": [{"kind": "translate", "late": True, "pass_id": "mystery"}],
     "covered": ["pass-a"]},
    {"events": [{"kind": "translate", "late": True, "pass_id": "pass-a"},
                {"kind": "compute_compile", "late": True, "pass_id": "pass-a",
                 "foreground": False, "spirv_words": 10},
                {"kind": "mystery_kind", "late": True, "pass_id": "pass-a"}],
     "covered": ["pass-a"]},
]
for case in GATES:
    case["expected"] = gate(case["events"], case["covered"])


def inv(new):
    return classify_invalidation(entry(), new)


INVALIDATION = [
    {"new": {**entry().__dict__}, "expected": inv(entry())},
    {"new": {**entry(device_digest="dev-b").__dict__},
     "expected": inv(entry(device_digest="dev-b"))},
    {"new": {**entry(compiler_stamp="stamp-b").__dict__},
     "expected": inv(entry(compiler_stamp="stamp-b"))},
    {"new": {**entry(scope_title="GAME00000_01.003.000").__dict__},
     "expected": inv(entry(scope_title="GAME00000_01.003.000"))},
    {"new": {**entry(pipeline="cc=1 c0=R8G8B8A8Srgb m0=f").__dict__},
     "expected": inv(entry(pipeline="cc=1 c0=R8G8B8A8Srgb m0=f"))},
    {"new": {**entry(variant="sb=x").__dict__},
     "expected": inv(entry(variant="sb=x"))},
]

vectors = {
    "format": 1,
    "entries": [
        {"entry": {**e.__dict__}, "module_key": e.module_key(),
         "pipeline_key": e.pipeline_key(), "catalog_key": e.catalog_key()}
        for e in ENTRIES
    ],
    "catalog_subset": [
        {**entry().__dict__},
        {**entry(stage="vs", guest_hash="00a6a9cdd9190000", pipeline="").__dict__},
    ],
    "catalog_text": subset_cat.dumps(),
    "catalog_text_sha256": hashlib.sha256(subset_cat.dumps().encode()).hexdigest(),
    "schedule": {
        "input": [{**e.__dict__} for e in sched_entries],
        "graphics_guest_hashes": [e.guest_hash for e in gfx],
        "large_guest_hashes": [e.guest_hash for e in large],
        "budget_input": [
            {**entry(guest_hash="0000000000000020", use_rank=0, code_words=10_000).__dict__},
            {**entry(guest_hash="0000000000000021", use_rank=1, code_words=10).__dict__},
        ],
        "budget_graphics_guest_hashes": [e.guest_hash for e in budget_gfx],
        "budget_max_code_words": 100,
    },
    "gates": GATES,
    "invalidation": INVALIDATION,
}

out = HERE.parent / "tests" / "vectors.json"
out.write_text(json.dumps(vectors, sort_keys=True, indent=1, ensure_ascii=True) + "\n")
print(f"wrote {out} ({len(ENTRIES)} entries)")
