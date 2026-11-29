# kyty

## add Functional

- [Device-local buffer spill](../../../core/kyty/graphics/host_gpu/renderer/cache/streamBuffer.cpp) can still occupy VRAM on Windows even when it uses a non-device-local memory type; that type does not guarantee physical placement. An out-of-budget device-local or stream buffer now retries on the spill allocator with that type filter, including after the spill allocator's budgeted attempt fails, and does not retry the main allocator without its budget limit after attempting the spill. The original unbudgeted main retry remains when the spill allocator is absent or no non-device-local memory types exist; the latter also retains the final spill fallback if the main retry fails. Driver-reported device-local heap usage and cache eviction remain necessary under pressure. Closes when: driver-usage-based collection prevents VRAM exhaustion under the workload in [#315](https://github.com/simnJS/AnyPS5/issues/315).
