# Eviction audit — non-budget-skip corruption sources (Class R, second source)

**Status:** read-only code audit + design only. No renderer code changed, no GPU run, no build.
**Repo/branch:** `/home/reng/arch-work/AnyKyty-Kleiner`, `experimental/engine-native-backend` @ `a7d37113df` (+ uncommitted `renderCompute.cpp` suspect gates are in-tree at the lines cited).
**Inputs:** `CLASS_R_DEEPDIVE.md`, `CLASS_H_CRASH.md` §9, `STATUS.md` tail (seed-base-9 validation `input-0x70726f6741`: zero budget exhaustions, `exhausted=0`, 26 skipped ops, one ring timeout; local VRAM 7.36/8.23 GB).
**Wedging consumers (op-ts, later runs):** `fb3ca6c727da6121` dispatch-indirect-threads (sentinel-walk + buffer-count loops over input buffers; gate comment `renderCompute.cpp:1478-1481`) and `817d9d2f8e73938d` direct 1×1×1 (prefix-sum over buffer-loaded count at offset 108; gate comment `renderCompute.cpp:1058-1061`).

**Question:** with zero budget skips, how can consumer B observe stale/zero/garbage bytes for a range producer A wrote earlier in the same tick/flip, with no producer skip? Every path below needs **no skip and no eviction failure of the scheduler** — they are coherence/bookkeeping holes in the mirror+tracker layer, amplified by VRAM pressure (local usage > target ⇒ eviction and bind-starvation paths become hot).

## 0. Measured pressure state (6741, seed-9, zero-skip)

From `gameplay/input-0x70726f6741/game.log` (`[kyty-mem]` minute lines + `[kyty-mirror]` 10 s summaries, parsed):

- `local_usage` peaks **7,359,827,968** vs `local_target` **7,152,934,912**, `local_budget` 8,226,676,736; `mirror_bound` 6,712,655,872. `MirrorEviction::Over` (`mirrorEviction.h:56-59`, `usage + Margin(256 MiB) > target`) is therefore permanently non-zero in the wedge window — by ~460 MiB.
- Age evictions **did run**: 4,962 blocks (64 KiB) unbound in 11 eviction passes across 15 summaries; **0** `mirror block evicted by age reached again` HackNotice lines, **0** unbound reads, **0** starvations, **0** spoiled blocks, **0** `gave back` lines in 6741. (6745: 1 refault line, 6,066 blocks/16 passes; 6744: 24 unbound reads + 1 give-back line. So the refault notice is real but rare/absent in the zero-skip run — absence in 6741 weakens "age-evicted block re-faulted" as *the* 6741 mechanism, not as a class.)
- 53 window moves, all `(no GPU use yet)` for range `0xb000000000+0x617000001` — unbound-window repacking, not producer data (§3, P6).

So in 6741 eviction was active but the classic refault signature never fired. The remaining paths are quieter: they produce no log at all.

## 1. Lifecycle trace (producer A → consumer B, same tick)

1. **Bind (record time).** A and B bind SSBOs via `NativeStorageBuffer` (`descriptors.cpp:483` → `BufferCache::ObtainRange`/`ObtainReach`/`ObtainRangeWithProvenWrites`). `ObtainSynchronizedRange` (`bufferCache.cpp:2980-3039`): read path syncs CPU-dirty pages CPU→GPU (`SynchronizeRange(false)`, `:2638-2665`); written path marks `m_gpu_modified_ranges` (full range, `:3015`), then `SynchronizeRange(true)` (:3033) which uploads CPU-dirty pages via `UploadWritten` (`memoryTracker.h:699-727`). Small reads (≤16 KiB) can take the stream-buffer fast path instead (:2982-3006, §3 P5).
2. **Upload.** `ForEachUploadRange` (`memoryTracker.h:468-508`) iterates **tracker-page granularity** (4 KiB `TRACKER_PAGE_SIZE`; `RegionManager::ForEachModifiedRange`, `regionManager.h:442-466`); copies are recorded into the current command buffer at bind time (`UploadCopies`, `bufferCache.cpp:2748-2824`, reads guest backing synchronously at record time, `:2816`). Record order = execution order on the queue.
3. **GPU execution.** A executes on the graphics queue against the sparse mirror `VkBuffer` at the flat offset (`GuestMirror::Offset`). Writes land in the physical 32 MiB chunk slot (`GuestMirror::Bind`, `guestMirror.cpp:1699-1711` — **no fill/clear on bind**).
4. **Write bookkeeping (record time, not execution time).** A's bind already marked the range GPU-modified *before* A ran. Sub-page truth is lost: `MarkGpuDirtyUnlessCpuDirty` (`regionManager.h:573-593`) marks tracker GPU-dirty only for pages **not** CPU-dirty (`mask(~m_cpu_dirty)`, :579) — a CPU-dirty page A writes is *not* tracker-GPU-dirty, although `gpu_written`/`gpu_noted` are set (:577-578) and `m_gpu_modified_ranges` (BufferCache-level) covers the full range. `NoteGpuWrites` (`bufferCache.cpp:4983-5023`, used by the indirect-write-tables path `indirectWriteTables.cpp:184`) further restricts marking to **resident** subranges only (:5011-5022).
5. **Consumer bind.** B's `ObtainRange` repeats step 1. Any page still (or again) CPU-dirty is re-uploaded from guest backing **after** A's recorded dispatch in the same stream — overwriting A's bytes in shared pages. This needs no eviction (§3, P1).
6. **Eviction (any time).** GC per flip (`RenderContext::RunGarbageCollector` → `BufferCache::RunGarbageCollector`, `bufferCache.cpp:4730-4739`: `Age`+`Fold`, then `EvictOldBlocks`) and pacing during pipeline waits (`EaseMemoryWhileWaiting` → `PaceGuestMirror`, `pipelineCache.cpp:4993-5014`, throttled 500 ms, GPU thread only). `EvictOldBlocks` (`bufferCache.cpp:4868-4900`) → `PickVictims` (`guestMirror.cpp:1113-1190`, via `MirrorEviction::Picker::Pick`, `mirrorEviction.h:234-265`) → `EvictBlocks(runs, age=true)` (:4926-4941): download GPU-modified (`DownloadMemory<true>`, result **discarded**, :4933), `Wait(CurrentTick)` + `WaitPriorityOperations` (:4936-4938), then `ForgetBlocks` (:4943-4969): unmark GPU-modified, **mark whole range CPU-modified** (:4950), clear residency, bump registration epoch, `GuestMirror::Release` (async sparse unbind on binder thread, `guestMirror.cpp:1208-1244`).
7. **Re-bind.** Next `ObtainRange` → `RequestRange` (`bufferCache.cpp:2490-2575`): retire/release window pins (:2504-2508), `MapWindows` (may reclaim/move/drop windows, `guestMirror.cpp:827-993`), `Use` (:2539), fresh blocks via `NoteRange`+`SetResident(true)` (:2544, :2570) — `SetResident` marks newly-resident blocks CPU-modified via `NotePromotion` (:2591-2596 → :2398-2403) so the following sync uploads guest backing. **If the residency bit never dropped (window moved/dropped, §3 P6) promotion does not fire and no upload happens.**

## 2. Ranked hypotheses for the seed-9 zero-skip wedge

