# libSceTtsEngine

## add Unknown function info

- [sceTtsEngineClear, sceTtsEngineGetAudio, sceTtsEngineSetDepth, sceTtsEngineSetPitch, sceTtsEngineSetSpeed, sceTtsEngineSetText, sceTtsEngineSetVolume, sceTtsEngineUnknown00 and sceTtsEngineUnknown01](../../../core/libs/prx/libSceTtsEngine/Export.cpp) - parameterless import-resolution placeholders (`ULO80qzqyLo` and `BGb-DqWHvH8` for the two unknown NID exports) that unconditionally return `SCE_TTS_ENGINE_ERROR_NOT_INITIALIZED` (`0x81A10004`) without reading arguments, matching the firmware 13.42 uninitialized engine pointer check while `sceTtsEngineInitialize` throws `NotImplemented_nid_no_patch`. Signatures, parameter layouts, and post-init speech synthesis behavior remain unknown. Closes when: TTS engine initialization, ABI contracts for synthesis and parameters, and runtime tests are implemented.
