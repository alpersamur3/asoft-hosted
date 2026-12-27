// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for OneiOSCompatLogic.h and AbsintheBag.h (no Darwin SDK required).
#include "../AbsintheBag.h"
#include "../OneiOSCompatLogic.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_appleid_roles(void)
{
    assert(oneios_appleid_roles_for_process_c(NULL) == kOneiOSAppleIDRoleNone);
    assert(oneios_appleid_roles_for_process_c("SpringBoard") == kOneiOSAppleIDRoleNone);
    assert(oneios_appleid_roles_for_process_c("mobileactivationd") == kOneiOSAppleIDRoleNone);
    assert(oneios_appleid_roles_for_process_c("locationd") == kOneiOSAppleIDRoleNone);

    assert(oneios_appleid_roles_for_process_c("akd") == kOneiOSAppleIDRoleKeychain);
    // adid provisions ADI/Anisette after akd: the same passcode-bound keychain write, so the same downgrade.
    assert(oneios_appleid_roles_for_process_c("adid") == kOneiOSAppleIDRoleKeychain);
    // accountsd also carries the store role (redfin injects its libmescal there too:
    // SSV signing and storefront normalization happen alongside the keychain downgrade).
    assert(oneios_appleid_roles_for_process_c("accountsd") ==
           (kOneiOSAppleIDRoleKeychain | kOneiOSAppleIDRoleStore));

    unsigned store_roles = kOneiOSAppleIDRoleBagShim | kOneiOSAppleIDRoleFairPlay | kOneiOSAppleIDRoleStore;
    assert(oneios_appleid_roles_for_process_c("appstored") == store_roles);
    assert(oneios_appleid_roles_for_process_c("itunesstored") == store_roles);
    assert(oneios_appleid_roles_for_process_c("AppStore") == store_roles);
    assert(oneios_appleid_roles_for_process_c("amsaccountsd") == store_roles);
}

static void test_fairplay_agent_guard(void)
{
    // Kernel 0118 FairPlayIOKit bridge present -> keep AMSUserAgent native by default.
    assert(oneios_appleid_should_bypass_fairplay_agent_c(1, NULL) == 0);
    assert(oneios_appleid_should_bypass_fairplay_agent_c(1, "") == 0);
    // FairPlay-less kernel -> bypass AMSUserAgent by default.
    assert(oneios_appleid_should_bypass_fairplay_agent_c(0, NULL) == 1);
    assert(oneios_appleid_should_bypass_fairplay_agent_c(0, "") == 1);
    // Explicit env overrides win in both directions.
    assert(oneios_appleid_should_bypass_fairplay_agent_c(1, "1") == 1);
    assert(oneios_appleid_should_bypass_fairplay_agent_c(0, "0") == 0);
    assert(oneios_appleid_should_bypass_fairplay_agent_c(1, "0") == 0);
    assert(oneios_appleid_should_bypass_fairplay_agent_c(0, "1") == 1);
}

static void test_keychain_downgrade_actions(void)
{
    assert(oneios_appleid_keychain_action_c(0, 0) == kOneiOSKeychainKeep);
    assert(oneios_appleid_keychain_action_c(0, 1) == kOneiOSKeychainReplaceAkpuWithCku);
    assert(oneios_appleid_keychain_action_c(1, 0) == kOneiOSKeychainStripAccessControlSetCku);
    assert(oneios_appleid_keychain_action_c(1, 1) == kOneiOSKeychainStripAccessControlSetCku);
}

