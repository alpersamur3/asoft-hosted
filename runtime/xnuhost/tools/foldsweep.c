// SPDX-License-Identifier: MIT
// foldsweep: moves the hinge of a foldable guest from a shell, for a check on the phone before the app has a control.
//   foldsweep <session>/input.sock FROM TO [SECONDS]     degrees, 0 closed to 180 open; 1.5 s unless given
//   foldsweep <session>/input.sock ANGLE                 one step
// Sends XHF1 messages 60 times a second, a hinge's steps, and prints every XHD1 (the lit panel) that comes back, for 3 s after
// the last step too. The socket has one client: this one takes the app's place until the app connects again.
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static const char *path;
static struct timespec began;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)(t.tv_sec - began.tv_sec) + (double)(t.tv_nsec - began.tv_nsec) / 1e9; }

static int join(void)
{
  struct sockaddr_un a = { .sun_family = AF_UNIX };
  if (strlen(path) >= sizeof a.sun_path) { fprintf(stderr, "foldsweep: the path is too long for a socket\n"); exit(2); }
  strcpy(a.sun_path, path);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) { fprintf(stderr, "foldsweep: %s: %s\n", path, strerror(errno)); exit(1); }
  return fd;
}

static void listen_for(int fd, int ms, double angle)
{
  const double end = now() + ms / 1000.0;
  for (;;) {
    const int left = (int)((end - now()) * 1000);
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, left > 0 ? left : 0) != 1) return;
    struct { char magic[4]; uint32_t panel, width, height; } m;
    const ssize_t n = recv(fd, &m, sizeof m, MSG_DONTWAIT);
    if (n == 0) { if (left > 0) usleep((useconds_t)left * 1000); return; }
    if (n == (ssize_t)sizeof m && !memcmp(m.magic, "XHD1", 4))
      printf("%7.3f s  angle %6.2f  lit: %s %ux%u\n", now(), angle, m.panel ? "inner" : "cover", m.width, m.height);
  }
}

int main(int argc, char **argv)
{
  if (argc < 3 || argc > 5) { fprintf(stderr, "usage: foldsweep SOCKET FROM TO [SECONDS]  |  foldsweep SOCKET ANGLE\n"); return 2; }
  path = argv[1];
  const double from = atof(argv[2]), to = argc > 3 ? atof(argv[3]) : from, seconds = argc > 4 ? atof(argv[4]) : 1.5;
  const unsigned steps = argc > 3 && seconds > 0 ? (unsigned)(seconds * 60 + 0.5) : 0;
  setvbuf(stdout, NULL, _IOLBF, 0);
  clock_gettime(CLOCK_MONOTONIC, &began);
  int fd = join();
  double angle = from;
  for (unsigned i = 0; i <= steps; i++) {
    angle = steps ? from + (to - from) * i / steps : from;
    const struct { char magic[4]; uint32_t count; int32_t centidegrees; uint32_t flags; } m = { { 'X', 'H', 'F', '1' }, 1, (int32_t)(angle * 100 + 0.5), 0 };
    if (send(fd, &m, sizeof m, MSG_NOSIGNAL) != (ssize_t)sizeof m) {
      close(fd);                                     // the app connected again and took the place: taken back
      fd = join();
      if (send(fd, &m, sizeof m, MSG_NOSIGNAL) != (ssize_t)sizeof m) { fprintf(stderr, "foldsweep: %s\n", strerror(errno)); return 1; }
    }
    listen_for(fd, 16, angle);
  }
  printf("%7.3f s  angle %6.2f  sent %u steps\n", now(), angle, steps + 1);
  listen_for(fd, 3000, angle);
  return 0;
}
