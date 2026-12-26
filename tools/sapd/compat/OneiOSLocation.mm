// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchLocation/SwitchLocation.mm,
// commit 9f681c3358, merged in 90764160f4).
// -[CLMescalSigner initInSilo:] blocks locationd's silo waiting on fairplayd SAP initialization;
// returning nil matches locationd's own SAP-init failure path (contract identified by
// frxncyyy/ios-denniz and oosexgang/hakios-xnu-kernel).
#import "OneiOSLocation.h"

#include <objc/runtime.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

static NSError *oneios_location_error(NSString *reason)
{
    return [NSError errorWithDomain:@"org.oneios.compat.location"
                               code:1
                           userInfo:@{NSLocalizedDescriptionKey : reason}];
}

static NS_RETURNS_RETAINED id oneios_init_in_silo(__attribute__((ns_consumed)) id self, SEL selector, id silo)
{
    (void)self;
    (void)selector;
    (void)silo;
    return nil;
}

static BOOL oneios_matches_init_in_silo(Method method)
{
    if (method_getNumberOfArguments(method) != 3)
        return NO;
    char *ret = method_copyReturnType(method);
    char *arg0 = method_copyArgumentType(method, 0);
    char *arg1 = method_copyArgumentType(method, 1);
    char *arg2 = method_copyArgumentType(method, 2);
    BOOL ok = ret && arg0 && arg1 && arg2 && !strcmp(ret, "@") && !strcmp(arg0, "@") && !strcmp(arg1, ":") &&
              !strcmp(arg2, "@");
    free(ret);
    free(arg0);
    free(arg1);
    free(arg2);
    return ok;
}

BOOL oneios_location_activate_class(Class signer, NSError **error)
{
    if (!signer)
        return YES;
    SEL selector = sel_registerName("initInSilo:");
    Method method = class_getInstanceMethod(signer, selector);
    if (!method)
        return YES;
    Class superclass = class_getSuperclass(signer);
    if (superclass && method == class_getInstanceMethod(superclass, selector))
        return YES;
    if (!oneios_matches_init_in_silo(method)) {
        if (error)
            *error = oneios_location_error(@"Unexpected -[CLMescalSigner initInSilo:] ABI");
        return NO;
    }
    class_replaceMethod(signer, selector, reinterpret_cast<IMP>(oneios_init_in_silo), method_getTypeEncoding(method));
    return YES;
}

BOOL oneios_location_activate(NSError **error)
{
    return oneios_location_activate_class(objc_getClass("CLMescalSigner"), error);
}

#if !ONEIOS_LOCATION_TEST
__attribute__((constructor)) static void oneios_location_start(void)
{
    if (!oneios_location_is_target_process_c(getprogname()))
        return;
    @autoreleasepool {
        NSError *error = nil;
        if (!oneios_location_activate(&error)) {
            os_log_error(OS_LOG_DEFAULT, "OneiOSLocation: %{public}@", error);
        }
    }
}
#endif
