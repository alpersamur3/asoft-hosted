// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchAppleID/SwitchAppleID.mm,
// commit 9f681c3358, merged in 90764160f4).
// Store sign-in and download hooks ported from DenialOfGravity/ios-redfin (phone/store/sapd/libmescal.m), MIT License, Copyright (c) 2026 dipa-studio. https://github.com/DenialOfGravity/ios-redfin
// Apple ID and AMS compatibility hooks for a passcode-free guest:
//   - akd/accountsd: downgrade SecAccessControl and akpu keychain writes to cku via
//     AccountsDaemon ObjC hooks and SecItem interposing (no /var/jb or inline code patching).
//   - appstored/itunesstored/AppStore/amsaccountsd: return a frozen AMSBagValue for missing
//     absinthe-requests in ISAMSBagShim, and optionally bypass FairPlay device-type queries
//     in AMSUserAgent only when OneiOS's kernel 0118 FairPlayIOKit bridge is absent (or
//     explicitly requested via ONEIOS_APPLEID_BYPASS_FAIRPLAY=1).
//   - store role (appstored/itunesstored/AppStore/amsaccountsd/accountsd, from ios-redfin):
//     SSV FairPlay SAP signing to OneiOS's loopback sapd (http://127.0.0.1:8099/sign, env
//     ONEIOS_SAPD_URL), one consistent store User-Agent (env ONEIOS_STORE_UA), storefront
//     suffix normalization (,32 -> ,29) on ACAccount and *.itunes.apple.com response headers,
//     and the APSR reverse-push disable; the STDRDL/STDQ purchase-download path lands behind
//     ONEIOS_STORE_DOWNLOAD=1 (opt-in until phone-proven).
// Apple-side contracts identified by oosexgang/hakios-xnu-kernel.
#import "OneiOSAppleID.h"
#import "AbsintheBag.h"

#import <Security/Security.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static os_unfair_lock oneios_appleid_lock = OS_UNFAIR_LOCK_INIT;
static IMP oneios_original_acd_add;
static IMP oneios_original_acd_update;
static IMP oneios_original_acd_mgr_add;
static IMP oneios_original_acd_mgr_set;
static IMP oneios_original_array_for_key;
static IMP oneios_original_bag_value;
static Class oneios_bag_value_class;
static Class oneios_failing_bag_value_class;
static IMP oneios_frozen_bag_value_imp;
static BOOL oneios_acd_add_hooked;
static BOOL oneios_acd_update_hooked;
static BOOL oneios_acd_mgr_add_hooked;
static BOOL oneios_acd_mgr_set_hooked;
static BOOL oneios_bag_array_hooked;
static BOOL oneios_bag_value_hooked;
static BOOL oneios_fairplay_agent_hooked;

/* Store hooks (ported from ios-redfin libmescal.m). */
static IMP oneios_original_ssv_signature_with_data;
static IMP oneios_original_ssv_sign_data_completion;
static IMP oneios_original_ams_data_task_signpost;
static IMP oneios_original_ams_data_task_completion;
static IMP oneios_original_ams_data_task;
static IMP oneios_original_ac_set_storefront;
static IMP oneios_original_ac_set_storefront_media_type;
static IMP oneios_original_http_value_for_header_field;
static IMP oneios_original_http_all_header_fields;
static IMP oneios_original_reverse_push_sampling_percentage;
static IMP oneios_original_set_reverse_push_type;
static IMP oneios_original_reverse_push_type;
static IMP oneios_original_store_protocol_decode;
static BOOL oneios_ssv_signature_with_data_hooked;
static BOOL oneios_ssv_sign_data_completion_hooked;
static BOOL oneios_ams_data_task_signpost_hooked;
static BOOL oneios_ams_data_task_completion_hooked;
static BOOL oneios_ams_data_task_hooked;
static BOOL oneios_ac_set_storefront_hooked;
static BOOL oneios_ac_set_storefront_media_type_hooked;
static BOOL oneios_http_value_for_header_field_hooked;
static BOOL oneios_http_all_header_fields_hooked;
static BOOL oneios_reverse_push_sampling_percentage_hooked;
static BOOL oneios_set_reverse_push_type_hooked;
static BOOL oneios_reverse_push_type_hooked;
static BOOL oneios_store_protocol_decode_hooked;
static os_unfair_lock oneios_store_compat_cache_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSString *, NSString *> *oneios_store_compat_cache;
static char oneios_store_context_key;

#if !ONEIOS_APPLEID_TEST
static unsigned oneios_active_roles;
#endif

static constexpr NSUInteger kOneiOSAMSBagValueTypeArray = 0;

static NSError *oneios_appleid_error(NSString *reason)
{
    return [NSError errorWithDomain:@"org.oneios.compat.appleid"
                               code:1
                           userInfo:@{NSLocalizedDescriptionKey : reason}];
}

unsigned oneios_appleid_roles_for_process(const char *progname)
{
    return oneios_appleid_roles_for_process_c(progname);
}

BOOL oneios_appleid_should_bypass_fairplay_agent(BOOL kernelHasFairPlayBridge, const char *envOverride)
{
    return oneios_appleid_should_bypass_fairplay_agent_c(kernelHasFairPlayBridge ? 1 : 0, envOverride) != 0;
}

CFDictionaryRef oneios_appleid_downgrade_keychain_attributes(CFDictionaryRef attributes)
{
    if (!attributes)
        return NULL;
    int hasAcl = CFDictionaryGetValue(attributes, kSecAttrAccessControl) != NULL ? 1 : 0;
    CFTypeRef accessible = CFDictionaryGetValue(attributes, kSecAttrAccessible);
    int isAkpu = (accessible != NULL && CFGetTypeID(accessible) == CFStringGetTypeID() &&
                  CFEqual(accessible, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly))
                     ? 1
                     : 0;
    int action = oneios_appleid_keychain_action_c(hasAcl, isAkpu);
    if (action == kOneiOSKeychainKeep)
        return NULL;
    CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, attributes);
    if (!copy)
        return NULL;
    if (action == kOneiOSKeychainStripAccessControlSetCku)
        CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
    CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    return copy;
}

static id oneios_downgrade_dictionary_if_needed(id dictionary)
{
    if (![dictionary isKindOfClass:NSDictionary.class])
        return dictionary;
    CFDictionaryRef fixed = oneios_appleid_downgrade_keychain_attributes((__bridge CFDictionaryRef)dictionary);
    return fixed ? CFBridgingRelease(fixed) : dictionary;
}

static id oneios_downgrade_accessibility_if_needed(id accessibility)
{
    if ([accessibility isKindOfClass:NSString.class] &&
        CFEqual((__bridge CFTypeRef)accessibility, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
        return (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    }
    return accessibility;
}

NSArray *oneios_appleid_absinthe_requests(void)
{
    static NSArray *cached;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSData *data = [NSData dataWithBytesNoCopy:const_cast<char *>(kOneiOSAbsintheRequestsJson)
                                            length:strlen(kOneiOSAbsintheRequestsJson)
                                      freeWhenDone:NO];
        id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([parsed isKindOfClass:NSArray.class])
            cached = parsed;
    });
    return cached;
}

static BOOL oneios_is_absinthe_requests_key(id key)
{
    return [key isKindOfClass:NSString.class] && [key isEqualToString:@"absinthe-requests"];
}

static BOOL oneios_bag_value_is_missing(id result)
{
    if (!result)
        return YES;
    return oneios_failing_bag_value_class && [result isKindOfClass:oneios_failing_bag_value_class];
}

static id oneios_frozen_absinthe_bag_value(id key, NSUInteger valueType)
{
    if (valueType != kOneiOSAMSBagValueTypeArray || !oneios_bag_value_class || !oneios_frozen_bag_value_imp)
        return nil;
    NSArray *requests = oneios_appleid_absinthe_requests();
    if (!requests)
        return nil;
    SEL sel = sel_registerName("frozenBagValueWithKey:value:valueType:");
    auto fn = reinterpret_cast<id (*)(id, SEL, id, id, NSUInteger)>(oneios_frozen_bag_value_imp);
    return fn(oneios_bag_value_class, sel, key, requests, valueType);
}

static void oneios_acd_add_item(id self, SEL selector, id serviceName, id username, id accessGroup, id passwordData,
                                id options, NSError *__autoreleasing *error)
{
    auto original =
        reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *)>(oneios_original_acd_add);
    id fixedOptions = oneios_downgrade_dictionary_if_needed(options);
    original(self, selector, serviceName, username, accessGroup, passwordData, fixedOptions, error);
}

static void oneios_acd_update_item(id self, SEL selector, id serviceName, id username, id accessGroup, id newValues,
                                   id options, NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *)>(
        oneios_original_acd_update);
    id fixedValues = oneios_downgrade_dictionary_if_needed(newValues);
    id fixedOptions = oneios_downgrade_dictionary_if_needed(options);
    original(self, selector, serviceName, username, accessGroup, fixedValues, fixedOptions, error);
}

static void oneios_acd_mgr_add_item(id self, SEL selector, id item, id serviceName, id username, id accessGroup,
                                    id accessibility, BOOL syncable, BOOL requiresTouchID,
                                    NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *)>(
        oneios_original_acd_mgr_add);
    id fixedAccessibility = oneios_downgrade_accessibility_if_needed(accessibility);
    (void)requiresTouchID;
    original(self, selector, item, serviceName, username, accessGroup, fixedAccessibility, syncable, NO, error);
}

static void oneios_acd_mgr_set_item(id self, SEL selector, id item, id serviceName, id username, id accessGroup,
                                    id accessibility, BOOL syncable, BOOL requiresTouchID, id options,
                                    NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *)>(
        oneios_original_acd_mgr_set);
    id fixedAccessibility = oneios_downgrade_accessibility_if_needed(accessibility);
    id fixedOptions = oneios_downgrade_dictionary_if_needed(options);
    (void)requiresTouchID;
    original(self, selector, item, serviceName, username, accessGroup, fixedAccessibility, syncable, NO, fixedOptions,
             error);
}

static id oneios_array_for_key(id self, SEL selector, id key)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id)>(oneios_original_array_for_key);
    id result = original(self, selector, key);
    if (oneios_is_absinthe_requests_key(key) && oneios_bag_value_is_missing(result)) {
        id frozen = oneios_frozen_absinthe_bag_value(key, kOneiOSAMSBagValueTypeArray);
        if (frozen)
            return frozen;
    }
    return result;
}

static id oneios_bag_value_for_key(id self, SEL selector, id key, NSUInteger valueType)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, NSUInteger)>(oneios_original_bag_value);
    id result = original(self, selector, key, valueType);
    if (valueType == kOneiOSAMSBagValueTypeArray && oneios_is_absinthe_requests_key(key) &&
        oneios_bag_value_is_missing(result)) {
        id frozen = oneios_frozen_absinthe_bag_value(key, valueType);
        if (frozen)
            return frozen;
    }
    return result;
}

static id oneios_fairplay_device_type(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return nil;
}

static BOOL oneios_is_own_method(Class cls, Method method, SEL selector)
{
    Class superclass = class_getSuperclass(cls);
    return !superclass || method != class_getInstanceMethod(superclass, selector);
}

/* The ABI check of every hook below: the decisions are OneiOSCompatLogic.h's, which the host tests cover
 * (tools/sapd/compat/tests/test_compat_logic.c), so the phone and the host agree on what "BOOL", "INT" and
 * "@" accept. An object argument may be a block (`@?`, a completion handler) and an integer may be any
 * width: iOS 27.2.1 (24B156) declares AMSURLSession's signpostID `I` where earlier builds declare `Q`, and
 * a completion handler `@?` where the shim was written against `@`. */
static BOOL oneios_matches_signature(Method method, const char *expectedRet, const char *const *expectedArgs,
                                     unsigned argCount)
{
    if (method_getNumberOfArguments(method) != argCount)
        return NO;
    char *ret = method_copyReturnType(method);
    BOOL ok = oneios_type_matches_c(expectedRet, ret) ? YES : NO;
    free(ret);
    for (unsigned i = 0; ok && i < argCount; ++i) {
        char *arg = method_copyArgumentType(method, i);
        ok = oneios_type_matches_c(expectedArgs[i], arg) ? YES : NO;
        free(arg);
    }
    return ok;
}

