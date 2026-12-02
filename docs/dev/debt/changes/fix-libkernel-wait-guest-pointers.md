# libkernel

## add Functional

- [sceKernelWaitSema](../../../core/libs/prx/libkernel/Semaphore/src/Semaphore.cpp), [sceKernelWaitEventFlag and sceKernelPollEventFlag](../../../core/libs/prx/libkernel/EventFlag/src/EventFlag.cpp) (libkernel) - unreadable non-null wait timeouts and unwritable result or remaining-time pointers return `SCE_KERNEL_ERROR_EFAULT` as host-safety fallbacks; console behavior for these invalid pointers is unmeasured. A fast successful wait still ignores its timeout pointer. If a caller makes an output unwritable after a wait queues, the wait can consume a semaphore token or event before its checked output fails.
