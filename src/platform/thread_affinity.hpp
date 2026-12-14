#pragma once

#include <cstdint>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace pipensx {

// Horizon OS does not migrate threads off Core 0 (the Borealis UI/NVN thread)
// automatically, and std::thread inherits Core 0 and default priority (0x2C).
// Pin background workers to Core 1 (network/IO) or Core 2 (install/crypto/misc)
// with a lower priority (higher numeric value) so UI rendering stays responsive
// and download/install stages can run in parallel across cores.
inline void configureBackgroundThread(int preferredCoreOrdinal,
                                      uint32_t priority = 0x34) {
#ifdef __SWITCH__
    s32 preferredCore = -1;
    u64 affinityMask = 0;
    if (R_SUCCEEDED(svcGetThreadCoreMask(&preferredCore, &affinityMask,
                                         CUR_THREAD_HANDLE))) {
        s32 targetCore = -1;
        int remaining = preferredCoreOrdinal;
        for (s32 core = 0; core < 4; ++core) {
            if ((affinityMask & (1ULL << core)) == 0)
                continue;
            targetCore = core;
            if (remaining == 0)
                break;
            --remaining;
        }
        if (targetCore >= 0 && targetCore != preferredCore) {
            svcSetThreadCoreMask(CUR_THREAD_HANDLE, targetCore,
                                 static_cast<u32>(affinityMask));
        }
    }
    svcSetThreadPriority(CUR_THREAD_HANDLE, priority);
#else
    (void)preferredCoreOrdinal;
    (void)priority;
#endif
}

} // namespace pipensx
