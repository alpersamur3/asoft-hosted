// SPDX-License-Identifier: MIT
//
// OneiOS: UIKit's in-process animations at the panel's rate. Appended to the Metal plug-in's NativeAdrenoMetalPlugin.mm
// by userland/metal/build.sh (stage), as DisplayWide.inc is: the plug-in is the OneiOS code that every process with a
// Metal device loads (SpringBoard, Safari, WebKit's GPU process, the posters, backboardd: oneios-gpu-text lines of the
// 2026-11-24 gpumem session).
//
// Why: the in-process animation manager (the animations an app or SpringBoard runs in its own process, a home-screen
// page settling, an app's open and close) asks its CADisplayLink for 20..120 a second, 30 preferred. On a ProMotion
// iPhone the low rate saves power; here the panel refreshes at 120 whatever is drawn, so those frames came 33 ms apart.
// Ported from UniXNU-zizhan (qiumochen/UniXNU-zizhan, userland/ui_compat18.c display_link_rates, commit 42629e5, SPDX
// MIT; itself from hakios 7caa457): their moving fps 56.7-58.4 -> 95.3, the frame interval p50 after a release 33.2 ->
// 8.3 ms (docs/evidence/2026-11-04-g298-displaylink.txt there). The animation manager's links lose the rate they ask;
// SpringBoard's fallback is limited to unclassified interactive links, including legacy 40/60 fps setters; idle
// clocks and motion effects keep their requested rates.
//
// iOS 27 (24A446's cache, `oneios-tool sym cstr`): the manager is AnimationKit's (`_TtC12AnimationKit25InProcess-
// AnimationManager`, with UIKit's nested `...InProcessAnimationManager...CADisplayBasedDisplay` and `DisplayObserver`),
// not UIKit's of iPadOS 18, so the target's class hierarchy is searched for the stable "AnimationManager" component
// (zizhan compared whole names). A link can be made three ways: +[CADisplayLink displayLinkWithTarget:selector:],
// +[CADisplayLink displayLinkWithDisplay:target:selector:] and -[CADisplay displayLinkWithTarget:selector:] (UIKit's
// display-based path, a guess from the class name): each that exists is hooked, marking is the same in all three.
//
// Switch: boot argument oneios-dl-full=0 (boot-args-add=oneios-dl-full=0 in the image set's xnuhost.conf) keeps every
// rate asked (docs/switches.md). In SpringBoard, unclassified interactive links asking a range (min >= 20,
// 30 <= preferred < 120, min < max, preferred <= max) are raised to the panel's rate even when iOS caps the request at
// 40 or 60 Hz. Unclassified legacy numeric requests from 40 through 119 fps get the same treatment. Only links without a
// recorded target class use this fallback; known non-manager targets keep their asked rate.
// The idle ranges SpringBoard links ask on a still screen (10..120, 10 and
// 15..120, 15: the clock's second hand, the ambient links) keep their rate: raising them (v0.1.49) redrew a still home
// screen at 98 fps (982 flushes in 10 s, backboardd 240% CPU, 16.8 GB of copies in 10 s, the SoC at 95 C). 1 Hz clock
// links (min < 10) and fixed low-rate links (_UIMotionEffectEngine 32..32, max < 120) stay untouched as before.
//
// What it logs (iOS's log, each process that loads the plug-in; lasting, a handful of lines a process):
//   "OneiOS display links: hooked (made M fps 1 range 1)"   M: the makers hooked, of 3
//   "OneiOS display links: <process> in-process animation link at the panel's rate (asked MIN..MAX, PREF)"  the first one
//   "OneiOS display links: <process> interactive fallback at the panel's rate (asked MIN..MAX, PREF)" first fallback
//   "OneiOS display links: <process> kept: <class> asks MIN..MAX, PREF"   the first 4 other links that ask under 120: the
//                                                                         class to match if the animations stay slow
//                                                                         ("(made before the plug-in)" for the idle
//                                                                         10..120, 10 / 15..120, 15 pre-existing ones)
// nothing with oneios-dl-full=0.
// Keep the pure policy available to the host test without Apple SDK headers.
namespace oneios_display_links {
struct Range { float minimum, maximum, preferred; };   // CAFrameRateRange

static constexpr bool fallbackEligible(bool springBoard, bool hasTargetClass) {
    return springBoard && !hasTargetClass;
}

static constexpr bool fallbackFps(bool eligible, long asked) {
    return eligible && asked >= 40 && asked < 120;
}

static constexpr bool fallbackRange(bool eligible, const Range &asked) {
    return eligible && asked.minimum >= 20.0f && asked.preferred >= 30.0f && asked.preferred < 120.0f &&
           asked.minimum < asked.maximum && asked.minimum <= asked.preferred && asked.preferred <= asked.maximum;
}
}   // namespace oneios_display_links

