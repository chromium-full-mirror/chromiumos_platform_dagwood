/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "espi_emulator.h"

#include <string.h>

#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/* Named Controller-to-Target Virtual Wire table for Shell convenience */
struct espi_vw_signal_map {
	const char *name;
	uint8_t index;
	uint8_t bit_pos;
};

static const struct espi_vw_signal_map ctrl_to_target_vws[] = {
	{ "slp_s3", ESPI_VW_IDX_02, 0 },
	{ "slp_s4", ESPI_VW_IDX_02, 1 },
	{ "slp_s5", ESPI_VW_IDX_02, 2 },
	{ "sus_stat", ESPI_VW_IDX_03, 0 },
	{ "pltrst", ESPI_VW_IDX_03, 1 },
	{ "oob_rst_warn", ESPI_VW_IDX_03, 2 },
	{ "host_rst_warn", ESPI_VW_IDX_07, 0 },
	{ "smiout", ESPI_VW_IDX_07, 1 },
	{ "nmiout", ESPI_VW_IDX_07, 2 },
	{ "sus_warn", ESPI_VW_IDX_41, 0 },
	{ "sus_pwrdn_ack", ESPI_VW_IDX_41, 1 },
	{ "slp_a", ESPI_VW_IDX_41, 3 },
	{ "slp_lan", ESPI_VW_IDX_42, 0 },
	{ "slp_wlan", ESPI_VW_IDX_42, 1 },
	{ "host_c10", ESPI_VW_IDX_47, 0 },
};

static int cmd_espi_reset(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	espi_emul_reset();
	shell_print(sh, "eSPI reset complete");
	return 0;
}

static int cmd_espi_init(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = espi_emul_init_link();
	if (ret < 0) {
		shell_error(sh, "eSPI link init failed: %d", ret);
		return ret;
	}

	shell_print(sh, "eSPI link initialized and VW channel ready");
	return 0;
}

static int cmd_espi_status(const struct shell *sh, size_t argc, char **argv)
{
	struct espi_emul_status st;
	uint16_t live_status = 0;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = espi_emul_get_status(&live_status);
	espi_emul_fill_status(&st);

	shell_print(sh, "Link Ready:       %u (GET_STATUS ret=%d)",
		    st.link_ready, ret);
	shell_print(sh, "ESPI_RST_N:       %u", st.reset_deasserted);
	shell_print(sh, "ALERT0_N Pin:     %u (alerts=%u)", st.alert_pin,
		    st.alert_count);
	shell_print(sh, "Last Rsp Code:    0x%02x", st.last_rsp_code);
	shell_print(sh, "Target Status:    0x%04x", st.target_status);
	shell_print(sh, "Device ID (0x04): 0x%08x", st.dev_id);
	shell_print(sh, "Gen Cfg   (0x08): 0x%08x", st.gen_cfg);
	shell_print(sh, "VW Cfg    (0x20): 0x%08x", st.vw_cfg);
	shell_print(sh,
		    "RX VWs (EC->Host): idx04=0x%02x idx05=0x%02x idx06=0x%02x "
		    "idx40=0x%02x",
		    st.vw_rx_idx04, st.vw_rx_idx05, st.vw_rx_idx06,
		    st.vw_rx_idx40);
	shell_print(sh,
		    "TX VWs (Host->EC): idx02=0x%02x idx03=0x%02x idx07=0x%02x "
		    "idx41=0x%02x idx42=0x%02x idx47=0x%02x",
		    st.vw_tx_idx02, st.vw_tx_idx03, st.vw_tx_idx07,
		    st.vw_tx_idx41, st.vw_tx_idx42, st.vw_tx_idx47);
	shell_print(sh, "Pulses:           SCI#=%u SMI#=%u WAKE#=%u",
		    st.sci_pulse_count, st.smi_pulse_count,
		    st.wake_pulse_count);

	return 0;
}

static int cmd_espi_cfg_get(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long reg_ul;
	uint16_t reg;
	uint32_t val = 0;
	int err = 0;
	int ret;

	ARG_UNUSED(argc);

	reg_ul = shell_strtoul(argv[1], 0, &err);
	if (err || reg_ul > 0xFFFU) {
		shell_error(sh, "Invalid config register address: %s", argv[1]);
		return err ? err : -EINVAL;
	}
	reg = (uint16_t)reg_ul;

	ret = espi_emul_get_config(reg, &val);
	if (ret < 0) {
		shell_error(sh, "GET_CONFIGURATION(0x%04x) failed: %d", reg,
			    ret);
		return ret;
	}

	shell_print(sh, "CFG[0x%04x] = 0x%08x", reg, val);
	return 0;
}

