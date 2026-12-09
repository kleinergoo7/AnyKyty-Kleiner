#!/usr/bin/env python3
"""Offline prototype for the RAGE-native AOT shader catalog (workstream E).

Design only + format validation: no Vulkan, no recompiler, no writes to any
normal/seed cache. See docs/dev/experimental/SHADER_CATALOG_DESIGN.md.

Default digest mode is now ``xxh3``: XXH3-64 (unseeded, default secret —
the only form the C++ identities use) over a byte serialization that
mirrors `ManifestModuleIdentity` / `ManifestPipelineIdentity`
(`pipelineManifestFormat.cpp:1191-1240`, `IR::Writer`/`Io` in
`recompiler/ir/Serialize.h`) field-for-field for the fields a catalog
entry carries. The exact byte layout and the catalog adaptations are
documented on `CatalogEntry.module_identity_bytes` /
`pipeline_identity_bytes` and in `rust-catalog/README.md` ("XXH3 digest
parity"). Two honest caveats: (1) a catalog entry's abstract `variant` /
`pipeline` blobs stand in for the C++ `static_state` span /
`GraphicsPipelineKey` struct — there is no catalog field that decodes to
a real `ResourceSpecialization` or `GraphicsPipelineKey`, so parity is
exact at the serialization+XXH3 level for the mapped subset, not a
literal call into the production structs; (2) scope/device/compiler
stamp/float modes have no counterpart in the C++ identities (they are
usability stamps, design §2.3) and enter only the catalog-level
`catalog_key`, never the module/pipeline identities.

The legacy SHA-256 mode (`digest="sha256"`, 64-hex keys over canonical
JSON) is kept for compatibility; `Catalog.loads` infers the mode from
the stored key length (16 = xxh3, 64 = sha256). Do not feed either mode's
keys to `PipelineCache` until production integration calls the C++
identity functions on real manifest records.
"""
from __future__ import annotations

import hashlib
import json
import struct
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


# --- XXH3-64 (seed 0, default secret), ported from the in-tree spec ---
# 3rdparty/xxHash/doc/xxhash_spec.md (v0.8.3). Verified against the
# in-tree XXH3_64bits for every length class in the tests.
_XXH3_SECRET = bytes([
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c, 0xf7, 0x21, 0xad, 0x1c,
    0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb, 0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f,
    0xcb, 0x79, 0xe6, 0x4e, 0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6, 0x81, 0x3a, 0x26, 0x4c,
    0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb, 0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3,
    0x71, 0x64, 0x48, 0x97, 0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7, 0xc7, 0x0b, 0x4f, 0x1d,
    0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31, 0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64,
    0xea, 0xc5, 0xac, 0x83, 0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26, 0x29, 0xd4, 0x68, 0x9e,
    0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc, 0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce,
    0x45, 0xcb, 0x3a, 0x8f, 0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
])
_M64 = (1 << 64) - 1
_P32_1, _P32_2, _P32_3 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
_P64_1, _P64_2 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F
_P64_3, _P64_4, _P64_5 = 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5
_MX1, _MX2 = 0x165667919E3779F9, 0x9FB21C651E98DF25


def _r64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def _r32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _avalanche(x):
    x ^= x >> 37
    x = (x * _MX1) & _M64
    x ^= x >> 32
    return x


def _avalanche64(x):
    x ^= x >> 33
    x = (x * _P64_2) & _M64
    x ^= x >> 29
    x = (x * _P64_3) & _M64
    x ^= x >> 32
    return x


def _fold128(a, b):
    r = a * b
    return ((r & _M64) ^ (r >> 64)) & _M64


def _mix_step(data, off):
    a = _r64(data, 0) ^ _r64(_XXH3_SECRET, off)
    b = _r64(data, 8) ^ _r64(_XXH3_SECRET, off + 8)
    return _fold128(a, b)


