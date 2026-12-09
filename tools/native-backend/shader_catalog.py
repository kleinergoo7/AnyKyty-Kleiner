#!/usr/bin/env python3
"""Offline prototype for the RAGE-native AOT shader catalog (workstream E).

Design only + format validation: no Vulkan, no recompiler, no writes to any
normal/seed cache. See docs/dev/experimental/SHADER_CATALOG_DESIGN.md.

The production key must reuse the C++ identities
(ManifestModuleIdentity / GraphicsPipelineKeyHash in
core/kyty/graphics/host_gpu/renderer/pipeline/). This prototype hashes a
canonical JSON form with SHA-256 so the *shape* (which fields participate,
dedupe, scheduling, invalidation, gate accounting) can be tested offline
without an xxhash dependency. Digests here are NOT wire-compatible with the
C++ store; do not feed them to PipelineCache.
"""
from __future__ import annotations

import hashlib
import json
from dataclasses import dataclass, field

FORMAT_VERSION = 1
DOMAIN = b"kyty-native-backend-shader-catalog-v1\x00"
# Mirrors LargeSpirvWords in pipelineManifest.cpp (24f47fa475).
LARGE_SPIRV_WORDS = 50_000

SOURCES = {"capture", "manifest", "pass", "seed", "runtime", "inventory"}
STAGES = {"vs", "hs", "gs", "ps", "cs", "ms", "ts", "unknown"}
STATES = {"discovered", "queued", "translated", "compiled",
          "binary_saved", "verified", "failed", "stale"}


def _canon(obj) -> bytes:
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode()


def _digest(*parts: bytes) -> str:
    h = hashlib.sha256()
    h.update(DOMAIN)
    for p in parts:
        h.update(len(p).to_bytes(8, "little"))
        h.update(p)
    return h.hexdigest()


@dataclass(frozen=True)
class CatalogEntry:
    """One discovered (module | pipeline | compute) AOT unit.

    guest_hash   : ProgramHash() equivalent (code_hash, or hash(code,back)).
    variant      : static_state + specialization + key switches + linked
                   function_code digest (ManifestModuleIdentity inputs).
    pipeline     : GraphicsPipelineKey minus stage_ids, plus plain_pixel /
                   float modes / library flag (ManifestPipelineIdentity).
                   Empty for a bare module entry.
    device_digest: digest of vendor/device/driver/pipelineCacheUUID and
                   feature flags; opaque here, never a raw device dump.
    compiler_stamp: recompiler/profile/subgroup/wave/RT-mode stamp digest.
    """
    scope_title: str            # title id + APP_VER stem, e.g. GAME00000_01.002.001
    stage: str
    guest_hash: str             # 16 hex chars
    variant: str = ""           # canonical variant blob (already a digest or JSON)
    pipeline: str = ""          # canonical pipeline-state blob; "" => module-only
    guest_back_hash: str = ""
    user_data_count: int = 0
    push_data_cursor: int = 0
    float_modes: str = ""
    plain_pixel: bool = False
    pre_rasterization_library: bool = False
    device_digest: str = ""
    compiler_stamp: str = ""
    spirv_words: int = 0
    code_words: int = 0
    source: str = "manifest"
    pass_id: str = ""           # native/AGC pass signature when known (stream B/C)
    referenced_by_pipeline: bool = False
    mesh_as_compute: bool = False
    use_rank: int = 2**32 - 1   # .use order; UINT32_MAX = unranked
    binary_ref: str = ""        # relative ref + checksum owned by normal cache/seed
    state: str = "discovered"

    def module_key(self) -> str:
        return _digest(_canon({
            "scope": self.scope_title, "stage": self.stage,
            "guest": self.guest_hash, "back": self.guest_back_hash,
            "ud": self.user_data_count, "cursor": self.push_data_cursor,
            "variant": self.variant, "float": self.float_modes,
            "device": self.device_digest, "stamp": self.compiler_stamp,
        }))

    def pipeline_key(self) -> str:
        mods = [self.module_key()] if not self.pipeline else []
        return _digest(_canon({
            "scope": self.scope_title, "pipeline": self.pipeline,
            "plain": self.plain_pixel, "prlib": self.pre_rasterization_library,
            "float": self.float_modes, "device": self.device_digest,
            "stamp": self.compiler_stamp, "mods": mods,
        }))

    def catalog_key(self) -> str:
        """guest hash + variant + pipeline state (plan §3.5)."""
        return _digest(_canon({"m": self.module_key(), "p": self.pipeline_key(),
                                "stage": self.stage}))

    def is_large_compute(self) -> bool:
        return self.stage == "cs" and self.spirv_words > LARGE_SPIRV_WORDS

    def validate(self) -> list[str]:
        errs = []
        if not self.scope_title:
            errs.append("scope_title empty (seed must be title/APP_VER scoped)")
        if self.stage not in STAGES:
            errs.append(f"unknown stage {self.stage!r}")
        if len(self.guest_hash) != 16 or any(c not in "0123456789abcdef" for c in self.guest_hash):
            errs.append("guest_hash must be 16 lowercase hex chars")
        if self.source not in SOURCES:
            errs.append(f"unknown source {self.source!r}")
        if self.state not in STATES:
            errs.append(f"unknown state {self.state!r}")
        if self.spirv_words < 0 or self.code_words < 0:
            errs.append("negative word count")
        return errs


