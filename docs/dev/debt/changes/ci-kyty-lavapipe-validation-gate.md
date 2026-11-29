# libSceAgcDriver

## add Functional

- [Masked material store GPU test](../../../core/libs/prx/libSceAgcDriver/KytyShim/tests/MaskedMaterialStore.cpp) passes on Ubuntu 26.04 llvmpipe while the 1.4.341 validation layer reports `VUID-VkShaderModuleCreateInfo-pCode-08740`: its generated SPIR-V declares `StorageBufferArrayNonUniformIndexing` without the device feature enabled. The fixture's feature negotiation or shader generation needs correction. Closes when: this test runs on that layer without the VUID.
- [Indirect dispatch dimensions test](../../../core/libs/prx/libSceAgcDriver/KytyShim/tests/IndirectDispatchDimensions.cpp) passes on Ubuntu 26.04 llvmpipe while the 1.4.341 validation layer reports `VUID-vkCmdPipelineBarrier-srcAccessMask-02815`: a barrier pairs `HOST_WRITE` access with an `ALL_COMMANDS` source stage. The exact barrier path and correction remain unverified. Closes when: this test runs on that layer without the VUID.
