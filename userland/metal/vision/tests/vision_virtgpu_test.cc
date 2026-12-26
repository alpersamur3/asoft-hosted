// Host test of VisionVirtgpu.inc: the constructor states TU_DARWIN_VIRTGPU=1 without overriding the process's own choice, says
// (once) when it was the one that chose the route, and the note is "no note" where the Turnip build has none.
// Build and run: userland/metal/vision/tests/run.sh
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
static unsigned gClientPort;
static int rows;                            // what the backboardd hook sent
static void clientFailure(unsigned, const char *, const char *) { rows++; }
}
static void (*native_bridge_metal_problem_hook)(const char *);
static const char *getprogname() { return "vision_virtgpu_test"; }
namespace turnip { static bool libraryPath(char *, size_t) { return false; } }
#define VISION_SWITCH_DIR "/tmp/vision_virtgpu_test.sw."
#include "../VisionVirtgpu.inc"
int main() {
    // the constructor ran at load: no value before and no vgpu-3d=1, so it set it and says it chose
    const char *value = getenv("TU_DARWIN_VIRTGPU");
    assert(value && !strcmp(value, "1"));
    assert(gVisionRouteForced);
    // a process's own value stays
    setenv("TU_DARWIN_VIRTGPU", "0", 1);
    visionVirtgpuDefault();
    assert(!strcmp(getenv("TU_DARWIN_VIRTGPU"), "0"));
    unsetenv("TU_DARWIN_VIRTGPU");
    visionVirtgpuDefault();
    assert(!strcmp(getenv("TU_DARWIN_VIRTGPU"), "1"));
    // no Turnip: the note says so
    assert(!strcmp(visionTurnipNote(), "no note"));
    // the route note: said once, only where the constructor chose
    visionRouteNote(1);
    assert(told && !strcmp(told, "route forced: no vgpu-3d=1 in boot-args"));
    told = nullptr;
    visionRouteNote(1);
    assert(!told);
    // not forced where the process has its own value, or where the boot arguments have vgpu-3d=1
    gVisionRouteForced = false; gVisionRouteTold = false;
    setenv("TU_DARWIN_VIRTGPU", "0", 1);
    visionVirtgpuDefault();
    assert(!gVisionRouteForced);
    unsetenv("TU_DARWIN_VIRTGPU"); publish::stubBoot = true;
    visionVirtgpuDefault();
    assert(!gVisionRouteForced);
    visionRouteNote(1);
    assert(!told);
    // the hook's counts: the null pipelines' names, the share rows and the head pose each have their own, so none of them uses up another's
    auto send = [](const char *row, int times) {
        const int before = publish::rows;
        for (int i = 0; i < times; i++) visionBackboarddHook(row);
        return publish::rows - before;
    };
    assert(send("native-metal: other", 1) == 0);
    assert(send("native-metal: wk x", 3000) == 2500);
    assert(send("native-metal: ck0 kn x", 2000) == 1500);
    assert(send("native-metal: pnull0 v x", 2000) == 1000);
    assert(send("native-metal: shx tot n1", 600) + send("native-metal: shp0 1", 600) == 1000);
    assert(send("native-metal: hmd cls1 flag1", 2000) == 1500);
    // kit 56: the census switch is off by default, a whole word in the switches file or the census-on file turns it on
    unlink(VISION_SWITCH_DIR "switches"); unlink(VISION_SWITCH_DIR "census-on");
    assert(!visionCensusRead());
    // the frame trace's rows go through (a count of their own); what was dropped is said beside its totals
    assert(send("native-metal: Fb0 on trace1 fill0", 1) == 1);
    assert(send("native-metal: nobody wants this", 14) == 0);
    assert(send("native-metal: Fb0S e0 f0 w0 x0 h0 l0", 1) == 2);
    assert(send("native-metal: Fb1:00abcd", 1000) == 898);
    auto switches = [](const char *text) {
        FILE *file = fopen(VISION_SWITCH_DIR "switches", "w");
        assert(file); fputs(text, file); fclose(file);
        return visionCensusRead();
    };
    assert(!switches("asoft-census=0 asoft-census=10 xasoft-census=1\n"));
    assert(switches("asoft-diag=0\nasoft-census=1\n"));
    assert(switches("asoft-census=1"));
    unlink(VISION_SWITCH_DIR "switches");
    { FILE *file = fopen(VISION_SWITCH_DIR "census-on", "w"); assert(file); fclose(file); }
    assert(visionCensusRead() && visionCensusRows());
    unlink(VISION_SWITCH_DIR "census-on");
    // (the general count is used up above, so the kit row is not counted here) the render server's hook
    puts("vision_virtgpu_test: ok");
    return 0;
}
