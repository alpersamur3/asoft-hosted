/*
 * Host test: bluetoothd's BT_HCI_TRANSPORT (oneios_bt_env.h) and the vendor-command answers of the H4 core
 * (oneios_bt_h4.c obt_local_answer) in both modes. Run by drivers/tests/host.sh.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "oneios_bt.h"
#include "oneios_bt_coex.h"
#include "oneios_bt_env.h"

bool obt_vsc_empty;
char oneios_bluetoothd_env[64];

static void
env(void)
{
	char out[OBT_HCI_ENV_MAX];

	assert(obt_hci_env("", out, sizeof(out)) == 2 && !strcmp(out, "BT_HCI_TRANSPORT=H4:POSIX"));
	assert(obt_hci_env("0", out, sizeof(out)) == 0 && out[0] == '\0');
	assert(obt_hci_env("H4BC:POSIX", out, sizeof(out)) == 1 && !strcmp(out, "BT_HCI_TRANSPORT=H4BC:POSIX"));
	assert(obt_hci_env("H5:POSIX:/dev/cu.bluetooth", out, sizeof(out)) == 1 &&
	    !strcmp(out, "BT_HCI_TRANSPORT=H5:POSIX:/dev/cu.bluetooth"));
	/* bluetoothd's own lookup would fail on these: the default instead */
	assert(obt_hci_env("H4", out, sizeof(out)) == 3 && !strcmp(out, "BT_HCI_TRANSPORT=H4:POSIX"));
	assert(obt_hci_env("H4,POSIX", out, sizeof(out)) == 3);
	assert(obt_hci_env("H4:UART", out, sizeof(out)) == 3);
	assert(obt_hci_env("H:POSIX", out, sizeof(out)) == 3);
	assert(obt_hci_env("H4:POSIX:dev", out, sizeof(out)) == 3);
	assert(obt_hci_env("H4:POSIX:/dev/a:b", out, sizeof(out)) == 3);
	assert(obt_hci_env("H4:POSIX:/dev/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", out, sizeof(out)) == 3);
	assert(obt_hci_env("", out, 16) == 0);                 /* no room: nothing */
	/* the longest value that fits leaves the NUL in the buffer */
	{
		char v[64] = "H4:POSIX:/";
		while (strlen(v) + sizeof(OBT_HCI_ENV_KEY) < OBT_HCI_ENV_MAX) {
			strcat(v, "a");
		}
		assert(obt_hci_env(v, out, sizeof(out)) == 1 && strlen(out) == OBT_HCI_ENV_MAX - 1);
	}
}

static void
vsc(void)
{
	struct obt_shim s = { 0 };
	uint8_t ev[OBT_LOCAL_EVENT_MAX];
	const uint8_t wr_addr[] = { 1, 0x06, 0xfc, 6, 1, 2, 3, 4, 5, 6 };   /* 0xfc06: BTVC's Write BD_ADDR */
	const uint8_t unknown[] = { 1, 0x99, 0xfd, 1, 7 };                   /* 0xfd99: in no table */
	const uint8_t reset[] = { 1, 0x03, 0x0c, 0 };

	/* iOS 16's table: unknown vendor commands get 0x01 and 8 bytes */
	assert(obt_local_answer(&s, unknown, sizeof(unknown), ev) == 15 && ev[1] == 0x0e && ev[2] == 12 && ev[6] == 0x01 &&
	    ev[7] == 7);
	assert(obt_local_answer(&s, reset, sizeof(reset), ev) == 0);
	/* bluetoothd's virtual controller: every vendor command Command Complete, status 0, no parameters */
	s.vsc_empty = true;
	assert(obt_local_answer(&s, unknown, sizeof(unknown), ev) == 7);
	assert(ev[0] == 4 && ev[1] == 0x0e && ev[2] == 4 && ev[3] == 1 && ev[4] == 0x99 && ev[5] == 0xfd && ev[6] == 0);
	assert(obt_local_answer(&s, wr_addr, sizeof(wr_addr), ev) == 7 && ev[6] == 0 && ev[4] == 0x06 && ev[5] == 0xfc);
	assert(obt_local_answer(&s, reset, sizeof(reset), ev) == 0);        /* standard commands go to the controller */
	{
		const uint8_t ext[] = { 1, 0x4a, 0x20, 0 };                   /* 0x204a stays answered here */
		assert(obt_local_answer(&s, ext, sizeof(ext), ev) == 8);
	}
}

