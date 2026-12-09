# libScePatchCheckerClient

## add Unknown function info

- [`scePatchCheckerCancel`, `scePatchCheckerCheckPatch`, `scePatchCheckerCreateHandler`, `scePatchCheckerDestroyHandler`, `scePatchCheckerGetApplicableTick`, `scePatchCheckerGetPackageInfo`, `scePatchCheckerRequestCheckPatch` and `scePatchCheckerRequestCheckPatchByType`](../../../core/libs/prx/libScePatchCheckerClient/Export.cpp) (libScePatchCheckerClient) - each unconditionally returns `SCE_PATCH_CHECKER_ERROR_NOT_INITIALIZED` (`0x80182402`), matching firmware 13.42's null-state guard before arguments are inspected, because `scePatchCheckerInitialize` throws `NotImplemented_nid_no_patch` and the client never initializes. Parameter ABIs and post-init request handling are unverified. Closes when: `scePatchCheckerInitialize` is implemented and these 8 exports implement post-init patch-checker behavior.
