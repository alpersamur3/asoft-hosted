// OneiOS (userland/metal/vision/xros-compat.h): the macOS SDK's headers, compiled for a visionOS target.
//
// The build has no visionOS SDK, only the macOS 27.2 SDK's headers (build.sh, IOS_SDK). Its availability annotations list
// macosx, ios, tvos and watchos but not visionos, and clang for an xros target then marks every declaration that names ios and not
// visionos "unavailable on visionOS" (an error at the first use, in sys/_types/_fd_def.h already). The Xcode visionOS SDK's headers
// name visionos next to ios; Apple's clang reads iOS's line for visionOS. Here the ios annotations are read as visionOS ones: the
// per-platform macros of AvailabilityInternal.h say visionos where they say ios. Only what the headers say about availability changes;
// no declaration, no type and no TARGET_OS_ macro does. xros-clang (build.sh) puts this file in front of every C, C++ and
// Objective-C compile of the visionOS build with `-include`.
#pragma once
#include <Availability.h>
#include <AvailabilityMacros.h>
#undef __API_AVAILABLE_PLATFORM_ios
#undef __API_DEPRECATED_PLATFORM_ios
#undef __API_OBSOLETED_PLATFORM_ios
#define __API_AVAILABLE_PLATFORM_ios(x) visionos,introduced=1.0
#define __API_DEPRECATED_PLATFORM_ios(x,y) visionos,introduced=1.0,deprecated=y
#define __API_OBSOLETED_PLATFORM_ios(x,y,z) visionos,introduced=1.0,deprecated=y,obsoleted=z

// The same for the older macros: CoreFoundation's and Foundation's CF_/NS_ ones name ios directly in an attribute, and the
// __OSX_AVAILABLE_ family of Availability.h pastes an ios version into __AVAILABILITY_INTERNAL__IPHONE_x.
#include <CoreFoundation/CFAvailability.h>
#define __XROS_AVAIL(v) __attribute__((availability(visionos,introduced=1.0)))
#undef CF_AVAILABLE
#undef CF_AVAILABLE_IOS
#undef CF_DEPRECATED
#undef CF_DEPRECATED_IOS
#define CF_AVAILABLE(_mac, _ios) __attribute__((availability(visionos,introduced=1.0)))
#define CF_AVAILABLE_IOS(_ios) __attribute__((availability(visionos,introduced=1.0)))
#define CF_DEPRECATED(_macIntro, _macDep, _iosIntro, _iosDep, ...) __attribute__((availability(visionos,introduced=1.0,deprecated=_iosDep,message="" __VA_ARGS__)))
#define CF_DEPRECATED_IOS(_iosIntro, _iosDep, ...) __attribute__((availability(visionos,introduced=1.0,deprecated=_iosDep,message="" __VA_ARGS__)))

// The legacy families of Availability.h. __OSX_AVAILABLE_STARTING(_osx, _ios) pastes its iOS version into
// __AVAILABILITY_INTERNAL__IPHONE_x, an attribute naming ios: here it is visionOS's "available" when the iOS version is a
// version and "unavailable" when it is __IPHONE_NA (an API that iOS does not have); a deprecation version is not carried
// over. __OS_AVAILABILITY(_target, ...) (the __IOS_AVAILABLE, __IOS_PROHIBITED ... macros) has its ios target named visionos.
#define __XROS_PROBE___IPHONE_NA ~,1
#define __XROS_SECOND(a, b, ...) b
#define __XROS_IS_NA(...) __XROS_SECOND(__VA_ARGS__, 0, 0)
#define __XROS_AVAIL_1 __attribute__((availability(visionos,unavailable)))
#define __XROS_AVAIL_0 __attribute__((availability(visionos,introduced=1.0)))
#define __XROS_PICK_(n) __XROS_AVAIL_##n
#define __XROS_PICK(n) __XROS_PICK_(n)
#define __XROS_LEGACY_(probe) __XROS_PICK(__XROS_IS_NA(probe))
#undef __OSX_AVAILABLE_STARTING
#undef __OSX_AVAILABLE_BUT_DEPRECATED
#undef __OSX_AVAILABLE_BUT_DEPRECATED_MSG
// (each pastes its _ios argument itself: an argument that is not next to ## is macro-expanded first, __IPHONE_NA to 99999)
#define __OSX_AVAILABLE_STARTING(_osx, _ios) __XROS_LEGACY_(__XROS_PROBE_##_ios)
#define __OSX_AVAILABLE_BUT_DEPRECATED(_osxIntro, _osxDep, _iosIntro, _iosDep) __XROS_LEGACY_(__XROS_PROBE_##_iosIntro)
#define __OSX_AVAILABLE_BUT_DEPRECATED_MSG(_osxIntro, _osxDep, _iosIntro, _iosDep, _msg) __XROS_LEGACY_(__XROS_PROBE_##_iosIntro)
#define __XROS_T_ios visionos
#define __XROS_T_macosx macosx
#define __XROS_T_macos macos
#define __XROS_T_tvos tvos
#define __XROS_T_watchos watchos
#define __XROS_T_bridgeos bridgeos
#define __XROS_T_driverkit driverkit
#define __XROS_T_visionos visionos
#define __XROS_T_macCatalyst macCatalyst
#define __XROS_T_swift swift
#undef __OS_AVAILABILITY
#undef __OS_AVAILABILITY_MSG
#define __OS_AVAILABILITY(_target, _availability) __attribute__((availability(__XROS_T_##_target,_availability)))
#define __OS_AVAILABILITY_MSG(_target, _availability, _msg) __attribute__((availability(__XROS_T_##_target,_availability,message=_msg)))
