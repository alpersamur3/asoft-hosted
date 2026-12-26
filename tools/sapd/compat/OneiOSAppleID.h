// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (commit 9f681c3358, merged in 90764160f4).
// Store sign-in and download hooks ported from DenialOfGravity/ios-redfin (phone/store/sapd/libmescal.m), MIT License, Copyright (c) 2026 dipa-studio. https://github.com/DenialOfGravity/ios-redfin
#pragma once

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

#include "OneiOSCompatLogic.h"

unsigned oneios_appleid_roles_for_process(const char *progname);
BOOL oneios_appleid_should_bypass_fairplay_agent(BOOL kernelHasFairPlayBridge, const char *envOverride);
CFDictionaryRef oneios_appleid_downgrade_keychain_attributes(CFDictionaryRef attributes);
NSArray *oneios_appleid_absinthe_requests(void);
BOOL oneios_appleid_activate_keychain_classes(Class acdKeychain, Class acdKeychainManager, NSError **error);
BOOL oneios_appleid_activate_bag_shim(Class bagShim, Class bagValueClass, Class failingBagValueClass, NSError **error);
BOOL oneios_appleid_activate_fairplay_agent(Class userAgent, NSError **error);
BOOL oneios_appleid_activate_store_signing(Class ssvFairPlaySAPSession, NSError **error);
BOOL oneios_appleid_activate_store_user_agent(Class amsURLSession, NSError **error);
BOOL oneios_appleid_activate_storefront(Class account, Class httpURLResponse, NSError **error);
BOOL oneios_appleid_activate_reverse_push(Class purchaseProtocolHandler, Class urlRequestProperties, NSError **error);
BOOL oneios_appleid_activate_store_download(Class amsURLProtocolHandler, NSError **error);

#if ONEIOS_APPLEID_TEST
void oneios_appleid_reset_for_test(void);
#endif
