/*
 * SPDX-License-Identifier: MIT
 *
 * Minimal Darwin <notify.h> declarations for host-side benchmarking of
 * userland/helpers/oneios-bootstat.c on Linux.
 */
#ifndef ONEIOS_MOCK_DARWIN_NOTIFY_H
#define ONEIOS_MOCK_DARWIN_NOTIFY_H

#include <stdint.h>

#define NOTIFY_STATUS_OK 0u

uint32_t notify_register_check(const char *name, int *out_token);
uint32_t notify_get_state(int token, uint64_t *state64);
uint32_t notify_check(int token, int *check);
uint32_t notify_cancel(int token);

#endif
