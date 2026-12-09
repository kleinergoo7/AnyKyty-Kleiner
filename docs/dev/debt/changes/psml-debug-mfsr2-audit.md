# libScePsml_debug

## add Unknown function info

- [`scePsmlMfsr2CreateContext`, `scePsmlMfsr2CreateSharedResources`, `scePsmlMfsr2GetContextInitRequirement`, `scePsmlMfsr2GetDispatchPackets`, `scePsmlMfsr2GetDispatchPacketsSizeInDwords`, `scePsmlMfsr2GetSharedResourcesInitRequirement`, `scePsmlMfsr2ReleaseContext` and `scePsmlMfsr2ReleaseSharedResources`](../../../core/libs/prx/libScePsml_debug/Export.cpp) (libScePsml_debug) - each unconditionally returns `Mfsr2ErrorNotInitialized` (`0x8A8A0001`) without inspecting its arguments because only a non-Trinity console without PSSR is modelled and `scePsmlMfsr2Init` never initializes. Post-init resource/context requirements, `0x800`-dword dispatch sizes, and command packet emission are unimplemented and only reached if `sceKernelIsTrinityMode` returns nonzero. Closes when: Trinity/PSSR mode and `scePsmlMfsr2Init` are implemented and these 8 MFSR2 exports implement full post-init behavior.
