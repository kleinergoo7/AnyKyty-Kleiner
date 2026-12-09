# libSceIpmi

## remove [libSceIpmi no-op handlers]

## remove [libSceIpmi config estimators and empty queries]

## add Unknown function info

- [_ZN4IPMI6ClientD1Ev, _ZN4IPMI6ClientD2Ev, _ZN4IPMI6ServerD1Ev, _ZN4IPMI6ServerD2Ev, _ZN4IPMI7SessionD1Ev, _ZN4IPMI7SessionD2Ev, _ZN4IPMI6Server12EventHandlerD1Ev and _ZN4IPMI6Server12EventHandlerD2Ev](../../../core/libs/prx/libSceIpmi/PendingExports.cpp) (libSceIpmi) - non-deleting D1/D2 destructors implemented from the 11.00 module, where each body is a single `ret`; they take the object pointer and leave it untouched. Closes when: measured on a console.

- [_ZN4IPMI6Server12EventHandler15onSessionKilledEPNS_7SessionE, _ZN4IPMI6Server12EventHandler20onSyncMethodDispatchEPNS_7SessionEjPKNS_8DataInfoEjPNS_10BufferInfoEj, _ZN4IPMI6Server12EventHandler20onSyncMethodDispatchEPNS_7SessionEjPvmmS4_m, _ZN4IPMI6Server12EventHandler21onAsyncMethodDispatchEPNS_7SessionEjjPKNS_8DataInfoEj and _ZN4IPMI6Server12EventHandler21onAsyncMethodDispatchEPNS_7SessionEjjPvmS4_m](../../../core/libs/prx/libSceIpmi/PendingExports.cpp) (libSceIpmi) - default `EventHandler` callbacks implemented from the 11.00 module, where each body is a single `ret`; they take the object pointer and leave it untouched. Closes when: measured on a console.

- [_ZN4IPMI6Client6Config24estimateClientMemorySizeEv, _ZN4IPMI7Session6Config25estimateSessionMemorySizeEv and _ZNK4IPMI6Server6Config29estimateTempWorkingMemorySizeEv](../../../core/libs/prx/libSceIpmi/PendingExports.cpp) (libSceIpmi) - memory estimators implemented from the 11.00 module: `Session::Config::estimateSessionMemorySize` returns 0, `Client::Config::estimateClientMemorySize` returns 0x1000, and `Server::Config::estimateTempWorkingMemorySize` returns `max(field0 + 0x100, field1 + 0x100)`. Closes when: measured on a console.

- [_ZN4IPMI4impl10ClientImpl12tryGetResultEjPiPvPmm, _ZN4IPMI4impl10ClientImpl17invokeAsyncMethodEjPKvmPjPKNS_6Client12EventNotifeeE and _ZN4IPMI4impl11SessionImpl11tryDispatchEPvm](../../../core/libs/prx/libSceIpmi/Export.cpp) (libSceIpmi) - non-blocking queries implemented from the 11.00 module: `ClientImpl::tryGetResult` (`PvPmm` overload), `ClientImpl::invokeAsyncMethod` (`PKvm` overload) and `SessionImpl::tryDispatch` return 0 without touching the object. Closes when: IPMI client/session dispatch is implemented and measured on a console.
