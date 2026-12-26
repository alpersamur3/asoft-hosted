// SPDX-License-Identifier: MIT
//
// OneiOS: boot-argument switches for the opt-in render pipeline prewarm, opt-in async binary-archive compilation, and
// client shader-cache persistence override. Appended to NativeAdrenoMetalPlugin.mm by userland/metal/build.sh (stage),
// before any process opens its Metal device.
//
// All new prewarm features are OPT-IN (default OFF on S24 Ultra until A/B phone-tested):
//   oneios-prewarm=1           ONEIOS_PREWARM=1 (backboardd): keep render pipeline states, record descriptors in
//                              <cache>/prewarm2.log (SOURCE@SPECIALIZED keys), and prewarm on QOS_CLASS_UTILITY 20 s
//                              after the first pipeline. Default OFF.
//   oneios-prewarm-archive=1   ONEIOS_PREWARM_ARCHIVE=1 (backboardd): answer MTLPipelineOptionFailOnBinaryArchiveMiss
//                              from kept states or compile a copy asynchronously on QOS_CLASS_UTILITY so the first
//                              real draw hits a kept state. Default OFF.
//   oneios-prewarm-max=N       ONEIOS_PREWARM_MAX=N (1..16383, default 1024): cap on kept/queued pipeline states.
//   oneios-client-cache=temp   ONEIOS_CLIENT_CACHE=temp: disable the persistent $HOME/Library/Caches/<app>/m2v client
//                              cache fallback and use only confstr cache/temp directories.
#include <os/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

namespace oneios_prewarm_switches {

static bool bootWord(const char *args, const char *word) {
    const size_t length = strlen(word);
    for (const char *at = strstr(args, word); at; at = strstr(at + 1, word)) {
        const char end = at[length];
        if ((at == args || at[-1] == ' ') && (end == 0 || end == ' ')) return true;
    }
    return false;
}

static bool bootValue(const char *args, const char *key, char *out, size_t size) {
    const size_t length = strlen(key);
    for (const char *at = strstr(args, key); at; at = strstr(at + 1, key)) {
        if (at != args && at[-1] != ' ') continue;
        size_t n = strcspn(at + length, " ");
        if (n >= size) n = size - 1;
        memcpy(out, at + length, n);
        out[n] = 0;
        return true;
    }
    return false;
}

__attribute__((constructor)) static void apply() {
    char args[1100] = {};
    size_t size = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) != 0) return;
    char said[192] = {};
    auto note = [&](const char *what) {
        if (said[0]) strlcat(said, ", ", sizeof said);
        strlcat(said, what, sizeof said);
    };
    if (bootWord(args, "oneios-prewarm=1")) {
        setenv("ONEIOS_PREWARM", "1", 1);
        note("oneios-prewarm=1");
    }
    if (bootWord(args, "oneios-prewarm-archive=1")) {
        setenv("ONEIOS_PREWARM_ARCHIVE", "1", 1);
        note("oneios-prewarm-archive=1");
    }
    char most[16] = {};
    if (bootValue(args, "oneios-prewarm-max=", most, sizeof most)) {
        char *end = nullptr;
        const unsigned long n = strtoul(most, &end, 10);
        if (end != most && !*end && n > 0 && n < 16384) {
            setenv("ONEIOS_PREWARM_MAX", most, 1);
            char item[40];
            snprintf(item, sizeof item, "oneios-prewarm-max=%lu", n);
            note(item);
        }
    }
    if (bootWord(args, "oneios-client-cache=temp")) {
        setenv("ONEIOS_CLIENT_CACHE", "temp", 1);
        note("oneios-client-cache=temp");
    }
    if (said[0]) os_log(OS_LOG_DEFAULT, "OneiOS prewarm switches: %{public}s", said);
}

}  // namespace oneios_prewarm_switches