| # | Path | Needs eviction? | Log signature | Fits 6741? |
|---|---|---|---|---|
| **P1** | **Dual-dirty page re-upload**: consumer (or any later bind) uploads a CPU-dirty 4 KiB page over producer GPU bytes in the same page | No | **None** | **Prime.** Explains zero-skip + zero-refault + zero-spoiled. Trigger is ordinary ring/args page sharing. |
| **P2** | **Incomplete download-on-evict** (tracker ∩ `gpu_modified_ranges` intersection; result discarded; `ForgetBlocks` then marks CPU) feeding P1 on re-bind | Yes (age/GC) | None (download size never asserted) | Strong. 6741 age-evicted 4,962 blocks; any missed page becomes stale-on-rebind. Needs P1's upload to manifest. |
| **P3** | **Spoiled bind window**: binder `Recover` gives up after 1 s grace; recorded consumers read unbound sparse (= zero on RADV) / producer writes lost | Pressure only | `[kyty-mirror] could not allocate…` + spoiled summary | Not in 6741 (0 starvations/spoiled) — **excluded for 6741**, live class at higher pressure. |
| **P4** | **BDA first-read-zero**: consumer reads via device address before re-bind completes; fault processed next GC | Re-bind after evict | HackNotice `mirror block evicted by age reached again… (first read may be zero)` | 0 in 6741, 1 in 6745. Excluded as 6741's sole mechanism; proven class. |
| **P5** | **Stream-buffer memo fast path** serving stale guest copy for small indirect args | No | None | Possible contributor for fb3c args (12 B at `renderCompute.cpp:1415`); grid is clamped downstream, so wedge still needs stale *input buffers* (P1/P2). |
| **P6** | **Window move/drop without residency/upload repair** (stale slot word / missing `NotePromotion`) | Admission pressure | `moved from slot` / `dropped window` lines | 53 moves in 6741 but all unbound windows — low for 6741, latent garbage source for bound windows moved via reclaim. |
| P7 | Image-heap park/evict + recycled `VkImage` reuse without clear | Pressure | heap stats | Consumers are buffer loops; count-image relevance only. Low. |
| P8 | `TrimCompleted` / pipeline release | — | — | **Audited clean** for buffer data (§4). |

