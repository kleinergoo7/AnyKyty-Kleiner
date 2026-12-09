# Workstream F — ResourceBroker facade (Phase 0.5) test notes

## What changed per upstream conflict C1

`docs/dev/experimental/UPSTREAM_SYNTHESIS.md` §5/C1: §3.3's `ResourceBroker`
must be a **facade over the existing MemoryTracker / guestMirror / VMA
infrastructure, not a second parallel resource registry** (one owner per
resource domain). The first draft registered resources in broker-owned slots;
it was revised before any test ran:

- **Removed:** broker-owned resource registration/lifetime/description.
  There is no `RegisterResource(desc)` and the broker stores no descriptor,
  dirty-bit, residency or lifetime state of its own.
- **Now:** `IResourceBackingStore` (in `resourceBroker.h`/`resourceTypes.h`)
  is injected at construction. Existence, descriptor, residency tier and
  guest dirty state (`IsGuestRangeCpuModified/GpuModified`) are **queried
  live** on every `Lookup`/`Acquire`/`ValidateTemplate`. The broker keeps
  only an overlay keyed by the backing store's opaque `backing_id`:
  generation counter, owner/refcount, tokens, per-pass usage, handoffs.
- **Backing lifecycle:** `AttachResource(backing_id)` begins oversight of an
  existing resource; `DetachResource(handle)` ends oversight (backing
  resource untouched); `InvalidateBackingResource(backing_id)` is the
  backing destroy path's notification — forced, bumps generation, drops
  tokens/handoffs/usages. Vanishing without notification is also detected
  defensively at `Acquire` time.
- **Tokens/templates/validation API unchanged:** ownership tokens
  (Native/Fallback/SharedRead), explicit handoff tokens requiring a
  `SyncPoint` signalled after the sender token was issued (receiver must
  present the identical point), per-pass usage declarations with derived
  barriers, and exact §3.4 template validation are all as originally scoped.

## Backing-store relationship (real adapter mapping, integrator follow-up)

No existing file was modified and no real adapter is implemented yet; the
seam is `IResourceBackingStore`. The future adapter (stream F integration or
the renderer owner) maps onto existing single-owner state:

| Broker query | Existing owner |
|---|---|
| existence / kind / size / format | renderer buffer/image cache entries |
| residency `DeviceLocal` vs `HostSpill` | `GraphicContext` VMA primary vs spill allocator (`vma.cpp`) |
| residency `GuestMirror` + guest range | buffer cache `GuestMirror` |
| `IsGuestRangeCpuModified` | `MemoryTracker::IsRegionCpuModified(vaddr, size)` (`memoryTracker.h:31`) |
| `IsGuestRangeGpuModified` | `MemoryTracker::IsRegionGpuModified` / `MayBeGpuModified` |
| destroy notification | cache/tracker destroy path → `InvalidateBackingResource()` |

Backing queries must not call back into the broker (locking contract).

## Semantics pinned by the tests

- Double ownership: second exclusive acquire (any owner, incl. same owner),
  exclusive over SharedRead, and SharedRead+Write are all rejected.
  Multiple concurrent SharedRead tokens are allowed.
- Handoff requires a sync token: missing → `SyncPointRequired`, foreign →
  `SyncPointForeign`, signalled before acquire → `SyncPointStale`, wrong
  point at accept → `SyncPointMismatch`. Sender token is consumed; the
  resource is unacquirable while pending; accept is single-use; cancel
  re-issues to the sender. SharedRead tokens cannot be handed off.
- Generation invalidation on release: `DetachResource` and
  `InvalidateBackingResource` both bump the generation; old handles fail
  `Lookup`/`Acquire` with `StaleGeneration`, dropped tokens fail with
  `TokenNotActive`, and templates expecting the old generation report
  `StaleGeneration` — including after the same backing_id is re-attached.
- Template validation: every `TemplateKey` field (pass signature, pipeline
  state, binding schema, descriptor layout, barrier pattern, queue family,
  feature set tag+version, device, driver) and every binding (count,
  missing/unknown/duplicate, handle, generation, offset, format, view,
  access, required owner) yields an exact `MismatchReason`;
  `DescribeMismatch` renders `binding 'tex' (index 0): FormatMismatch
  expected='...' actual='...'`.

## Build & run (host, no GPU)

Standalone CMake target (added cleanly, not wired into the parent build):

```sh
cmake -S core/kyty/graphics/native_backend/tests -B /tmp/rage-broker-test
cmake --build /tmp/rage-broker-test
ctest --test-dir /tmp/rage-broker-test -V
```

Equivalent direct compile (gcc or clang++):

```sh
g++ -std=c++20 -Wall -Wextra -I core/kyty \
  -DNATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN=1 \
  core/kyty/graphics/native_backend/tests/resourceBrokerTest.cpp \
  core/kyty/graphics/native_backend/resourceBroker/resourceBroker.cpp \
  core/kyty/graphics/native_backend/resourceBroker/commandTemplate.cpp \
  -o /tmp/rage_broker_test && /tmp/rage_broker_test
```

## Integration notes / honest limits

- `core/kyty/CMakeLists.txt` globs `graphics/**/*.cpp` into `kyty_gpu`, so
  `resourceBroker.cpp`/`commandTemplate.cpp` join that library on the next
  configure with no CMake edit. They are written for its flags
  (C++20, `-fno-exceptions`, `-fno-rtti`, Clang) and that was verified by
  compiling the TUs with those flags; a full `kyty_gpu` build was **not**
  run by Workstream F (heavyweight; left to the integrator's normal build).
- The test TU is guarded by `NATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN` so the
  same glob does not put a `main()` into `kyty_gpu`.
- Not yet done (by design, Phase 0.5 gate is ownership/sync invariants
  only): the real `MemoryTracker`/cache/VMA adapter, mapping `SyncPoint`
  onto a `VkTimelineSemaphore`, template persistence, and C8 validation
  (second-Vulkan-app coexistence, budget-shrink injection) from the
  upstream synthesis.
