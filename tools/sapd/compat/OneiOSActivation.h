// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (commit 9f681c3358, merged in 90764160f4).
#pragma once

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

#include "OneiOSCompatLogic.h"

BOOL oneios_activation_forced_answer(CFStringRef key, int *value);
CFTypeRef oneios_activation_copy_answer(CFStringRef key, BOOL active, CFTypeRef (*fallback)(CFStringRef));
BOOL oneios_activation_activate_class(Class deviceType, NSError **error);
BOOL oneios_activation_activate(NSError **error);