def classify_invalidation(old: CatalogEntry, new: CatalogEntry) -> list[str]:
    """Reasons a previously saved binary/catalog row must not be reused."""
    why = []
    if old.scope_title != new.scope_title:
        why.append("scope: title/APP_VER mismatch")
    if old.device_digest != new.device_digest:
        why.append("device: vendor/device/driver/feature change")
    if old.compiler_stamp != new.compiler_stamp:
        why.append("compiler: recompiler/profile/subgroup stamp change")
    if old.module_key() != new.module_key():
        why.append("module: guest/variant identity change")
    if old.pipeline and new.pipeline and old.pipeline_key() != new.pipeline_key():
        why.append("pipeline: pipeline-state change")
    return why


def schedule_aot(entries, *, max_modules=2048, max_code_words=0):
    """AOT order mirroring SelectLateModules (b3e5de348e) + the large-compute
    FIFO split (24f47fa475). Returns (graphics_queue, large_compute_fifo).

    Graphics: pipeline-referenced first, then mesh-as-compute, then .use rank,
    then smaller code. Large compute (>50k SPIR-V words) never joins the
    graphics queue; it goes to its own FIFO in discovery order. Small compute
    is scheduled after graphics (its binary normally restores from cache).
    """
    valid = [e for e in entries if not e.validate()]
    large = [e for e in valid if e.is_large_compute()]
    large_ids = {id(e) for e in large}
    rest = [e for e in valid if id(e) not in large_ids]
    rest.sort(key=lambda e: (not e.referenced_by_pipeline, not e.mesh_as_compute,
                             e.use_rank, e.code_words, e.catalog_key()))
    graphics, words = [], 0
    for e in rest:
        if e.stage == "cs":
            continue  # small compute handled by binary restore, not graphics prep
        if len(graphics) >= max_modules:
            break
        if max_code_words and e.code_words and words + e.code_words > max_code_words:
            continue
        graphics.append(e)
        words += e.code_words
    small_compute = [e for e in rest if e.stage == "cs"]
    return graphics + small_compute, large


@dataclass
class GateReport:
    late_translations: int = 0
    late_graphics_compiles: int = 0
    late_compute_compiles: int = 0
    foreground_large_compute: int = 0
    uncovered_passes: list = field(default_factory=list)
    ok: bool = False


def evaluate_gate(catalog_keys: set[str], events: list[dict],
                  covered_passes: set[str]) -> GateReport:
    """Zero-late gate for covered passes (plan §3.5 / Phase 5).

    events: dicts with kind in {translate, graphics_compile, compute_compile},
    catalog_key, pass_id, foreground (bool), spirv_words.
    A late compile counts only when it happens after the pass first runs;
    callers tag events with late=True. Uncovered passes are reported, not
    silently passed.
    """
    rep = GateReport()
    seen_passes = set()
    for ev in events:
        seen_passes.add(ev.get("pass_id", ""))
        if not ev.get("late"):
            continue
        if ev.get("pass_id", "") not in covered_passes:
            rep.uncovered_passes.append(ev.get("pass_id", ""))
            continue
        if ev.get("kind") == "translate":
            rep.late_translations += 1
        elif ev.get("kind") == "graphics_compile":
            rep.late_graphics_compiles += 1
        elif ev.get("kind") == "compute_compile":
            rep.late_compute_compiles += 1
            if ev.get("foreground") and ev.get("spirv_words", 0) > LARGE_SPIRV_WORDS:
                rep.foreground_large_compute += 1
    rep.uncovered_passes = sorted(set(rep.uncovered_passes))
    rep.ok = (rep.late_translations == 0 and rep.late_graphics_compiles == 0
              and rep.late_compute_compiles == 0 and rep.foreground_large_compute == 0
              and not rep.uncovered_passes)
    return rep


class Catalog:
    def __init__(self):
        self._by_key: dict[str, CatalogEntry] = {}

    def add(self, entry: CatalogEntry) -> str:
        """Insert; identical key+payload dedupes, same key different payload conflicts."""
        errs = entry.validate()
        if errs:
            raise ValueError("; ".join(errs))
        key = entry.catalog_key()
        prev = self._by_key.get(key)
        if prev is not None and prev != entry:
            raise ValueError(f"catalog conflict for key {key[:12]}: payload differs")
        self._by_key[key] = entry
        return key

    def __len__(self):
        return len(self._by_key)

    def lookup(self, entry: CatalogEntry):
        return self._by_key.get(entry.catalog_key())

    def covered(self, entry: CatalogEntry) -> bool:
        hit = self.lookup(entry)
        return hit is not None and hit.state in {"compiled", "binary_saved", "verified"}

    # -- persistence: JSONL with a checksum header line (prototype format) --
    def dumps(self) -> str:
        rows = [self._by_key[k] for k in sorted(self._by_key)]
        body = "".join(_canon({**e.__dict__, "catalog_key": e.catalog_key()}).decode() + "\n"
                       for e in rows)
        head = _canon({"format": FORMAT_VERSION, "count": len(rows),
                       "sha256": hashlib.sha256(body.encode()).hexdigest()}).decode()
        return head + "\n" + body

    @classmethod
    def loads(cls, text: str) -> "Catalog":
        lines = text.splitlines()
        if not lines:
            raise ValueError("empty catalog")
        head = json.loads(lines[0])
        if head.get("format") != FORMAT_VERSION:
            raise ValueError(f"unsupported catalog format {head.get('format')!r}")
        body = "".join(l + "\n" for l in lines[1:])
        if hashlib.sha256(body.encode()).hexdigest() != head.get("sha256"):
            raise ValueError("catalog checksum mismatch (corrupt or truncated)")
        if head.get("count") != len(lines) - 1:
            raise ValueError("catalog count mismatch")
        cat = cls()
        for line in lines[1:]:
            row = json.loads(line)
            key = row.pop("catalog_key")
            entry = CatalogEntry(**row)
            if entry.catalog_key() != key:
                raise ValueError("catalog key mismatch (field tampering)")
            cat.add(entry)
        return cat