static BOOL oneios_replace_method(Class target, const char *selectorName, const char *expectedRet,
                                  const char *const *expectedArgs, unsigned argCount, IMP replacement, IMP *originalOut,
                                  BOOL *hookedFlag, NSString *label, NSError **error)
{
    if (*hookedFlag)
        return YES;
    SEL selector = sel_registerName(selectorName);
    Method method = class_getInstanceMethod(target, selector);
    if (!method || !oneios_is_own_method(target, method, selector))
        return YES;
    if (!oneios_matches_signature(method, expectedRet, expectedArgs, argCount)) {
        // The real type encoding, so a boot log says what the method is and not only that it did not fit. On
        // iOS 27.2.1 (24B156) +[AMSPurchaseProtocolHandler reversePushSamplingPercentageForTask:] still did not
        // fit the three-argument table this build expects (an S25 Ultra boot of 2026-12-10): this line names its
        // encoding, and the table follows from it.
        const char *encoding = method_getTypeEncoding(method);
        char expected[96];
        size_t used = (size_t)snprintf(expected, sizeof expected, "%s (", expectedRet);
        for (unsigned i = 0; i < argCount && used + 4 < sizeof expected; ++i) {
            used += (size_t)snprintf(expected + used, sizeof expected - used, "%s%s", i ? "," : "", expectedArgs[i]);
        }
        snprintf(expected + used, sizeof expected - used, ")");
        os_log(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@: unexpected ABI: the method is \"%s\" (%u args), this build expects %s",
               label, encoding ? encoding : "(none)", method_getNumberOfArguments(method), expected);
        if (error)
            *error = oneios_appleid_error([NSString stringWithFormat:@"Unexpected %@ ABI", label]);
        return NO;
    }
    if (originalOut)
        *originalOut = method_getImplementation(method);
    class_replaceMethod(target, selector, replacement, method_getTypeEncoding(method));
    *hookedFlag = YES;
    return YES;
}

BOOL oneios_appleid_activate_keychain_classes(Class acdKeychain, Class acdKeychainManager, NSError **error)
{
    if (!acdKeychain && !acdKeychainManager)
        return YES;
    static const char *const kAcdItemArgs[] = {"@", ":", "@", "@", "@", "@", "@", "^@"};
    static const char *const kAcdMgrAddArgs[] = {"@", ":", "@", "@", "@", "@", "@", "BOOL", "BOOL", "^@"};
    static const char *const kAcdMgrSetArgs[] = {"@", ":", "@", "@", "@", "@", "@", "BOOL", "BOOL", "@", "^@"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    if (acdKeychain) {
        Class meta = object_getClass(acdKeychain);
        ok = oneios_replace_method(
            meta, "addItemWithServiceName:username:accessGroup:passwordData:options:error:", "v", kAcdItemArgs,
            sizeof(kAcdItemArgs) / sizeof(kAcdItemArgs[0]), reinterpret_cast<IMP>(oneios_acd_add_item),
            &oneios_original_acd_add, &oneios_acd_add_hooked,
            @"+[ACDKeychain addItemWithServiceName:username:accessGroup:passwordData:options:error:]", error);
        if (ok) {
            ok = oneios_replace_method(
                meta, "updateItemForServiceName:username:accessGroup:newValues:options:error:", "v", kAcdItemArgs,
                sizeof(kAcdItemArgs) / sizeof(kAcdItemArgs[0]), reinterpret_cast<IMP>(oneios_acd_update_item),
                &oneios_original_acd_update, &oneios_acd_update_hooked,
                @"+[ACDKeychain updateItemForServiceName:username:accessGroup:newValues:options:error:]", error);
        }
    }
    if (ok && acdKeychainManager) {
        Class meta = object_getClass(acdKeychainManager);
        ok = oneios_replace_method(
            meta,
            "_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:",
            "v", kAcdMgrAddArgs, sizeof(kAcdMgrAddArgs) / sizeof(kAcdMgrAddArgs[0]),
            reinterpret_cast<IMP>(oneios_acd_mgr_add_item), &oneios_original_acd_mgr_add, &oneios_acd_mgr_add_hooked,
            @"+[ACDKeychainManager _keychainLock_addItem:...]", error);
        if (ok) {
            ok = oneios_replace_method(
                meta,
                "_setItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:options:error:",
                "v", kAcdMgrSetArgs, sizeof(kAcdMgrSetArgs) / sizeof(kAcdMgrSetArgs[0]),
                reinterpret_cast<IMP>(oneios_acd_mgr_set_item), &oneios_original_acd_mgr_set,
                &oneios_acd_mgr_set_hooked, @"+[ACDKeychainManager _setItem:...]", error);
        }
    }
    os_unfair_lock_unlock(&oneios_appleid_lock);
    return ok;
}

BOOL oneios_appleid_activate_bag_shim(Class bagShim, Class bagValueClass, Class failingBagValueClass, NSError **error)
{
    if (!bagShim)
        return YES;
    static const char *const kArrayForKeyArgs[] = {"@", ":", "@"};
    static const char *const kBagValueForKeyArgs[] = {"@", ":", "@", "INT"};
    static const char *const kFrozenBagValueArgs[] = {"@", ":", "@", "@", "INT"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    if (bagValueClass) {
        Class meta = object_getClass(bagValueClass);
        SEL frozenSel = sel_registerName("frozenBagValueWithKey:value:valueType:");
        Method frozenMethod = class_getInstanceMethod(meta, frozenSel);
        if (frozenMethod) {
            if (!oneios_matches_signature(frozenMethod, "@", kFrozenBagValueArgs,
                                          sizeof(kFrozenBagValueArgs) / sizeof(kFrozenBagValueArgs[0]))) {
                if (error)
                    *error =
                        oneios_appleid_error(@"Unexpected +[AMSBagValue frozenBagValueWithKey:value:valueType:] ABI");
                ok = NO;
            } else {
                oneios_bag_value_class = bagValueClass;
                oneios_frozen_bag_value_imp = method_getImplementation(frozenMethod);
            }
        }
    }
    if (failingBagValueClass)
        oneios_failing_bag_value_class = failingBagValueClass;
    if (ok) {
        ok = oneios_replace_method(bagShim, "arrayForKey:", "@", kArrayForKeyArgs,
                                   sizeof(kArrayForKeyArgs) / sizeof(kArrayForKeyArgs[0]),
                                   reinterpret_cast<IMP>(oneios_array_for_key), &oneios_original_array_for_key,
                                   &oneios_bag_array_hooked, @"-[ISAMSBagShim arrayForKey:]", error);
    }
    if (ok) {
        ok = oneios_replace_method(bagShim, "_bagValueForKey:valueType:", "@", kBagValueForKeyArgs,
                                   sizeof(kBagValueForKeyArgs) / sizeof(kBagValueForKeyArgs[0]),
                                   reinterpret_cast<IMP>(oneios_bag_value_for_key), &oneios_original_bag_value,
                                   &oneios_bag_value_hooked, @"-[ISAMSBagShim _bagValueForKey:valueType:]", error);
    }
    os_unfair_lock_unlock(&oneios_appleid_lock);
    return ok;
}

BOOL oneios_appleid_activate_fairplay_agent(Class userAgent, NSError **error)
{
    if (!userAgent)
        return YES;
    static const char *const kFairPlayArgs[] = {"@", ":"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = oneios_replace_method(
        userAgent, "_sharedComponentFairPlayDeviceType", "@", kFairPlayArgs,
        sizeof(kFairPlayArgs) / sizeof(kFairPlayArgs[0]), reinterpret_cast<IMP>(oneios_fairplay_device_type), NULL,
        &oneios_fairplay_agent_hooked, @"-[AMSUserAgent _sharedComponentFairPlayDeviceType]", error);
    os_unfair_lock_unlock(&oneios_appleid_lock);
    return ok;
}

/*
 * Store sign-in and download hooks, ported from DenialOfGravity/ios-redfin
 * (phone/store/sapd/libmescal.m, MIT, Copyright (c) 2026 dipa-studio). Their logic is kept;
 * functions renamed to the oneios_ style, decision helpers moved to OneiOSCompatLogic.h,
 * their file-flag switches replaced by ONEIOS_* environment variables, and every bounded
 * wait uses pthread_cond_timedwait (never a dispatch semaphore on the main thread).
 */
static NSString *const oneios_store_error_domain = @"org.oneios.compat.appleid.store";
static NSString *const oneios_store_default_user_agent =
    @"iTunes/12.6.5 (Macintosh; OS X 10.13.6) AppleWebKit/605.1.15";

static NSURL *oneios_sapd_url(void)
{
    static NSURL *url;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = getenv("ONEIOS_SAPD_URL");
        NSString *string =
            (env && env[0] != '\0') ? [NSString stringWithUTF8String:env] : @"http://127.0.0.1:8099/sign";
        url = [NSURL URLWithString:string];
    });
    return url;
}

static NSURLSession *oneios_sapd_session(void)
{
    static NSURLSession *session;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        configuration.connectionProxyDictionary = @{};
        configuration.URLCache = nil;
        configuration.HTTPCookieStorage = nil;
        configuration.HTTPMaximumConnectionsPerHost = 16;
        configuration.timeoutIntervalForRequest = 30.0;
        configuration.timeoutIntervalForResource = 30.0;
        session = [NSURLSession sessionWithConfiguration:configuration];
    });
    return session;
}

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int done;
    unsigned refs;
} oneios_wait_t;

static oneios_wait_t *oneios_wait_create(void)
{
    oneios_wait_t *wait = static_cast<oneios_wait_t *>(calloc(1, sizeof(*wait)));
    if (!wait)
        return NULL;
    pthread_mutex_init(&wait->mutex, NULL);
    pthread_cond_init(&wait->condition, NULL);
    wait->refs = 2;
    return wait;
}

static void oneios_wait_release(oneios_wait_t *wait)
{
    int destroy = 0;
    pthread_mutex_lock(&wait->mutex);
    if (--wait->refs == 0)
        destroy = 1;
    pthread_mutex_unlock(&wait->mutex);
    if (destroy) {
        pthread_cond_destroy(&wait->condition);
        pthread_mutex_destroy(&wait->mutex);
        free(wait);
    }
}

static struct timespec oneios_wait_deadline(NSTimeInterval seconds)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += (time_t)seconds;
    return deadline;
}

static void oneios_sapd_sign_async(NSData *data, NSTimeInterval timeout,
                                   void (^completion)(NSData *signature, NSError *error))
{
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:oneios_sapd_url()];
    request.HTTPMethod = @"POST";
    request.timeoutInterval = timeout;
    request.HTTPBody = [data copy];
    [request setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];
    [[oneios_sapd_session() dataTaskWithRequest:request
                              completionHandler:^(NSData *body, NSURLResponse *response, NSError *taskError) {
                                  long status = [response isKindOfClass:NSHTTPURLResponse.class]
                                                    ? (long)(static_cast<NSHTTPURLResponse *>(response)).statusCode
                                                    : 0;
                                  if (status == 200 && body.length > 0) {
                                      completion([body copy], nil);
                                      return;
                                  }
                                  completion(
                                      nil,
                                      taskError ?: [NSError errorWithDomain:oneios_store_error_domain
                                                                       code:(status > 0 ? status : -1)
                                                                   userInfo:@{NSLocalizedDescriptionKey :
                                                                                  @"sapd unavailable"}]);
                              }] resume];
}

static NSData *oneios_sapd_sign_sync(NSData *data, NSError *__autoreleasing *errorOut)
{
    __block NSData *result = nil;
    __block NSError *resultError = nil;
    oneios_wait_t *wait = oneios_wait_create();
    if (!wait)
        return nil;
    oneios_sapd_sign_async(data, 20.0, ^(NSData *signature, NSError *error) {
        pthread_mutex_lock(&wait->mutex);
        result = signature;
        resultError = error;
        wait->done = 1;
        pthread_cond_signal(&wait->condition);
        pthread_mutex_unlock(&wait->mutex);
        oneios_wait_release(wait);
    });
    struct timespec deadline = oneios_wait_deadline(22.0);
    pthread_mutex_lock(&wait->mutex);
    while (!wait->done) {
        if (pthread_cond_timedwait(&wait->condition, &wait->mutex, &deadline) != 0)
            break;
    }
    NSData *signature = result;
    NSError *error = resultError;
    pthread_mutex_unlock(&wait->mutex);
    oneios_wait_release(wait);
    if (!signature && errorOut) {
        *errorOut = error ?: [NSError errorWithDomain:oneios_store_error_domain
                                                 code:-3
                                             userInfo:@{NSLocalizedDescriptionKey : @"sapd timeout"}];
    }
    return signature;
}