static void test_activation_mg_filter(void)
{
    int value = -1;
    assert(oneios_activation_is_target_process_c("mobileactivationd") == 1);
    assert(oneios_activation_is_target_process_c("SpringBoard") == 0);
    assert(oneios_activation_is_target_process_c(NULL) == 0);

    assert(oneios_activation_forced_answer_cstr("CertificateProductionStatus", &value) == 1 && value == 0);
    value = -1;
    assert(oneios_activation_forced_answer_cstr("EffectiveProductionStatusAp", &value) == 1 && value == 0);
    value = -1;
    assert(oneios_activation_forced_answer_cstr("CertificateSecurityMode", &value) == 1 && value == 1);
    value = -1;
    assert(oneios_activation_forced_answer_cstr("EffectiveSecurityModeSEP", &value) == 1 && value == 1);

    value = 42;
    assert(oneios_activation_forced_answer_cstr("ProductType", &value) == 0 && value == 42);
    assert(oneios_activation_forced_answer_cstr("EffectiveSecurityModeAp", &value) == 0 && value == 42);
    assert(oneios_activation_forced_answer_cstr(NULL, &value) == 0);
    assert(oneios_activation_forced_answer_cstr("CertificateProductionStatus", NULL) == 0);
}

static void test_location_target(void)
{
    assert(oneios_location_is_target_process_c("locationd") == 1);
    assert(oneios_location_is_target_process_c("akd") == 0);
    assert(oneios_location_is_target_process_c(NULL) == 0);
}

static void test_store_host_and_headers(void)
{
    // Strict *.itunes.apple.com suffix, as in redfin's libmescal.
    assert(oneios_store_host_is_itunes_c("p11-buy.itunes.apple.com") == 1);
    assert(oneios_store_host_is_itunes_c("pd.itunes.apple.com") == 1);
    assert(oneios_store_host_is_itunes_c("itunes.apple.com") == 0);
    assert(oneios_store_host_is_itunes_c("notitunes.apple.com") == 0);
    assert(oneios_store_host_is_itunes_c("buy.itunes.apple.com.evil.example") == 0);
    assert(oneios_store_host_is_itunes_c("auth.itunes.apple.comx") == 0);
    assert(oneios_store_host_is_itunes_c(NULL) == 0);
    assert(oneios_store_host_is_itunes_c("") == 0);

    // Case-insensitive X-Set-Apple-Store-Front match, exact name only.
    assert(oneios_store_header_is_store_front_c("x-set-apple-store-front") == 1);
    assert(oneios_store_header_is_store_front_c("X-Set-Apple-Store-Front") == 1);
    assert(oneios_store_header_is_store_front_c("X-SET-APPLE-STORE-FRONT") == 1);
    assert(oneios_store_header_is_store_front_c("X-Set-Apple-Store-Front-Extra") == 0);
    assert(oneios_store_header_is_store_front_c("User-Agent") == 0);
    assert(oneios_store_header_is_store_front_c(NULL) == 0);
}

static void test_storefront_normalization(void)
{
    // ,32 (macOS) -> ,29 normalization needed; ,29 and plain storefronts pass through.
    assert(oneios_store_storefront_needs_normalization_c("143441,32") == 1);
    assert(oneios_store_storefront_needs_normalization_c("143465,32,17") == 1);
    assert(oneios_store_storefront_needs_normalization_c("143441,29") == 0);
    assert(oneios_store_storefront_needs_normalization_c("143441") == 0);
    assert(oneios_store_storefront_needs_normalization_c(NULL) == 0);
    assert(oneios_store_storefront_needs_normalization_c("") == 0);
}