static int cmd_espi_cfg_set(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long reg_ul;
	unsigned long val_ul;
	uint16_t reg;
	uint32_t val;
	int err = 0;
	int ret;

	ARG_UNUSED(argc);

	reg_ul = shell_strtoul(argv[1], 0, &err);
	if (err || reg_ul > 0xFFFU) {
		shell_error(sh, "Invalid config register address: %s", argv[1]);
		return err ? err : -EINVAL;
	}

	val_ul = shell_strtoul(argv[2], 0, &err);
	if (err) {
		shell_error(sh, "Invalid config register value: %s", argv[2]);
		return err;
	}

	reg = (uint16_t)reg_ul;
	val = (uint32_t)val_ul;
	ret = espi_emul_set_config(reg, val);
	if (ret < 0) {
		shell_error(sh, "SET_CONFIGURATION(0x%04x, 0x%08x) failed: %d",
			    reg, val, ret);
		return ret;
	}

	shell_print(sh, "CFG[0x%04x] <= 0x%08x OK", reg, val);
	return 0;
}

static int cmd_espi_vw_set(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t index = 0;
	uint8_t vw_data = 0;
	bool found_named = false;
	int err = 0;
	int ret;

	ARG_UNUSED(argc);

	for (size_t i = 0; i < ARRAY_SIZE(ctrl_to_target_vws); i++) {
		unsigned long level;

		if (strcmp(argv[1], ctrl_to_target_vws[i].name) != 0) {
			continue;
		}

		level = shell_strtoul(argv[2], 0, &err);
		if (err || level > 1U) {
			shell_error(sh, "Invalid VW level: %s", argv[2]);
			return err ? err : -EINVAL;
		}
		index = ctrl_to_target_vws[i].index;
		vw_data = ESPI_VW_WIRE_BYTE(ctrl_to_target_vws[i].bit_pos,
					    level != 0);
		found_named = true;
		break;
	}

	if (!found_named) {
		unsigned long idx_ul = shell_strtoul(argv[1], 0, &err);
		unsigned long data_ul;

		if (err || idx_ul > 0xFFU) {
			shell_error(sh, "Invalid VW signal or index: %s",
				    argv[1]);
			return err ? err : -EINVAL;
		}
		data_ul = shell_strtoul(argv[2], 0, &err);
		if (err || data_ul > 0xFFU) {
			shell_error(sh, "Invalid VW data byte: %s", argv[2]);
			return err ? err : -EINVAL;
		}
		index = (uint8_t)idx_ul;
		vw_data = (uint8_t)data_ul;
	}

	ret = espi_emul_put_vwire(index, vw_data);
	if (ret < 0) {
		shell_error(sh, "PUT_VWIRE(0x%02x, 0x%02x) failed: %d", index,
			    vw_data, ret);
		return ret;
	}

	shell_print(sh, "PUT_VWIRE idx=0x%02x data=0x%02x OK", index, vw_data);
	return 0;
}

static int cmd_espi_vw_get(const struct shell *sh, size_t argc, char **argv)
{
	struct espi_emul_status st;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	(void)espi_emul_get_vwire();
	espi_emul_fill_status(&st);

	shell_print(sh,
		    "RX VWs: idx04=0x%02x (PME#=%u WAKE#=%u OOB_ACK=%u) "
		    "idx05=0x%02x (BOOT_STS=%u NF=%u F=%u BOOT_DONE=%u)",
		    st.vw_rx_idx04, (st.vw_rx_idx04 >> 3) & 1,
		    (st.vw_rx_idx04 >> 2) & 1, st.vw_rx_idx04 & 1,
		    st.vw_rx_idx05, (st.vw_rx_idx05 >> 3) & 1,
		    (st.vw_rx_idx05 >> 2) & 1, (st.vw_rx_idx05 >> 1) & 1,
		    st.vw_rx_idx05 & 1);
	shell_print(sh,
		    "        idx06=0x%02x (HOST_RST_ACK=%u RCIN#=%u SMI#=%u "
		    "SCI#=%u) idx40=0x%02x (SUS_ACK#=%u)",
		    st.vw_rx_idx06, (st.vw_rx_idx06 >> 3) & 1,
		    (st.vw_rx_idx06 >> 2) & 1, (st.vw_rx_idx06 >> 1) & 1,
		    st.vw_rx_idx06 & 1, st.vw_rx_idx40, st.vw_rx_idx40 & 1);
	shell_print(sh, "Pulses: SCI#=%u SMI#=%u WAKE#=%u", st.sci_pulse_count,
		    st.smi_pulse_count, st.wake_pulse_count);

	return 0;
}