static NSURLSession *oneios_store_session(void)
{
    static NSURLSession *session;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        configuration.connectionProxyDictionary = @{};
        configuration.URLCache = nil;
        configuration.HTTPCookieStorage = nil;
        configuration.HTTPMaximumConnectionsPerHost = 8;
        configuration.timeoutIntervalForRequest = 15.0;
        configuration.timeoutIntervalForResource = 25.0;
        session = [NSURLSession sessionWithConfiguration:configuration];
    });
    return session;
}

static NSData *oneios_store_http_sync(NSURLRequest *request, NSTimeInterval timeout, NSHTTPURLResponse **responseOut,
                                      NSError **errorOut)
{
    __block NSData *result = nil;
    __block NSHTTPURLResponse *response = nil;
    __block NSError *error = nil;
    oneios_wait_t *wait = oneios_wait_create();
    if (!wait)
        return nil;
    [[oneios_store_session() dataTaskWithRequest:request
                               completionHandler:^(NSData *body, NSURLResponse *taskResponse, NSError *taskError) {
                                   result = [body copy];
                                   if ([taskResponse isKindOfClass:NSHTTPURLResponse.class])
                                       response = static_cast<NSHTTPURLResponse *>(taskResponse);
                                   error = taskError;
                                   pthread_mutex_lock(&wait->mutex);
                                   wait->done = 1;
                                   pthread_cond_signal(&wait->condition);
                                   pthread_mutex_unlock(&wait->mutex);
                                   oneios_wait_release(wait);
                               }] resume];
    struct timespec deadline = oneios_wait_deadline(timeout + 2.0);
    pthread_mutex_lock(&wait->mutex);
    while (!wait->done) {
        if (pthread_cond_timedwait(&wait->condition, &wait->mutex, &deadline) != 0)
            break;
    }
    int timedOut = !wait->done;
    pthread_mutex_unlock(&wait->mutex);
    oneios_wait_release(wait);
    if (timedOut) {
        error = [NSError errorWithDomain:oneios_store_error_domain
                                    code:-10
                                userInfo:@{NSLocalizedDescriptionKey : @"store http timeout"}];
    }
    if (responseOut)
        *responseOut = response;
    if (errorOut)
        *errorOut = error;
    return timedOut ? nil : result;
}

static NSString *oneios_store_user_agent(void)
{
    static NSString *agent;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = getenv("ONEIOS_STORE_UA");
        agent = (env && env[0] != '\0') ? [NSString stringWithUTF8String:env] : oneios_store_default_user_agent;
    });
    return agent;
}

static BOOL oneios_store_download_enabled(void)
{
    const char *env = getenv("ONEIOS_STORE_DOWNLOAD");
    return env && strcmp(env, "1") == 0;
}

static oneios_os_version_t oneios_store_device_os_version(void)
{
    oneios_os_version_t version = {0, 0, 0};
    const char *env = getenv("ONEIOS_STORE_OS_VERSION");
    if (env && env[0] != '\0' && oneios_os_version_parse_c(env, &version))
        return version;
    // In the guest the daemon's own OS version is the guest's, which is the right target.
    NSOperatingSystemVersion os = [[NSProcessInfo processInfo] operatingSystemVersion];
    version.major = static_cast<long>(os.majorVersion);
    version.minor = static_cast<long>(os.minorVersion);
    version.patch = static_cast<long>(os.patchVersion);
    return version;
}

static NSString *oneios_store_clean_external_version(id value)
{
    if (!value || value == [NSNull null])
        return nil;
    NSString *string =
        [[value description] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (string.length == 0 || [string isEqualToString:@"0"])
        return nil;
    return string;
}

static NSString *oneios_store_normalized_storefront(NSString *storefront)
{
    if (![storefront isKindOfClass:NSString.class])
        return storefront;
    if (!oneios_store_storefront_needs_normalization_c(storefront.UTF8String))
        return storefront;
    NSString *fixed = [storefront stringByReplacingOccurrencesOfString:@",32" withString:@",29"];
    os_log(OS_LOG_DEFAULT, "OneiOSAppleID: normalized storefront %{public}@ -> %{public}@", storefront, fixed);
    return fixed;
}

static NSDictionary<NSString *, NSString *> *oneios_store_normalized_headers(NSDictionary *headers)
{
    if (![headers isKindOfClass:NSDictionary.class])
        return nil;
    NSMutableDictionary *fixed = nil;
    for (NSString *key in headers) {
        if (![key isKindOfClass:NSString.class])
            continue;
        id value = headers[key];
        if (![value isKindOfClass:NSString.class])
            continue;
        if (oneios_store_header_is_store_front_c(key.UTF8String)) {
            if (!fixed)
                fixed = [headers mutableCopy];
            fixed[key] = oneios_store_normalized_storefront(value);
        }
    }
    return fixed ? [fixed copy] : headers;
}

static NSDictionary *oneios_store_context_for_request(NSURLRequest *request, NSDictionary *body, NSString *userAgent)
{
    NSString *adamId = body ? [body[@"salableAdamId"] description] : nil;
    NSString *guid = body ? [body[@"guid"] description] : nil;
    if (guid.length == 0 && request.URL) {
        NSURLComponents *components = [NSURLComponents componentsWithURL:request.URL resolvingAgainstBaseURL:NO];
        for (NSURLQueryItem *item in components.queryItems) {
            if ([item isKindOfClass:NSURLQueryItem.class] && [item.name isEqualToString:@"guid"] &&
                item.value.length > 0) {
                guid = item.value;
                break;
            }
        }
    }
    NSString *pricingParameters = body ? [body[@"pricingParameters"] description] : nil;
    NSString *externalVersionId =
        body ? (oneios_store_clean_external_version(body[@"appExtVrsId"]) ?:
                       oneios_store_clean_external_version(body[@"externalVersionId"]))
             : nil;
    NSString *productType = body ? [body[@"productType"] description] : nil;
    BOOL isIAP = (body && body[@"offerName"] != nil) ||
                 (productType.length > 0 && ![productType isEqualToString:@"C"]);

    NSMutableDictionary *context = [NSMutableDictionary dictionary];
    if (adamId.length > 0)
        context[@"adamId"] = adamId;
    if (guid.length > 0)
        context[@"guid"] = guid;
    if (pricingParameters.length > 0)
        context[@"pricingParameters"] = pricingParameters;
    if (externalVersionId.length > 0)
        context[@"appExtVrsId"] = externalVersionId;
    if (request.URL.host.length > 0)
        context[@"host"] = request.URL.host;
    context[@"query"] = request.URL.query.length ? [NSString stringWithFormat:@"?%@", request.URL.query] : @"";
    context[@"userAgent"] =
        userAgent ?: [request valueForHTTPHeaderField:@"User-Agent"] ?: oneios_store_default_user_agent;
    if (request.allHTTPHeaderFields)
        context[@"headers"] = oneios_store_normalized_headers(request.allHTTPHeaderFields);
    context[@"isIAP"] = @(isIAP);
    return [context copy];
}

static NSString *oneios_store_compat_cache_get(NSString *key)
{
    if (!key)
        return nil;
    os_unfair_lock_lock(&oneios_store_compat_cache_lock);
    NSString *value = oneios_store_compat_cache ? oneios_store_compat_cache[key] : nil;
    os_unfair_lock_unlock(&oneios_store_compat_cache_lock);
    return value;
}

static void oneios_store_compat_cache_set(NSString *key, NSString *value)
{
    if (!key || !value)
        return;
    os_unfair_lock_lock(&oneios_store_compat_cache_lock);
    if (!oneios_store_compat_cache)
        oneios_store_compat_cache = [NSMutableDictionary dictionary];
    if (oneios_store_compat_cache.count > 256)
        [oneios_store_compat_cache removeAllObjects];
    oneios_store_compat_cache[key] = value;
    os_unfair_lock_unlock(&oneios_store_compat_cache_lock);
}

static uint16_t oneios_store_read_u16_le(const uint8_t *bytes)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(bytes[0]) | (static_cast<uint16_t>(bytes[1]) << 8));
}

