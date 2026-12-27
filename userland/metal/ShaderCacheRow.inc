// SPDX-License-Identifier: MIT
//
// ASoftware: the switch of the persistent shader and pipeline cache, and the rows a verifier reads it by. Appended to the Metal
// plug-in's NativeAdrenoMetalPlugin.mm by `oneios-tool build guest metal` (stage), as CommandPoolRow.inc is; `ios
// metal-stage-edit` declares asoft_shcache_row_start near the top of the plug-in and calls it where a process gets its device
// (the render server's path and a client's), next to the command pool row's start. The cache itself is the rt bridge's
// (userland/metal/rt/bridge/src/shcache.rs): the directory rt keeps its lowerings and its VkPipelineCache blob in, keyed by
// the runtime's build, capped, probed for writing, and left out where the switch says so.
//
// Switches (boot-args-add=... in the image set's xnuhost.conf, or `--set boot-args-add=...` for one run):
//   asoft-shcache=0        no cache files at all in any Metal process: nothing is read from or written to the cache directory
//                          (every pipeline is made again at every start, the cold-boot cost). 1, the default, keeps it on.
//   asoft-shcache-cap=N    MiB, 16..4096, default 256: half bounds the lowerings, half the pipeline blobs, per process.
//   asoft-warm=0           no read-ahead: the cache directory's files and the big libraries' pages are read when the process asks for
//                          them, not before (an A/B of the first frame's time; the default, 1, reads them ahead on threads of their own).
//
// What it logs, per Metal process, at most 63 characters a text row (the kernel's oneios-gpu-text lines in xnuhost.log) and
// the same text through os_log ("ASOFT shcache: ..." in iOS's log):
//   SC loaded 15800000 B / 1043 entries b01234567   once, 15 s after the device: what the directory held at the open (bytes,
//                                                   entries: lowerings, records, blobs) and the build key; "~" the scan is
//                                                   still running
//   SC hit 812 miss 12 rec 230/2 pipe 345/3.2s saved 3407872 B
//                                                   hit: lowerings taken from the directory; miss: made by the translator;
//                                                   rec: render records read/stale; pipe: VkPipelines made / seconds in the
//                                                   driver; saved: bytes written to the directory so far
//   SC pc 7.3M grew 1.2M seedmiss 0 drop 0 skip 0/0 repl 0
//                                                   the driver cache's size, its growth since the open, creations before the
//                                                   blob was seeded, writes dropped, looks/writes skipped, caches replaced
//   SC dir group com.apple.lsd.iconscache/iconservicesagent
//                                                   where the directory is: kept (the one the plug-in gave), home or group
//                                                   (moved off a temporary directory that a boot empties: the home's or a
//                                                   system group container's Library/Caches/com.asoft.m2v), temp (it is
//                                                   temporary and nothing better could be written: one boot only)
//   SC off (asoft-shcache=0) | SC denied errno 13 (memory only) | SC nodir (memory only)
// Rows after the first go out every 60 s (every 5 minutes after ten) while a figure moved. Each row is followed by 4 s of
// quiet: the kernel keeps the latest text row only, and a sample must catch every one.
#include <atomic>
#include <os/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>

__attribute__((constructor)) static void asoftShcacheSwitch() {
    char args[1024] = {};
    size_t size = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0)) return;
    char said[96] = {};
    for (const char *at = strstr(args, "asoft-shcache"); at; at = strstr(at + 1, "asoft-shcache")) {
        if (at != args && at[-1] != ' ') continue;
        if (!strncmp(at, "asoft-shcache=", 14)) {
            const char value = at[14];
            if ((value == '0' || value == '1') && (at[15] == 0 || at[15] == ' ')) {
                setenv("ASOFT_SHCACHE", value == '0' ? "0" : "1", 1);
                strlcat(said, value == '0' ? "asoft-shcache=0 " : "asoft-shcache=1 ", sizeof said);
            }
        } else if (!strncmp(at, "asoft-shcache-cap=", 18)) {
            char digits[8] = {};
            size_t n = strspn(at + 18, "0123456789");
            if (n > 0 && n < sizeof digits && (at[18 + n] == 0 || at[18 + n] == ' ')) {
                memcpy(digits, at + 18, n);
                setenv("ASOFT_SHCACHE_CAP_MIB", digits, 1);
                strlcat(said, "asoft-shcache-cap=", sizeof said);
                strlcat(said, digits, sizeof said);
            }
        }
    }
    for (const char *at = strstr(args, "asoft-warm="); at; at = strstr(at + 1, "asoft-warm=")) {
        if (at != args && at[-1] != ' ') continue;
        const char value = at[11];
        if ((value == '0' || value == '1') && (at[12] == 0 || at[12] == ' ')) {
            setenv("ASOFT_WARM", value == '0' ? "0" : "1", 1);
            strlcat(said, value == '0' ? "asoft-warm=0 " : "asoft-warm=1 ", sizeof said);
        }
    }
    if (said[0]) os_log(OS_LOG_DEFAULT, "ASOFT shcache switches: %{public}s", said);
}

extern "C" size_t nmb_shcache_row(unsigned index, char *out, size_t size) __attribute__((weak));

namespace publish {

extern "C" void asoft_shcache_row_start(unsigned port) {
    if (!&nmb_shcache_row) return;
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    Gpu *gpu = makeGpu(port);   // null: the rows go to the iOS log only
    asoft_boot_row_start(gpu);  // BootRow.inc (included before this file): the boot timing rows, at their own times
    std::thread([gpu]{
        pthread_setname_np("shcache-reporter");
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        char shown[4][72] = {};
        sleep(15);
        for (unsigned tick = 0;; ++tick) {
            for (unsigned index = 0; index < 4; ++index) {
                char row[72] = {};
                // The open's own row waits for the scan of the directory (a few seconds), but not for ever.
                for (unsigned wait = 0; index == 0 && tick == 0 && wait < 20 && !nmb_shcache_row(0, row, sizeof row); ++wait) sleep(1);
                if (!nmb_shcache_row(index, row, sizeof row) || !row[0]) continue;
                if (!strcmp(row, shown[index])) continue;
                strlcpy(shown[index], row, sizeof shown[index]);
                os_log(OS_LOG_DEFAULT, "ASOFT shcache: %{public}s", row);
                if (gpu) streamText(*gpu, row);
                sleep(4);
            }
            sleep(tick < 10 ? 60 : 300);
        }
    }).detach();
}

}  // namespace publish