static void test_os_version_helpers(void)
{
    oneios_os_version_t version = {0, 0, 0};
    assert(oneios_os_version_parse_c("16.7.16", &version) == 1);
    assert(version.major == 16 && version.minor == 7 && version.patch == 16);
    assert(oneios_os_version_parse_c("16.7", &version) == 1);
    assert(version.major == 16 && version.minor == 7 && version.patch == 0);
    assert(oneios_os_version_parse_c("26", &version) == 1);
    assert(version.major == 26 && version.minor == 0 && version.patch == 0);
    assert(oneios_os_version_parse_c("", &version) == 0);
    assert(oneios_os_version_parse_c("0.7", &version) == 0);
    assert(oneios_os_version_parse_c(NULL, &version) == 0);
    assert(oneios_os_version_parse_c("16.7.16", NULL) == 0);

    assert(oneios_os_version_compare_c(version, version) == 0);
    assert(oneios_os_version_compare_c((oneios_os_version_t){16, 7, 16}, (oneios_os_version_t){16, 8, 0}) == -1);
    assert(oneios_os_version_compare_c((oneios_os_version_t){17, 0, 0}, (oneios_os_version_t){16, 9, 9}) == 1);

    // An unreadable MinimumOSVersion counts as compatible (never interfere).
    assert(oneios_os_version_is_compatible_c(NULL, (oneios_os_version_t){16, 7, 16}) == 1);
    assert(oneios_os_version_is_compatible_c("garbage", (oneios_os_version_t){16, 7, 16}) == 1);
    assert(oneios_os_version_is_compatible_c("16.7.16", (oneios_os_version_t){16, 7, 16}) == 1);
    assert(oneios_os_version_is_compatible_c("16.7.17", (oneios_os_version_t){16, 7, 16}) == 0);
    assert(oneios_os_version_is_compatible_c("17.0", (oneios_os_version_t){16, 7, 16}) == 0);
    assert(oneios_os_version_is_compatible_c("12.0", (oneios_os_version_t){16, 7, 16}) == 1);
}

static void test_store_download_decisions(void)
{
    // failureType=5002 is the only transient, retried failure redfin retries.
    assert(oneios_store_failure_type_is_transient_c("5002") == 1);
    assert(oneios_store_failure_type_is_transient_c("9610") == 0);
    assert(oneios_store_failure_type_is_transient_c("50021") == 0);
    assert(oneios_store_failure_type_is_transient_c(NULL) == 0);

    // STDRDL buyProduct -> volumeStoreDownloadProduct needs buyProduct in the path, STDRDL
    // pricing, and both salableAdamId and guid in the body.
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "517661419",
                                                "0F1B5EA4-6D9A") == 1);
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZBuy.woa/wa/buyProduct", "STDQ", "517661419",
                                                "0F1B5EA4-6D9A") == 0);
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "",
                                                "0F1B5EA4-6D9A") == 0);
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "517661419", "") ==
           0);
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "517661419",
                                                NULL) == 0);
    assert(oneios_store_should_rewrite_stdrdl_c("/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct", "STDRDL",
                                                "517661419", "0F1B5EA4-6D9A") == 0);
    assert(oneios_store_should_rewrite_stdrdl_c(NULL, "STDRDL", "517661419", "0F1B5EA4-6D9A") == 0);

    // One-tap STDQ auto-download: purchase answered status=0, no dialog, no failure, empty
    // songList, and the pricing parameters name the free app (empty or STDQ).
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 0, 0, "STDQ") == 1);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 0, 0, NULL) == 1);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 0, 0, "") == 1);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 0, 0, "STDRDL") == 0);
    assert(oneios_store_should_auto_download_stdq_c(1, 1, 0, 0, 0, "STDQ") == 0);
    assert(oneios_store_should_auto_download_stdq_c(0, 0, 0, 0, 0, "STDQ") == 0);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 1, 0, 0, "STDQ") == 0);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 1, 0, "STDQ") == 0);
    assert(oneios_store_should_auto_download_stdq_c(0, 1, 0, 0, 1, "STDQ") == 0);
}