static uint32_t oneios_store_read_u32_le(const uint8_t *bytes)
{
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

static uint64_t oneios_store_read_u64_le(const uint8_t *bytes)
{
    return static_cast<uint64_t>(oneios_store_read_u32_le(bytes)) |
           (static_cast<uint64_t>(oneios_store_read_u32_le(bytes + 4)) << 32);
}

static int oneios_store_parse_content_range(NSHTTPURLResponse *response, uint64_t *startOut, uint64_t *totalOut)
{
    if (!response)
        return 0;
    NSString *range = [response valueForHTTPHeaderField:@"Content-Range"];
    if (![range isKindOfClass:NSString.class] || ![range hasPrefix:@"bytes "])
        return 0;
    unsigned long long start = 0, end = 0, total = 0;
    if (sscanf(range.UTF8String + 6, "%llu-%llu/%llu", &start, &end, &total) == 3 && total > 0) {
        if (startOut)
            *startOut = static_cast<uint64_t>(start);
        if (totalOut)
            *totalOut = static_cast<uint64_t>(total);
        return 1;
    }
    return 0;
}

static NSData *oneios_store_fetch_http_range(NSURL *url, NSString *rangeHeader, NSHTTPURLResponse **responseOut)
{
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:url];
    request.HTTPMethod = @"GET";
    request.timeoutInterval = 12.0;
    [request setValue:rangeHeader forHTTPHeaderField:@"Range"];
    [request setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
    NSHTTPURLResponse *response = nil;
    NSData *data = oneios_store_http_sync(request, 14.0, &response, NULL);
    if (responseOut)
        *responseOut = response;
    if (!response || (response.statusCode != 206 && response.statusCode != 200) || data.length == 0)
        return nil;
    return data;
}

static int oneios_store_is_main_app_info_plist(const char *name, size_t length)
{
    static const char kPrefix[] = "Payload/";
    static const char kSuffix[] = ".app/Info.plist";
    const size_t prefixLength = sizeof(kPrefix) - 1;
    const size_t suffixLength = sizeof(kSuffix) - 1;
    if (length <= prefixLength + suffixLength)
        return 0;
    if (memcmp(name, kPrefix, prefixLength) != 0)
        return 0;
    if (memcmp(name + length - suffixLength, kSuffix, suffixLength) != 0)
        return 0;
    for (size_t i = prefixLength; i < length - suffixLength; ++i) {
        if (name[i] == '/')
            return 0;
    }
    return 1;
}

static NSData *oneios_store_inflate_raw_deflate(const uint8_t *input, size_t inputLength, size_t expectedOutput)
{
    if (!input || inputLength == 0)
        return nil;
    const size_t kMaxOutput = 4 * 1024 * 1024;
    size_t capacity = expectedOutput > 0 ? expectedOutput : 65536;
    if (capacity < 4096)
        capacity = 4096;
    if (capacity > kMaxOutput)
        capacity = kMaxOutput;

    NSMutableData *output = [NSMutableData dataWithLength:capacity];
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    stream.next_in = const_cast<Bytef *>(input);
    stream.avail_in = static_cast<uInt>(inputLength);

    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
        return nil;

    int result = Z_OK;
    while (result != Z_STREAM_END) {
        if (stream.total_out >= output.length) {
            if (output.length >= kMaxOutput) {
                inflateEnd(&stream);
                return nil;
            }
            size_t nextLength = output.length * 2;
            if (nextLength > kMaxOutput)
                nextLength = kMaxOutput;
            [output setLength:nextLength];
        }
        stream.next_out = static_cast<Bytef *>(output.mutableBytes) + stream.total_out;
        stream.avail_out = static_cast<uInt>(output.length - stream.total_out);
        result = inflate(&stream, Z_NO_FLUSH);
        if (result == Z_STREAM_END)
            break;
        if (result == Z_BUF_ERROR && stream.avail_in == 0)
            break;
        if (result != Z_OK && result != Z_BUF_ERROR) {
            inflateEnd(&stream);
            return nil;
        }
    }
    size_t finalLength = static_cast<size_t>(stream.total_out);
    inflateEnd(&stream);
    if (finalLength == 0)
        return nil;
    [output setLength:finalLength];
    return output;
}

/* Reads MinimumOSVersion out of Payload/<App>.app/Info.plist inside the IPA, over HTTP Range
 * requests plus a raw-deflate inflate of the ZIP entry (ios-redfin's fetch_ipa_min_os_version). */
static NSString *oneios_store_fetch_ipa_min_os_version(NSString *ipaUrlString)
{
    if (![ipaUrlString isKindOfClass:NSString.class] || ipaUrlString.length == 0)
        return nil;
    NSURL *url = [NSURL URLWithString:ipaUrlString];
    if (!url)
        return nil;

    NSHTTPURLResponse *tailResponse = nil;
    NSData *tail = oneios_store_fetch_http_range(url, @"bytes=-65536", &tailResponse);
    if (!tail || tail.length < 22)
        return nil;

    uint64_t tailStart = 0;
    uint64_t fileSize = static_cast<uint64_t>(tail.length);
    if (tailResponse.statusCode == 206 && !oneios_store_parse_content_range(tailResponse, &tailStart, &fileSize))
        return nil;

    const uint8_t *tailBytes = static_cast<const uint8_t *>(tail.bytes);
    size_t tailLength = tail.length;
    ssize_t eocdPosition = -1;
    for (ssize_t position = static_cast<ssize_t>(tailLength) - 22; position >= 0; --position) {
        if (oneios_store_read_u32_le(tailBytes + position) == 0x06054b50U) {
            uint16_t commentLength = oneios_store_read_u16_le(tailBytes + position + 20);
            if (static_cast<size_t>(position) + 22 + commentLength == tailLength) {
                eocdPosition = position;
                break;
            }
        }
    }
    if (eocdPosition < 0)
        return nil;

    uint64_t centralSize = oneios_store_read_u32_le(tailBytes + eocdPosition + 12);
    uint64_t centralOffset = oneios_store_read_u32_le(tailBytes + eocdPosition + 16);

    /* ZIP64 end-of-central-directory handling. */
    if ((centralOffset == 0xFFFFFFFFULL || centralSize == 0xFFFFFFFFULL) && eocdPosition >= 20 &&
        oneios_store_read_u32_le(tailBytes + eocdPosition - 20) == 0x07064b50U) {
        uint64_t zip64Offset = oneios_store_read_u64_le(tailBytes + eocdPosition - 20 + 8);
        const uint8_t *zip64 = NULL;
        NSData *zip64Data = nil;
        if (zip64Offset >= tailStart && (zip64Offset - tailStart) + 56 <= tailLength) {
            zip64 = tailBytes + static_cast<size_t>(zip64Offset - tailStart);
        } else {
            NSString *range = [NSString stringWithFormat:@"bytes=%llu-%llu", zip64Offset, zip64Offset + 55];
            zip64Data = oneios_store_fetch_http_range(url, range, NULL);
            if (zip64Data.length >= 56)
                zip64 = static_cast<const uint8_t *>(zip64Data.bytes);
        }
        if (zip64 && oneios_store_read_u32_le(zip64) == 0x06064b50U) {
            centralSize = oneios_store_read_u64_le(zip64 + 40);
            centralOffset = oneios_store_read_u64_le(zip64 + 48);
        }
    }

    if (centralSize == 0 || centralSize > 16ULL * 1024 * 1024 || centralOffset + centralSize > fileSize)
        return nil;

    NSData *centralData = nil;
    if (centralOffset >= tailStart && (centralOffset - tailStart) + centralSize <= tailLength) {
        centralData = [tail subdataWithRange:NSMakeRange(static_cast<NSUInteger>(centralOffset - tailStart),
                                                          static_cast<NSUInteger>(centralSize))];
    } else {
        NSString *range =
            [NSString stringWithFormat:@"bytes=%llu-%llu", centralOffset, centralOffset + centralSize - 1];
        centralData = oneios_store_fetch_http_range(url, range, NULL);
    }
    if (!centralData || centralData.length < 46)
        return nil;

    const uint8_t *central = static_cast<const uint8_t *>(centralData.bytes);
    size_t centralLength = centralData.length;
    size_t offset = 0;
    int found = 0;
    uint16_t method = 0;
    uint64_t compressedSize = 0;
    uint64_t uncompressedSize = 0;
    uint64_t localOffset = 0;
    uint16_t foundNameLength = 0;

    while (offset + 46 <= centralLength) {
        if (oneios_store_read_u32_le(central + offset) != 0x02014b50U)
            break;
        uint16_t entryMethod = oneios_store_read_u16_le(central + offset + 10);
        uint64_t entryCompressed = oneios_store_read_u32_le(central + offset + 20);
        uint64_t entryUncompressed = oneios_store_read_u32_le(central + offset + 24);
        uint16_t nameLength = oneios_store_read_u16_le(central + offset + 28);
        uint16_t extraLength = oneios_store_read_u16_le(central + offset + 30);
        uint16_t commentLength = oneios_store_read_u16_le(central + offset + 32);
        uint64_t entryLocalOffset = oneios_store_read_u32_le(central + offset + 42);
        size_t nextOffset = offset + 46 + nameLength + extraLength + commentLength;
        if (nextOffset > centralLength)
            break;

        if (oneios_store_is_main_app_info_plist(reinterpret_cast<const char *>(central + offset + 46), nameLength)) {
            if (entryCompressed == 0xFFFFFFFFULL || entryUncompressed == 0xFFFFFFFFULL ||
                entryLocalOffset == 0xFFFFFFFFULL) {
                const uint8_t *extra = central + offset + 46 + nameLength;
                size_t extraOffset = 0;
                while (extraOffset + 4 <= extraLength) {
                    uint16_t fieldId = oneios_store_read_u16_le(extra + extraOffset);
                    uint16_t fieldSize = oneios_store_read_u16_le(extra + extraOffset + 2);
                    extraOffset += 4;
                    if (extraOffset + fieldSize > extraLength)
                        break;
                    if (fieldId == 0x0001) {
                        size_t position = 0;
                        if (entryUncompressed == 0xFFFFFFFFULL && position + 8 <= fieldSize) {
                            entryUncompressed = oneios_store_read_u64_le(extra + extraOffset + position);
                            position += 8;
                        }
                        if (entryCompressed == 0xFFFFFFFFULL && position + 8 <= fieldSize) {
                            entryCompressed = oneios_store_read_u64_le(extra + extraOffset + position);
                            position += 8;
                        }
                        if (entryLocalOffset == 0xFFFFFFFFULL && position + 8 <= fieldSize) {
                            entryLocalOffset = oneios_store_read_u64_le(extra + extraOffset + position);
                            position += 8;
                        }
                        break;
                    }
                    extraOffset += fieldSize;
                }
            }
            found = 1;
            method = entryMethod;
            compressedSize = entryCompressed;
            uncompressedSize = entryUncompressed;
            localOffset = entryLocalOffset;
            foundNameLength = nameLength;
            break;
        }
        offset = nextOffset;
    }

    if (!found || (method != 0 && method != 8) || compressedSize == 0 || compressedSize > 4ULL * 1024 * 1024 ||
        uncompressedSize > 8ULL * 1024 * 1024 || localOffset >= fileSize)
        return nil;

    uint64_t fetchEnd = localOffset + 30 + foundNameLength + 1024 + compressedSize - 1;
    if (fetchEnd >= fileSize)
        fetchEnd = fileSize - 1;
    NSString *localRange = [NSString stringWithFormat:@"bytes=%llu-%llu", localOffset, fetchEnd];
    NSData *localData = oneios_store_fetch_http_range(url, localRange, NULL);
    if (!localData || localData.length < 30)
        return nil;

    const uint8_t *local = static_cast<const uint8_t *>(localData.bytes);
    if (oneios_store_read_u32_le(local) != 0x04034b50U)
        return nil;
    uint16_t localNameLength = oneios_store_read_u16_le(local + 26);
    uint16_t localExtraLength = oneios_store_read_u16_le(local + 28);
    uint64_t payloadRelative = 30ULL + localNameLength + localExtraLength;

    NSData *compressedData = nil;
    if (payloadRelative + compressedSize <= localData.length) {
        compressedData = [localData subdataWithRange:NSMakeRange(static_cast<NSUInteger>(payloadRelative),
                                                                 static_cast<NSUInteger>(compressedSize))];
    } else if (localOffset + payloadRelative + compressedSize <= fileSize) {
        NSString *payloadRange = [NSString stringWithFormat:@"bytes=%llu-%llu", localOffset + payloadRelative,
                                                            localOffset + payloadRelative + compressedSize - 1];
        compressedData = oneios_store_fetch_http_range(url, payloadRange, NULL);
    }
    if (!compressedData || compressedData.length < compressedSize)
        return nil;

    NSData *plistData = (method == 0)
                            ? compressedData
                            : oneios_store_inflate_raw_deflate(static_cast<const uint8_t *>(compressedData.bytes),
                                                               static_cast<size_t>(compressedSize),
                                                               static_cast<size_t>(uncompressedSize));
    if (!plistData)
        return nil;

    id plist = [NSPropertyListSerialization propertyListWithData:plistData options:0 format:NULL error:nil];
    if (![plist isKindOfClass:NSDictionary.class])
        return nil;
    id minimumOS = static_cast<NSDictionary *>(plist)[@"MinimumOSVersion"];
    if (!minimumOS || minimumOS == [NSNull null])
        return nil;
    NSString *minimumString = [[minimumOS description]
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return minimumString.length > 0 ? minimumString : nil;
}

static NSString *oneios_store_extract_song_min_os(NSDictionary *song)
{
    if (![song isKindOfClass:NSDictionary.class])
        return nil;
    NSDictionary *metadata = [song[@"metadata"] isKindOfClass:NSDictionary.class] ? song[@"metadata"] : nil;
    id metadataMin = metadata[@"minimumOsVersion"] ?: metadata[@"MinimumOSVersion"];
    if (metadataMin && metadataMin != [NSNull null]) {
        NSString *string = [[metadataMin description]
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        oneios_os_version_t parsed;
        if (oneios_os_version_parse_c(string.UTF8String, &parsed))
            return string;
    }
    NSString *ipaUrl = [song[@"URL"] isKindOfClass:NSString.class] ? song[@"URL"] : nil;
    return oneios_store_fetch_ipa_min_os_version(ipaUrl);
}

static int oneios_store_song_list_valid(NSDictionary *dictionary)
{
    if (![dictionary isKindOfClass:NSDictionary.class])
        return 0;
    NSArray *songList = [dictionary[@"songList"] isKindOfClass:NSArray.class] ? dictionary[@"songList"] : nil;
    if (songList.count == 0 || ![songList[0] isKindOfClass:NSDictionary.class])
        return 0;
    NSString *url = [songList[0][@"URL"] isKindOfClass:NSString.class] ? songList[0][@"URL"] : nil;
    return url.length > 0;
}

static NSDictionary *oneios_store_fetch_volume_download(NSDictionary *context, NSString *externalVersionId,
                                                        NSData **rawDataOut)
{
    NSString *adamId = context[@"adamId"];
    NSString *guid = context[@"guid"];
    NSString *host = context[@"host"] ?: @"p11-buy.itunes.apple.com";
    NSString *query = context[@"query"] ?: @"";
    NSString *userAgent = context[@"userAgent"] ?: oneios_store_default_user_agent;
    NSDictionary *headers = context[@"headers"];

    if (adamId.length == 0 || guid.length == 0)
        return nil;

    NSString *urlString = [NSString
        stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct%@", host, query];
    NSURL *url = [NSURL URLWithString:urlString];
    if (!url)
        return nil;

    NSMutableDictionary *bodyDictionary = [NSMutableDictionary
        dictionaryWithDictionary:@{ @"salableAdamId" : adamId, @"guid" : guid, @"creditDisplay" : @"" }];
    NSString *cleanVersion = oneios_store_clean_external_version(externalVersionId);
    if (cleanVersion.length > 0)
        bodyDictionary[@"externalVersionId"] = cleanVersion;

    NSData *body = [NSPropertyListSerialization dataWithPropertyList:bodyDictionary
                                                              format:NSPropertyListXMLFormat_v1_0
                                                             options:0
                                                               error:nil];
    if (body.length == 0)
        return nil;

    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:url];
    request.HTTPMethod = @"POST";
    request.HTTPBody = body;
    request.timeoutInterval = 15.0;

    if ([headers isKindOfClass:NSDictionary.class]) {
        for (NSString *key in headers) {
            if (![key isKindOfClass:NSString.class])
                continue;
            if (oneios_store_name_equals_case_insensitive_c(key.UTF8String, "Content-Length") ||
                oneios_store_name_equals_case_insensitive_c(key.UTF8String, "X-Apple-ActionSignature") ||
                oneios_store_name_equals_case_insensitive_c(key.UTF8String, "Host")) {
                continue;
            }
            id value = headers[key];
            if ([value isKindOfClass:NSString.class])
                [request setValue:static_cast<NSString *>(value) forHTTPHeaderField:key];
        }
    }
    [request setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
    [request setValue:[NSString stringWithFormat:@"%lu", static_cast<unsigned long>(body.length)]
        forHTTPHeaderField:@"Content-Length"];
    [request setValue:userAgent forHTTPHeaderField:@"User-Agent"];

    NSHTTPURLResponse *response = nil;
    NSData *data = oneios_store_http_sync(request, 16.0, &response, NULL);
    if (!response || response.statusCode != 200 || data.length == 0)
        return nil;

    id object = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:nil];
    if (![object isKindOfClass:NSDictionary.class])
        return nil;
    if (rawDataOut)
        *rawDataOut = data;
    return static_cast<NSDictionary *>(object);
}

/* Bounded exponential + binary search across softwareVersionExternalIdentifiers for the
 * newest build whose MinimumOSVersion fits the guest (ios-redfin's
 * resolve_compatible_download). */
static int oneios_store_resolve_compatible_download(NSDictionary *context, NSDictionary *initialDictionary,
                                                    NSData *initialData, NSDictionary **outDictionary,
                                                    NSData **outData)
{
    if (!oneios_store_song_list_valid(initialDictionary))
        return 0;
    NSDictionary *song = initialDictionary[@"songList"][0];
    NSDictionary *metadata = [song[@"metadata"] isKindOfClass:NSDictionary.class] ? song[@"metadata"] : nil;
    NSString *adamId = context[@"adamId"] ?: [metadata[@"itemId"] description] ?:
                                         [song[@"songId"] description] ?: @"?";
    NSString *currentVersion = oneios_store_clean_external_version(metadata[@"softwareVersionExternalIdentifier"]) ?:
                               @"?";
    NSString *currentShort = [metadata[@"bundleShortVersionString"] description] ?: @"?";

    oneios_os_version_t deviceVersion = oneios_store_device_os_version();
    NSString *currentMinOS = oneios_store_extract_song_min_os(song);
    os_log(OS_LOG_DEFAULT,
           "OneiOSAppleID: compat check adamId=%{public}@ ver=%{public}@ (v%{public}@) minOS=%{public}@ "
           "device=%ld.%ld.%ld",
           adamId, currentVersion, currentShort, currentMinOS ?: @"?", deviceVersion.major, deviceVersion.minor,
           deviceVersion.patch);

    if (!currentMinOS || oneios_os_version_is_compatible_c(currentMinOS.UTF8String, deviceVersion))
        return 0; /* already compatible (or unreadable -> do not interfere) */

    NSArray *rawVersions = [metadata[@"softwareVersionExternalIdentifiers"] isKindOfClass:NSArray.class]
                                ? metadata[@"softwareVersionExternalIdentifiers"]
                                : nil;
    if (rawVersions.count < 2) {
        /* An explicit externalVersionId may omit the full version list: refetch unfiltered. */
        NSDictionary *unfiltered = oneios_store_fetch_volume_download(context, nil, NULL);
        if (oneios_store_song_list_valid(unfiltered)) {
            NSDictionary *unfilteredMetadata =
                [unfiltered[@"songList"][0][@"metadata"] isKindOfClass:NSDictionary.class]
                    ? unfiltered[@"songList"][0][@"metadata"]
                    : nil;
            if ([unfilteredMetadata[@"softwareVersionExternalIdentifiers"] isKindOfClass:NSArray.class])
                rawVersions = unfilteredMetadata[@"softwareVersionExternalIdentifiers"];
        }
    }
    if (rawVersions.count < 2) {
        os_log(OS_LOG_DEFAULT, "OneiOSAppleID: compat adamId=%{public}@ has no older externalVersionIds", adamId);
        return 0;
    }

    NSMutableArray<NSString *> *versions = [NSMutableArray arrayWithCapacity:rawVersions.count];
    NSMutableSet<NSString *> *seen = [NSMutableSet setWithCapacity:rawVersions.count];
    for (id version in rawVersions) {
        NSString *cleaned = oneios_store_clean_external_version(version);
        if (cleaned && ![seen containsObject:cleaned]) {
            [seen addObject:cleaned];
            [versions addObject:cleaned];
        }
    }
    if (versions.count < 2)
        return 0;

    NSString *latestVersion = versions.lastObject;
    NSString *cacheKey = [NSString stringWithFormat:@"%@:%@@%ld.%ld.%ld", adamId, latestVersion, deviceVersion.major,
                                                    deviceVersion.minor, deviceVersion.patch];
    NSString *cachedVersion = oneios_store_compat_cache_get(cacheKey);
    if (cachedVersion.length > 0) {
        NSData *cachedData = nil;
        NSDictionary *cachedDictionary = oneios_store_fetch_volume_download(context, cachedVersion, &cachedData);
        if (oneios_store_song_list_valid(cachedDictionary)) {
            NSString *cachedMinOS = oneios_store_extract_song_min_os(cachedDictionary[@"songList"][0]);
            if (cachedMinOS && oneios_os_version_is_compatible_c(cachedMinOS.UTF8String, deviceVersion)) {
                os_log(OS_LOG_DEFAULT,
                       "OneiOSAppleID: compat cache hit adamId=%{public}@ extVrsId=%{public}@ minOS=%{public}@",
                       adamId, cachedVersion, cachedMinOS);
                if (outDictionary)
                    *outDictionary = cachedDictionary;
                if (outData)
                    *outData = cachedData;
                return 1;
            }
        }
    }

    NSInteger currentIndex = static_cast<NSInteger>(versions.count) - 1;
    NSUInteger foundCurrent = [versions indexOfObject:currentVersion];
    if (foundCurrent != NSNotFound)
        currentIndex = static_cast<NSInteger>(foundCurrent);
    if (currentIndex <= 0)
        return 0;

    const int kMaxProbes = 16;
    int probes = 0;
    NSInteger high = currentIndex; /* known incompatible */
    NSInteger low = -1;            /* highest known compatible */
    NSDictionary *bestDictionary = nil;
    NSData *bestData = nil;
    NSString *bestMinOS = nil;
    NSString *bestVersion = nil;
    NSString *bestShort = nil;
    NSMutableIndexSet *dead = [NSMutableIndexSet indexSet];

    /* Phase A: exponential backward search from the known-incompatible index. */
    NSInteger step = 1;
    while (high > 0 && probes < kMaxProbes) {
        NSInteger index = (high > step) ? (high - step) : 0;
        while (index > 0 && [dead containsIndex:static_cast<NSUInteger>(index)])
            --index;
        if ([dead containsIndex:static_cast<NSUInteger>(index)])
            break;

        NSString *versionId = versions[static_cast<NSUInteger>(index)];
        ++probes;
        NSData *probeData = nil;
        NSDictionary *probeDictionary = oneios_store_fetch_volume_download(context, versionId, &probeData);
        NSString *probeMinOS =
            oneios_store_song_list_valid(probeDictionary) ? oneios_store_extract_song_min_os(probeDictionary[@"songList"][0]) : nil;

        if (!probeMinOS) {
            [dead addIndex:static_cast<NSUInteger>(index)];
            if (index == 0)
                break;
            step = (step < 4) ? (step + 1) : (step * 2);
            continue;
        }
        if (oneios_os_version_is_compatible_c(probeMinOS.UTF8String, deviceVersion)) {
            low = index;
            bestDictionary = probeDictionary;
            bestData = probeData;
            bestMinOS = probeMinOS;
            bestVersion = versionId;
            NSDictionary *probeMetadata =
                [probeDictionary[@"songList"][0][@"metadata"] isKindOfClass:NSDictionary.class]
                    ? probeDictionary[@"songList"][0][@"metadata"]
                    : nil;
            bestShort = [probeMetadata[@"bundleShortVersionString"] description] ?: @"?";
            break;
        }
        high = index;
        if (index == 0)
            break;
        step *= 2;
    }

    /* Phase B: binary search in (low, high) for the newest compatible build. */
    while (low >= 0 && low + 1 < high && probes < kMaxProbes) {
        NSInteger middle = low + (high - low) / 2;
        if ([dead containsIndex:static_cast<NSUInteger>(middle)]) {
            NSInteger alternative = -1;
            for (NSInteger delta = 1; delta < (high - low); ++delta) {
                if (middle + delta < high && ![dead containsIndex:static_cast<NSUInteger>(middle + delta)]) {
                    alternative = middle + delta;
                    break;
                }
                if (middle - delta > low && ![dead containsIndex:static_cast<NSUInteger>(middle - delta)]) {
                    alternative = middle - delta;
                    break;
                }
            }
            if (alternative < 0)
                break;
            middle = alternative;
        }

        NSString *versionId = versions[static_cast<NSUInteger>(middle)];
        ++probes;
        NSData *probeData = nil;
        NSDictionary *probeDictionary = oneios_store_fetch_volume_download(context, versionId, &probeData);
        NSString *probeMinOS =
            oneios_store_song_list_valid(probeDictionary) ? oneios_store_extract_song_min_os(probeDictionary[@"songList"][0]) : nil;

        if (!probeMinOS) {
            [dead addIndex:static_cast<NSUInteger>(middle)];
            continue;
        }
        if (oneios_os_version_is_compatible_c(probeMinOS.UTF8String, deviceVersion)) {
            low = middle;
            bestDictionary = probeDictionary;
            bestData = probeData;
            bestMinOS = probeMinOS;
            bestVersion = versionId;
            NSDictionary *probeMetadata =
                [probeDictionary[@"songList"][0][@"metadata"] isKindOfClass:NSDictionary.class]
                    ? probeDictionary[@"songList"][0][@"metadata"]
                    : nil;
            bestShort = [probeMetadata[@"bundleShortVersionString"] description] ?: @"?";
        } else {
            high = middle;
        }
    }

    if (bestDictionary && bestData && bestVersion) {
        oneios_store_compat_cache_set(cacheKey, bestVersion);
        os_log(OS_LOG_DEFAULT,
               "OneiOSAppleID: resolved compatible adamId=%{public}@ extVrsId=%{public}@ (v%{public}@ "
               "minOS=%{public}@, probes=%d, replaced=%{public}@)",
               adamId, bestVersion, bestShort ?: @"?", bestMinOS ?: @"?", probes, currentVersion);
        if (outDictionary)
            *outDictionary = bestDictionary;
        if (outData)
            *outData = bestData;
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "OneiOSAppleID: no iOS %ld.%ld.%ld-compatible build found for adamId=%{public}@ (probes=%d)",
           deviceVersion.major, deviceVersion.minor, deviceVersion.patch, adamId, probes);
    (void)initialData;
    return 0;
}

/* --- SSV FairPlay SAP signing -> loopback sapd (the Apple ID sign-in gap) --- */
static id oneios_ssv_signature_with_data(id self, SEL selector, id data, NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, NSError *__autoreleasing *)>(oneios_original_ssv_signature_with_data);
    NSUInteger inputLength = [data isKindOfClass:NSData.class] ? static_cast<NSData *>(data).length : 0;
    NSError *sapdError = nil;
    NSData *signature = oneios_sapd_sign_sync(data, &sapdError);
    if (signature.length > 0) {
        os_log(OS_LOG_DEFAULT, "OneiOSAppleID: SSVFairPlaySAPSession signatureWithData %lu B -> sapd %lu B",
               static_cast<unsigned long>(inputLength), static_cast<unsigned long>(signature.length));
        if (error)
            *error = nil;
        return signature;
    }
    os_log_error(OS_LOG_DEFAULT,
                 "OneiOSAppleID: SSVFairPlaySAPSession signatureWithData %lu B -> sapd unavailable (%{public}@), "
                 "falling back to native signing",
                 static_cast<unsigned long>(inputLength), sapdError);
    return original(self, selector, data, error);
}

static void oneios_ssv_sign_data_completion(id self, SEL selector, id data,
                                            void (^completionBlock)(NSData *, NSError *))
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, void (^)(NSData *, NSError *))>(
        oneios_original_ssv_sign_data_completion);
    if (![data isKindOfClass:NSData.class] || !completionBlock) {
        original(self, selector, data, completionBlock);
        return;
    }
    NSUInteger inputLength = static_cast<NSData *>(data).length;
    oneios_sapd_sign_async(data, 20.0, ^(NSData *signature, NSError *error) {
        if (signature.length > 0) {
            os_log(OS_LOG_DEFAULT, "OneiOSAppleID: SSVFairPlaySAPSession signData(async) %lu B -> sapd %lu B",
                   static_cast<unsigned long>(inputLength), static_cast<unsigned long>(signature.length));
            completionBlock(signature, nil);
            return;
        }
        os_log_error(OS_LOG_DEFAULT,
                     "OneiOSAppleID: SSVFairPlaySAPSession signData(async) %lu B -> sapd unavailable (%{public}@), "
                     "falling back to native signing",
                     static_cast<unsigned long>(inputLength), error);
        original(self, selector, data, completionBlock);
    });
}

