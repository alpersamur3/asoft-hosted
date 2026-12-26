// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchAppleID/SwitchActivation.mm,
// commit 9f681c3358, merged in 90764160f4).
// mobileactivationd queries development-fuse MobileGestalt keys and -[DeviceType should_hactivate]
// to short-circuit activation state to "Activated" when no Secure Enclave fuse is present, while
// letting the rest of userland see production fuses (identity-production-fuses=1).
// Leave -[MobileActivationDaemon getActivationStateWithCompletionBlock:] untouched so Apple's
// own dealwith_activation produces the NSDictionary reply format MadGate expects.
#import "OneiOSActivation.h"

#include <objc/runtime.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

#if !ONEIOS_APPLEID_TEST
extern "C" CFTypeRef MGCopyAnswer(CFStringRef key);
static BOOL oneios_activation_is_target;
#endif

static NSError *oneios_activation_error(NSString *reason)
{
    return [NSError errorWithDomain:@"org.oneios.compat.activation"
                               code:1
                           userInfo:@{NSLocalizedDescriptionKey : reason}];
}

BOOL oneios_activation_forced_answer(CFStringRef key, int *value)
{
    char name[64];
    if (!key || !value || !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8))
        return NO;
    return oneios_activation_forced_answer_cstr(name, value) != 0;
}

CFTypeRef oneios_activation_copy_answer(CFStringRef key, BOOL active, CFTypeRef (*fallback)(CFStringRef))
{
    int forced = 0;
    if (active && oneios_activation_forced_answer(key, &forced))
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &forced);
    return fallback ? fallback(key) : NULL;
}

#if !ONEIOS_APPLEID_TEST
static CFTypeRef oneios_mg_copy_answer(CFStringRef key)
{
    return oneios_activation_copy_answer(key, oneios_activation_is_target, MGCopyAnswer);
}

__attribute__((used)) static const struct {
    const void *replacement;
    const void *original;
} oneios_mg_interpose[] __attribute__((section("__DATA,__interpose"))) = {
    {reinterpret_cast<const void *>(oneios_mg_copy_answer), reinterpret_cast<const void *>(MGCopyAnswer)},
};
#endif

static BOOL oneios_should_hactivate(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return YES;
}

static BOOL oneios_is_own_method(Class cls, Method method, SEL selector)
{
    Class superclass = class_getSuperclass(cls);
    return !superclass || method != class_getInstanceMethod(superclass, selector);
}

static BOOL oneios_matches_should_hactivate(Method method)
{
    if (method_getNumberOfArguments(method) != 2)
        return NO;
    char *ret = method_copyReturnType(method);
    char *arg0 = method_copyArgumentType(method, 0);
    char *arg1 = method_copyArgumentType(method, 1);
    BOOL ok =
        ret && arg0 && arg1 && (!strcmp(ret, "B") || !strcmp(ret, "c")) && !strcmp(arg0, "@") && !strcmp(arg1, ":");
    free(ret);
    free(arg0);
    free(arg1);
    return ok;
}

BOOL oneios_activation_activate_class(Class deviceType, NSError **error)
{
    if (!deviceType)
        return YES;
    SEL selector = sel_registerName("should_hactivate");
    Method method = class_getInstanceMethod(deviceType, selector);
    if (method && oneios_is_own_method(deviceType, method, selector)) {
        if (!oneios_matches_should_hactivate(method)) {
            if (error)
                *error = oneios_activation_error(@"Unexpected -[DeviceType should_hactivate] ABI");
            return NO;
        }
        class_replaceMethod(deviceType, selector, reinterpret_cast<IMP>(oneios_should_hactivate),
                            method_getTypeEncoding(method));
    }
    return YES;
}

BOOL oneios_activation_activate(NSError **error)
{
    return oneios_activation_activate_class(objc_getClass("DeviceType"), error);
}

#if !ONEIOS_APPLEID_TEST
__attribute__((constructor)) static void oneios_activation_start(void)
{
    oneios_activation_is_target = oneios_activation_is_target_process_c(getprogname()) != 0;
    if (!oneios_activation_is_target)
        return;
    @autoreleasepool {
        NSError *error = nil;
        if (!oneios_activation_activate(&error)) {
            os_log_error(OS_LOG_DEFAULT, "OneiOSActivation: %{public}@", error);
        }
    }
}
#endif
