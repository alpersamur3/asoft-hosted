/*
 * SPDX-License-Identifier: MIT
 *
 * Host test of oneios-bootstat's process search (the Darwin path of userland/helpers/oneios-bootstat.c, built here on Linux
 * with libproc and notify mocked). libproc's proc_listallpids returns the NUMBER of pids it stored, and the kernel lists the
 * newest process first. The helper once took the return value for bytes and looked at the first quarter of the list: with
 * 130 processes it saw only pids 130..99, so a backboardd of pid 54 and a SpringBoard of pid 32 were never found and the
 * `ONEIOS-GUEST stage=backboardd-up|springboard-process` lines were missing from xnuhost's log (S25, 2026-12-13, runs
 * ios27-base, ios27-n-sc1, ios27-n-sc2 and others).
 *
 * Build and run:
 *   cc -std=c11 -O1 -Wall -Wextra -Werror -D_DEFAULT_SOURCE -Iuserland/tests/mock-darwin \
 *      userland/tests/test_bootstat_scan.c -o /tmp/test_bootstat_scan && /tmp/test_bootstat_scan
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <notify.h>

enum { MOCK_NPIDS = 130, MOCK_BACKBOARDD = 54, MOCK_SPRINGBOARD = 32 };

static int g_springboard_alive;

/* The kernel's order: newest process first. Returns a count, as libproc does (bytes only for a NULL buffer's size). */
int proc_listallpids(void *buffer, int buffersize) {
	if (!buffer) return MOCK_NPIDS;
	int room = buffersize / (int)sizeof(pid_t);
	int n = room < MOCK_NPIDS ? room : MOCK_NPIDS;
	for (int i = 0; i < n; i++) ((pid_t *)buffer)[i] = (pid_t)(MOCK_NPIDS - i);
	return n;
}

int proc_name(int pid, void *buffer, uint32_t buffersize) {
	const char *name = "daemon";
	if (pid == MOCK_BACKBOARDD) name = "backboardd";
	else if (pid == MOCK_SPRINGBOARD) name = g_springboard_alive ? "SpringBoard" : "gone";
	snprintf(buffer, buffersize, "%s", name);
	return (int)strlen(name);
}

uint32_t notify_register_check(const char *name, int *out_token) {
	(void)name;
	*out_token = 1;
	return NOTIFY_STATUS_OK;
}
uint32_t notify_get_state(int token, uint64_t *state64) {
	(void)token;
	*state64 = 0;
	return NOTIFY_STATUS_OK;
}
uint32_t notify_check(int token, int *check) { (void)token; if (check) *check = 0; return NOTIFY_STATUS_OK; }
uint32_t notify_cancel(int token) { (void)token; return NOTIFY_STATUS_OK; }

#ifndef __APPLE__
#define __APPLE__ 1
#define TEST_DEFINED_APPLE 1
#endif
#undef ONEIOS_HOST_TEST
#define main bootstat_main
#include "../helpers/oneios-bootstat.c"
#undef main

static int failures;
#define CHECK(cond)                                                      \
	do {                                                             \
		if (!(cond)) {                                           \
			fprintf(stderr, "test_bootstat_scan.c:%d: %s\n", __LINE__, #cond); \
			++failures;                                      \
		}                                                        \
	} while (0)

/* One run of the helper (3 polls, 1 ms apart): what it printed. */
static void run(char *out, size_t size) {
	char path[] = "/tmp/oneios-bootstat-scan.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) { perror("mkstemp"); exit(2); }
	fflush(stdout);
	int saved = dup(STDOUT_FILENO);
	dup2(fd, STDOUT_FILENO);
	setenv("ONEIOS_CONSOLE", "/dev/null", 1);
	setenv("ONEIOS_ROOT", "/nonexistent-oneios-bootstat-scan", 1);
	char *argv[] = {(char *)"oneios-bootstat", (char *)"-n", (char *)"3", (char *)"-i", (char *)"10", NULL};
	int rc = bootstat_main(5, argv);
	fflush(stdout);
	dup2(saved, STDOUT_FILENO);
	close(saved);
	CHECK(rc == 0);
	lseek(fd, 0, SEEK_SET);
	ssize_t n = read(fd, out, size - 1);
	out[n < 0 ? 0 : n] = 0;
	close(fd);
	unlink(path);
}

int main(void) {
	char out[1024];
	g_springboard_alive = 0;
	run(out, sizeof out);
	CHECK(strstr(out, "stage=bootstat-up"));
	CHECK(strstr(out, "stage=backboardd-up"));
	CHECK(!strstr(out, "stage=springboard-process"));
	g_springboard_alive = 1;
	run(out, sizeof out);
	CHECK(strstr(out, "stage=backboardd-up"));
	CHECK(strstr(out, "stage=springboard-process"));
	if (failures) {
		fprintf(stderr, "%d check(s) failed; output:\n%s\n", failures, out);
		return 1;
	}
	printf("test_bootstat_scan: ok\n");
	return 0;
}