static int cmd_espi_iord(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr_ul;
	unsigned long len_ul = 1;
	uint16_t addr;
	uint8_t buf[4] = { 0 };
	int err = 0;
	int ret;

	addr_ul = shell_strtoul(argv[1], 0, &err);
	if (err || addr_ul > 0xFFFFU) {
		shell_error(sh, "Invalid I/O address: %s", argv[1]);
		return err ? err : -EINVAL;
	}
	if (argc >= 3) {
		len_ul = shell_strtoul(argv[2], 0, &err);
		if (err) {
			shell_error(sh, "Invalid I/O length: %s", argv[2]);
			return err;
		}
	}

	addr = (uint16_t)addr_ul;
	ret = espi_emul_iord_short(addr, buf, (size_t)len_ul);
	if (ret < 0) {
		shell_error(sh, "IORD(0x%04x, %lu) failed: %d", addr, len_ul,
			    ret);
		return ret;
	}

	shell_print(sh, "IORD[0x%04x] = 0x%08x", addr, sys_get_le32(buf));
	return 0;
}

static int cmd_espi_iowr(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long addr_ul;
	unsigned long val_ul;
	unsigned long len_ul = 1;
	uint16_t addr;
	uint32_t val;
	uint8_t buf[4];
	int err = 0;
	int ret;

	addr_ul = shell_strtoul(argv[1], 0, &err);
	if (err || addr_ul > 0xFFFFU) {
		shell_error(sh, "Invalid I/O address: %s", argv[1]);
		return err ? err : -EINVAL;
	}
	val_ul = shell_strtoul(argv[2], 0, &err);
	if (err) {
		shell_error(sh, "Invalid I/O value: %s", argv[2]);
		return err;
	}
	if (argc >= 4) {
		len_ul = shell_strtoul(argv[3], 0, &err);
		if (err) {
			shell_error(sh, "Invalid I/O length: %s", argv[3]);
			return err;
		}
	}

	addr = (uint16_t)addr_ul;
	val = (uint32_t)val_ul;
	sys_put_le32(val, buf);
	ret = espi_emul_iowr_short(addr, buf, (size_t)len_ul);
	if (ret < 0) {
		shell_error(sh, "IOWR(0x%04x, 0x%x, %lu) failed: %d", addr, val,
			    len_ul, ret);
		return ret;
	}

	shell_print(sh, "IOWR[0x%04x] <= 0x%x OK", addr, val);
	return 0;
}

/* clang-format off */
SHELL_STATIC_SUBCMD_SET_CREATE(sub_espi_cfg,
	SHELL_CMD_ARG(get, NULL, "Get config reg: espi cfg get <addr>",
		      cmd_espi_cfg_get, 2, 0),
	SHELL_CMD_ARG(set, NULL, "Set config reg: espi cfg set <addr> <val>",
		      cmd_espi_cfg_set, 3, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_espi_vw,
	SHELL_CMD_ARG(set, NULL,
		      "Set VW: espi vw set <name|idx> <level|data>",
		      cmd_espi_vw_set, 3, 0),
	SHELL_CMD_ARG(get, NULL, "Poll and print VWs", cmd_espi_vw_get, 1, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_espi,
	SHELL_CMD_ARG(reset, NULL, "Pulse ESPI_RST_N and reset emulator",
		      cmd_espi_reset, 1, 0),
	SHELL_CMD_ARG(init, NULL, "Initialize eSPI link and enable VW channel",
		      cmd_espi_init, 1, 0),
	SHELL_CMD_ARG(status, NULL, "Query GET_STATUS and print eSPI state",
		      cmd_espi_status, 1, 0),
	SHELL_CMD(cfg, &sub_espi_cfg, "eSPI Configuration register access",
		  NULL),
	SHELL_CMD(vw, &sub_espi_vw, "eSPI Virtual Wire channel commands", NULL),
	SHELL_CMD_ARG(iord, NULL, "Short I/O read: espi iord <addr> [1|2|4]",
		      cmd_espi_iord, 2, 1),
	SHELL_CMD_ARG(iowr, NULL,
		      "Short I/O write: espi iowr <addr> <val> [1|2|4]",
		      cmd_espi_iowr, 3, 1),
	SHELL_SUBCMD_SET_END
);
/* clang-format on */

SHELL_CMD_REGISTER(espi, &sub_espi, "eSPI Controller Emulator commands", NULL);
