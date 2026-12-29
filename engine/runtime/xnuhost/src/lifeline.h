// SPDX-License-Identifier: MIT
// lifeline.c: the life line (ASOFT_LIFE_FD) and the data folder's lock wait.
#ifndef XNUHOST_LIFELINE_H
#define XNUHOST_LIFELINE_H
#include <stdbool.h>
#include <stddef.h>

// ASOFT_LIFE_FD's value: the descriptor (a decimal number above 2 that is open), or -1 (one info line when text is set but bad).
int  xh_life_parse(const char *text);
// parse + FD_CLOEXEC + remembered for xh_life_close_in_child / xh_life_close_for_exec. -1: no life line.
int  xh_life_init(const char *text);
int  xh_life_fd(void);
// In a forked child (the task factory): close our copy.
void xh_life_close_in_child(void);
// Before an in-place restart (exec): closes every descriptor from 3 up except the life line, which stays open across the exec.
void xh_life_close_for_exec(void);
// Blocks until the other end of fd is gone (end-of-file, hang-up or error); bytes that arrive are read and dropped.
bool xh_life_wait_gone(int fd);
// A thread that waits with xh_life_wait_gone, logs one line, calls stop() (the engine's clean stop request), and if the
// process is still there limit_ms later calls hard_exit() (which must end it).
int  xh_life_start(int fd, void (*stop)(void), void (*hard_exit)(void), unsigned limit_ms);

// The lock's error text for the pid read from the lock file ("" = unreadable). The words "is in use by another xnuhost" are matched by the app.
void xh_lock_describe(const char *data, const char *pidtext, char *out, size_t size);
// <data>/xnuhost.lock held with flock; when it is held by another, retries every step_ms for up to wait_ms (one log line when
// the wait starts). 0: held (*fd_out, our pid written in it); -1: the file or flock failed; -2: still held after the wait (logged).
int  xh_data_lock(const char *data, unsigned wait_ms, unsigned step_ms, int *fd_out);
#endif