**Ranking rationale for 6741 specifically:** P3/P4 are *excluded by the run's own counters* (0 starved/spoiled/unbound-reads/refaults). P8 cannot corrupt buffer bytes. P7 does not feed these consumers. P6's moves touched only unbound windows. That leaves **P1 (with or without P2's eviction assist)** as the only path consistent with *all* of: zero skips, active age eviction, 7.3 GB local usage, garbage-but-plausible count at `817d` offset 108, and a sentinel-walk over stale input buffers at `fb3c`. P1 also explains why the Class-R E3 float-like garbage (`0xba812818`) appeared in the *budget-skip* era too: the same overwrite occurs whenever the args page is CPU-dirty at consumer bind, skip or not — the skip era just made the page *always* stale.

## 3. Path-by-path evidence

### P1 — Dual-dirty page upload-over-GPU-write (prime)

- Tracker marking is page-granular and asymmetric: `MarkGpuDirtyUnlessCpuDirty` (`regionManager.h:573-593`) sets GPU-dirty only on `~m_cpu_dirty` pages (:579-588). A page the guest CPU dirtied earlier in the frame and producer A then writes (via SSBO bind marking at `bufferCache.cpp:3012-3038`, or BDA/indirect-writes) is **not** tracker-GPU-dirty.
- `SynchronizeRange` (`bufferCache.cpp:2638-2665`) uploads every CPU-dirty page in the range for both read (`is_written=false`, early-return only if *no* CPU-dirty, :2639) and written binds. `UploadWritten` (`memoryTracker.h:699-727`) uploads CPU ranges and only marks the rest GPU. Neither consults `m_gpu_modified_ranges` or `WriteTicks` (`bufferCache.cpp:3275-3474`: per-range last-write tick exists and is maintained by `CommitWriteTicks` (:3468-3475) — but sync never compares it against CPU-dirty epoch).
- Guest CPU fault-write path completes the dual-dirty state: `InvalidateMemory` (`bufferCache.cpp:865-875`) downloads only if the *tracker* says GPU-modified (`memoryTracker.h:50-69`, `IsModified<Gpu>`); a producer-touched-but-tracker-clean page is handed to CPU with no download, CPU writes backing, page stays CPU-dirty.
- **Same-tick sequence:** A records (bind sync uploads page, clears CPU-dirty, marks GPU in `gpu_modified_ranges` only) → guest CPU writes same 4 KiB page (args ring neighbor, descriptor ring, next-frame header — all share pages with count buffers at page granularity) → page CPU-dirty again → B bind uploads whole page from backing, recorded after A in-stream → A's count at +108 (817d) / input-buffer head (fb3c) replaced by backing bytes. Zero eviction, zero skip, zero log.
- **Affected:** any compute/draw whose producer and consumer share a 4 KiB tracker page with CPU-writable neighbors — i.e. essentially all small control buffers (counts, args, sentinel heads). `fb3c` args via `ObtainRange(args_addr, 12, false)` (`renderCompute.cpp:1414-1415`) hit the read variant directly.
- **Visibility:** op-ts names B only; breadcrumbs are record-time (no data); no counter increments. Invisible without §5 instrumentation.

### P2 — Incomplete download on eviction, then CPU-mark + re-upload

- `CollectDownloadCopies` (`bufferCache.cpp:580-615`) copies only `trackerGpuDirty ∩ m_gpu_modified_ranges` (:583-599). Pages producer-touched but tracker-clean (P1's precondition) yield **zero-copy segments silently**; `DownloadMemory` returns `false` on empty copies (:631-633) and `EvictBlocks` discards the result (`(void)DownloadMemory<true>(…)`, :4933).
- `ForgetBlocks` then unmarks both sets and marks the *entire* run CPU-modified (:4948-4950) — destroying the evidence and guaranteeing the next sync re-uploads guest backing over the lost bytes.
- `GiveBackBlocks` (`bufferCache.cpp:4786-4828`, starved/spoiled/admit relief) is worse: it picks "clean" victims via `IsRegionGpuModified`+`gpu_modified_ranges` (:4792-4798) and calls `ForgetBlocks` **with no download at all** (:4820), waiting only for the last *submitted* tick (:4817-4819) — producer writes recorded-but-unsubmitted in the current tick are not waited for. A P1-dual-dirty page reads as "clean" here.
- `NoteGpuWrites` resident-only marking (:5011-5022) adds a second miss source: BDA/indirect writes to blocks not resident at marking time never enter either set.
- **Trigger:** `Over>0` (6741: permanent, §0) + GC/pacing eviction (`EvictOldBlocks`, :4868-4900) with `KeepRefaultedBlocks` (:4894) as the only content guard — and refault protection itself expires after `YoungMs*3` ≈ 9 s (`NoteRefaultedBlocks`, :2173-2195; `IsRefaultedBlock`, :2211-2221) and is *cleared* by `ForgetRefaultedBlocks` on every forget (:2197-2209).
- **Visibility:** mirror summaries count blocks/evictions, never bytes-downloaded vs bytes-GPU-modified. P2 is invisible in existing logs.

### P3 — Spoiled/starved bind (excluded in 6741, proven class)

- Binder `Allocate` (`guestMirror.cpp:1415-1509`) fails when VMA chunks can't grow (local target exceeded; spill to host allocator attempted :1474-1488). `Recover` (:1511-1564) sets `m_starved`, waits `StarveGraceNs`=1 s (:1538), then `Bind` spoils the remainder (:1691-1697 `Spoil(block, fresh)`).
- `RelieveGuestMirror` (`bufferCache.cpp:4746-4768`) logs the consequence verbatim: *"the operations recorded meanwhile saw them unbound, they are uploaded again on their next request"* (:4755-4757). Sparse-unbound reads return zero (RADV); sparse-unbound writes are dropped and only recorded in the fault bitmap.
- **Visibility:** loud (`could not allocate`, starvation counters). 6741: none. Keep as pressure-ceiling hazard: at 7.9 GB sustained (later runs) this is the first path to arm.

### P4 — Device-address fault first-read-zero (proven, rare)

- `CacheFaultedMemory` (`bufferCache.cpp:2256-2265`) HackNotice text: *"a shader read that memory before its block was bound again (first read may be zero)"* (:2259-2261). Faults are drained only at GC (`ProcessFaultBuffer`, `faultManager.cpp:105-124`; called from `RenderContext::RunGarbageCollector` only when `m_fault_process_pending`, `renderContext.cpp:1749-1753`) — i.e. the zero read already executed.
- Age-eviction eligibility itself is sound against *recorded* uses (pending bits excluded in `Collect`, `mirrorEviction.h:83`; `FilterAgeVictims` drops pending, `guestMirror.cpp:1192-1206`; BDA uses refreshed via `ProcessUseBuffer(true)` before eviction, `bufferCache.cpp:4889-4892`, `faultManager.cpp:254-261`) — but a block whose last use is a *future* consumer (producer wrote it frames ago, consumer binds it this tick via descriptor without `RequestRange` until bind) has an old stamp. Relaxed pacer (`mirrorEviction.h:319`: `cutoff = max(Cutoff, Recent())` when `GuestMirrorEarlyEviction` — off by default, `bufferCache.cpp:72-84`) shrinks the floor from 3 s (`YoungMs`, :20) to "unused since last fold".
- **Visibility:** HackNotice (rate-limited upstream). 6741: 0 — so P4 alone cannot explain 6741; it remains the documented failure mode of the same eviction machinery.

### P5 — Stream-buffer small-range memo (fb3c args contributor)

- `ObtainSynchronizedRange` fast path (`bufferCache.cpp:2982-3006`): size ≤ `CACHING_PAGESIZE`, tracker-not-GPU-modified, memo hit on `(vaddr,size,DrawWindow,StreamBuffer lap,GpuWriteGeneration)` → returns previously streamed copy of **guest backing** (`StreamGuestData`, :2826-2844).
- `GpuWriteGeneration()` is the global `GpuWriteEpochTracker` generation (`bufferCache.h:323`), bumped by `NoteGpuWrites`/written `ObtainRange` — **not** by BDA writes whose marking is deferred to `ProcessWriteBuffer` at GC (`renderContext.cpp:1773-1778`) or host-view-import stores. A producer BDA write followed by a memoized consumer args read in the same tick can therefore serve the pre-producer backing copy to `IndirectThreadPass::Record` (`renderCompute.cpp:1450`), which clamps the grid from stale args. The grid clamp bounds work, but fb3c's wedge is a *data* loop (sentinel walk over input buffers), so P5 is at most a contributor; the input-buffer staleness still needs P1/P2.
- Stream ring wrap itself is guarded (`WaitPendingOperations`, `streamBuffer.cpp:566-587`; wrap fallback retains dedicated temps for cache lifetime, `bufferCache.cpp:736-740, 2940-2951`) — audited sound.

### P6 — Window move/drop admission (latent)

- `MapWindows` (`guestMirror.cpp:827-993`) can move windows between slots and drop unbound ones (`Disown` only, :857-865 — no download, no CPU-mark, no residency-word repair). Direct moves are restricted to unbound windows (`droppable`, :845; log confirms `(no GPU use yet)`), and bound windows go through `PlanReclaim`→`ReclaimMirrorWindows`→`EvictBlocks`+`WaitIdle` (`bufferCache.cpp:4902-4914`) — safe modulo P2.
- Residual hole: after a move/drop, `RequestRange`'s `Owned()` early-return (`bufferCache.cpp:2540-2542`) can skip the `SetResident(true)`/`NotePromotion` upload-marking (:2570, :2591-2596) for a range whose residency bits were never cleared — consumer then reads the recycled slot's previous tenant bytes (`Bind` never clears, `guestMirror.cpp:1699-1711`; slot free-lists reused in `Allocate` :1433-1440, `Free` :1837-1841). Requires a bound→moved transition 6741 didn't exhibit; latent.
- Current-tick pins do **not** protect windows from repacking by design (`mirrorWindowTable.cpp:62-69`: pin protects only if `tick <= submitted`; `ReleasePendingPins` :96-113; `RequestRange` calls both at `bufferCache.cpp:2504-2508`). Any same-tick producer window is movable by a later same-tick admission — protection rests entirely on `EvictBlocks`' download (P2).

### P7 — Image heap / recycled images (low for these consumers)

- Heap parking excludes GPU-modified/bound/shader-written images (`Parkable`, `imageHeap.cpp:3421-3438`; `EvictUnread`→`CanRetireCleanTexture`, `textureCache.cpp:6468-6478,6515-6526`); sweep eviction is two-snapshot confirmed with `refs!=0` excluded (`imageHeap.cpp:2056-2164`). Sound *if* `IsGpuModified` marking is complete — same marking-completeness caveat as P2.
- `Vma` recycled-image reuse (`vma.cpp:593-607`, pool caps :49-50, graveyard :848-853) hands a previous tenant's `VkImage` with **no clear** — the known count-image R2-d candidate. Relevant if fb3c/817d inputs include heap images; prompt evidence says input *buffers*, so ranked low here. `TrimRecycledImages` pressure path (`textureCache.cpp:6463-6465`) only frees the pool.

### P8 — TrimCompleted / pipeline release (audited clean for buffer data)

- `CommandPool::TrimCompleted` (`commandScheduler.cpp:98-122`) resets/frees only buffers with `tick <= KnownGpuTick` (completed), keeps ≥`GrowStep` trailing buffers, and the open deferred buffer carries `UINT64_MAX` (`CommitDeferred` :88-91, sentinel check in `Retire` :93-96) — in-use ranges cannot be released. KnownGpuTick staleness would delay, not corrupt.
- Pipeline destroys cover only never-served duplicates and `~PipelineCache` retired handles (`pipelineCache.cpp:3088-3091, 3125-3154`); stream-recorded handles are pinned (CLASS_H §9.3). Their only buffer-data relevance is timing: `EaseMemoryWhileWaiting`→`PaceGuestMirror` during consumer pipeline waits (§1 step 6) — covered under P2's trigger, not a release-path defect.

## 4. Trigger summary (pressure thresholds)

| Gate | Condition | Site |
|---|---|---|
| Age eviction `Over` | `usage + 256 MiB > local_target` (target ≈ budget − reserve, `localMemoryBudget.cpp:89-95,116`; 6741: ~460 MiB over) | `mirrorEviction.h:17,56-59` |
| Age floor | block stamp `< now−3000 ms` (`YoungMs`); relaxed: unused since last fold | `mirrorEviction.h:20,54,291-294,319` |
| Pacer due | ≥1 s since check, or pressured + ≥64 MiB fresh + ≥100 ms (`RushBytes/RushNs`) | `mirrorEviction.h:19,23,302-305` |
| Mirror bound limit | 4 GiB default (3 GiB early), local+spilled | `bufferCache.cpp:89-101` |
| Admit give-back | `usage + growth + Margin > min(target,budget)` | `bufferCache.cpp:4830-4866` |
| Starve/spoil | chunk `Allocate` fails after spill tries; grace 1 s | `guestMirror.cpp:1447-1509,1511-1564` |

P1 needs **none** of these — it arms at any pressure, which is why it fits a zero-skip, moderate-pressure run. P2 arms whenever `Over>0`. P3/P4 arm at the top of the pressure range.

## 5. Fix designs (design only — no code in this workstream)

**F1. Download-before-upload arbitration for dual-dirty pages (kills P1+P2).**
In `SynchronizeRange`/`UploadWritten`, treat a page that is in `m_gpu_modified_ranges` with `WriteTicks.Latest > cpu_dirty_epoch_tick` as GPU-owned: download it to backing first (existing `DownloadMemory`/`ReadMemory` path), clear CPU-dirty, and skip the upload for that page. Symmetrically in `CollectDownloadCopies`, union tracker-GPU-dirty with `m_gpu_modified_ranges` (authoritative at BufferCache level) instead of intersecting. Assert in `EvictBlocks`: downloaded bytes must cover `gpu_modified_ranges ∩ range`; on shortfall, fall back to downloading the `gpu_modified_ranges` set directly and *never* let `ForgetBlocks` mark undownloaded pages CPU-modified. This makes P2's silent loss impossible and removes P1's overwrite.

**F2. Producer-output pinning until tick consumers complete (kills P2/P6 eviction-during-tick).**
Extend the existing window-pin machinery (`MirrorWindowTable::PinUntil`, `mirrorWindowTable.cpp:78-81`) from *moves* to *eviction*: `PickVictims`/`GiveBackBlocks`/`EvictOldBlocks` must exclude blocks whose last write tick is ≥ oldest-unretired tick (current recording tick and submitted-but-unfinished ticks), regardless of age stamp. Concretely: maintain a `RangeSet` of ranges written since `KnownGpuTick` (fed by `NoteWrite`/`m_pending_writes` + `WriteTicks`); `FilterAgeVictims`-style subtraction before `EvictBlocks`. Age eviction then only touches ranges idle for ≥1 completed flip *and* ≥`YoungMs`. `GiveBackBlocks` (no-download path) must apply the same exclusion plus its existing clean check.

**F3. Eviction exclusion window (cheap partial F2).**
Pacer/GC: blocks with `WriteTicks.Latest >= CurrentTick-1` are ineligible even under the relaxed cutoff; disable `Recent()` relaxation for such blocks (`mirrorEviction.h:319`). Bounds worst-case staleness to one flip while keeping pressure relief within ~2 flips of data death.

**F4. Spoil elimination (kills P3 zero-reads).**
`Recover` must not spoil ranges with recorded consumers: before spoiling, force give-back of cold blocks (already partially done via `RelieveGuestMirror`) with **unbounded** wait when the pending bind's range intersects `m_gpu_modified_ranges` or the current tick's recorded descriptors; alternatively make `SubmitGuestMirror`'s gate fail the submit into a re-recordable error instead of silently executing against unbound sparse. Minimum viable: in `ObtainRange`, if `!GuestMirror::Requested(range)` after `RequestRange` (spoiled), stall and re-request rather than returning an unbound offset.

**F5. BDA fault read-after-bind ordering (kills P4).**
Process fault buffer *before* recording any dispatch whose BDA reach intersects a refaulted block (drain is already host-side and synchronous; it is only scheduled at GC). Cheaper: in `PrepareShaderBda`/`CacheDmaBases` paths, if `IsRefaultedBlock(reach)` then `ProcessFaultBuffer()` inline before bind. Converts first-read-zero into a bind-then-read.

**F6. Stream memo hardening (kills P5).**
Fast path must also require `!m_gpu_modified_ranges.Intersects(vaddr,size)` and no pending `WriteTicks` for the range (not just tracker-GPU-clean + global generation). Same check in `FindStreamCopy` (`bufferCache.cpp:2875-2887`).

**F7. Bind-time zero-fill safety net (last-resort garbage→zero conversion).**
In `GuestMirror::Bind` (`guestMirror.cpp:1660-1743`), when a recycled slot is bound for a block with no upload recorded this tick (no `NotePromotion` CPU-mark coverage), `vkCmdFillBuffer` zero the slot segment in the bind command stream. Turns any residual recycled-tenant garbage into a zero count (consumer skips loops) instead of a wedge. Cost: one fill per genuinely-fresh block under pressure only.

**F8. Coherence barrier audit (not the missing piece).**
Producer→consumer on the same queue is already ordered by stream order + deferred shader barriers (`descriptors.cpp:3007-3049`); H2's rebind covers bind/draw splits. The failures above are **host record-time upload-ordering** bugs, not GPU barrier bugs — no additional `pipelineBarrier` fixes P1/P2. Do not spend the fix budget there.

## 6. Minimal instrumentation for the next run (discriminate P1 vs P2 vs P4)

Goal: name the exact bytes B saw vs A wrote, for fb3c/817d input buffers, without perturbing timing enough to hide the wedge (env-gated, sampled).

**Phase 1 — learn the guest addresses (one run, logging only).**
At `NativeStorageBuffer` (`descriptors.cpp:467-484`) and at `DispatchIndirectThreads` args obtain (`renderCompute.cpp:1414-1415`), when the consuming shader is `fb3ca6c727da6121`/`817d9d2f8e73938d` (hashes already extracted via `program.shader_hash` at both sites), log per buffer: `{shader, tick, vaddr, size, written, reach}`. Buffer descriptors are guest-side (`ShaderBufferResource` source address/size via `PreparedBindings::BufferSource`, `descriptors.cpp:450`); the log line is the hook — no new plumbing. Addresses are expected stable across runs (args ring base is fixed in this title, cf. `0x106c007b80` slot in CLASS_R_DEEPDIVE E3).

**Phase 2 — watchpoints on those ranges (env `KYTY_BUFFER_WATCH=addr:size,addr:size`).**
All hooks inside `BufferCache` (existing APIs, no new surfaces):
- `SynchronizeRange` upload copies (`bufferCache.cpp:2650-2659`): if a copy intersects a watched range, log `{tick, is_written, copy_addr/size, tracker CpuModified?, gpu_modified_ranges intersect?, WriteTicks.Latest}` — **P1 fires here**: an upload to a watched range whose `Latest` write tick is after the page's CPU-dirty epoch, with no eviction between.
- `EvictBlocks`/`ForgetBlocks`/`GiveBackBlocks` (`bufferCache.cpp:4926-4969, 4786-4828`): if victims intersect watched range, log `{reason, download_bytes_copied, gpu_modified_bytes_in_range}` — **P2 fires** iff `download_bytes < gpu_modified_bytes`.
- `CacheFaultedMemory` (`bufferCache.cpp:2256-2265`): existing HackNotice + watched-intersect flag — **P4 discriminator** (already counted; just add range).
- `ObtainSynchronizedRange` fast path (`bufferCache.cpp:2982-3006`): log memo hits on watched ranges with `GpuWriteGeneration` — **P5 discriminator**.
- Post-producer verification readback (the decisive datum): when a watched range's `WriteTicks` advances to a new tick (producer recorded), schedule a deferred `ReadMemory` of the watched dword(s) (for 817d: count at `base+108`; for fb3c: first 64 B of each input buffer) after that tick completes (`DeferPriorityOperation` on the range, `commandScheduler.cpp:471-474`), and log `{tick, value}`. Compare against the value B's bind uploaded (P1 log) and against guest backing. Three-way compare names the corrupting transition in one run.

State queries needed are all existing public/`BufferCache`-internal APIs: `IsRegionCpuModified`/`IsRegionGpuModified`/`HasGpuDirtyBytes` (`bufferCache.h:223-227`), `GuestMirror::Requested/Ready/Owned/IsBound` (`guestMirror.h:273-318`), `WriteTicks::Latest` via `ReadAheadSize`'s existing pattern (`bufferCache.cpp:2136-2147`), `m_gpu_modified_ranges.Intersects` (locked by `m_readback_state_mutex`, as at :4796-4797). `IsResident` is private (:2392) — the watch code lives inside `BufferCache.cpp`, so no access change needed.

**Decision table:** upload-over-watched-after-producer ⇒ P1 (fix F1). Eviction with partial download ⇒ P2 (F1+F2). Refault notice on watched range before consumer tick ⇒ P4 (F5). Memo hit with stale generation ⇒ P5 (F6). None fire but value still garbage ⇒ escalate to P6/F7 watch (log `MapWindows` moves/drops intersecting watched windows, `guestMirror.cpp:849-866`).

## 7. Evidence pointers

- Wedges: `renderCompute.cpp:1058-1064` (817d gate), `:1478-1491` (fb3c gate); hang files `gameplay/input-0x70726f6741/hang/device-lost-*-tick44853.txt` (last-finished 817d, markers unreliable), op-ts captures per STATUS tail.
- Pressure/eviction counts: `input-0x70726f6741/game.log` `[kyty-mem]`/`[kyty-mirror]` summaries (parsed in §0); `localMemoryBudget.cpp:89-116`; `mirrorEviction.h:17-24,56-59,275-322`.
- P1: `regionManager.h:573-593`; `memoryTracker.h:50-69,468-508,699-727`; `bufferCache.cpp:865-875,2638-2665,2980-3039,3275-3475`.
- P2: `bufferCache.cpp:580-615,4786-4828,4868-5000` (4926-4969 Evict/Forget).
- P3: `guestMirror.cpp:1415-1564,1660-1743`; `bufferCache.cpp:4746-4768`.
- P4: `bufferCache.cpp:2173-2265`; `faultManager.cpp:105-124,254-261`; `mirrorEviction.h:75-90`; `guestMirror.cpp:1113-1206`.
- P5: `bufferCache.cpp:2875-2904,2982-3006`; `streamBuffer.cpp:478-587`.
- P6: `guestMirror.cpp:827-993,1208-1244,1837-1841`; `mirrorWindowTable.cpp:33-113`; `bufferCache.cpp:2490-2575,4902-4924`.
- P7/P8: `imageHeap.cpp:2037-2167,3421-3539`; `textureCache.cpp:6395-6526`; `vma.cpp:42-62,593-607,848-868`; `commandScheduler.cpp:84-122,372-412`; `pipelineCache.cpp:4993-5014`.

*No files changed by this workstream except this report. No builds, no GPU runs.*

## 8. F2/F3 implementation (workstream F2, uncommitted)

**Files changed:** only `core/kyty/graphics/host_gpu/renderer/cache/bufferCache.cpp` (eviction sections) + this report section. `guestMirror.{cpp,h}` and `renderer/cache/mirrorEviction.h` are **unchanged**: the picker has no access to `WriteTicks`/scheduler ticks, and threading a tick predicate through `PickVictims`/`Picker::Pick` signatures would widen the API for no benefit — the existing `PickCold` eligible-lambda (give-back) and a post-pick victim filter (age eviction) achieve the same exclusion at the BufferCache layer, per the workstream brief's preferred plumbing.

**Tick source.** One helper computes the pin threshold from the two existing tick counters on the same master-semaphore counter (`NextTick` at submit, `commandScheduler.cpp:925`):

```
pin_from = min(KnownGpuTick()+1, CurrentTick()-1)      // = min(oldest unretired, one-flip bound)
```

`KnownGpuTick()` (`MasterSemaphore`, via `m_scheduler.GetMasterSemaphore()`) is the completion watermark — `IsFree(tick) ⟺ KnownGpuTick() >= tick` — so `Known+1` is the oldest unretired tick (F2). `CurrentTick()-1` is the F3 one-flip bound, which dominates only when the GPU has caught up (`Known >= Current-1`). A tick-0 ("never written") latest never pins. `SubmittedTick()` was considered and rejected: it bounds the *submitted* end of the window, not the unretired end, and would miss recorded-but-unsubmitted writes in the current tick (pending writes, below).

**Per-block pin test** (file-local `BlockPinnedByRecentWrite` in an anonymous namespace just above `GiveBackColdBlocks`; template over the three state containers so no `bufferCache.h` change was needed — `WriteTicks` is a private nested type). A block `[begin,end)` pins iff any of:

1. a `m_pending_writes` entry intersects it — recorded in the current operation, not yet tick-committed (`CommitWriteTicks` runs per graphicsRun operation); its commit tick will be `CurrentTick() >= pin_from`;
2. a `m_gpu_modified_ranges` segment intersecting it has `WriteTicks::Latest(segment) >= pin_from`, or coverage unknown (`Latest == UINT64_MAX`) — unknown pinned, matching the readback paths' treatment (`StartReadbackQueueRead`, `TryReadMirroredGpuWrites`);
3. `m_device_address_pending` and the block intersects `m_gpu_modified_ranges` — the BDA epoch has no per-range tick until commit (global flag only, `bufferCache.h:385-389`), so existing readback code refuses to reason while it is set; pinning GPU-modified bytes is the conservative equivalent, and it clears at the next per-operation commit;
4. no GPU-modified segment, but `Latest(begin,end)` is finite and `>= pin_from` (written-then-downloaded blocks retain their tick) — pin.

Rule 4's finite-coverage condition is load-bearing: `Latest` returns `UINT64_MAX` on *any* coverage gap, so a naive `Latest(block) >= pin_from` would permanently pin every partially-written block (e.g. a 12 B args write inside a 64 KiB block). Segment-wise `Latest` over `m_gpu_modified_ranges ∩ block` is the correct reading of "last GPU write tick": those segments are exactly the ranges with GPU-only bytes, and all three `m_gpu_modified_ranges.Add` sites pair with `NoteWrite` on the same range, so committed segments are tick-covered. Blocks with no GPU-modified bytes and no finite recent tick carry nothing eviction could lose.

**Call sites.**

- *Age eviction* (`EvictOldBlocks`, evict lambda): after `ProcessUseBuffer`/`FilterAgeVictims` and `KeepRefaultedBlocks`, victims are split into mirror blocks, pinned blocks dropped (survivors re-merged into runs), empty → return 0 before `EvictBlocks(victims, true)`. Runs after the existing filters, so the relative order of the three exclusions does not affect the outcome set.
- *Give-back* (`GiveBackBlocks`): the test is folded into the pick-time `is_clean` lambda (inside its existing `m_readback_state_mutex` section, after the tracker/`m_gpu_modified_ranges` checks), so `PickCold` skips pinned blocks and substitutes older clean ones in both the primary and refaulted-fallback picks, instead of shrinking relief post-pick. This matters because give-back has no download path (`ForgetBlocks` marks CPU-modified) — exclusion is its only safety, and rule 1/4 cover the cases the clean check alone misses (pending BDA writes beyond tracker-marked pages; written-then-downloaded blocks). The existing wait for the last *submitted* tick is unchanged.
- *Deliberately unchanged:* `ReclaimMirrorWindows`/`ReleaseWindowBlocks` call `EvictBlocks` directly for explicitly requested windows and then `WaitIdle()`; filtering there would break the window-move contract, and their download+wait is the F1-fixed path, not age eviction. Stated here so the exclusion's scope is unambiguous.

**Locking.** No new lock or ordering: the helper takes no lock and documents that callers hold `m_readback_state_mutex` — the same lock every existing `m_write_ticks.Latest`/`m_pending_writes` reader uses (`RecordReadbackTraceState`, `StartReadbackQueueRead`, `ReadAheadSize`). Age path holds it once for the whole filter pass (helper calls only `Latest`/`ForEachInRange`, neither of which locks); give-back takes it per candidate exactly as the pre-existing `is_clean` did. Logging happens after unlock in both paths.

**Logging / no-op when idle.** Throttled (1 s, `static std::atomic<int64_t>` last-report, same pattern as `AdmitMirrorGrowth`), one line per path per second:

```
[kyty-mirror] pinned N recently-written block(s) (X.X MiB) against age eviction (write tick >= T pinned; current tick C, known GPU tick K)
[kyty-mirror] skipped N recently-written block(s) (X.X MiB) in give-back for <reason> (write tick >= T pinned; current tick C, known GPU tick K)
```

When nothing is pinned the kept-runs reconstruction is byte-identical to the input victims (block-piece split/re-merge), so behaviour is unchanged.

**Validation recipe (main builds first; no build/GPU run in this workstream).**

1. Build `experimental/engine-native-backend` with this diff; confirm clean compile (watch the templated helper's deduction against the private nested `WriteTicks` type from the two member-function call sites).
2. 600 s seed-10 run (same title/config as the seed-9 zero-skip validation). Expect: under VRAM pressure (`Over>0`), sparse `[kyty-mirror] pinned … age eviction` and/or `skipped … in give-back` lines (≤1/s each); zero `mirror block evicted by age reached again` HackNotices ideally; ring timeout target **zero** (the seed-10 wedge in `fb3ca6c727da6121`/`817d9d2f8e73938d` should not recur from the P2 arm).
3. Discriminators if it still wedges: pin lines firing heavily ⇒ F2/F3 engaged but P1 (F1) is the remaining arm; no pin lines at all under pressure ⇒ write ticks are ageing out before eviction picks the blocks (filter is a no-op in practice, revisit `pin_from`); pin lines + wedge ⇒ consumers still observe stale bytes via a non-eviction path (P1/P5), escalate to §6 watchpoints.
4. Regression check: eviction/give-back byte counters (`gave back …`, mirror summaries) should stay within noise of the seed-9 run when the GPU is not stalled — the pin window is normally ≪ the 3 s age floor, so relief throughput must not materially drop; if give-back returns 0 significantly more often, quota pressure will show as spoil/starvation lines, which would argue for narrowing rule 3.

## 9. F2b implementation — complete BDA write tracking (workstream F2b, uncommitted, no build in this workstream)

**Files changed:** only `core/kyty/graphics/host_gpu/renderer/cache/bufferCache.cpp` (`NoteGpuWrites` + `CollectDownloadCopies`) and this section. `bufferCache.h` is **unchanged** — no new members or declarations were needed (the download re-entry guard is a function-local `thread_local`). `CommitWriteTicks` is also unchanged: it already stamps every `m_pending_writes` entry, so feeding it complete entries is the whole tick-side fix.

### Root cause (confirmed at `2c8f6671a5`, pre-fix line numbers)

`NoteGpuWrites` (`bufferCache.cpp:5238-5278` pre-fix) iterated `m_guest_mirror->ForEachRequested(vaddr, size, …)` and, inside each requested segment, coalesced **resident** blocks only (`IsResident(block)`, pre-fix `:5269-5276`) into runs passed to the local `written(start, finish)` lambda. Exactly three things were skipped for a non-resident or unrequested subrange, because `written()` was never called for it:

1. `m_guest_mirror->Use(start, finish-start)` — no age-stamp refresh;
2. `NoteWrite(start, finish-start, writer)` — no `m_pending_writes` entry, hence **no `WriteTicks` coverage at `CommitWriteTicks`** (`:3587-3605`), so the F2 pin test (`BlockPinnedByRecentWrite`, `:4925`) saw neither rule 1 (pending) nor rules 2/4 (committed tick) for it, and readback eligibility tick math (`StartReadbackQueueRead`, `TryReadMirroredGpuWrites`) treated it as never/unknown-written;
3. `MarkRegionAsGpuModifiedUnlessCpuDirty` + the `m_gpu_modified_ranges.Add` inside its callback (`:5253-5260`) — so the range never entered the authoritative set the F1 download union (`CollectDownloadCopies` extras), `EvictBlocks`' dirty check (`:5179-5186`), `GiveBackBlocks`' clean check (`:4970`), and F1 download-before-upload arbitration (`SynchronizeRange`, `:2742`) all consult.

Subranges the mirror had never even *requested* were skipped one level earlier: `ForEachRequested` yields no segment for them at all. (Two things *were* recorded for the full range regardless of residency, and still are: `m_gpu_write_epochs.NoteWrite` and `CollectHotPageWrites` at the top of `NoteGpuWrites` — which is why stream-memo generation bumps looked right while every per-range consumer missed the write.) A related pre-existing exclusion inside the resident path is unchanged by design: pages the tracker already has CPU-dirty are excluded from the `UnlessCpuDirty` callback, so resident dual-dirty pages still reach `m_gpu_modified_ranges` only via the written-`ObtainRange` path (`:3134`); F2b closes the residency dimension, F1's union handles the bytes once the authoritative set covers them.

### Fix

**`NoteGpuWrites`.** The block loop now coalesces runs by residency instead of dropping non-resident blocks, and a cursor sweep over the whole `[vaddr, vaddr+size)` covers the gaps `ForEachRequested` does not yield. `written(start, finish, resident, requested)`:

- *resident ∧ requested* — byte-for-byte the old behaviour (tracker callback marking only);
- *non-resident ∧ requested* — `Use` + `NoteWrite` + tracker `MarkRegionAsGpuModifiedUnlessCpuDirty` marking, **plus an unconditional `m_gpu_modified_ranges.Add(start, finish-start)`** under the same `m_readback_state_mutex` hold, so CPU-dirty pages of the write are in the authoritative set too (F1 union + F2 rule 2 now see them);
- *unrequested gap* — `Use` (no-op unless the piece lies in the mirror span) + `NoteWrite` + unconditional authoritative add, but **no tracker marking**: no mirror pages are held for an unrequested range, and the `MirrorWindows` test asserts exactly that a GPU write outside the requested blocks must not mark tracker pages (`KytyShim/tests/MirrorWindows.cpp:669-672`). `IsRegionGpuModified` is tracker-only (`bufferCache.cpp:3990`), so this choice is what keeps that invariant while F2/F1 (both of which consult `m_gpu_modified_ranges` directly) still see the write.

`NoteWrite` on every piece ⇒ `CommitWriteTicks` stamps the entire written range (batch ticks unchanged: still one commit per graphicsRun operation, `graphicsRun.cpp:1315`). Locking discipline unchanged: the unconditional add happens inside the same lock section as the tracker callback, and `NoteGpuModifiedChange` is still called under the lock as at every other `Add` site (`:3134`, `:3174`).

**`CollectDownloadCopies` download path.** Complete tracking makes tracked-but-non-resident segments reachable by downloads for the first time, and the copy loop's `EXIT_IF(chunk == 0)` (`ContiguousSize`) would have turned that into a crash. Two changes:

1. *Fault-in pre-pass* (before `m_readback_state_mutex` is taken, mirroring `CacheFaultedMemory` → `EnsureRangeContents` at `:2308-2316`/`:2381-2384`): snapshot `m_gpu_modified_ranges ∩ [vaddr,size)` under the lock, walk it in mirror-block pieces, and collect pieces that are not (`IsResident` ∧ contiguous). Each collected piece is faulted in with `EnsureRangeContents` — i.e. `RequestRange` + `SynchronizeRange(false)`. A freshly admitted block is promoted CPU-modified (`NotePromotion` via `SetResident`) and its guest backing is uploaded *before* the download copy is recorded, so the copy reads backing bytes rather than a recycled slot tenant; a still-bound segment whose residency bit is stale (P6 window move) keeps its slot bytes, and if its pages are CPU-dirty the F1 arbitration inside `SynchronizeRange` downloads the slot to backing first, which is exactly the recovery that case needs. Re-entry is bounded by a function-local `thread_local` guard: `RequestRange` may reclaim windows (`ReclaimMirrorWindows` → `EvictBlocks` → `DownloadMemory` → this function) and `SynchronizeRange`'s F1 path re-enters it too; nested calls skip the pre-pass and take the plain copy path. The snapshot is re-read under the lock in the main pass, so segments a nested download already subtracted are not double-counted. Cost when nothing is non-resident: one `ForEachInRange` snapshot over the query range. A throttled (1 s) line reports fault-ins: `[kyty-mirror] download faulted in N tracked non-resident segment(s) (X.X MiB) of 0x…+0x… from CollectDownloadCopies`.
2. *Skip instead of exit*: in `emit_copies`, a piece whose `ContiguousSize` is still 0 after the pre-pass (outside the mirror span — excluded from fault-in candidates by the `Base..Base+GuestSpan` clamp — or admission refused) is skipped block-by-block with no copy emitted, instead of `EXIT_IF`. The existing `m_gpu_modified_ranges.Subtract(address, bytes)` after the loop still drops the tracking for the whole queried piece, so guest backing stays authoritative for the skipped bytes: correct, because a write noted against a segment with no mirror slot went to unbound sparse memory and no mirror bytes exist to recover — copying the recycled slot would be strictly worse (tenant garbage into backing).

### Invariants preserved

- **Batch ticks:** unchanged — `CommitWriteTicks` untouched; more `m_pending_writes` entries per commit, same commit points. The fault-in pre-pass goes through `SynchronizeRange`, whose F1 path already flushes an active upload batch before its synchronous download (`:2750`), which is the ordering the batch-tick assert in `RecordUploadBatch` needs; a fault-in with no CPU-dirty pages returns before touching the batch.
- **Readback mutex:** `m_readback_state_mutex` is never held across `EnsureRangeContents`/`RequestRange` (snapshot and main pass each take it separately, as before); `NoteWrite`'s own lock use (trace writers only) is unchanged. No new lock, no new ordering.
- **`ValidateGpuDirtyPages` (debug):** it asserts every tracker-GPU-dirty page intersects `m_gpu_modified_ranges` (`memoryTracker.cpp:40-53`). F2b only *adds* to `m_gpu_modified_ranges` (and adds tracker marks only together with the authoritative add on the same piece), so tracker ⊆ authoritative still holds on every page the validator sees; the fault-in upload path cannot create tracker-dirty pages without authoritative coverage either (promotion marks CPU, not GPU).
- **MirrorWindows test invariants:** unrequested-range writes still do not mark tracker pages (above); resident requested writes behave identically to pre-fix.

### Risks / open edges

- **Readback-queue ordering:** `StartReadbackQueueRead` also funnels through `CollectDownloadCopies`. A fault-in there records upload copies on the main command stream and binds via the binder thread, while the readback copy is recorded on the separate readback queue immediately afterwards; nothing in the readback tick math (`needed <= SubmittedTick`) fences the *bind* submission. Pre-F2b this situation was an `EXIT_IF(chunk == 0)` crash, so the pre-pass is strictly better, but if the validation run shows readback-queue consumers observing pre-fault-in slot bytes, the follow-up is to skip the pre-pass on that path (plain skip-copy is already safe) rather than fault in.
- **Phantom-range cost:** a bogus or stale tracked range now costs a real fault-in (bind + upload + download identity copy) on its first download instead of being ignored. Bounded by the tracked set ∩ the query range, and the tracking is subtracted by that first download, so it is once per note, not per read. Watch RSS/local-usage noise in validation.
- **Bytes written while unbound stay lost** (by hardware, before this fix ever runs): if a producer's BDA write executed against an unbound slot, the fault bitmap notes the page but the bytes were dropped; F2b makes the bookkeeping honest (backing authoritative, no recycled-garbage copy) but cannot resurrect them. That remains the P3/P4 spoil/fault ordering class, not this hole.
- **Stream memo (P5/F6) untouched:** the small-read memo fast path still keys on tracker state + global generation, not on `m_gpu_modified_ranges`; an unrequested-range BDA write now bumps the global generation via `NoteGpuWrites` as before, but a requested-non-resident write's tracker mark does block the memo. F6 remains a separate follow-up if §6 watchpoints indict it.

### Validation recipe for main (no build performed in this workstream — main builds)

1. Build `experimental/engine-native-backend` with this diff; confirm clean compile (watch the function-local `thread_local` + guard struct in `CollectDownloadCopies`, and the three-argument `written` lambda captures in `NoteGpuWrites`). Run the `KytyShim` mirror/buffer tests (`MirrorWindows`, `BufferCachePages`) if the harness is available — expectations per the invariants above: `MirrorWindows.cpp:669-672` (unrequested write leaves tracker clean) and `:561-564` (requested write marks) must both still pass.
2. 600 s seed-10 run (same title/config as §8). Expectations: `[kyty-mirror] download faulted in …` lines may appear sparsely under pressure (≤1/s); `fb3c`-class wedges (`fb3ca6c727da6121` sentinel-walk, `817d9d2f8e73938d` count loop) should be gone or changed in shape, since producer-fresh blocks can no longer be age-evicted/given-back as "clean" with their bytes untracked (F2 pins now see the ticks, give-back's clean check sees the authoritative set). Zero download-path asserts is the hard gate: specifically no `EXIT_IF` from `CollectDownloadCopies` and no `ValidateGpuDirtyPages` debug exits (`buffer download`) — a debug build is the stricter test here.
3. Discriminators if it still wedges: `download faulted in` firing heavily with a wedge ⇒ tracked writes are landing on non-resident ranges at scale and faulting in is not recovering execution-time bytes (look at P3/P4 ordering — writes executed unbound); no fault-in lines but wedge persists ⇒ the remaining arm is P1 dual-dirty on *resident* pages (F1 territory, §5) or P5; fault-in lines + wedge with `pinned … age eviction` lines absent ⇒ eviction is not the vector, escalate to §6 watchpoints on the fb3c/817d input ranges.
4. Regression check vs the §8 baseline: mirror summaries / give-back bytes within noise; local usage must not step up materially (fault-ins bind blocks a download otherwise would have skipped — if usage climbs and spoil lines appear, the fault-in candidates are too broad and the pre-pass should be narrowed to `ContiguousSize == 0` pieces only).

## 10. F3-extended implementation — P4 fault-drain ordering, P3 spoiled binds, P6 window move/drop (workstream F3, uncommitted, NO build in this workstream — main builds)

**Files changed (exclusive ownership set only):** `core/kyty/graphics/host_gpu/renderer/cache/bufferCache.cpp`, `.../bufferCache.h` (declarations only), `.../guestMirror.cpp` (the brief's `core/kyty/graphics/host_gpu/guestMirror.{cpp,h}` paths do not exist; the mirror lives in `renderer/cache/guestMirror.{cpp,h}` and `guestMirror.h` needed no change), and this section. `renderContext.cpp` is **not** touched: the new public `BufferCache::DrainFaultsIfRefaultedInSpans` is callable from `SynchronizeDmaReach` by main if wanted, but the in-`SynchronizeBuffersInSpans` hook below makes that optional. F1/F2/F2b/F5/F6 (§8/§9) are not redone.

### P4-extended — BDA fault drain ordering (audit F5 extended)

`DrainFaultsOncePerTick` at `PrepareShaderBda` entry (tick-throttled, `renderContext.cpp:1656-1658`) misses faults whose refault-ring entry is produced by a deferred scan running after that drain, and ranges synced later in the tick. New gated drain, `BufferCache::DrainFaultsIfRefaulted(ranges, end_exclusive)` (`bufferCache.cpp:2908`) + public span wrapper `DrainFaultsIfRefaultedInSpans([begin,end) spans)` (`bufferCache.cpp:2968`, decl `bufferCache.h:269`):

- One lock pass over `m_refault_ring` (unexpired entries only) intersected against all spans/ranges — no per-span `IsRefaultedBlock` rescans. Cold path is one ring scan with an early-out while the ring was never populated.
- On intersection: `ProcessFaultBuffer()` inline, then **re-check** the ring (result logged; `FaultManager::Process` defers the scan host-side, so the entry legitimately remains — the deferred `CacheFaultedMemory` scan is what binds/uploads, and re-draining would only re-dispatch on an already-cleared bitmap). A `thread_local` guard bounds re-entry (the deferred scan's `EnsureRangeContents` never re-enters this path, but the guard mirrors `CollectDownloadCopies`).
- Throttle reset: after an explicit drain, `m_fault_drain_tick` is stored to the current tick, so a later `DrainFaultsOncePerTick` the same tick does not re-drain; symmetrically the explicit drain is a no-op when this tick was already drained by any path — sound because no GPU execution (hence no new fault-bitmap entries) intervenes within one recording tick.
- Hooks: top of `SynchronizeBuffersInSpans` before the `UploadBatch` opens (`bufferCache.cpp:5756`, fault dispatch precedes the span uploads in-stream), top of `SynchronizeRanges` (`:3027`, covers `SynchronizeBuffersInSet`), and `SynchronizeBuffersInRange` (`:6013`, covers the single-span `SynchronizeRange` path that bypasses `SynchronizeRanges`).

### P3 — spoiled binds (audit F4 minimum viable, strengthened)

`EnsureRangeBoundAfterRequest(vaddr, size)` (`bufferCache.cpp:3334`), called right after `RequestRange` in `ObtainSynchronizedRange` (`:3421`, covering `ObtainRange`/`ObtainReach` and both read and written branches, before any GPU-modified marking) and in `ObtainRangeWithProvenWrites` (`:3462`, which bypasses `ObtainSynchronizedRange`):

- **Fast path byte-identical to before:** `Requested && !HasSpoiled && Starved()==0` returns immediately — a merely-pending bind keeps flowing through the submit gate. `Requested()` alone cannot detect a spoil (`NoteRange` sets the bound bit synchronously, `Spoil` leaves it set; only `Ready()` clears), which is why the flags gate the fast path rather than a bare `Requested` check.
- **Suspicious episode only:** relieve a starved binder first (unblocks `Recover`), `Flush` + `WaitIdle` to settle the bind deterministically (`Recover`'s 1 s grace bounds this; no deadlock — give-back is driven by this thread, `Recover` polls with a timeout), then `Requested && Ready` or `RelieveGuestMirror` (forgets spoiled blocks + give-back) and re-`RequestRange`; at most 3 re-requests, then `EXIT` with the range — an unbound offset is never returned silently. Throttled (1 s) diagnostic: `range ... not bound after request (requested=..., ready=..., spoiled=..., starved=...); relieving and re-requesting...`.

### P6 — window move/drop residency repair (audit F7-adjacent, promotion side)

Verified against current code: direct moves/drops are gated to unbound windows (`droppable`, `guestMirror.cpp:845`), and bound windows move only after `ReclaimMirrorWindows` unbinds (download + `SetResident(false)`), so the *direct* bound-move hole is closed. The residual divergence is real via two other paths: (a) `FreeWindow` (called from `renderContext.cpp:663,778`) dropped the translation without touching `m_owned`/residency, so a later `Place` at a different slot left `Owned()` true with a stale encoded slot and `RequestRange`'s early return skipped `NotePromotion`; (b) a dropped window's `Disown` clears ownership but a stuck residency bit makes the re-`Own` → `SetResident(true)` transition 0→1-free, so no CPU-mark/upload fires. Fixes, both sides of the layering (GuestMirror cannot mark CPU-modified — the tracker is BufferCache's):

- `BufferCache::RepairStaleResidencySlots` (`bufferCache.cpp:2720`), called in `RequestRange` on the `Owned()` early return (`:2679`) and before the fresh-`Own` `SetResident(true)` loop (`:2711`): per 16-block residency group, compare the encoded slot against `FlatOffset(group)>>WindowBits` (groups never straddle the 16 MiB windows, so the slot is unambiguous; a piece-mask gate skips groups with no resident block in the piece). On mismatch, clear + re-set the resident runs — the 0→1 transition re-fires `NotePromotion` (CPU-modified re-mark, next sync re-uploads guest backing) and `SetResident` re-encodes the slot. Throttled log: `repaired stale residency slot for N block(s) at 0x...`.
- `guestMirror.cpp` defensive layer: `FreeWindow` now `Disown`s the window before freeing the translation (`:763`); in `MapWindows::apply`, a moved/dropped window that still has bound blocks is `Disown`ed (forcing the re-Own path above) with a throttled `still had bound blocks when rehomed` line (`:869,886,900`). Unbound move/drop behaviour is unchanged.

### Invariants preserved

- **Batch ticks:** the span drain runs before `UploadBatch` in `SynchronizeBuffersInSpans`; in `SynchronizeRanges` it precedes the existing batch flush, and the deferred scan's uploads go through `SynchronizeRange` (which flushes an active batch before its F1 download) exactly as `CacheFaultedMemory` already does at GC.
- **Normal-path behaviour:** all three fixes are gated — refault-ring intersection, pending spoil/starve flags, resident-slot mismatch. When binds succeed first try and slots agree (the overwhelmingly common case), the only added work is one ring scan / two atomic flag loads / one residency-word compare per group in `RequestRange`.
- **MirrorWindows invariants:** no tracker marking added for unrequested ranges; `RepairStaleResidencySlots` only flips residency bits that were already set (slot re-encode + promotion), `FreeWindow`'s `Disown` is a no-op when nothing is owned.

### Left design-only / residual risks (with reasons)

- **`SynchronizeDmaReach` call site (renderContext.cpp) — optional, not done:** the hook inside `SynchronizeBuffersInSpans` (which `SynchronizeDmaReach` reaches via `SynchronizeDmaFootprint`) covers the ordering; main may additionally call `DrainFaultsIfRefaultedInSpans(m_dma_spans)` before footprint sync if traces show the ring populated before the span sync. Not required for correctness of this fix.
- **F7 (`vkCmdFillBuffer` zero-fill on bind) — not implemented:** the promotion repair now guarantees an upload (or a correct slot) for diverged blocks, which is the audit's primary mechanism; zero-fill would additionally mask *any* other recycled-slot garbage at a per-bind cost, and risks zeroing GPU-modified bytes whose slot is correct but whose upload was legitimately elided (written-memo hits). Revisit only if §10 validation shows recycled-tenant reads with no repair line.
- **P3 `EXIT` after bounded retries:** fail-fast is the codebase idiom for unadmitted ranges (`RequestRange` already `EXIT`s) and is strictly better than executing against unbound sparse; if validation shows this firing under recoverable pressure, the follow-up is to widen give-back relief inside the retry loop rather than returning the offset.
- **WaitIdle settle cost:** under sustained starvation every `Obtain*` in an episode can pay a binder settle (bounded by `Recover`'s grace + 3 retries). Binder `Recover` already logs starvation; watch for obtain-path stalls in validation.
- **Deferred-scan timing (P4 residual):** the explicit drain records the fault-process dispatch now, but `CacheFaultedMemory` still runs deferred; a consumer dispatch recorded in the same tick *before* the host scan runs relies on the submit gate ordering (fault dispatch → upload copies → consumer, all in-stream). If validation still shows first-read-zero HackNotices, the escalation is a synchronous scan (`Process(..., before_eviction=true)`-style) gated on the same ring intersection.

### Validation recipe for main (NO build performed in this workstream — main builds)

1. Build `experimental/engine-native-backend` with this diff; confirm clean compile (watch: the function-local `thread_local` + guard in `DrainFaultsIfRefaulted`, `fmt` bool formatting in the drain/repair logs, `[[nodiscard]]` on the new public API — in-tree callers cast to void). Run `KytyShim` `MirrorWindows`/`BufferCachePages` if available.
2. 600 s seed-10 run (same title/config as §8/§9). Expectations: **zero** `not bound after request` spoiled-bind lines and zero `still had bound blocks when rehomed` lines in a clean run; `drained fault buffer before span sync` lines only under genuine refault pressure (≤1/s); zero `repaired stale residency slot` lines unless a move/drop/FreeWindow divergence actually occurs (any such line names the address — check it against §6 watchpoints); `fb3c`-class wedges (`fb3ca6c727da6121`, `817d9d2f8e73938d`) gone or changed in shape. Hard gates: no new `EXIT`, no ring timeout attributable to a `WaitIdle` settle (bind-stall lines in breadcrumbs would name `EnsureRangeBoundAfterRequest`).
3. Discriminators if it still wedges: spoiled-bind line firing ⇒ pressure ceiling (P3) is the live arm — check `could not allocate` counts; drain lines + wedge ⇒ refaults are real but the deferred scan lands after the consumer (escalate per residual above); repair lines + wedge ⇒ window rehomes are happening with residency divergence (guestMirror side); none of the new lines + wedge ⇒ remaining arm is P1/P5 (§6 watchpoints), not P3/P4/P6.