static void test_absinthe_bag_json(void)
{
    const char *json = kOneiOSAbsintheRequestsJson;
    assert(json != NULL);
    size_t len = strlen(json);
    assert(len > 100 && json[0] == '[' && json[len - 1] == ']');
    // Verify top-level JSON array has exactly 11 rule objects (matching upstream AbsintheBag.h).
    int depth = 0;
    int top_objects = 0;
    int in_string = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = json[i];
        if (in_string) {
            if (c == '\\' && i + 1 < len) {
                ++i;
            } else if (c == '"') {
                in_string = 0;
            }
            continue;
        }
        if (c == '"') {
            in_string = 1;
        } else if (c == '[' || c == '{') {
            if (depth == 1 && c == '{')
                ++top_objects;
            ++depth;
        } else if (c == ']' || c == '}') {
            --depth;
        }
    }
    assert(!in_string && depth == 0);
    assert(top_objects == 11);
    assert(strstr(json, "\"/buyProduct\"") != NULL);
    assert(strstr(json, "X-Apple-I-Client-Time") != NULL);
    assert(strstr(json, "xp_app_install") != NULL);
}

static void test_type_matching(void)
{
    /* BOOL: both encodings Apple's frameworks use. */
    assert(oneios_type_is_bool_c("B") == 1);
    assert(oneios_type_is_bool_c("c") == 1);
    assert(oneios_type_is_bool_c("C") == 0);
    assert(oneios_type_is_bool_c("i") == 0);
    assert(oneios_type_is_bool_c("") == 0);
    assert(oneios_type_is_bool_c(NULL) == 0);

    /* INT: every integer width, signed and unsigned. iOS 27.2.1 (24B156) declares AMSURLSession's signpostID
     * `I` where earlier builds declare `Q`; the check this replaced accepted only q Q l L and made the whole
     * AMSURLSession hook fail with "Unexpected ABI". */
    const char *integers[] = {"c", "C", "s", "S", "i", "I", "l", "L", "q", "Q"};
    for (size_t i = 0; i < sizeof(integers) / sizeof(integers[0]); ++i)
        assert(oneios_type_is_integer_c(integers[i]) == 1);
    assert(oneios_type_is_integer_c("d") == 0);
    assert(oneios_type_is_integer_c("f") == 0);
    assert(oneios_type_is_integer_c("@") == 0);
    assert(oneios_type_is_integer_c("^@") == 0);
    assert(oneios_type_is_integer_c("qq") == 0);
    assert(oneios_type_is_integer_c("") == 0);
    assert(oneios_type_is_integer_c(NULL) == 0);

    /* An object argument: `@`, or a block `@?` (a completion handler, which the hooks pass through). */
    assert(oneios_type_matches_c("@", "@") == 1);
    assert(oneios_type_matches_c("@", "@?") == 1);
    assert(oneios_type_matches_c("@", "^@") == 0);
    assert(oneios_type_matches_c("@", "v") == 0);
    assert(oneios_type_matches_c("@", NULL) == 0);

    /* The two keywords. */
    assert(oneios_type_matches_c("BOOL", "B") == 1);
    assert(oneios_type_matches_c("BOOL", "c") == 1);
    assert(oneios_type_matches_c("BOOL", "i") == 0);
    assert(oneios_type_matches_c("INT", "I") == 1);
    assert(oneios_type_matches_c("INT", "i") == 1);
    assert(oneios_type_matches_c("INT", "Q") == 1);
    assert(oneios_type_matches_c("INT", "@") == 0);

    /* Everything else is the encoding itself, byte for byte. */
    assert(oneios_type_matches_c(":", ":") == 1);
    assert(oneios_type_matches_c("^@", "^@") == 1);
    assert(oneios_type_matches_c("d", "d") == 1);
    assert(oneios_type_matches_c("q", "i") == 0);
    assert(oneios_type_matches_c("d", "f") == 0);
    assert(oneios_type_matches_c(NULL, "@") == 0);
    assert(oneios_type_matches_c("@", NULL) == 0);
}

int main(void)
{
    test_appleid_roles();
    test_fairplay_agent_guard();
    test_keychain_downgrade_actions();
    test_type_matching();
    test_activation_mg_filter();
    test_location_target();
    test_store_host_and_headers();
    test_storefront_normalization();
    test_os_version_helpers();
    test_store_download_decisions();
    test_absinthe_bag_json();
    puts("test_compat_logic: ok");
    return 0;
}