/* --- One consistent store User-Agent, with the opt-in STDRDL download rewrite --- */
static id oneios_maybe_rewrite_store_request(id request)
{
    if (![request isKindOfClass:NSURLRequest.class])
        return request;
    NSURLRequest *originalRequest = static_cast<NSURLRequest *>(request);
    NSString *host = originalRequest.URL.host;
    NSString *path = originalRequest.URL.path;

    BOOL isBuy = [host isEqualToString:@"buy.itunes.apple.com"] || [host hasSuffix:@"-buy.itunes.apple.com"] ||
                 [path containsString:@"buyProduct"] || [path containsString:@"volumeStoreDownloadProduct"];
    BOOL wantsUserAgent = isBuy ||
                          [host isEqualToString:@"pd.itunes.apple.com"] ||
                          [host isEqualToString:@"entitlements.itunes.apple.com"] ||
                          ([host isEqualToString:@"auth.itunes.apple.com"] && [path hasPrefix:@"/auth/v1/native"]);
    if (!wantsUserAgent)
        return request;
    NSString *userAgent = oneios_store_user_agent();

    NSDictionary *body = nil;
    if (originalRequest.HTTPBody.length > 0) {
        id parsed = [NSPropertyListSerialization propertyListWithData:originalRequest.HTTPBody
                                                              options:0
                                                               format:NULL
                                                                error:nil];
        if ([parsed isKindOfClass:NSDictionary.class])
            body = static_cast<NSDictionary *>(parsed);
    }
    NSString *adamId = body ? [body[@"salableAdamId"] description] : nil;
    NSString *guid = body ? [body[@"guid"] description] : nil;
    NSString *pricingParameters = body ? [body[@"pricingParameters"] description] : nil;

    /* Opt-in (ONEIOS_STORE_DOWNLOAD=1): STDRDL buyProduct -> volumeStoreDownloadProduct without
     * the unprovisioned fairplayd.H2 kbsync, appExtVrsId forwarded as externalVersionId. */
    if (oneios_store_download_enabled() &&
        oneios_store_should_rewrite_stdrdl_c(path.UTF8String, pricingParameters.UTF8String, adamId.UTF8String,
                                             guid.UTF8String)) {
        NSString *externalVersionId = oneios_store_clean_external_version(body[@"appExtVrsId"]);
        NSString *query = originalRequest.URL.query.length
                              ? [NSString stringWithFormat:@"?%@", originalRequest.URL.query]
                              : @"";
        NSString *urlString = [NSString
            stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct%@",
                             host ?: @"p11-buy.itunes.apple.com", query];
        NSMutableDictionary *newBody = [NSMutableDictionary
            dictionaryWithDictionary:@{ @"salableAdamId" : adamId, @"guid" : guid, @"creditDisplay" : @"" }];
        if (externalVersionId.length > 0)
            newBody[@"externalVersionId"] = externalVersionId;
        NSData *newBodyData = [NSPropertyListSerialization dataWithPropertyList:newBody
                                                                         format:NSPropertyListXMLFormat_v1_0
                                                                        options:0
                                                                          error:nil];
        if (newBodyData.length > 0) {
            NSMutableURLRequest *rewritten = [request isKindOfClass:NSMutableURLRequest.class]
                                                ? static_cast<NSMutableURLRequest *>(request)
                                                : [originalRequest mutableCopy];
            rewritten.URL = [NSURL URLWithString:urlString];
            rewritten.HTTPBody = newBodyData;
            [rewritten setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
            [rewritten setValue:[NSString stringWithFormat:@"%lu", static_cast<unsigned long>(newBodyData.length)]
                  forHTTPHeaderField:@"Content-Length"];
            [rewritten setValue:userAgent forHTTPHeaderField:@"User-Agent"];
            objc_setAssociatedObject(rewritten, &oneios_store_context_key,
                                     oneios_store_context_for_request(rewritten, body, userAgent),
                                     OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            os_log(OS_LOG_DEFAULT,
                   "OneiOSAppleID: rewrote STDRDL buyProduct -> volumeStoreDownloadProduct adamId=%{public}@ "
                   "extVrsId=%{public}@",
                   adamId, externalVersionId ?: @"(auto)");
            return rewritten;
        }
    }

    NSMutableURLRequest *rewritten = [request isKindOfClass:NSMutableURLRequest.class]
                                       ? static_cast<NSMutableURLRequest *>(request)
                                       : [originalRequest mutableCopy];
    [rewritten setValue:userAgent forHTTPHeaderField:@"User-Agent"];
    if (oneios_store_download_enabled() && body &&
        ([path containsString:@"buyProduct"] || [path containsString:@"volumeStoreDownloadProduct"])) {
        objc_setAssociatedObject(rewritten, &oneios_store_context_key,
                                 oneios_store_context_for_request(rewritten, body, userAgent),
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return rewritten;
}

static void oneios_store_attach_context(id task, id request)
{
    if (!task || !request)
        return;
    NSDictionary *context = objc_getAssociatedObject(request, &oneios_store_context_key);
    if (context)
        objc_setAssociatedObject(task, &oneios_store_context_key, context, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

/* The signpostID is passed through unchanged. The method's own width varies by build (`I` on iOS 27.2.1,
 * `Q` on earlier ones), and this replacement reads it as the widest one: on arm64 an integer argument
 * arrives in a register whose low 32 bits are the value a 32-bit parameter carries, and the original reads
 * those same low bits back, so a narrower declared width does not change what the caller sees. The hook
 * never uses the value itself. */
static id oneios_ams_data_task_signpost(id self, SEL selector, id request, unsigned long long signpostID,
                                        id completionHandler)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, unsigned long long, id)>(oneios_original_ams_data_task_signpost);
    id rewritten = oneios_maybe_rewrite_store_request(request);
    id task = original(self, selector, rewritten, signpostID, completionHandler);
    oneios_store_attach_context(task, rewritten);
    return task;
}

static id oneios_ams_data_task_completion(id self, SEL selector, id request, id completionHandler)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, id)>(oneios_original_ams_data_task_completion);
    id rewritten = oneios_maybe_rewrite_store_request(request);
    id task = original(self, selector, rewritten, completionHandler);
    oneios_store_attach_context(task, rewritten);
    return task;
}

static id oneios_ams_data_task(id self, SEL selector, id request)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id)>(oneios_original_ams_data_task);
    id rewritten = oneios_maybe_rewrite_store_request(request);
    id task = original(self, selector, rewritten);
    oneios_store_attach_context(task, rewritten);
    return task;
}

