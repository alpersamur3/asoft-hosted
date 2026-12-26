/* Minimal Darwin <os/log.h> stand-in for Linux host tests of oneios_radeonsi.c. SPDX-License-Identifier: MIT */
#ifndef ONEIOS_FAKE_OS_LOG_H
#define ONEIOS_FAKE_OS_LOG_H

#include <stdio.h>

typedef void *os_log_t;
#define OS_LOG_DEFAULT ((os_log_t)0)
#define OS_LOG_TYPE_DEFAULT 0
#define OS_LOG_TYPE_ERROR 16

void oneios_fake_os_log(int type, const char *fmt, ...);

#define os_log_with_type(log, type, fmt, ...) ((void)(log), oneios_fake_os_log((type), (fmt), ##__VA_ARGS__))

#endif
