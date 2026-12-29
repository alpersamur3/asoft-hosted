// SPDX-License-Identifier: MIT
// A stand-in for `liboneiosaudio.so`, the AAudio helper an app's xnuhost starts in the overlay mode (make check-overlay): it
// speaks as much of audio_proto.h as the check needs, with no AAudio, and says what it was given. xnuhost starts it as
// `liboneiosaudio.so 3` (the socket is its descriptor 3), from the folder its own executable is in.
#define _GNU_SOURCE
#include "audio_proto.h"
#include <dirent.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv)
{
  if (argc != 2) { fprintf(stderr, "usage: liboneiosaudio.so SOCKET_FD\n"); return 2; }
  const int sock = atoi(argv[1]);
  setvbuf(stderr, NULL, _IOLBF, 0);
  const char *volume = getenv("ASOFT_AUDIO_MEDIA_VOLUME"), *ahead = getenv("ASOFT_AUDIO_MIC_AHEAD_S");
  fprintf(stderr, "asoft-audio-stub: ready: fd %d, media volume %s, microphone ahead %s s\n", sock, volume ? volume : "unset", ahead ? ahead : "unset");
  // What xnuhost handed this program besides its socket: a memfd here is the guest's RAM or the trap memfd, which a helper must never hold
  // (xnuhost creates them with CLOEXEC; the real helper also closes whatever it was given: aaudio_helper.c close_inherited).
  DIR *d = opendir("/proc/self/fd");
  unsigned open_fds = 0, memfds = 0;
  for (struct dirent *e; d && (e = readdir(d));) {
    char path[64], target[256];
    if (e->d_name[0] == '.') continue;
    open_fds++;
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    ssize_t n = readlink(path, target, sizeof target - 1);
    if (n <= 0) continue;
    target[n] = 0;
    if (strstr(target, "memfd:")) { memfds++; fprintf(stderr, "asoft-audio-stub: inherited memfd: fd %s -> %s\n", e->d_name, target); }
  }
  if (d) closedir(d);
  fprintf(stderr, "asoft-audio-stub: %u descriptors open, %u of them memfds\n", open_fds, memfds);
  static struct { struct au_header header; int16_t pcm[AU_MAX_FRAMES * 2]; } packet;
  unsigned long messages = 0, frames = 0;
  for (;;) {
    struct pollfd wait = { .fd = sock, .events = POLLIN };
    if (poll(&wait, 1, 1000) == 0) continue;
    ssize_t got = recv(sock, &packet, sizeof packet, MSG_DONTWAIT);
    if (got == 0) break;                                    // xnuhost closed its end
    if (got < 0) continue;
    messages++;
    if (packet.header.kind == AU_PCM) frames += packet.header.value;
  }
  fprintf(stderr, "asoft-audio-stub: socket closed: %lu messages, %lu frames: exit\n", messages, frames);
  return 0;
}