static void
dup_bypass(void)
{
	struct obt_shim s = { 0 };
	uint8_t ev[OBT_LOCAL_EVENT_MAX];
	const uint8_t bypass_on[] = { 1, 0xe2, 0xfc, 8, 0x1e, 0, 0, 0, 0x01, 0, 0, 0 };
	const uint8_t bypass_off[] = { 1, 0xe2, 0xfc, 8, 0x1e, 0, 0, 0, 0x00, 0, 0, 0 };
	uint8_t scan_leg[] = { 1, 0x0c, 0x20, 2, 0x01, 0x01 };
	uint8_t scan_ext[] = { 1, 0x42, 0x20, 6, 0x01, 0x01, 0, 0, 0, 0 };
	uint8_t le_host[] = { 1, 0x6d, 0x0c, 2, 0x01, 0x01 };

	s.vsc_empty = true;
	/* Without bypass, Filter_Duplicates stays untouched; 0x0c6d still clears Simultaneous_LE_Host. */
	assert(obt_fix_command(&s, scan_leg, sizeof(scan_leg)) == 0 && scan_leg[5] == 1);
	assert(obt_fix_command(&s, scan_ext, sizeof(scan_ext)) == 0 && scan_ext[5] == 1);
	assert(obt_fix_command(&s, le_host, sizeof(le_host)) == 1 && le_host[5] == 0);

	/* 0xfce2 sub-op 0x1e non-zero mask enables bypass; both legacy and extended scan clear Filter_Duplicates. */
	assert(obt_local_answer(&s, bypass_on, sizeof(bypass_on), ev) == 7 && ev[6] == 0 && s.dup_bypass);
	assert(obt_fix_command(&s, scan_leg, sizeof(scan_leg)) == 1 && scan_leg[5] == 0);
	assert(obt_fix_command(&s, scan_ext, sizeof(scan_ext)) == 1 && scan_ext[5] == 0);

	/* Zero mask turns bypass back off. */
	scan_leg[5] = 1;
	scan_ext[5] = 1;
	assert(obt_local_answer(&s, bypass_off, sizeof(bypass_off), ev) == 7 && ev[6] == 0 && !s.dup_bypass);
	assert(obt_fix_command(&s, scan_leg, sizeof(scan_leg)) == 0 && scan_leg[5] == 1);
	assert(obt_fix_command(&s, scan_ext, sizeof(scan_ext)) == 0 && scan_ext[5] == 1);

	/* HCI Reset (0x0c03) clears dup_bypass while still letting Reset reach the controller (returns 0). */
	const uint8_t reset[] = { 1, 0x03, 0x0c, 0 };
	assert(obt_local_answer(&s, bypass_on, sizeof(bypass_on), ev) == 7 && s.dup_bypass);
	assert(obt_local_answer(&s, reset, sizeof(reset), ev) == 0 && !s.dup_bypass);
}

