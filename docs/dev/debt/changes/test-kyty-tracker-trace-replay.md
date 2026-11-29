# kyty

## add Functional

- [Tracker trace recorder](../../../core/kyty/graphics/host_gpu/trackerTrace.cpp) and [replay](../../../core/libs/prx/libSceAgcDriver/KytyShim/tests/TrackerReplay.cpp) check v2 calls, results and destructor state digests. Renderer atomic loads through `PageManager::ReadGranules()` remain untraced. On Linux, a signal reentering during chunk mapping drops its nested record to avoid self-deadlock; strict replay rejects the gap. Exit finalization does not drain active writers, and forced termination leaves an unfinalized trace. Per-method records omit object identity, so strict replay rejects overlapping tracker instances; serial replay may differ from concurrent calls. V1 traces remain inspection only. Closes when: bitmap decisions and concurrent ordering are traced, shutdown drains writers, and v1 is fully supported or retired.
