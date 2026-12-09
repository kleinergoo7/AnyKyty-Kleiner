# ResourceBroker integration — production adapter wiring (Workstream L3)

Status: adapter layer implemented and compile-verified; **not yet called
from any production path**. The broker core
(`core/kyty/graphics/native_backend/resourceBroker/`) and this adapter
(`core/kyty/graphics/native_backend/adapter/`) are picked up by the existing
`kyty_gpu` glob (`file(GLOB_RECURSE ... "graphics/*.cpp")` in
`core/kyty/CMakeLists.txt:285`, `CONFIGURE_DEPENDS`), so **no CMake edit
was needed** — verified against the noble build tree, which already
contains `graphics/native_backend/{resourceBroker,tests}/*.o` objects from
that glob. No `MemoryTracker`/`GuestMirror`/VMA/renderer file was
modified; the adapter uses their public headers only.

## What's wired

| Piece | File | Over real API |
|---|---|---|
| Backing store | `adapter/memoryTrackerBacking.{h,cpp}` `MemoryTrackerBackingStore` | `IResourceBackingStore` over range tokens (below) |
| Dirty queries | `MemoryTrackerDirtyQuery` (ANYPS5_KYTY only) | `MemoryTracker::IsRegionCpuModified` / `IsRegionGpuModified` / `MayBeGpuModified` (`graphics/host_gpu/memoryTracker.h:31-46`) |
| Mirror residency | `GuestMirrorResidencyQuery` (ANYPS5_KYTY only) | `GuestMirror::Holds` / `Ready` (`guestMirror.h:273,278`), public const |
| Timeline | `adapter/timelineSync.{h,cpp}` `BrokerTimelineSync` + `ITimeline` | broker `SyncPoint.timeline_value` used verbatim as the timeline value |
| Timeline (real) | `VulkanTimelineSemaphore` (ANYPS5_KYTY only) | `VkTimelineSemaphore` created/destroyed like `MasterSemaphore` (`renderer/masterSemaphore.cpp:277-297`); `vkGetSemaphoreCounterValue` / `vkSignalSemaphore` / `vkWaitSemaphores` |
| Timeline (test) | `FakeTimeline` | GPU-free; `Signal`/`AdvanceTo` mark values complete |

Real-API classes are guarded by `#if defined(ANYPS5_KYTY)`, which the
`kyty_gpu` target defines PUBLIC (`core/kyty/CMakeLists.txt:348`). In the
standalone test build the macro is absent, so the adapter logic runs over
fakes and no Vulkan/MemoryTracker headers are needed. This mirrors the
existing `MasterSemaphore.h` guard pattern.

### backing_id = guest-range token (honest mapping)

The tracker is range-keyed, the broker is per-resource-keyed. The adapter
bridges them explicitly: `RegisterGuestRange({vaddr, size, ...})` mints a
monotonic, **never-reused** `backing_id` token per registered range
(re-registering a live range returns its existing token). The token is
not the vaddr. Existence/descriptor come from the registration record;
dirty state and `GuestMirror` residency are queried live on every broker
`Lookup`/`Acquire`/`ValidateTemplate`. Residency derivation:
`Holds && Ready` on the mirror ⇒ `ResidencyTier::GuestMirror`; otherwise
the registration descriptor's tier stands. `HostSpill` is **not** derived
anywhere here (see stub list) — a caller whose allocation came from the
VMA spill allocator passes it as the descriptor hint.

Invalid ranges never reach `MemoryTracker` (it `EXIT`s on them): empty
ranges report not-modified; out-of-guest-space ranges report
cpu=false, gpu=true (conservative, matching `MayBeGpuModified`).

## What's stubbed / not done

- **No production caller.** Nothing constructs `MemoryTrackerBackingStore`
  or `BrokerTimelineSync` yet; wiring them into `GraphicContext`/cache
  destroy paths is renderer-owner work. Until then the broker overlay is
  inert (existing objects prove it links into `kyty_gpu` unchanged).
- **VMA tier (`HostSpill` vs `DeviceLocal`)** is hint-only. Deriving it
  live needs the allocation's allocator identity, which neither the
  tracker nor the mirror exposes per guest range.
- **Per-resource descriptor enrichment** (kind/size/format beyond what the
  registrant supplies) is not sourced from the buffer/image caches; the
  registration descriptor is the descriptor. Sourcing it from cache
  entries is the integrator follow-up already listed in
  `native_backend/tests/README.md`.
- **`VulkanTimelineSemaphore::Signal`** is the host signal
  (`vkSignalSemaphore`). It is only truthful after sender completion is
  host-known. Submit-time signalling must use `Handle()` +
  `VkTimelineSemaphoreSubmitInfo` on the sender's submission (sequence B
  below) — that code path does not exist yet because no pass submits
  through the broker.
