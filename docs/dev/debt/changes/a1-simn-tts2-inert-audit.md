# libSceTextToSpeech2

## add Silent stubs

- [sceTextToSpeech2GetSystemStatus, sceTextToSpeech2GetSpeechStatus](../../../core/libs/prx/libSceTextToSpeech2/Export.cpp) unconditionally return `SCE_KERNEL_ERROR_EOPNOTSUPP` (`0x8002002D`) without reading or writing `status` because no host speech synthesis engine is present. Closes when: a speech synthesis backend or console-measured null/unwritable pointer and status-query contract is implemented and tested.
