
// ASoftware: the switches of the bridge on metal2vulkan-rt for the Mac, set once as the plug-in loads, before any device is
// made. Appended to the staged macOS class by userland/metal/macos/build.sh `stage`. iOS's file is
// userland/metal/rt/RtSwitches.inc (QuartzCore options, boot-args, a table of iOS's processes); the Mac takes from it what
// the runtime and this Turnip were run with there, the render server and a client told apart the same way:
//   TU_DEBUG=nocb                     no concurrent binning: Turnip's autotuner chooses GMEM or sysmem per pass
//                                     (turnip-gmem-mutable-swap.patch), the setting iOS 27 runs this Turnip with.
//   WindowServer (the render server)  surplus idle blocks age 2 s (METAL2VULKAN_IDLE_MS) and are capped at 96 MiB per
//                                     memory class (METAL2VULKAN_IDLE_MAX_MIB), as backboardd.
//   every other process               the idle reserves are kept 1 s and not for the device's life, which is the runtime's
//                                     default (METAL2VULKAN_FREE_RESERVE_MS), and surplus idle blocks are capped at 16 MiB
//                                     per class, as an iOS client: every block is wired guest memory.
// The block unit (METAL2VULKAN_BLOCK_MIB 16, /private/var/ngpu/debug/block-mib), Turnip's BO cache and the queue priority
// stay the class's own, set as the device is made. Nothing is overwritten: a value already in the environment wins.
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

namespace asoft_mac_rt {

__attribute__((constructor)) static void macRtSwitches() {
    const char *name = getprogname();
    const bool renderServer = name && !strcmp(name, "WindowServer");
    setenv("TU_DEBUG", "nocb", 0);
    if (renderServer) {
        setenv("METAL2VULKAN_IDLE_MS", "2000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "96", 0);
    } else {
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "1000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "16", 0);
    }
    const char *tu = getenv("TU_DEBUG");
    const char *reserve = getenv("METAL2VULKAN_FREE_RESERVE_MS");
    const char *idle = getenv("METAL2VULKAN_IDLE_MS");
    const char *idleMax = getenv("METAL2VULKAN_IDLE_MAX_MIB");
    os_log(OS_LOG_DEFAULT, "ASoftware rt switches: TU_DEBUG=%{public}s free_reserve_ms=%{public}s idle_ms=%{public}s idle_max_mib=%{public}s",
           tu ? tu : "(unset)", reserve ? reserve : "(default)", idle ? idle : "(default)", idleMax ? idleMax : "(default)");
}

}  // namespace asoft_mac_rt