def xxh3_64(data: bytes) -> int:
    """XXH3-64, seed 0, default secret (C `XXH3_64bits`)."""
    n = len(data)
    if n <= 16:
        if n > 8:
            low = (_r64(_XXH3_SECRET, 24) ^ _r64(_XXH3_SECRET, 32)) ^ _r64(data, 0)
            high = (_r64(_XXH3_SECRET, 40) ^ _r64(_XXH3_SECRET, 48)) ^ _r64(data, n - 8)
            value = (n + struct.unpack(">Q", struct.pack("<Q", low))[0] + high
                     + _fold128(low, high)) & _M64
            return _avalanche(value)
        if n >= 4:
            combined = _r32(data, n - 4) | (_r32(data, 0) << 32)
            v = (_r64(_XXH3_SECRET, 8) ^ _r64(_XXH3_SECRET, 16)) ^ combined
            v ^= (((v << 49) | (v >> 15)) & _M64) ^ (((v << 24) | (v >> 40)) & _M64)
            v = (v * _MX2) & _M64
            v ^= (v >> 35) + n
            v = (v * _MX2) & _M64
            v ^= v >> 28
            return v
        if n > 0:
            combined = (data[n - 1] | (n << 8) | (data[0] << 16)
                        | (data[n >> 1] << 24))
            v = ((_r32(_XXH3_SECRET, 0) ^ _r32(_XXH3_SECRET, 4)) ^ combined) & _M64
            return _avalanche64(v)
        return _avalanche64(_r64(_XXH3_SECRET, 56) ^ _r64(_XXH3_SECRET, 64))
    if n <= 240:
        acc = (n * _P64_1) & _M64
        if n <= 128:
            rounds = ((n - 1) >> 5) + 1
            for i in range(rounds - 1, -1, -1):
                acc = (acc + _mix_step(data[i * 16:i * 16 + 16], i * 32)
                       + _mix_step(data[n - i * 16 - 16:n - i * 16], i * 32 + 16)) & _M64
        else:
            chunks = n >> 4
            for i in range(8):
                acc = (acc + _mix_step(data[i * 16:i * 16 + 16], i * 16)) & _M64
            acc = _avalanche(acc)
            for i in range(8, chunks):
                acc = (acc + _mix_step(data[i * 16:i * 16 + 16], (i - 8) * 16 + 3)) & _M64
            acc = (acc + _mix_step(data[n - 16:n], 119)) & _M64
        return _avalanche(acc)
    acc = [_P32_3, _P64_1, _P64_2, _P64_3, _P64_4, _P32_2, _P64_5, _P32_1]

    def accumulate(stripe, soff):
        for i in range(8):
            val = _r64(stripe, i * 8) ^ _r64(_XXH3_SECRET, soff + i * 8)
            acc[i ^ 1] = (acc[i ^ 1] + _r64(stripe, i * 8)) & _M64
            acc[i] = (acc[i] + (val & 0xFFFFFFFF) * (val >> 32)) & _M64

    nb_blocks = (n - 1) // 1024
    for block in range(nb_blocks):
        base = block * 1024
        for s in range(16):
            accumulate(data[base + s * 64:base + s * 64 + 64], s * 8)
        for i in range(8):
            acc[i] ^= acc[i] >> 47
            acc[i] ^= _r64(_XXH3_SECRET, 192 - 64 + i * 8)
            acc[i] = (acc[i] * _P32_1) & _M64
    last = nb_blocks * 1024
    for s in range((n - last - 1) // 64):
        accumulate(data[last + s * 64:last + s * 64 + 64], s * 8)
    accumulate(data[n - 64:n], 192 - 71)
    result = (n * _P64_1) & _M64
    for i in range(4):
        a = acc[i * 2] ^ _r64(_XXH3_SECRET, 11 + i * 16)
        b = acc[i * 2 + 1] ^ _r64(_XXH3_SECRET, 11 + i * 16 + 8)
        result = (result + _fold128(a, b)) & _M64
    return _avalanche(result)


def xxh3_hex(data: bytes) -> str:
    return f"{xxh3_64(data):016x}"


def _xxh3_digest(*parts: bytes) -> str:
    buf = bytearray(DOMAIN)
    for p in parts:
        buf += len(p).to_bytes(8, "little")
        buf += p
    return xxh3_hex(bytes(buf))


# ShaderType ordinal (graphics/shader/shader.h); catalog stage -> code.
# "gs" is the GCN local shader (ShaderType::Local).
STAGE_CODES = {"unknown": 0, "vs": 1, "ps": 2, "cs": 3, "ms": 4,
               "gs": 5, "hs": 6, "ts": 7}
# Graphics stage slot for ManifestPipeline.stages presence encoding.
STAGE_SLOTS = {"vs": 0, "hs": 1, "gs": 2, "ps": 3}
NO_STAGE = 0xFFFFFFFF
DIGESTS = {"xxh3", "sha256"}


def _u64_hex(text: str) -> int:
    try:
        return int(text, 16) if text else 0
    except ValueError:
        return 0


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

    # -- XXH3 mode: byte layouts mirroring the C++ identities --
    # ManifestModuleIdentity (pipelineManifestFormat.cpp:1191): Writer IoAll
    #   u8 stage, u64 code_hash, u64 back_hash, u32 user_data_count,
    #   u32 push_data_cursor, ResourceSpecialization (Io: u32 count +
    #   elements per vector — catalog entries carry no specialization, so
    #   three zero counts), [u8 modes iff !=0 — catalog has no runtime_*
    #   flags, assumed encoded in the variant blob, so omitted],
    #   Raw(static_state bytes) — catalog `variant` blob,
    #   [u64 XXH3(function_code) iff linked — no catalog field, omitted].
    #   All integers little-endian (host layout, Writer::Raw of the value).
    def module_identity_bytes(self) -> bytes:
        b = bytearray()
        b.append(STAGE_CODES.get(self.stage, 0))
        b += struct.pack("<Q", _u64_hex(self.guest_hash))
        b += struct.pack("<Q", _u64_hex(self.guest_back_hash) if self.guest_back_hash else 0)
        b += struct.pack("<I", self.user_data_count & 0xFFFFFFFF)
        b += struct.pack("<I", self.push_data_cursor & 0xFFFFFFFF)
        b += struct.pack("<III", 0, 0, 0)  # empty specialization vectors
        b += self.variant.encode()
        return bytes(b)

    # ManifestPipelineIdentity (:1230): IoAll(array<u32,4> stages, bool
    #   plain), Raw(&key with stage_ids zeroed, sizeof(key)) — catalog
    #   `pipeline` blob stands in for the GraphicsPipelineKey bytes
    #   (stage_ids excluded in C++ too, hence zeroed),
    #   [Raw("prlib",5) iff pre_rasterization_library].
    #   Catalog adaptation: stages[] are manifest module indices in C++;
    #   a catalog entry knows only its own stage, encoded as presence:
    #   0 in its graphics slot (vs/hs/gs/ps = 0/1/2/3), NO_STAGE elsewhere.
    def pipeline_identity_bytes(self) -> bytes:
        stages = [NO_STAGE] * 4
        slot = STAGE_SLOTS.get(self.stage)
        if slot is not None:
            stages[slot] = 0
        b = bytearray(struct.pack("<4I", *stages))
        b.append(1 if self.plain_pixel else 0)
        b += self.pipeline.encode()
        if self.pre_rasterization_library:
            b += b"prlib"
        return bytes(b)

    def module_key(self, digest: str = "xxh3") -> str:
        if digest == "xxh3":
            return xxh3_hex(self.module_identity_bytes())
        if digest == "sha256":
            return _digest(_canon({
                "scope": self.scope_title, "stage": self.stage,
                "guest": self.guest_hash, "back": self.guest_back_hash,
                "ud": self.user_data_count, "cursor": self.push_data_cursor,
                "variant": self.variant, "float": self.float_modes,
                "device": self.device_digest, "stamp": self.compiler_stamp,
            }))
        raise ValueError(f"unknown digest {digest!r}")

    def pipeline_key(self, digest: str = "xxh3") -> str:
        if digest == "xxh3":
            return xxh3_hex(self.pipeline_identity_bytes())
        if digest == "sha256":
            mods = [self.module_key("sha256")] if not self.pipeline else []
            return _digest(_canon({
                "scope": self.scope_title, "pipeline": self.pipeline,
                "plain": self.plain_pixel, "prlib": self.pre_rasterization_library,
                "float": self.float_modes, "device": self.device_digest,
                "stamp": self.compiler_stamp, "mods": mods,
            }))
        raise ValueError(f"unknown digest {digest!r}")

    def catalog_key(self, digest: str = "xxh3") -> str:
        """guest hash + variant + pipeline state (plan §3.5).

        xxh3 mode: catalog-level key with no C++ counterpart — folds the
        usability stamps the C++ identities exclude (scope, float modes,
        device digest, compiler stamp) over the two identity keys, so a
        stamp change changes catalog_key but not module/pipeline keys.
        sha256 mode: legacy canonical-JSON digest (see module_key).
        """
        if digest == "xxh3":
            return _xxh3_digest(
                self.scope_title.encode(), self.float_modes.encode(),
                self.device_digest.encode(), self.compiler_stamp.encode(),
                self.module_key("xxh3").encode(),
                self.pipeline_key("xxh3").encode(), self.stage.encode())
        if digest == "sha256":
            return _digest(_canon({"m": self.module_key("sha256"),
                                    "p": self.pipeline_key("sha256"),
                                    "stage": self.stage}))
        raise ValueError(f"unknown digest {digest!r}")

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
    if old.float_modes != new.float_modes:
        why.append("float: float-mode change")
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
    def __init__(self, digest: str = "xxh3"):
        if digest not in DIGESTS:
            raise ValueError(f"unknown digest {digest!r}")
        self.digest = digest
        self._by_key: dict[str, CatalogEntry] = {}

    def add(self, entry: CatalogEntry) -> str:
        """Insert; identical key+payload dedupes, same key different payload conflicts."""
        errs = entry.validate()
        if errs:
            raise ValueError("; ".join(errs))
        key = entry.catalog_key(self.digest)
        prev = self._by_key.get(key)
        if prev is not None and prev != entry:
            raise ValueError(f"catalog conflict for key {key[:12]}: payload differs")
        self._by_key[key] = entry
        return key

    def __len__(self):
        return len(self._by_key)

    def lookup(self, entry: CatalogEntry):
        return self._by_key.get(entry.catalog_key(self.digest))

    def covered(self, entry: CatalogEntry) -> bool:
        hit = self.lookup(entry)
        return hit is not None and hit.state in {"compiled", "binary_saved", "verified"}

    # -- persistence: JSONL with a checksum header line (prototype format) --
    def dumps(self) -> str:
        rows = [self._by_key[k] for k in sorted(self._by_key)]
        body = "".join(_canon({**e.__dict__,
                               "catalog_key": e.catalog_key(self.digest)}).decode() + "\n"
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
        # Digest mode is inferred from the stored key length (the header
        # stays format/count/body-sha256 for both modes).
        digest = "xxh3"
        if len(lines) > 1:
            first = json.loads(lines[1]).get("catalog_key", "")
            if len(first) == 64:
                digest = "sha256"
            elif len(first) != 16:
                raise ValueError("catalog key mismatch (field tampering)")
        cat = cls(digest)
        for line in lines[1:]:
            row = json.loads(line)
            key = row.pop("catalog_key")
            entry = CatalogEntry(**row)
            if entry.catalog_key(digest) != key:
                raise ValueError("catalog key mismatch (field tampering)")
            cat.add(entry)
        return cat
