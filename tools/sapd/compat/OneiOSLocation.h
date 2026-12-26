// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (commit 9f681c3358, merged in 90764160f4).
#pragma once

#import <Foundation/Foundation.h>

#include "OneiOSCompatLogic.h"

BOOL oneios_location_activate_class(Class signer, NSError **error);
BOOL oneios_location_activate(NSError **error);