- **No device-loss / creation-failure policy**: creation failure leaves
  `valid()==false` and all ops fail cleanly (deliberately no `EXIT` in
  the adapter). `MasterSemaphore`'s breadcrumb reporting is not reused.

## Ownership-transfer call sequences (fallback handoff)

Actors: **owner path** = whoever registered the range (cache/renderer
destroy path), **sender** = current token holder (Native or Fallback),
**receiver** = the other backend. The broker never waits on the GPU and
never submits; the timeline wait below is the receiver's gate and must
happen before `AcceptHandoff` — the broker checks point *identity*, not
completion.

### A. Registration / attach (once per resource, by the owner path)

```cpp
MemoryTrackerDirtyQuery dirty(tracker);          // production only
GuestMirrorResidencyQuery mirror(buffer_cache.GetGuestMirror()); // may be null
MemoryTrackerBackingStore backing(&dirty, &mirror);
VulkanTimelineSemaphore timeline(device);
BrokerTimelineSync sync(broker, timeline);

uint64_t backing_id = backing.RegisterGuestRange({vaddr, size, kind, tier_hint, name, format});
auto handle = broker.AttachResource(backing_id); // fails UnknownResource if unregistered
```

### B. Native → Fallback handoff, submit-time signal (intended production form)

```cpp
auto sender = broker.Acquire(pass, handle, BackendOwner::Native);   // after DeclareUsage
SyncPoint point = sync.MintPoint();                                  // broker clock only
// ... submit Native work with VkTimelineSemaphoreSubmitInfo signalling
//     timeline.Handle() at point.timeline_value (caller keeps the value storage alive) ...
auto handoff = broker.Handoff(sender.value, BackendOwner::Fallback, point);
// resource is unacquirable while handoff is pending
bool done = sync.WaitFor(point, timeout_ns);                         // receiver gate
if (done) {
    auto receiver = broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, point);
    // ... Fallback pass runs under receiver token ...
    broker.Release(receiver.value);
} else {
    auto back = broker.CancelHandoff(handoff.value);                 // sender re-issued
}
```

### C. Host-known completion (host-signal form, e.g. after a device wait)

Same as B, but replace the `VkTimelineSemaphoreSubmitInfo` step with
`sync.SignalPoint(point)` **after** the sender's completion is already
host-known (device idle, fence waited, or CPU work done). `SignalPoint`
on a `FakeTimeline` is exactly this form, which is how the tests drive it.

### D. Destruction (owner path, before freeing the backing range)

```cpp
broker.InvalidateBackingResource(backing_id);  // forced: drops tokens/handoff, bumps generation
backing.UnregisterGuestRange(backing_id);      // existence ends; token never reused
```

Skipping the first call is detected defensively at next `Acquire`
(`UnknownResource` + overlay invalidated), but templates holding the old
generation must be rebuilt either way (`StaleGeneration`).

## Tests & build verification (honest status)

- Standalone (host, GPU-free): `cmake -S core/kyty/graphics/native_backend/tests`
  builds two binaries. `native_backend_resource_broker` (pre-existing, 116
  checks) and `native_backend_adapter` (new `tests/adapterTest.cpp`, 37
  checks: token mapping, live dirty/residency forwarding, unregister /
  token non-reuse, fake-timeline handoff gate, foreign-point rejection).
  Both pass.
- Production-path compile check (**single-TU**, not a full
  `kyty_gpu_bundle` build): in the noble environment
  (`$HOME/arch-work/noble-run.sh`, clang++-20, Ubuntu 24.04 rootfs)
  under `flock`, both adapter TUs compile clean with kyty flags
  (`-std=c++20 -fno-rtti -fno-exceptions -march=x86-64-v3
  -ftls-model=global-dynamic -fvisibility=hidden -DANYPS5_KYTY=1
  -DIMGUI_IMPL_VULKAN_NO_PROTOTYPES`, kyty/Vulkan-Headers/VMA/fmt/imgui/
  tracy include dirs, generated headers from the noble build tree).
  `memoryTrackerBacking.cpp` is also clean under `-Wthread-safety`.
  `tests/adapterTest.cpp` compiled in this mode is an empty TU (768-byte
  object), confirming the test `main()` stays out of `kyty_gpu`.
- **Not run:** a full `kyty_gpu_bundle` build or any GPU execution of the
  Vulkan timeline path. The noble build tree is shared with other
  sessions; reconfiguring/rebuilding it for this check was judged out of
  scope given the clean single-TU compiles and the pre-existing glob
  evidence. First real build will happen on the next normal configure.
