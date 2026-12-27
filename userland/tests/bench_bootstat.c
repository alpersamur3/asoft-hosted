/*
 * SPDX-License-Identifier: MIT
 *
 * Standalone host benchmark for userland/helpers/oneios-bootstat.c's Darwin
 * steady-state polling path (200 mocked PIDs, 1,000 steady-state ticks after
 * SpringBoard is up), without modifying oneios-bootstat.c.
 *
 * Build:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -D_DEFAULT_SOURCE \
 *      -Iuserland/tests/mock-darwin \
 *      userland/tests/bench_bootstat.c -o /tmp/bench_bootstat
 * Run:
 *   /tmp/bench_bootstat
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <notify.h>

enum {
	MOCK_NPIDS = 200,
	MOCK_IDX_BACKBOARD = 100,
	MOCK_IDX_SPRINGBOARD = 195,
	STEADY_TICKS = 1000,
};

static pid_t g_mock_pids[MOCK_NPIDS];
static char g_mock_names[MOCK_NPIDS][64];

static uint64_t g_listall_calls;
static uint64_t g_procname_calls;
static uint64_t g_notify_get_calls;
static uint64_t g_notify_check_calls;

static long g_tick_count;
static double g_steady_t0_ms;
static double g_steady_t1_ms;

static double
bench_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void
bench_init_mocks(void)
{
	pid_t self = getpid();
	for (int i = 0; i < MOCK_NPIDS; i++) {
		pid_t p = (pid_t)(100000 + i);
		if (p == self) p += 10000;
		g_mock_pids[i] = p;
		snprintf(g_mock_names[i], sizeof g_mock_names[i], "daemon_%03d", i);
	}
	snprintf(g_mock_names[MOCK_IDX_BACKBOARD], sizeof g_mock_names[MOCK_IDX_BACKBOARD], "backboardd");
	g_mock_pids[MOCK_IDX_SPRINGBOARD] = self;
	snprintf(g_mock_names[MOCK_IDX_SPRINGBOARD], sizeof g_mock_names[MOCK_IDX_SPRINGBOARD], "SpringBoard");
}

int
proc_listallpids(void *buffer, int buffersize)
{
	g_listall_calls++;
	if (!buffer) {
		return MOCK_NPIDS; /* libproc: a count */
	}
	int max_pids = buffersize / (int)sizeof(pid_t);
	int n = max_pids < MOCK_NPIDS ? max_pids : MOCK_NPIDS;
	if (n > 0) {
		memcpy(buffer, g_mock_pids, (size_t)n * sizeof(pid_t));
	}
	return n; /* libproc: a count of pids, not bytes */
}

int
proc_name(int pid, void *buffer, uint32_t buffersize)
{
	g_procname_calls++;
	if (!buffer || buffersize == 0) {
		return 0;
	}
	for (int i = 0; i < MOCK_NPIDS; i++) {
		if ((int)g_mock_pids[i] == pid) {
			size_t len = strlen(g_mock_names[i]);
			if (len >= buffersize) len = buffersize - 1;
			memcpy(buffer, g_mock_names[i], len);
			((char *)buffer)[len] = '\0';
			return (int)len;
		}
	}
	return 0;
}

uint32_t
notify_register_check(const char *name, int *out_token)
{
	if (!name || !out_token) return 1u;
	if (!strcmp(name, "com.apple.springboard.finishedstartup")) *out_token = 1;
	else if (!strcmp(name, "com.apple.springboard.lockstate")) *out_token = 2;
	else if (!strcmp(name, "com.apple.springboard.hasBlankedScreen")) *out_token = 3;
	else *out_token = 4;
	return NOTIFY_STATUS_OK;
}

uint32_t
notify_get_state(int token, uint64_t *state64)
{
	g_notify_get_calls++;
	if (!state64) return 1u;
	if (token == 1) *state64 = 1; /* finishedstartup = 1 */
	else *state64 = 0;            /* unlocked, screen lit */
	return NOTIFY_STATUS_OK;
}

uint32_t
notify_check(int token, int *check)
{
	(void)token;
	g_notify_check_calls++;
	if (check) *check = 0;
	return NOTIFY_STATUS_OK;
}

uint32_t
notify_cancel(int token)
{
	(void)token;
	return NOTIFY_STATUS_OK;
}

static int
bench_on_tick(useconds_t us)
{
	(void)us;
	if (g_tick_count == 0) {
		/* Tick 0 finished bringing up backboardd + SpringBoard; start steady-state window. */
		g_listall_calls = 0;
		g_procname_calls = 0;
		g_notify_get_calls = 0;
		g_notify_check_calls = 0;
		g_steady_t0_ms = bench_now_ms();
	}
	g_tick_count++;
	if (g_tick_count == STEADY_TICKS + 1) {
		g_steady_t1_ms = bench_now_ms();
	}
	return 0;
}

/* Compile the Darwin libproc/notify path of oneios-bootstat.c cleanly on Linux. */
#ifndef __APPLE__
#define __APPLE__ 1
#define BENCH_DEFINED_APPLE 1
#endif
#undef ONEIOS_HOST_TEST
#define main bootstat_main
#define usleep bench_on_tick
#include "../helpers/oneios-bootstat.c"
#undef usleep
#undef main
#ifdef BENCH_DEFINED_APPLE
#undef __APPLE__
#undef BENCH_DEFINED_APPLE
#endif

int
main(void)
{
	bench_init_mocks();
	setenv("ONEIOS_CONSOLE", "/dev/null", 1);
	setenv("ONEIOS_ROOT", "/nonexistent-oneios-bench-root", 1);

	/* Silence startup lines printed by bootstat_main on tick 0. */
	fflush(stdout);
	int saved_stdout = dup(STDOUT_FILENO);
	int devnull = open("/dev/null", O_WRONLY);
	if (saved_stdout >= 0 && devnull >= 0) {
		dup2(devnull, STDOUT_FILENO);
	}

	char arg0[] = "oneios-bootstat";
	char arg1[] = "-n";
	char arg2[] = "1001"; /* 1 startup tick + 1,000 steady-state ticks */
	char arg3[] = "-i";
	char arg4[] = "10";
	char *argv[] = { arg0, arg1, arg2, arg3, arg4, NULL };

	int rc = bootstat_main(5, argv);

	fflush(stdout);
	if (saved_stdout >= 0) {
		dup2(saved_stdout, STDOUT_FILENO);
		close(saved_stdout);
	}
	if (devnull >= 0) {
		close(devnull);
	}
	if (rc != 0) {
		fprintf(stderr, "bench_bootstat: bootstat_main returned %d\n", rc);
		return 1;
	}

	double elapsed_ms = g_steady_t1_ms - g_steady_t0_ms;
	uint64_t total_proc_calls = g_listall_calls + g_procname_calls;
	printf("BENCH bootstat_steady_syscalls: %llu calls (%.2f ms; proc_listallpids=%llu, proc_name=%llu, notify_get_state=%llu)\n",
	    (unsigned long long)total_proc_calls,
	    elapsed_ms,
	    (unsigned long long)g_listall_calls,
	    (unsigned long long)g_procname_calls,
	    (unsigned long long)g_notify_get_calls);
	return 0;
}