/* --- Storefront suffix normalization (,32 -> ,29) --- */
static void oneios_ac_set_storefront(id self, SEL selector, id storefront)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id)>(oneios_original_ac_set_storefront);
    original(self, selector, oneios_store_normalized_storefront(storefront));
}

static void oneios_ac_set_storefront_media_type(id self, SEL selector, id storefront, id mediaType)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id)>(oneios_original_ac_set_storefront_media_type);
    original(self, selector, oneios_store_normalized_storefront(storefront), mediaType);
}

static id oneios_http_value_for_header_field(id self, SEL selector, id field)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id)>(oneios_original_http_value_for_header_field);
    id value = original(self, selector, field);
    if ([field isKindOfClass:NSString.class] &&
        oneios_store_header_is_store_front_c(static_cast<NSString *>(field).UTF8String) &&
        [self isKindOfClass:NSHTTPURLResponse.class]) {
        NSHTTPURLResponse *response = static_cast<NSHTTPURLResponse *>(self);
        if (oneios_store_host_is_itunes_c(response.URL.host.UTF8String))
            return oneios_store_normalized_storefront(value);
    }
    return value;
}

static id oneios_http_all_header_fields(id self, SEL selector)
{
    auto original = reinterpret_cast<id (*)(id, SEL)>(oneios_original_http_all_header_fields);
    id headers = original(self, selector);
    if (![headers isKindOfClass:NSDictionary.class] || ![self isKindOfClass:NSHTTPURLResponse.class])
        return headers;
    NSHTTPURLResponse *response = static_cast<NSHTTPURLResponse *>(self);
    if (!oneios_store_host_is_itunes_c(response.URL.host.UTF8String))
        return headers;
    NSDictionary *dictionary = static_cast<NSDictionary *>(headers);
    for (NSString *key in dictionary) {
        if ([key isKindOfClass:NSString.class] && oneios_store_header_is_store_front_c(key.UTF8String) &&
            [dictionary[key] isKindOfClass:NSString.class]) {
            return oneios_store_normalized_headers(dictionary);
        }
    }
    return headers;
}

/* --- APSR reverse-push disable (kills a 30 s IDS timeout on buyProduct) --- */
static double oneios_reverse_push_sampling_percentage(id self, SEL selector, id task)
{
    (void)self;
    (void)selector;
    (void)task;
    return 0.0;
}

static void oneios_set_reverse_push_type(id self, SEL selector, long long type)
{
    (void)type;
    auto original = reinterpret_cast<void (*)(id, SEL, long long)>(oneios_original_set_reverse_push_type);
    original(self, selector, 0);
}

static long long oneios_reverse_push_type(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return 0;
}

/* --- Store download path (AMSURLProtocolHandler), gated behind ONEIOS_STORE_DOWNLOAD=1 --- */
static int oneios_store_status_is_zero(NSDictionary *dictionary)
{
    id status = dictionary[@"status"];
    if (!status || status == [NSNull null])
        return 0;
    if ([status isKindOfClass:NSNumber.class])
        return [static_cast<NSNumber *>(status) integerValue] == 0;
    if ([status isKindOfClass:NSString.class])
        return [static_cast<NSString *>(status) isEqualToString:@"0"];
    return 0;
}

