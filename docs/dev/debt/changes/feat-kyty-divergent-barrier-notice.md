# kyty

## add Functional

- [S_BARRIER control flow](../../../core/kyty/graphics/shader/recompiler/ir/passes/BarrierUniformity.cpp) (kyty recompiler) reports possible workgroup divergence when a guest barrier is control-dependent on a branch not proven constant. This is an upper bound: a runtime condition uniform across the workgroup may also be reported. The emitter still writes `OpControlBarrier` without enforcing Vulkan's dynamic-uniformity rule. The two-wave divergent fixture is compiled and validated as SPIR-V but is not dispatched. Closes when: barrier control is proven workgroup-uniform or lowered with equivalent workgroup semantics and tested on a Vulkan GPU.
