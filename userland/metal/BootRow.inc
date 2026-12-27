// SPDX-License-Identifier: MIT
//
// ASoftware: the boot timing rows of the rt bridge. Appended to the Metal plug-in's NativeAdrenoMetalPlugin.mm by
// `oneios-tool build guest metal` (stage), before ShaderCacheRow.inc, whose reporter starts it (`asoft_shcache_row_start`
// calls `asoft_boot_row_start` where a process gets its device: the render server's path and a client's). The figures are the
// bridge's (userland/metal/rt/bridge/src/boottime.rs): wall-clock time in the calls a process makes to start up.
//
// What it logs, per Metal process, six text rows of at most 63 characters (the kernel's oneios-gpu-text lines in xnuhost.log)
// and the same text through os_log ("ASOFT boot: ..." in iOS's log), 33 s and again 110 s after the device is made:
//   BT dev 1731ms lib 12/904ms fn 340/312ms     the device's open (driver, rt's device, the cache's open), the libraries
//                                               read (count/ms) and the functions made (count/ms)
//   BT rp 73/3104ms max 412ms cp 5/203ms        render pipeline states made (count/ms in the calls, the longest) and compute ones
//   BT rp1 +2301ms rpN +6012ms c1 +5906ms dev +1731ms
//                                               milliseconds since the process's first call into the bridge: the first render
//                                               pipeline began, the last ended, the first command buffer was committed, the
//                                               device's open ended ("-": not yet; each as +123ms)
//   BT open drv 120 inst 40 chk 30 sh 8 dev 700 idx 20
//                                               the device's open step by step, milliseconds: the driver's dylib, the Vulkan
//                                               instance and device list, the floor check, the persistent cache's open, rt's
//                                               device (its memory and pipeline cache), the index grants
//   BT pf 5/812ms 21M warm 219f 5300K 640ms     the libraries read ahead by several threads before their parse (count/ms, MiB of
//                                               libraries; inside `lib` above) and the cache directory's files read ahead
//                                               (files, KiB, ms until the last thread ended; "running" before)
//   BT tr 3510ms made 0 ld 146 rec 73 enc 0/0ms
//                                               rt's translator: its time in this process (the pipeline states' assembly from
//                                               their lowered stages included), lowerings made, lowerings loaded, render records
//                                               read, contents made at an encode (count/ms)
// Read the render server (backboardd) of a boot with caches warm: `rp` over 4000 ms puts the boot's wait in the pipeline
// states' making; `dev` over 1000 ms in the open; `c1` far past `rpN` in something else (the display's own start). The rows are
// spaced 4 s apart with ShaderCacheRow.inc's, which the kernel's one-row text slot also needs.
#include <atomic>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <unistd.h>

extern "C" size_t nmb_boot_row(unsigned index, char *out, size_t size) __attribute__((weak));

namespace publish {

extern "C" void asoft_boot_row_start(Gpu *gpu) {
    if (!&nmb_boot_row) return;
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    std::thread([gpu] {
        pthread_setname_np("boot-reporter");
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        for (unsigned round = 0; round < 2; ++round) {
            sleep(round ? 53 : 33);   // 33 s after the device, then 110 s: the cache reporter's rows (15 s to 31 s, then 91 s) are not stepped on
            for (unsigned index = 0; index < 6; ++index) {
                char row[72] = {};
                if (!nmb_boot_row(index, row, sizeof row) || !row[0]) continue;
                os_log(OS_LOG_DEFAULT, "ASOFT boot: %{public}s", row);
                if (gpu) streamText(*gpu, row);
                sleep(4);
            }
        }
    }).detach();
}

}  // namespace publish
