# libSceSaveData.native

## add Silent stubs

- [sceSaveDataCheckIpmiIfSize, sceSaveDataDebug, sceSaveDataDebugCheckBackupData, sceSaveDataDebugCleanMount, sceSaveDataDebugCompiledSdkVersion, sceSaveDataDebugCreateSaveDataRoot, sceSaveDataDebugProspero, sceSaveDataDebugRemoveSaveDataRoot, sceSaveDataDebugTarget](../../../core/libs/prx/libSceSaveData.native/Export.cpp) return `0` unconditionally with parameterless import-resolution signatures (`GuestSaveDataSearch` exercises their `0` return); console signatures and debug/IPMI behavior are unverified. Closes when: retail console signatures and behaviors (or verified unsupported errors) are measured and implemented.