static void
coex_le_scan(void)
{
	/* Mode selection across 2.4 GHz band boundaries, 5 GHz, 6 GHz, and unassociated (0). */
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 0) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 2411) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 2485) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 5220) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 5320) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 5955) == ONEIOS_COEX_LE_CLAMP_NONE);
	assert(!oneios_bt_coex_le_scan_should_clamp(false, 0));
	assert(!oneios_bt_coex_le_scan_should_clamp(false, 5320));

	assert(oneios_bt_coex_le_scan_clamp_mode(true, 0) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 2411) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 2485) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 5320) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 5745) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 5955) == ONEIOS_COEX_LE_CLAMP_AWDL_5G);
	assert(oneios_bt_coex_le_scan_should_clamp(true, 0));
	assert(oneios_bt_coex_le_scan_should_clamp(true, 5320));

	assert(oneios_bt_coex_le_scan_clamp_mode(false, 2412) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 2437) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_clamp_mode(false, 2484) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 2412) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 2437) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_clamp_mode(true, 2484) == ONEIOS_COEX_LE_CLAMP_2G);
	assert(oneios_bt_coex_le_scan_should_clamp(false, 2437));
	assert(oneios_bt_coex_le_scan_should_clamp(true, 2437));

	/* Boundary intervals, windows, NULL/short inputs, and MAX_INTERVAL clamping. */
	{
		uint16_t iv = 0, win = 16;
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, &win));
		iv = 64;
		win = 0;
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, &win));
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, NULL, &win));
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, NULL));
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_NONE, 0, &iv, &win));

		/* Small windows (<= 16 slots): only interval expands to meet duty cap. */
		iv = 16;
		win = 8;
		assert(oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_AWDL_5G, 0, &iv, &win));
		assert(win == 8 && iv == 32); /* <=25% passive */
		iv = 20;
		win = 10;
		assert(oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_AWDL_5G, 1, &iv, &win));
		assert(win == 10 && iv == 30); /* <=33% active */
		iv = 32;
		win = 8;
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_AWDL_5G, 0, &iv, &win));
		assert(oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, &win));
		assert(win == 8 && iv == 80); /* <=10% passive on 2.4 GHz */

		/* Interval above spec maximum (0x4000) is clamped down to 0x4000. */
		iv = 0x5000;
		win = 16;
		assert(oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, &win));
		assert(win == 16 && iv == ONEIOS_COEX_LE_MAX_INTERVAL);
		assert(!oneios_bt_coex_le_scan_clamp_mode_val(ONEIOS_COEX_LE_CLAMP_2G, 0, &iv, &win));

		/* Legacy boolean wrapper maps true -> 2G mode, false -> NONE. */
		iv = 64;
		win = 48;
		assert(!oneios_bt_coex_le_scan_clamp(false, 0, &iv, &win));
		assert(oneios_bt_coex_le_scan_clamp(true, 0, &iv, &win));
		assert(win == 16 && iv == 160);

		/* Short / malformed / unrelated opcodes never mutate. */
		uint8_t short_buf[7] = { 0, 0x40, 0x00, 0x30, 0x00, 0, 0 };
		assert(!oneios_bt_coex_le_scan_shape_mode(ONEIOS_COEX_LE_CLAMP_2G, ONEIOS_COEX_OP_LE_SCAN_PARAMS, NULL, 7));
		assert(!oneios_bt_coex_le_scan_shape_mode(ONEIOS_COEX_LE_CLAMP_2G, ONEIOS_COEX_OP_LE_SCAN_PARAMS, short_buf, 4));
		assert(!oneios_bt_coex_le_scan_shape_mode(ONEIOS_COEX_LE_CLAMP_2G, ONEIOS_COEX_OP_LE_EXT_SCAN_PARAMS, short_buf, 7));
		assert(!oneios_bt_coex_le_scan_shape_mode(ONEIOS_COEX_LE_CLAMP_2G, 0x200c, short_buf, 7));
		assert(oneios_bt_coex_le_scan_shape(true, ONEIOS_COEX_OP_LE_SCAN_PARAMS, short_buf, 5));
		assert(obt_le16(short_buf + 1) == 160 && obt_le16(short_buf + 3) == 16);
	}

	/* End-to-end obt_fix_command() transitions across NONE -> AWDL_5G -> 2G -> NONE. */
	struct obt_shim s = { 0 };
	const uint8_t tpl_passive_75[] = { 1, 0x0b, 0x20, 7, 0x00, 0x40, 0x00, 0x30, 0x00, 0x00, 0x00 }; /* 48/64 (75%) */
	const uint8_t tpl_passive_10[] = { 1, 0x0b, 0x20, 7, 0x00, 0xe0, 0x01, 0x30, 0x00, 0x00, 0x00 }; /* 48/480 (10%) */
	const uint8_t tpl_passive_5[]  = { 1, 0x0b, 0x20, 7, 0x00, 0xc0, 0x03, 0x30, 0x00, 0x00, 0x00 }; /* 48/960 (5%) */
	const uint8_t tpl_active_100[] = { 1, 0x0b, 0x20, 7, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00 }; /* 48/48 (100%) */
	const uint8_t tpl_ok_25[]      = { 1, 0x0b, 0x20, 7, 0x00, 0x40, 0x00, 0x10, 0x00, 0x00, 0x00 }; /* 16/64 (25%) */
	const uint8_t tpl_ok_10[]      = { 1, 0x0b, 0x20, 7, 0x00, 0xa0, 0x00, 0x10, 0x00, 0x00, 0x00 }; /* 16/160 (10%) */
	const uint8_t tpl_ext_dual[]   = {
		1, 0x41, 0x20, 13,
		0x01, 0x00, 0x05,               /* PHYs = 1M (bit 0) + Coded (bit 2) */
		0x00, 0x40, 0x00, 0x30, 0x00,   /* passive 48/64 */
		0x01, 0x30, 0x00, 0x30, 0x00,   /* active 48/48 */
	};
	uint8_t cmd[sizeof(tpl_ext_dual)];

	/* 1. Mode NONE: 5 GHz infra (or unassociated), AWDL inactive -> untouched. */
	s.awdl_active = false;
	s.infra_freq_mhz = 5320;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 0);
	assert(obt_le16(cmd + 5) == 64 && obt_le16(cmd + 7) == 48);
	memcpy(cmd, tpl_ext_dual, sizeof(tpl_ext_dual));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ext_dual)) == 0);
	assert(obt_le16(cmd + 8) == 64 && obt_le16(cmd + 10) == 48);
	assert(obt_le16(cmd + 13) == 48 && obt_le16(cmd + 15) == 48);

	/* 2. Mode AWDL_5G: 5 GHz infra + AWDL active -> <=16 slots, <=25% passive / <=33% active. */
	s.awdl_active = true;
	s.infra_freq_mhz = 5320;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 1);
	assert(obt_le16(cmd + 5) == 64 && obt_le16(cmd + 7) == 16);

	/* Lower requested duty cycles (10%, 5%) are preserved proportionally when shrinking window to 16. */
	memcpy(cmd, tpl_passive_10, sizeof(tpl_passive_10));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_10)) == 1);
	assert(obt_le16(cmd + 5) == 160 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_passive_5, sizeof(tpl_passive_5));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_5)) == 1);
	assert(obt_le16(cmd + 5) == 320 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_active_100, sizeof(tpl_active_100));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_active_100)) == 1);
	assert(obt_le16(cmd + 5) == 48 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_ok_25, sizeof(tpl_ok_25));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ok_25)) == 0);
	assert(obt_le16(cmd + 5) == 64 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_ext_dual, sizeof(tpl_ext_dual));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ext_dual)) == 1);
	assert(obt_le16(cmd + 8) == 64 && obt_le16(cmd + 10) == 16);
	assert(obt_le16(cmd + 13) == 48 && obt_le16(cmd + 15) == 16);

	/* Unassociated (infra_freq_mhz == 0) + AWDL active also selects AWDL_5G. */
	s.infra_freq_mhz = 0;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 1);
	assert(obt_le16(cmd + 5) == 64 && obt_le16(cmd + 7) == 16);

	/* 3. Mode 2G: 2.4 GHz infra (with or without AWDL) -> <=16 slots, <=10% passive / <=20% active. */
	s.awdl_active = true;
	s.infra_freq_mhz = 2437;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 1);
	assert(obt_le16(cmd + 5) == 160 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_active_100, sizeof(tpl_active_100));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_active_100)) == 1);
	assert(obt_le16(cmd + 5) == 80 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_passive_5, sizeof(tpl_passive_5));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_5)) == 1);
	assert(obt_le16(cmd + 5) == 320 && obt_le16(cmd + 7) == 16);

	/* 25% passive is compliant in AWDL_5G, but must clamp to 10% in 2G. */
	memcpy(cmd, tpl_ok_25, sizeof(tpl_ok_25));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ok_25)) == 1);
	assert(obt_le16(cmd + 5) == 160 && obt_le16(cmd + 7) == 16);

	memcpy(cmd, tpl_ok_10, sizeof(tpl_ok_10));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ok_10)) == 0);

	memcpy(cmd, tpl_ext_dual, sizeof(tpl_ext_dual));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_ext_dual)) == 1);
	assert(obt_le16(cmd + 8) == 160 && obt_le16(cmd + 10) == 16);
	assert(obt_le16(cmd + 13) == 80 && obt_le16(cmd + 15) == 16);

	/* Turning AWDL off while staying on 2.4 GHz keeps 2G clamping active. */
	s.awdl_active = false;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 1);
	assert(obt_le16(cmd + 5) == 160 && obt_le16(cmd + 7) == 16);

	/* Roaming back to 5 GHz with AWDL off returns to NONE. */
	s.infra_freq_mhz = 5745;
	memcpy(cmd, tpl_passive_75, sizeof(tpl_passive_75));
	assert(obt_fix_command(&s, cmd, sizeof(tpl_passive_75)) == 0);
	assert(obt_le16(cmd + 5) == 64 && obt_le16(cmd + 7) == 48);
}

int
main(void)
{
	env();
	vsc();
	dup_bypass();
	coex_le_scan();
	printf("drivers: bluetooth env, vendor answers, BLE dup-bypass, and AWDL coex scan shaping ok\n");
	return 0;
}