static id oneios_store_protocol_decode(id self, SEL selector, id mutableData, id taskObject,
                                       NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, id, NSError *__autoreleasing *)>(
        oneios_original_store_protocol_decode);
    id decoded = original(self, selector, mutableData, taskObject, error);
    if (!decoded || (error && *error != nil) || !oneios_store_download_enabled())
        return decoded;

    NSURLSessionTask *task =
        [taskObject isKindOfClass:NSURLSessionTask.class] ? static_cast<NSURLSessionTask *>(taskObject) : nil;
    if (!task)
        return decoded;
    NSHTTPURLResponse *response = [task.response isKindOfClass:NSHTTPURLResponse.class]
                                      ? static_cast<NSHTTPURLResponse *>(task.response)
                                      : nil;
    if (!response || response.statusCode != 200 || ![decoded isKindOfClass:NSDictionary.class])
        return decoded;

    NSString *host = response.URL.host;
    NSString *path = response.URL.path;
    BOOL isBuyProduct = [path containsString:@"buyProduct"];
    BOOL isVolumeDownload = [path containsString:@"volumeStoreDownloadProduct"];
    if ((!isBuyProduct && !isVolumeDownload) || !oneios_store_host_is_itunes_c(host.UTF8String))
        return decoded;
    NSDictionary *dictionary = static_cast<NSDictionary *>(decoded);

    NSURLRequest *currentRequest = task.currentRequest ?: task.originalRequest;
    os_log(OS_LOG_DEFAULT,
           "OneiOSAppleID: decode path=%{public}@ status=%{public}@ failureType=%{public}@ songs=%lu", path ?: @"?",
           dictionary[@"status"] ?: @"nil", dictionary[@"failureType"] ?: @"nil",
           static_cast<unsigned long>([dictionary[@"songList"] isKindOfClass:NSArray.class]
                                          ? static_cast<NSArray *>(dictionary[@"songList"]).count
                                          : 0));

    NSDictionary *context = objc_getAssociatedObject(task, &oneios_store_context_key);
    if (!context && currentRequest) {
        NSDictionary *body = nil;
        if (currentRequest.HTTPBody.length > 0) {
            id parsed = [NSPropertyListSerialization propertyListWithData:currentRequest.HTTPBody
                                                                  options:0
                                                                   format:NULL
                                                                    error:nil];
            if ([parsed isKindOfClass:NSDictionary.class])
                body = static_cast<NSDictionary *>(parsed);
        }
        context = oneios_store_context_for_request(currentRequest, body, oneios_store_user_agent());
    }
    if (!context)
        return decoded;

    /* Overlay the freshest wire headers from the task's current request. */
    if (currentRequest.allHTTPHeaderFields.count > 0) {
        NSMutableDictionary *updated = [context mutableCopy];
        NSMutableDictionary *headers = [context[@"headers"] isKindOfClass:NSDictionary.class]
                                           ? [context[@"headers"] mutableCopy]
                                           : [NSMutableDictionary dictionary];
        [headers addEntriesFromDictionary:currentRequest.allHTTPHeaderFields];
        updated[@"headers"] = [headers copy];
        context = [updated copy];
    }

    /* Case A: STDQ free-app purchase succeeded (status=0, no dialog/failure, empty songList)
     * -> auto-issue volumeStoreDownloadProduct and return the populated songList. */
    if (isBuyProduct &&
        oneios_store_should_auto_download_stdq_c([context[@"isIAP"] boolValue] ? 1 : 0,
                                                 oneios_store_status_is_zero(dictionary),
                                                 dictionary[@"dialog"] != nil, dictionary[@"failureType"] != nil,
                                                 oneios_store_song_list_valid(dictionary),
                                                 [context[@"pricingParameters"] UTF8String])) {
        NSString *adamId = context[@"adamId"];
        os_log(OS_LOG_DEFAULT, "OneiOSAppleID: STDQ status=0 empty songList adamId=%{public}@ -> auto "
                               "volumeStoreDownloadProduct",
               adamId);
        NSDictionary *volumeDictionary = nil;
        NSData *volumeData = nil;
        const useconds_t autoDelays[3] = {0, 500000, 1000000};
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (autoDelays[attempt] > 0)
                usleep(autoDelays[attempt]);
            NSData *data = nil;
            NSDictionary *candidate = oneios_store_fetch_volume_download(context, context[@"appExtVrsId"], &data);
            if (oneios_store_song_list_valid(candidate)) {
                volumeDictionary = candidate;
                volumeData = data;
                break;
            }
            id failureType = [candidate isKindOfClass:NSDictionary.class] ? candidate[@"failureType"] : nil;
            os_log(OS_LOG_DEFAULT,
                   "OneiOSAppleID: STDQ auto-download attempt %d adamId=%{public}@ no songList (failureType=%{public}@)",
                   attempt + 1, adamId, failureType ?: @"nil");
            if (failureType && ![[failureType description] isEqualToString:@"9610"])
                break;
        }
        if (volumeDictionary && volumeData) {
            NSDictionary *finalDictionary = volumeDictionary;
            NSDictionary *compatDictionary = nil;
            NSData *compatData = nil;
            if (oneios_store_resolve_compatible_download(context, volumeDictionary, volumeData, &compatDictionary,
                                                         &compatData))
                finalDictionary = compatDictionary;
            os_log(OS_LOG_DEFAULT,
                   "OneiOSAppleID: STDQ auto-download injected songList (count=%lu) adamId=%{public}@",
                   static_cast<unsigned long>([finalDictionary[@"songList"] isKindOfClass:NSArray.class]
                                                  ? static_cast<NSArray *>(finalDictionary[@"songList"]).count
                                                  : 0),
                   adamId);
            return finalDictionary;
        }
        return decoded;
    }

    /* Case B: volumeStoreDownloadProduct returned a songList -> ensure a guest-compatible
     * MinimumOSVersion build. */
    if (isVolumeDownload && oneios_store_song_list_valid(dictionary)) {
        NSData *originalData = [mutableData isKindOfClass:NSData.class] ? static_cast<NSData *>(mutableData) : nil;
        NSDictionary *compatDictionary = nil;
        NSData *compatData = nil;
        if (oneios_store_resolve_compatible_download(context, dictionary, originalData, &compatDictionary,
                                                     &compatData))
            return compatDictionary;
    }

    /* Case C: volumeStoreDownloadProduct transient failureType=5002 -> bounded retry with
     * short backoff and the full session headers. */
    if (isVolumeDownload && !oneios_store_song_list_valid(dictionary) && dictionary[@"failureType"] &&
        oneios_store_failure_type_is_transient_c([[dictionary[@"failureType"] description] UTF8String])) {
        NSString *adamId = context[@"adamId"] ?: @"?";
        const useconds_t retryDelays[3] = {500000, 1200000, 2000000};
        for (int attempt = 0; attempt < 3; ++attempt) {
            usleep(retryDelays[attempt]);
            NSData *retryData = nil;
            NSDictionary *retry = oneios_store_fetch_volume_download(context, context[@"appExtVrsId"], &retryData);
            id failureType = [retry isKindOfClass:NSDictionary.class] ? retry[@"failureType"] : nil;
            NSUInteger songCount = [retry[@"songList"] isKindOfClass:NSArray.class]
                                       ? static_cast<NSArray *>(retry[@"songList"]).count
                                       : 0;
            os_log(OS_LOG_DEFAULT,
                   "OneiOSAppleID: volumeStoreDownloadProduct 5002 retry %d/3 adamId=%{public}@ -> songs=%lu "
                   "failureType=%{public}@",
                   attempt + 1, adamId, static_cast<unsigned long>(songCount), failureType ?: @"nil");
            if (oneios_store_song_list_valid(retry)) {
                NSDictionary *finalDictionary = retry;
                NSDictionary *compatDictionary = nil;
                NSData *compatData = nil;
                if (oneios_store_resolve_compatible_download(context, retry, retryData, &compatDictionary,
                                                             &compatData))
                    finalDictionary = compatDictionary;
                return finalDictionary;
            }
            if (failureType &&
                !oneios_store_failure_type_is_transient_c([[failureType description] UTF8String]))
                break;
        }
    }

    return decoded;
}

// One hook of an activator, tried whatever the others did. A selector whose ABI this build does not have must
// not keep the remaining hooks of the same activator from being installed: iOS 27.2.1 (24B156) changed three of
// them, and the old chain (the next hook only when the previous one succeeded) left the rest unhooked after the
// first refusal. The activator reports the first refusal; every hook that fits is installed.
static BOOL oneios_try_hook(BOOL *allOk, NSError **first, Class target, const char *selectorName,
                            const char *expectedRet, const char *const *expectedArgs, unsigned argCount,
                            IMP replacement, IMP *originalOut, BOOL *hookedFlag, NSString *label)
{
    NSError *one = nil;
    BOOL hooked = oneios_replace_method(target, selectorName, expectedRet, expectedArgs, argCount, replacement,
                                        originalOut, hookedFlag, label, &one);
    if (!hooked) {
        *allOk = NO;
        if (*first == nil)
            *first = one;
    }
    return hooked;
}

