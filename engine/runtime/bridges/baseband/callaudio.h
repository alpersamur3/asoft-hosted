// SPDX-License-Identifier: MIT
// The sound of a phone call placed or answered by iOS.
//
// CommCenter speaks to the modem through the QMUX proxy, and the call comes up (VOICE All Call Status: conversation), but
// no one hears anything: on this phone the call's sound goes between the modem and the audio DSP (mic -> network,
// network -> earpiece) only once Android's audio stack is told that there is a call. In One UI that is Telecom's job
// (com.android.server.telecom: SamsungCallAudioModeStateMachine and SamsungAudioParameterManagerAdapterImpl, read from the
// S25's Telecom.apk on 2026-11-17):
//   AudioManager.setParameters("g_call_sim_slot=0x01" or "0x02")    the subscription of the call (phone id 0 / 1)
//   AudioManager.setParameters("g_call_state=2")                    CALL_STATUS_CS_VOICE_CALL_ON (a CS call); 514 is
//                                                                   CALL_STATUS_VOLTE_CP_VOICE_CALL_ON (over LTE/NR)
//   AudioManager.setMode(MODE_IN_CALL)                              = AudioPolicyService.setPhoneState(IN_CALL): the
//                                                                   policy routes the telephony devices (earpiece, mic)
// and at the end "g_call_state=1" (..._CALL_OFF) and MODE_NORMAL. In a session system_server is stopped, so the bridge
// makes these calls on audioserver itself (as root, which audioserver's permission checks let through):
//   media.audio_flinger  android.media.IAudioFlingerService  setParameters(int ioHandle, String keyValuePairs) = code 18
//   media.audio_policy   android.media.IAudioPolicyService   setPhoneState(AudioMode state, int uid)          = code 5
// (the codes from the BpAudioFlingerService/BpAudioPolicyService methods of the phone's audioflinger-aidl-cpp.so and
// audiopolicy-aidl-cpp.so, Android 17, 2026-11-17).
//
// The calls run on a thread of this module, never on the caller's: the proxy reports calls from its reader thread with
// its lock held.
#ifndef ASOFT_BRIDGES_CALLAUDIO_H
#define ASOFT_BRIDGES_CALLAUDIO_H

#include "../wifi/aidl.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define CA_AUDIO_FLINGER "media.audio_flinger"
#define CA_AUDIO_POLICY "media.audio_policy"
#define CA_FLINGER_DESCRIPTOR "android.media.IAudioFlingerService"
#define CA_POLICY_DESCRIPTOR "android.media.IAudioPolicyService"
enum { CA_CODE_SET_PARAMETERS = 18, CA_CODE_SET_PHONE_STATE = 5 };
enum { CA_MODE_NORMAL = 0, CA_MODE_IN_CALL = 2 };             // android.media.audio.common.AudioMode
enum { CA_CALL_OFF = 1, CA_CALL_CS = 2, CA_CALL_OVER_IP = 514 }; // Samsung's g_call_state values

// VOICE call states (libqmi's QmiVoiceCallState) and modes (QmiVoiceCallMode) the module decides by.
enum { CA_STATE_ORIGINATION = 1, CA_STATE_INCOMING, CA_STATE_CONVERSATION, CA_STATE_CC_IN_PROGRESS, CA_STATE_ALERTING,
       CA_STATE_HOLD, CA_STATE_WAITING, CA_STATE_DISCONNECTING, CA_STATE_END, CA_STATE_SETUP };
enum { CA_MODE_LTE = 4, CA_MODE_WLAN = 7, CA_MODE_NR5G = 8 };

// Does a call in this state need the call's sound? Dialing (the network's ringback is in the call's sound), talking, held,
// being set up after an answer: yes. Ringing or waiting (iOS plays its own ring), ending: no.
bool br_callaudio_state_active(uint8_t state);
bool br_callaudio_mode_over_ip(uint8_t mode);

typedef struct br_callaudio br_callaudio;
typedef struct {
  // A transaction on service `service` (CA_AUDIO_FLINGER or CA_AUDIO_POLICY): 0, or -errno / -EREMOTEIO with *specific
  // as ab_call. NULL: on /dev/binder (ab_open, ab_find_service, ab_call).
  int (*transact)(void *ctx, const char *service, uint32_t code, const ab_parcel *p, int32_t *specific);
  void *transact_ctx;
  FILE *log;            // one line per change and per call made ("callaudio: ..."); NULL: none
  int owner_uid;        // the uid setPhoneState names as the call's owner (whose capture stays allowed); root by default
} br_callaudio_config;

// NULL with errno on failure. Nothing is called on audioserver until a call needs it.
br_callaudio *br_callaudio_create(const br_callaudio_config *cfg);
// What `source` (a qmux interface and subscription: the bridge's numbering, < 8) says now; replaces what it said before.
// active: one of its calls needs the sound (br_callaudio_state_active); over_ip: that call goes over LTE/NR; subscription:
// the subscription the call is on (0, 1; -1 unknown: 0). Never blocks on audioserver.
void br_callaudio_set(br_callaudio *ca, unsigned source, bool active, bool over_ip, int subscription);
// Waits until everything set so far has been applied (the tests), up to timeout_ms: true when it has.
bool br_callaudio_settle(br_callaudio *ca, unsigned timeout_ms);
typedef struct { uint64_t calls_on, calls_off, transactions, failures; bool on; } br_callaudio_stats;
void br_callaudio_stats_get(br_callaudio *ca, br_callaudio_stats *out);
// The session ends (xnuhost stops; the guest no longer runs): the call's sound off now if it was on, and every later
// br_callaudio_set ignored. Waits up to timeout_ms for audioserver: true when it was done in time.
bool br_callaudio_end(br_callaudio *ca, unsigned timeout_ms);
// Back to MODE_NORMAL and g_call_state=1 when a call's sound was on, then the thread ends.
void br_callaudio_destroy(br_callaudio *ca);

#endif
