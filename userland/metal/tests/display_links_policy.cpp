// Compile-time tests share the policy actually used by the iOS hooks.
#define ONEIOS_DISPLAY_LINKS_POLICY_ONLY
#include "../DisplayLinks.inc"

using namespace oneios_display_links;
constexpr bool UnclassifiedSpringBoard = fallbackEligible(true, false);
constexpr bool KnownNonManager = fallbackEligible(true, true);
constexpr bool OtherProcess = fallbackEligible(false, false);
static_assert(UnclassifiedSpringBoard && !KnownNonManager && !OtherProcess);

static_assert(!fallbackFps(UnclassifiedSpringBoard, 39));
static_assert(fallbackFps(UnclassifiedSpringBoard, 40));
static_assert(fallbackFps(UnclassifiedSpringBoard, 60));
static_assert(fallbackFps(UnclassifiedSpringBoard, 119));
static_assert(!fallbackFps(UnclassifiedSpringBoard, 120));
static_assert(!fallbackFps(KnownNonManager, 60));
static_assert(!fallbackFps(OtherProcess, 60));

static_assert(fallbackRange(UnclassifiedSpringBoard, {20, 40, 40}));
static_assert(fallbackRange(UnclassifiedSpringBoard, {30, 60, 60}));
static_assert(fallbackRange(UnclassifiedSpringBoard, {60, 120, 60}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {40, 40, 40}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {60, 60, 60}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {10, 120, 10}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {15, 120, 15}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {20, 40, 60}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {60, 120, 30}));
static_assert(!fallbackRange(UnclassifiedSpringBoard, {60, 120, 120}));
static_assert(!fallbackRange(KnownNonManager, {20, 60, 60}));
static_assert(!fallbackRange(OtherProcess, {20, 60, 60}));
