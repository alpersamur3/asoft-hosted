// SPDX-License-Identifier: MIT
// Files for an app: what iOS asked of the phone, put where an Android app can read it (the overlay mode, xnuhost
// --mode overlay). A file is replaced whole by a rename, so a reader that opens it after an inotify event (FileObserver on
// the folder: MOVED_TO) never sees half a line. Nothing here needs root: the folder is the session's own.
#define _GNU_SOURCE
#include "bridges/bridges.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int br_publish(const char *dir, const char *name, const char *text)
{
  char path[700], tmp[720];
  if (!dir || !*dir || !name || !*name || strchr(name, '/')) return -EINVAL;
  if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) return -ENAMETOOLONG;
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return -errno;
  size_t length = strlen(text);
  ssize_t n = write(fd, text, length);
  int rc = n == (ssize_t)length ? 0 : -(n < 0 ? errno : EIO);
  close(fd);
  if (!rc && rename(tmp, path)) rc = -errno;
  if (rc) unlink(tmp);
  return rc;
}
