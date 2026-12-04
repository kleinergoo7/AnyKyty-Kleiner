# Modern GuestMirror host-memory staging fallback (CPU-only implementation)

Status: source-complete, `git diff --check` clean; not built and not run on a GPU.

## Environment switches

- `KYTY_GUEST_MIRROR_STAGING=1` opts in to the staging fallback. Unset or `0` keeps the historical
  zero-copy-only behavior. This is the new reversible switch.
- `KYTY_IMPORT_HOST_POINTER=0` and `KYTY_IMPORT_DMABUF=0` keep their existing meaning: only an
  explicit `0` disables that import path. Either path may be disabled independently; staging still
  applies to pieces that the remaining path cannot import.
- `KYTY_HOST_IMPORT_AUDIT=1` adds the new `staging_*` fields to the existing `[kyty-host-import]`
  line; `KYTY_DEVICE_MEMORY_REPORT=0` remains the RADV failed-import-report workaround and is
  unchanged by this work.

## Import-chain validation

`ValidateImportChain` now also requires a non-null, first-in-chain `VkMemoryAllocateFlagsInfo`
built locally, alongside the existing checks of `sType`, `pNext` depth/cycles, duplicate nodes,
`handleType`, host-pointer alignment, fd value, allocation size and memory-type index. Static
asserts pin the `sType`/`pNext` prefix layout used for the ABI-safe chain walk. `ImportPieceDirect`
additionally rejects null/overflowing host and guest ranges, releases a Windows sparse alias on
the host-pointer-unavailable path, and refuses a piece whose driver-reported device address is
zero. The DMA-BUF fd stays owned by the local RAII wrapper until `vkAllocateMemory` succeeds; only
then is it marked transferred, matching the Vulkan fd-import ownership rule.

## Fallback behavior and lifetime

`ImportPiece` first tries the existing direct import (DMA-BUF for populated backing, else host
pointer). If that fails for any reason, and staging is enabled and capable (VMA allocator, mapped
upload ring, device-local memory type, usable queue, command buffer being recorded), it allocates
a device-local `VkBuffer` with storage/BDA/transfer-src/transfer-dst usage, copies the guest bytes
through the existing host-visible `StreamBuffer` in page-sized chunks (the stream buffer handles
non-coherent atom alignment, flush and reuse watches), and returns that buffer's validated device
address. The copy is recorded before `Publish` writes the page-table entry, so residency and
`Lookup` see a ready buffer. The staging buffer is kept alive by `Imported::staged` until normal
`Forget`/retire/teardown destruction; destruction waits for the recorded tick unless the view is
already closed. Audit, `MemoryTelemetry::imported`, `Stats.staged`/`staged_bytes`, refusal counters
and the generation bump all use the existing paths; a staging piece is a normal resident `m_imports`
entry, so `ForEachSource` can still copy it into the mirror.

## Verification and known risks

There is no host-view unit harness in this tree, so no new test file was added; the static asserts
and this note are the focused checks. Unverified: actual build, GPU behavior, the non-coherent
staging path, out-of-memory behavior (the `Buffer` constructor exits rather than returning a
failure), re-staging split ranges after a guest unmap, guest writes to a staged-only range becoming
stale until `Refresh`/`Claim`, and the RADV failed-import crash (still requires
`KYTY_DEVICE_MEMORY_REPORT=0`). Refusals raised by a failed direct attempt are suppressed while a
staging fallback is available, so a recovered piece is not counted as refused; if staging also
fails, `ImportStaged` refuses it through the normal logged path.