#ifndef ONEIOS_DISPLAY_LINKS_POLICY_ONLY
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <atomic>

namespace oneios_display_links {
typedef id (*Maker)(id, SEL, id, SEL);
static Maker madeOriginal, screenMadeOriginal;
static id (*withDisplayOriginal)(id, SEL, id, id, SEL);
static void (*fpsOriginal)(id, SEL, long);
static void (*rangeOriginal)(id, SEL, Range);
static char fullKey, classKey;
static std::atomic<bool> said{false}, saidFallback{false}, saidFpsFallback{false};
static std::atomic<unsigned> kept{0};

static bool full(id link) { return link && objc_getAssociatedObject(link, &fullKey) != nil; }

static bool springBoard() {
    const char *prog = getprogname();
    return prog && !strcmp(prog, "SpringBoard");
}

// AnimationKit's private target spelling can vary across iOS builds. Match the stable AnimationManager component in the
// class hierarchy instead of requiring one exact prefix or depending on a subclass to repeat its superclass name.
static bool animationManagerTarget(id target) {
    if (!target) return false;
    for (Class cls = object_getClass(target); cls; cls = class_getSuperclass(cls)) {
        const char *name = class_getName(cls);
        if (name && strstr(name, "AnimationManager")) return true;
    }
    return false;
}

static bool springBoardUnclassified(id link) {
    return link && fallbackEligible(springBoard(), objc_getAssociatedObject(link, &classKey) != nil);
}

static void saySpringBoardFallback(const Range &asked) {
    if (saidFallback.exchange(true)) return;
    os_log(OS_LOG_DEFAULT, "OneiOS display links: %{public}s interactive fallback at the panel's rate (asked %.0f..%.0f, %.0f)",
           getprogname(), asked.minimum, asked.maximum, asked.preferred);
}

static void saySpringBoardFpsFallback(long asked) {
    if (saidFpsFallback.exchange(true)) return;
    os_log(OS_LOG_DEFAULT, "OneiOS display links: %{public}s interactive fallback at the panel's rate (fps asked %ld)",
           getprogname(), asked);
}

// Every link made after the plug-in loaded: the target's class (to name a kept link), and the mark when it is the manager's.
static id mark(id link, id target) {
    if (!link || !target) return link;
    Class of = object_getClass(target);
    objc_setAssociatedObject(link, &classKey, (id)of, OBJC_ASSOCIATION_ASSIGN);
    if (animationManagerTarget(target))   // AnimationKit's, UIKit's, and their nested classes
        objc_setAssociatedObject(link, &fullKey, (__bridge id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
    return link;
}

static void sayFirst(const Range &asked) {
    if (said.exchange(true)) return;
    os_log(OS_LOG_DEFAULT, "OneiOS display links: %{public}s in-process animation link at the panel's rate (asked %.0f..%.0f, %.0f)",
           getprogname(), asked.minimum, asked.maximum, asked.preferred);
}

static void sayKept(id link, const Range &asked) {
    const bool low = (asked.maximum > 0 && asked.maximum < 120) || (asked.preferred > 0 && asked.preferred < 120);
    if (!low || kept.load() >= 4 || kept.fetch_add(1) >= 4) return;
    Class of = (Class)objc_getAssociatedObject(link, &classKey);
    os_log(OS_LOG_DEFAULT, "OneiOS display links: %{public}s kept: %{public}s asks %.0f..%.0f, %.0f", getprogname(),
           of ? class_getName(of) : "(made before the plug-in)", asked.minimum, asked.maximum, asked.preferred);
}

static id made(id self, SEL selector, id target, SEL action) { return mark(madeOriginal(self, selector, target, action), target); }
static id withDisplay(id self, SEL selector, id display, id target, SEL action) {
    return mark(withDisplayOriginal(self, selector, display, target, action), target);
}
static id screenMade(id self, SEL selector, id target, SEL action) { return mark(screenMadeOriginal(self, selector, target, action), target); }

static void fps(id self, SEL selector, long asked) {
    if (full(self)) {
        sayFirst(Range{float(asked), float(asked), float(asked)});
        asked = 0;
    } else if (fallbackFps(springBoardUnclassified(self), asked)) {
        saySpringBoardFpsFallback(asked);
        asked = 0;
    } else {
        sayKept(self, Range{float(asked), float(asked), float(asked)});
    }
    fpsOriginal(self, selector, asked);
}

static void range(id self, SEL selector, Range asked) {
    if (full(self)) {
        sayFirst(asked);
        asked = Range{0, 0, 0};   // CAFrameRateRangeDefault: the display's own rate
    } else if (fallbackRange(springBoardUnclassified(self), asked)) {
        saySpringBoardFallback(asked);
        asked = Range{0, 0, 0};
    } else {
        sayKept(self, asked);
    }
    rangeOriginal(self, selector, asked);
}
}   // namespace oneios_display_links

__attribute__((constructor)) static void oneiosDisplayLinks() {
    using namespace oneios_display_links;
    if (!strcmp(getprogname(), "backboardd")) return;   // the render server runs no UIKit animations
    char args[1024] = {};
    size_t size = sizeof(args) - 1;
    if (!sysctlbyname("kern.bootargs", args, &size, nullptr, 0) && strstr(args, "oneios-dl-full=0")) return;
    Class link = objc_getClass("CADisplayLink");
    if (!link) return;
    Method f = class_getInstanceMethod(link, sel_registerName("setPreferredFramesPerSecond:"));
    Method r = class_getInstanceMethod(link, sel_registerName("setPreferredFrameRateRange:"));
    Method m = class_getClassMethod(link, sel_registerName("displayLinkWithTarget:selector:"));
    Method d = class_getClassMethod(link, sel_registerName("displayLinkWithDisplay:target:selector:"));
    Class display = objc_getClass("CADisplay");
    Method s = display ? class_getInstanceMethod(display, sel_registerName("displayLinkWithTarget:selector:")) : nullptr;
    const int makers = (m != nullptr) + (d != nullptr) + (s != nullptr);
    // Both setters and a maker, or nothing: a link marked with no setter hooked, or a setter with no marking, would be
    // half the change.
    if (!f || !r || !makers) {
        os_log(OS_LOG_DEFAULT, "OneiOS display links: not hooked (made %d fps %d range %d)", makers, f != nullptr, r != nullptr);
        return;
    }
    fpsOriginal = (void (*)(id, SEL, long))method_setImplementation(f, (IMP)fps);
    rangeOriginal = (void (*)(id, SEL, Range))method_setImplementation(r, (IMP)range);
    if (m) madeOriginal = (Maker)method_setImplementation(m, (IMP)made);
    if (d) withDisplayOriginal = (id (*)(id, SEL, id, id, SEL))method_setImplementation(d, (IMP)withDisplay);
    if (s) screenMadeOriginal = (Maker)method_setImplementation(s, (IMP)screenMade);
    os_log(OS_LOG_DEFAULT, "OneiOS display links: hooked (made %d fps 1 range 1)", makers);
}
#endif // ONEIOS_DISPLAY_LINKS_POLICY_ONLY