BOOL oneios_appleid_activate_store_signing(Class ssvFairPlaySAPSession, NSError **error)
{
    if (!ssvFairPlaySAPSession)
        return YES;
    static const char *const kSignatureArgs[] = {"@", ":", "@", "^@"};
    static const char *const kCompletionArgs[] = {"@", ":", "@", "@"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    NSError *first = nil;
    oneios_try_hook(&ok, &first, ssvFairPlaySAPSession, "signatureWithData:error:", "@", kSignatureArgs,
                    sizeof(kSignatureArgs) / sizeof(kSignatureArgs[0]),
                    reinterpret_cast<IMP>(oneios_ssv_signature_with_data), &oneios_original_ssv_signature_with_data,
                    &oneios_ssv_signature_with_data_hooked, @"-[SSVFairPlaySAPSession signatureWithData:error:]");
    oneios_try_hook(&ok, &first, ssvFairPlaySAPSession, "signData:completionBlock:", "v", kCompletionArgs,
                    sizeof(kCompletionArgs) / sizeof(kCompletionArgs[0]),
                    reinterpret_cast<IMP>(oneios_ssv_sign_data_completion), &oneios_original_ssv_sign_data_completion,
                    &oneios_ssv_sign_data_completion_hooked, @"-[SSVFairPlaySAPSession signData:completionBlock:]");
    os_unfair_lock_unlock(&oneios_appleid_lock);
    if (!ok && error)
        *error = first;
    return ok;
}

BOOL oneios_appleid_activate_store_user_agent(Class amsURLSession, NSError **error)
{
    if (!amsURLSession)
        return YES;
    static const char *const kDataTaskArgs[] = {"@", ":", "@"};
    static const char *const kDataTaskCompletionArgs[] = {"@", ":", "@", "@"};
    static const char *const kDataTaskSignpostArgs[] = {"@", ":", "@", "INT", "@"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    NSError *first = nil;
    oneios_try_hook(&ok, &first, amsURLSession, "dataTaskWithRequest:signpostID:completionHandler:", "@",
                    kDataTaskSignpostArgs, sizeof(kDataTaskSignpostArgs) / sizeof(kDataTaskSignpostArgs[0]),
                    reinterpret_cast<IMP>(oneios_ams_data_task_signpost), &oneios_original_ams_data_task_signpost,
                    &oneios_ams_data_task_signpost_hooked,
                    @"-[AMSURLSession dataTaskWithRequest:signpostID:completionHandler:]");
    oneios_try_hook(&ok, &first, amsURLSession, "dataTaskWithRequest:completionHandler:", "@",
                    kDataTaskCompletionArgs, sizeof(kDataTaskCompletionArgs) / sizeof(kDataTaskCompletionArgs[0]),
                    reinterpret_cast<IMP>(oneios_ams_data_task_completion), &oneios_original_ams_data_task_completion,
                    &oneios_ams_data_task_completion_hooked,
                    @"-[AMSURLSession dataTaskWithRequest:completionHandler:]");
    oneios_try_hook(&ok, &first, amsURLSession, "dataTaskWithRequest:", "@", kDataTaskArgs,
                    sizeof(kDataTaskArgs) / sizeof(kDataTaskArgs[0]), reinterpret_cast<IMP>(oneios_ams_data_task),
                    &oneios_original_ams_data_task, &oneios_ams_data_task_hooked,
                    @"-[AMSURLSession dataTaskWithRequest:]");
    os_unfair_lock_unlock(&oneios_appleid_lock);
    if (!ok && error)
        *error = first;
    return ok;
}

BOOL oneios_appleid_activate_storefront(Class account, Class httpURLResponse, NSError **error)
{
    if (!account && !httpURLResponse)
        return YES;
    static const char *const kSetterArgs[] = {"@", ":", "@"};
    static const char *const kSetterMediaArgs[] = {"@", ":", "@", "@"};
    static const char *const kGetterArgs[] = {"@", ":"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    if (account) {
        ok = oneios_replace_method(account, "ams_setStorefront:forMediaType:", "v", kSetterMediaArgs,
                                   sizeof(kSetterMediaArgs) / sizeof(kSetterMediaArgs[0]),
                                   reinterpret_cast<IMP>(oneios_ac_set_storefront_media_type),
                                   &oneios_original_ac_set_storefront_media_type,
                                   &oneios_ac_set_storefront_media_type_hooked,
                                   @"-[ACAccount ams_setStorefront:forMediaType:]", error);
        if (ok) {
            ok = oneios_replace_method(account, "ams_setStorefront:", "v", kSetterArgs,
                                       sizeof(kSetterArgs) / sizeof(kSetterArgs[0]),
                                       reinterpret_cast<IMP>(oneios_ac_set_storefront),
                                       &oneios_original_ac_set_storefront, &oneios_ac_set_storefront_hooked,
                                       @"-[ACAccount ams_setStorefront:]", error);
        }
    }
    if (ok && httpURLResponse) {
        ok = oneios_replace_method(httpURLResponse, "valueForHTTPHeaderField:", "@", kSetterArgs,
                                   sizeof(kSetterArgs) / sizeof(kSetterArgs[0]),
                                   reinterpret_cast<IMP>(oneios_http_value_for_header_field),
                                   &oneios_original_http_value_for_header_field,
                                   &oneios_http_value_for_header_field_hooked,
                                   @"-[NSHTTPURLResponse valueForHTTPHeaderField:]", error);
        if (ok) {
            ok = oneios_replace_method(httpURLResponse, "allHeaderFields", "@", kGetterArgs,
                                       sizeof(kGetterArgs) / sizeof(kGetterArgs[0]),
                                       reinterpret_cast<IMP>(oneios_http_all_header_fields),
                                       &oneios_original_http_all_header_fields,
                                       &oneios_http_all_header_fields_hooked,
                                       @"-[NSHTTPURLResponse allHeaderFields]", error);
        }
    }
    os_unfair_lock_unlock(&oneios_appleid_lock);
    return ok;
}

BOOL oneios_appleid_activate_reverse_push(Class purchaseProtocolHandler, Class urlRequestProperties, NSError **error)
{
    if (!purchaseProtocolHandler && !urlRequestProperties)
        return YES;
    static const char *const kGetterArgs[] = {"@", ":"};
    /* +[AMSPurchaseProtocolHandler reversePushSamplingPercentageForTask:] is a class method with the task
     * argument: (Class self, SEL _cmd, id task). The 2-argument getter table made it "Unexpected ABI" on
     * iOS 27.2.1 (24B156), where the method really carries three arguments. */
    static const char *const kTaskArgs[] = {"@", ":", "@"};
    static const char *const kSetterTypeArgs[] = {"@", ":", "INT"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = YES;
    NSError *first = nil;
    if (purchaseProtocolHandler) {
        oneios_try_hook(&ok, &first, object_getClass(purchaseProtocolHandler),
                        "reversePushSamplingPercentageForTask:", "d", kTaskArgs,
                        sizeof(kTaskArgs) / sizeof(kTaskArgs[0]),
                        reinterpret_cast<IMP>(oneios_reverse_push_sampling_percentage),
                        &oneios_original_reverse_push_sampling_percentage,
                        &oneios_reverse_push_sampling_percentage_hooked,
                        @"+[AMSPurchaseProtocolHandler reversePushSamplingPercentageForTask:]");
    }
    if (urlRequestProperties) {
        oneios_try_hook(&ok, &first, urlRequestProperties, "setReversePushType:", "v", kSetterTypeArgs,
                        sizeof(kSetterTypeArgs) / sizeof(kSetterTypeArgs[0]),
                        reinterpret_cast<IMP>(oneios_set_reverse_push_type),
                        &oneios_original_set_reverse_push_type, &oneios_set_reverse_push_type_hooked,
                        @"-[AMSURLRequestProperties setReversePushType:]");
        oneios_try_hook(&ok, &first, urlRequestProperties, "reversePushType", "q", kGetterArgs,
                        sizeof(kGetterArgs) / sizeof(kGetterArgs[0]),
                        reinterpret_cast<IMP>(oneios_reverse_push_type), &oneios_original_reverse_push_type,
                        &oneios_reverse_push_type_hooked, @"-[AMSURLRequestProperties reversePushType]");
    }
    os_unfair_lock_unlock(&oneios_appleid_lock);
    if (!ok && error)
        *error = first;
    return ok;
}

BOOL oneios_appleid_activate_store_download(Class amsURLProtocolHandler, NSError **error)
{
    /* Opt-in until the purchase/download flow is phone-proven on OneiOS. */
    if (!oneios_store_download_enabled())
        return YES;
    if (!amsURLProtocolHandler)
        return YES;
    static const char *const kDecodeArgs[] = {"@", ":", "@", "@", "^@"};
    os_unfair_lock_lock(&oneios_appleid_lock);
    BOOL ok = oneios_replace_method(amsURLProtocolHandler, "decodeMutableData:task:error:", "@", kDecodeArgs,
                                    sizeof(kDecodeArgs) / sizeof(kDecodeArgs[0]),
                                    reinterpret_cast<IMP>(oneios_store_protocol_decode),
                                    &oneios_original_store_protocol_decode, &oneios_store_protocol_decode_hooked,
                                    @"-[AMSURLProtocolHandler decodeMutableData:task:error:]", error);
    os_unfair_lock_unlock(&oneios_appleid_lock);
    return ok;
}

#if ONEIOS_APPLEID_TEST
void oneios_appleid_reset_for_test(void)
{
    os_unfair_lock_lock(&oneios_appleid_lock);
    oneios_original_acd_add = NULL;
    oneios_original_acd_update = NULL;
    oneios_original_acd_mgr_add = NULL;
    oneios_original_acd_mgr_set = NULL;
    oneios_original_array_for_key = NULL;
    oneios_original_bag_value = NULL;
    oneios_bag_value_class = Nil;
    oneios_failing_bag_value_class = Nil;
    oneios_frozen_bag_value_imp = NULL;
    oneios_acd_add_hooked = NO;
    oneios_acd_update_hooked = NO;
    oneios_acd_mgr_add_hooked = NO;
    oneios_acd_mgr_set_hooked = NO;
    oneios_bag_array_hooked = NO;
    oneios_bag_value_hooked = NO;
    oneios_fairplay_agent_hooked = NO;
    oneios_original_ssv_signature_with_data = NULL;
    oneios_original_ssv_sign_data_completion = NULL;
    oneios_original_ams_data_task_signpost = NULL;
    oneios_original_ams_data_task_completion = NULL;
    oneios_original_ams_data_task = NULL;
    oneios_original_ac_set_storefront = NULL;
    oneios_original_ac_set_storefront_media_type = NULL;
    oneios_original_http_value_for_header_field = NULL;
    oneios_original_http_all_header_fields = NULL;
    oneios_original_reverse_push_sampling_percentage = NULL;
    oneios_original_set_reverse_push_type = NULL;
    oneios_original_reverse_push_type = NULL;
    oneios_original_store_protocol_decode = NULL;
    oneios_ssv_signature_with_data_hooked = NO;
    oneios_ssv_sign_data_completion_hooked = NO;
    oneios_ams_data_task_signpost_hooked = NO;
    oneios_ams_data_task_completion_hooked = NO;
    oneios_ams_data_task_hooked = NO;
    oneios_ac_set_storefront_hooked = NO;
    oneios_ac_set_storefront_media_type_hooked = NO;
    oneios_http_value_for_header_field_hooked = NO;
    oneios_http_all_header_fields_hooked = NO;
    oneios_reverse_push_sampling_percentage_hooked = NO;
    oneios_set_reverse_push_type_hooked = NO;
    oneios_reverse_push_type_hooked = NO;
    oneios_store_protocol_decode_hooked = NO;
    os_unfair_lock_lock(&oneios_store_compat_cache_lock);
    oneios_store_compat_cache = nil;
    os_unfair_lock_unlock(&oneios_store_compat_cache_lock);
    os_unfair_lock_unlock(&oneios_appleid_lock);
}
#else
/*
 * Probe whether OneiOS's hosted kernel FairPlayIOKit bridge (0118) is active.
 * Mirrors tools/sapd/fairplay_serve.c so this dylib stays decoupled from IOKit at link time.
 */
static BOOL oneios_kernel_has_fairplay_bridge(void)
{
    typedef void *(*matching_fn_t)(const char *);
    typedef mach_port_t (*get_service_fn_t)(mach_port_t, void *);
    typedef kern_return_t (*obj_release_fn_t)(mach_port_t);

    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!iokit)
        return NO;
    auto fnMatching = reinterpret_cast<matching_fn_t>(dlsym(iokit, "IOServiceMatching"));
    auto fnGet = reinterpret_cast<get_service_fn_t>(dlsym(iokit, "IOServiceGetMatchingService"));
    auto fnRelease = reinterpret_cast<obj_release_fn_t>(dlsym(iokit, "IOObjectRelease"));
    if (!fnMatching || !fnGet || !fnRelease)
        return NO;

    static const char *const kDrivers[] = {"com_apple_driver_FairPlayIOKit", "AvpFairPlayDriver"};
    for (size_t i = 0; i < sizeof(kDrivers) / sizeof(kDrivers[0]); ++i) {
        void *match = fnMatching(kDrivers[i]);
        if (match) {
            mach_port_t svc = fnGet(MACH_PORT_NULL, match);
            if (MACH_PORT_VALID(svc)) {
                (void)fnRelease(svc);
                return YES;
            }
        }
    }
    return NO;
}

static OSStatus oneios_sec_item_add(CFDictionaryRef attributes, CFTypeRef *result)
{
    if (oneios_active_roles & kOneiOSAppleIDRoleKeychain) {
        CFDictionaryRef fixed = oneios_appleid_downgrade_keychain_attributes(attributes);
        if (fixed) {
            OSStatus status = SecItemAdd(fixed, result);
            CFRelease(fixed);
            return status;
        }
    }
    return SecItemAdd(attributes, result);
}

static OSStatus oneios_sec_item_update(CFDictionaryRef query, CFDictionaryRef attributesToUpdate)
{
    if (oneios_active_roles & kOneiOSAppleIDRoleKeychain) {
        CFDictionaryRef fixed = oneios_appleid_downgrade_keychain_attributes(attributesToUpdate);
        if (fixed) {
            OSStatus status = SecItemUpdate(query, fixed);
            CFRelease(fixed);
            return status;
        }
    }
    return SecItemUpdate(query, attributesToUpdate);
}

__attribute__((used)) static const struct {
    const void *replacement;
    const void *original;
} oneios_sec_interpose[] __attribute__((section("__DATA,__interpose"))) = {
    {reinterpret_cast<const void *>(oneios_sec_item_add), reinterpret_cast<const void *>(SecItemAdd)},
    {reinterpret_cast<const void *>(oneios_sec_item_update), reinterpret_cast<const void *>(SecItemUpdate)},
};

static void oneios_appleid_apply(void)
{
    @autoreleasepool {
        NSError *error = nil;
        if ((oneios_active_roles & kOneiOSAppleIDRoleKeychain) &&
            !oneios_appleid_activate_keychain_classes(objc_getClass("ACDKeychain"), objc_getClass("ACDKeychainManager"),
                                                      &error)) {
            os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
        }
        error = nil;
        if ((oneios_active_roles & kOneiOSAppleIDRoleBagShim) &&
            !oneios_appleid_activate_bag_shim(objc_getClass("ISAMSBagShim"), objc_getClass("AMSBagValue"),
                                              objc_getClass("AMSFailingBagValue"), &error)) {
            os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
        }
        error = nil;
        if ((oneios_active_roles & kOneiOSAppleIDRoleFairPlay) &&
            !oneios_appleid_activate_fairplay_agent(objc_getClass("AMSUserAgent"), &error)) {
            os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
        }
        if (oneios_active_roles & kOneiOSAppleIDRoleStore) {
            /* 1. SSV FairPlay SAP signing -> loopback sapd (the Apple ID sign-in gap). */
            error = nil;
            if (!oneios_appleid_activate_store_signing(objc_getClass("SSVFairPlaySAPSession"), &error))
                os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
            /* 2. One consistent store User-Agent across MZAuth, pd.itunes, entitlements.itunes
             *    and buyProduct (X-Token/UA binding). */
            error = nil;
            if (!oneios_appleid_activate_store_user_agent(objc_getClass("AMSURLSession"), &error))
                os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
            /* 3. Storefront normalization (,32 -> ,29): kills the storefront ping-pong
             *    bag-invalidation loop after MZAuth. */
            error = nil;
            if (!oneios_appleid_activate_storefront(objc_getClass("ACAccount"), objc_getClass("NSHTTPURLResponse"),
                                                    &error))
                os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
            /* 4. APSR reverse-push disable (kills a 30 s IDS timeout on buyProduct). */
            error = nil;
            if (!oneios_appleid_activate_reverse_push(objc_getClass("AMSPurchaseProtocolHandler"),
                                                      objc_getClass("AMSURLRequestProperties"), &error))
                os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
            /* 5. Store download path (opt-in: ONEIOS_STORE_DOWNLOAD=1 until phone-proven). */
            error = nil;
            if (!oneios_appleid_activate_store_download(objc_getClass("AMSURLProtocolHandler"), &error))
                os_log_error(OS_LOG_DEFAULT, "OneiOSAppleID: %{public}@", error);
        }
    }
}

static void oneios_appleid_image_added(const struct mach_header *header, intptr_t slide)
{
    (void)header;
    (void)slide;
    oneios_appleid_apply();
}

__attribute__((constructor)) static void oneios_appleid_start(void)
{
    const char *name = getprogname();
    unsigned roles = oneios_appleid_roles_for_process(name);
    if (roles == kOneiOSAppleIDRoleNone)
        return;
    if (roles & kOneiOSAppleIDRoleFairPlay) {
        BOOL hasBridge = oneios_kernel_has_fairplay_bridge();
        const char *envOverride = getenv("ONEIOS_APPLEID_BYPASS_FAIRPLAY");
        if (!oneios_appleid_should_bypass_fairplay_agent(hasBridge, envOverride)) {
            roles &= ~kOneiOSAppleIDRoleFairPlay;
            os_log(OS_LOG_DEFAULT,
                   "OneiOSAppleID: keeping native AMSUserAgent FairPlay device type in %{public}s "
                   "(kernel 0118 FairPlay bridge present=%d)",
                   name ? name : "?", hasBridge ? 1 : 0);
        }
    }
    oneios_active_roles = roles;
    if (oneios_active_roles == kOneiOSAppleIDRoleNone)
        return;
    _dyld_register_func_for_add_image(oneios_appleid_image_added);
}
#endif
