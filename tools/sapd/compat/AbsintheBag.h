// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (commit 9f681c3358, merged in 90764160f4).
// Default absinthe-requests AMS bag rules used when ISAMSBagShim lacks the key
// (AMSErrorDomain 204 during media-account authentication).
#pragma once

static const char *const kOneiOSAbsintheRequestsJson =
    "[{\"criteria\":{\"path\":\"/buyProduct\",\"buyParams\":{\"addFunds\":\"true\"},"
    "\"host\":\"buy.itunes.apple.com\"},\"body\":true},"
    "{\"headers\":[\"X-Apple-I-Client-Time\"],"
    "\"criteria\":{\"regex\":\"^https://.*-?buy[.]itunes[.]apple[.]com.*/offers/device($|[?].*)\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/commerce/adoption/eligibility.*\"},"
    "\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/WebObjects/MZFinance[.]woa/wa"
    "((/com[.]apple[.]jingle[.]app[.]finance[.]DirectAction)?)/adopt.*\"},\"body\":false,"
    "\"params\":[\"udid\",\"serial-no\"]},"
    "{\"criteria\":{\"regex\":\"^(http|https)://play[.]itunes[.]apple[.]com/WebObjects/MZPlay[.]woa/wa/"
    "eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://musicstatus[.]itunes[.]apple[.]com/v1/eligibility/"
    "deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://mzstorekit(-sb)?[.]itunes[.]apple[.]com/inApps/v1/refund.*\"},"
    "\"body\":false,\"params\":[\"guid\"]},"
    "{\"criteria\":{\"path\":\"/v1/owl/signToken\",\"host\":\"news-client.apple.com\","
    "\"params\":[\"udid\",\"serial-no\"]},\"body\":true},"
    "{\"criteria\":{\"path\":\"/account/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"path\":\"/adAttribution/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://amp-api[.]apps-marketplace[.]apple[.]com/report/2/xp_app_install\"},"
    "\"body\":true}]";
