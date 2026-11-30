# kyty

## add Functional

- [R8_UINT image atomics](../../../core/kyty/graphics/host_gpu/renderer/pipeline/descriptors.cpp) (Kyty) - a tracked R8_UINT storage resource is supported only when every merged use is IMAGE_ATOMIC_OR32. Other atomic opcodes or mixed image reads and writes on that resource fail specialization. Direct bindings with DCC decode uniform 0x00 as zero and mark it uncompressed, matching the sampled clear path; uniform 0xFF is already uncompressed. Candidate bindings and other or mixed codes remain unsupported. Promoted aliases require the same single-sample guest layout and DCC controls. Console behavior and a retail run are unverified.
