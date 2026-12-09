# libSceNpWebApi2

## add Silent stubs

- [sceNpWebApi2CheckTimeout](../../../core/libs/prx/libSceNpWebApi2/Export.cpp) (libSceNpWebApi2) - returns without side effects (`void`): `sceNpWebApi2SendRequest` fails immediately with `SCE_NP_WEBAPI2_ERROR_UNAVAILABLE` offline, so no HTTP request or timeout is active. Closes when: offline or online HTTP request timeout tracking is implemented.

- [sceNpWebApi2GetHttpResponseHeaderValue, sceNpWebApi2GetHttpResponseHeaderValueLength and sceNpWebApi2ReadData](../../../core/libs/prx/libSceNpWebApi2/Export.cpp) (libSceNpWebApi2) - return `SCE_NP_WEBAPI2_ERROR_UNAVAILABLE` without validating `request_id` or output pointers because `sceNpWebApi2SendRequest` always fails with `UNAVAILABLE` offline and no HTTP response exists. Closes when: console handle/pointer check order or HTTP response reading is measured.

# libSceNpUtility

## add Silent stubs

- [sceNpBandwidthTestAbort](../../../core/libs/prx/libSceNpUtility/Export.cpp) (libSceNpUtility) - returns `SCE_NP_ERROR_INVALID_ARGUMENT` for every `context_id` because `sceNpBandwidthTestInitStart`, `sceNpBandwidthTestInitStartDownload` and `sceNpBandwidthTestInitStartUpload` return `SCE_NP_ERROR_SIGNED_OUT` offline, leaving no active bandwidth-test context. Closes when: console error precedence for missing or active contexts is measured.
