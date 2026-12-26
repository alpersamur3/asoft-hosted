/*
 * SPDX-License-Identifier: MIT
 *
 * Standalone host benchmark for drivers/haptics/oneios_actuator.h (plus the
 * peak scan in drivers/haptics/oneios_haptic.c) and drivers/bluetooth/oneios_bt_h4.c.
 *
 * Build:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -D_DEFAULT_SOURCE \
 *      -Idrivers/haptics -Idrivers/bluetooth -Idrivers/bluetooth/test-include \
 *      drivers/tests/bench_drivers.c drivers/bluetooth/oneios_bt_h4.c -lm \
 *      -o /tmp/bench_drivers
 * Run:
 *   /tmp/bench_drivers
 */
#include "oneios_actuator.h"
#include "oneios_bt.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum {
	HAPTIC_PERIOD = 240u,  /* 5 ms at 48 kHz */
	HAPTIC_CHANNELS = 2u,  /* stereo */
	HAPTIC_ITERS = 100000u,
	H4_FRAME_BYTES = 512u, /* 5-byte ACL header + 507-byte payload */
	H4_ITERS = 100000u,
};

static volatile uint64_t g_sink;

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void
bench_haptics(void)
{
	static int16_t buf[HAPTIC_PERIOD * HAPTIC_CHANNELS];
	double phase = 0.0;
	for (uint32_t i = 0; i < HAPTIC_PERIOD; i++) {
		int16_t v = (int16_t)lrint(18000.0 * sin(phase));
		phase += 2.0 * 3.14159265358979323846 * 180.0 / 48000.0;
		buf[i * 2] = v;
		buf[i * 2 + 1] = (int16_t)(v / 2);
	}

	/* (a) oa_period alone (100,000 x 240-sample stereo) */
	struct oa_state s;
	memset(&s, 0, sizeof s);
	uint64_t acc = 0;
	double t0 = now_ms();
	for (uint32_t it = 0; it < HAPTIC_ITERS; it++) {
		struct oa_request r = oa_period(&s, buf, HAPTIC_PERIOD, HAPTIC_CHANNELS);
		acc += (uint64_t)r.action + r.intensity + r.hz;
	}
	double ms = now_ms() - t0;
	g_sink += acc;
	printf("BENCH drivers_haptics_oa_period_100k: %.2f ms (%.0f periods/s)\n",
	    ms, (double)HAPTIC_ITERS / (ms / 1000.0));

	/* (b) Peak scan + oa_period matching oneios_haptic_actuator_play in oneios_haptic.c */
	memset(&s, 0, sizeof s);
	acc = 0;
	t0 = now_ms();
	for (uint32_t it = 0; it < HAPTIC_ITERS; it++) {
		uint32_t peak = 0;
		for (uint32_t i = 0; i < HAPTIC_PERIOD * HAPTIC_CHANNELS; i++) {
			uint32_t m = buf[i] < 0 ? (uint32_t)(-(int32_t)buf[i]) : (uint32_t)buf[i];
			peak = m > peak ? m : peak;
		}
		struct oa_request r = oa_period(&s, buf, HAPTIC_PERIOD, HAPTIC_CHANNELS);
		acc += peak + (uint64_t)r.action + r.intensity + r.hz;
	}
	ms = now_ms() - t0;
	g_sink += acc;
	printf("BENCH drivers_haptics_play_100k: %.2f ms (%.0f periods/s)\n",
	    ms, (double)HAPTIC_ITERS / (ms / 1000.0));
}

static void
bench_bt_h4(void)
{
	uint8_t frame[H4_FRAME_BYTES];
	uint16_t payload_len = (uint16_t)(H4_FRAME_BYTES - 5u);
	frame[0] = 2u; /* H4 ACL packet */
	frame[1] = 0x40u;
	frame[2] = 0x20u;
	frame[3] = (uint8_t)(payload_len & 0xffu);
	frame[4] = (uint8_t)(payload_len >> 8);
	for (uint32_t i = 5; i < H4_FRAME_BYTES; i++) {
		frame[i] = (uint8_t)((i * 29u + 7u) & 0xffu);
	}

	/* (a) obt_h4_push byte-by-byte parsing (100,000 x 512-byte ACL frames) */
	struct obt_h4 parser;
	obt_h4_reset(&parser);
	uint64_t completed = 0;
	double t0 = now_ms();
	for (uint32_t it = 0; it < H4_ITERS; it++) {
		for (uint32_t i = 0; i < H4_FRAME_BYTES; i++) {
			int rc = obt_h4_push(&parser, frame[i]);
			if (rc == 1) {
				completed++;
			}
		}
	}
	double ms = now_ms() - t0;
	g_sink += completed + parser.used;
	if (completed != H4_ITERS) {
		fprintf(stderr, "bench_drivers: obt_h4_push expected %u frames, got %llu\n",
		    H4_ITERS, (unsigned long long)completed);
	}
	printf("BENCH drivers_bt_h4_push_100k: %.2f ms (%.0f frames/s)\n",
	    ms, (double)H4_ITERS / (ms / 1000.0));

	/* (b) obt_h4_frame_len byte-by-byte TX framing loop matching obt_ios_send */
	static uint8_t tx[OBT_H4_MAX];
	uint32_t txn = 0;
	completed = 0;
	t0 = now_ms();
	for (uint32_t it = 0; it < H4_ITERS; it++) {
		for (uint32_t i = 0; i < H4_FRAME_BYTES; i++) {
			tx[txn++] = frame[i];
			int fl = obt_h4_frame_len(tx, txn);
			if (fl < 0) {
				txn = 0;
			} else if (fl > 0 && txn == (uint32_t)fl) {
				completed++;
				txn = 0;
			}
		}
	}
	ms = now_ms() - t0;
	g_sink += completed + tx[H4_FRAME_BYTES - 1];
	if (completed != H4_ITERS) {
		fprintf(stderr, "bench_drivers: obt_h4_frame_len expected %u frames, got %llu\n",
		    H4_ITERS, (unsigned long long)completed);
	}
	printf("BENCH drivers_bt_h4_framelen_100k: %.2f ms (%.0f frames/s)\n",
	    ms, (double)H4_ITERS / (ms / 1000.0));
}

int
main(void)
{
	bench_haptics();
	bench_bt_h4();
	return 0;
}
