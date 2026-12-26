// Host test of WatchVirtgpu.inc: the constructor states TU_DARWIN_VIRTGPU=1 without overriding the process's own choice, says
// (once) when it was the one that chose the route, and the note is "no note" where the Turnip build has none.
// Build and run: userland/metal/watch/tests/run.sh
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// what the plug-in's namespace publish offers the include
struct Gpu {};
static const char *told;
static void streamText(Gpu &, const char *text) { told = text; }
namespace publish {
static bool stubBoot;                       // what kern.bootargs says about vgpu-3d=1
static bool bootArgSet(const char *key) { return stubBoot && !strcmp(key, "vgpu-3d=1"); }
static Gpu *makeGpu(unsigned) { return new Gpu; }
}
namespace turnip { static bool libraryPath(char *, size_t) { return false; } }
#include "../WatchVirtgpu.inc"
int main() {
    // the constructor ran at load: no value before and no vgpu-3d=1, so it set it and says it chose
    const char *value = getenv("TU_DARWIN_VIRTGPU");
    assert(value && !strcmp(value, "1"));
    assert(gWatchRouteForced);
    // a process's own value stays
    setenv("TU_DARWIN_VIRTGPU", "0", 1);
    watchVirtgpuDefault();
    assert(!strcmp(getenv("TU_DARWIN_VIRTGPU"), "0"));
    unsetenv("TU_DARWIN_VIRTGPU");
    watchVirtgpuDefault();
    assert(!strcmp(getenv("TU_DARWIN_VIRTGPU"), "1"));
    // no Turnip: the note says so
    assert(!strcmp(watchTurnipNote(), "no note"));
    // the route note: said once, only where the constructor chose
    watchRouteNote(1);
    assert(told && !strcmp(told, "route forced: no vgpu-3d=1 in boot-args"));
    told = nullptr;
    watchRouteNote(1);
    assert(!told);
    // not forced where the process has its own value, or where the boot arguments have vgpu-3d=1
    gWatchRouteForced = false; gWatchRouteTold = false;
    setenv("TU_DARWIN_VIRTGPU", "0", 1);
    watchVirtgpuDefault();
    assert(!gWatchRouteForced);
    unsetenv("TU_DARWIN_VIRTGPU"); publish::stubBoot = true;
    watchVirtgpuDefault();
    assert(!gWatchRouteForced);
    watchRouteNote(1);
    assert(!told);
    puts("watch_virtgpu_test: ok");
    return 0;
}
