# kyty

## add Functional

- [R8_UINT image atomics](../../../core/kyty/graphics/host_gpu/renderer/pipeline/descriptors.cpp) (Kyty) - a tracked R8_UINT storage resource is supported only when every merged use is IMAGE_ATOMIC_OR32. Other atomic opcodes or mixed image reads and writes on that resource fail specialization. Metadata-compressed R8 and overlapping promoted R8 layouts throw unless the alias has the exact same uncompressed, single-sample R8_UINT guest layout. Console behavior is unmeasured.
