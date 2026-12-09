# libSceRazorCpu

## change markers return zero without reading labels

- [libSceRazorCpu](../../../core/libs/prx/libSceRazorCpu/Export.cpp): capture-controller registration, thread-local capture storage, marker serialization and flushing are not implemented. The host implements only the confirmed uninitialized-profiler path: `sceRazorCpuPushMarker`, `sceRazorCpuPushMarkerStatic`, and `sceRazorCpuPopMarker` return zero without reading labels or arguments, and `sceRazorCpuFlushOccurred` returns false without writing its optional output.
