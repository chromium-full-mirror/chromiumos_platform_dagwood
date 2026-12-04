/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#define DT_DRV_COMPAT cros_kbd_matrix

#include "usb_request.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(kbd, LOG_LEVEL_INF);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "only one 'cros,kbd-matrix' compatible node may be present");

static const struct gpio_dt_spec kbd_ksi_gpios[] = {
	DT_INST_FOREACH_PROP_ELEM_SEP(0, ksi_gpios, GPIO_DT_SPEC_GET_BY_IDX,
				      (, ))
};

static const struct gpio_dt_spec kbd_kso_gpios[] = {
	DT_INST_FOREACH_PROP_ELEM_SEP(0, kso_gpios, GPIO_DT_SPEC_GET_BY_IDX,
				      (, ))
};

BUILD_ASSERT(ARRAY_SIZE(kbd_ksi_gpios) <= 8, "at most 8 KSI pins supported");
BUILD_ASSERT(ARRAY_SIZE(kbd_kso_gpios) <= 32, "at most 32 KSO pins supported");

/*
 * Drive KSI pins low according to drive_low_mask (bit i == 1 drives KSI[i]
 * low; bit i == 0 releases KSI[i] to high-Z input so the EC pull-up dominates).
 */
static int kbd_set_ksi(uint8_t drive_low_mask)
{
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(kbd_ksi_gpios); i++) {
		gpio_flags_t flags = (drive_low_mask & BIT(i)) ?
					     GPIO_OUTPUT_LOW :
					     GPIO_INPUT;

		ret = gpio_pin_configure_dt(&kbd_ksi_gpios[i], flags);
		if (ret < 0) {
			LOG_ERR("failed to configure KSI%zu: %d", i, ret);
			return ret;
		}
	}

	return 0;
}

/*
 * Read raw logic levels on KSO[17:0] and KSI[7:0] (bit == 1 means HIGH,
 * bit == 0 means LOW).
 */
static int kbd_get_state(uint32_t *kso_mask, uint8_t *ksi_mask)
{
	uint32_t kso = 0;
	uint8_t ksi = 0;
	int val;

	for (size_t i = 0; i < ARRAY_SIZE(kbd_kso_gpios); i++) {
		val = gpio_pin_get_dt(&kbd_kso_gpios[i]);
		if (val < 0) {
			LOG_ERR("failed to read KSO%zu: %d", i, val);
			return val;
		}
		if (val) {
			kso |= BIT(i);
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(kbd_ksi_gpios); i++) {
		val = gpio_pin_get_dt(&kbd_ksi_gpios[i]);
		if (val < 0) {
			LOG_ERR("failed to read KSI%zu: %d", i, val);
			return val;
		}
		if (val) {
			ksi |= BIT(i);
		}
	}

	*kso_mask = kso;
	*ksi_mask = ksi;

	return 0;
}

static int cmd_kbd_state(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t kso;
	uint8_t ksi;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = kbd_get_state(&kso, &ksi);
	if (ret < 0) {
		shell_error(sh, "kbd_get_state failed: %d", ret);
		return ret;
	}

	shell_print(sh, "KSO: 0x%05x  KSI: 0x%02x", kso, ksi);
	return 0;
}

static int cmd_kbd_ksi(const struct shell *sh, size_t argc, char **argv)
{
	int err = 0;
	unsigned long mask;

	ARG_UNUSED(argc);

	mask = shell_strtoul(argv[1], 0, &err);
	if (err || mask > 0xff) {
		shell_error(sh, "Invalid KSI mask: %s", argv[1]);
		return err ? err : -EINVAL;
	}

	return kbd_set_ksi((uint8_t)mask);
}

/* clang-format off */
SHELL_STATIC_SUBCMD_SET_CREATE(kbd_cmds,
	SHELL_CMD_ARG(state, NULL, "Read KSO and KSI pin levels",
		      cmd_kbd_state, 1, 0),
	SHELL_CMD_ARG(ksi, NULL, SHELL_HELP("Set KSI drive-low bitmask",
		      "<mask>"), cmd_kbd_ksi, 2, 0),
	SHELL_SUBCMD_SET_END);
/* clang-format on */

SHELL_CMD_REGISTER(kbd, &kbd_cmds, "Keyboard matrix test commands", NULL);

/**
 * @brief Handle host-to-device USB vendor requests for keyboard matrix control.
 *
 * Processes @ref USB_REQ_KBD_SET_KSI by applying the lower 8 bits of @p value
 * as the active-low KSI drive mask via kbd_set_ksi(). Unrelated request
 * indices are ignored.
 *
 * @param index USB vendor request ID (wIndex).
 * @param value 8-bit KSI drive-low bitmask (wValue).
 * @param buf   Unused request data payload.
 * @param size  Unused request data length.
 */
static void kbd_to_dev(uint16_t index, uint16_t value, const uint8_t *buf,
		       size_t size)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(size);

	if (index != USB_REQ_KBD_SET_KSI) {
		return;
	}

	kbd_set_ksi((uint8_t)(value & 0xff));
}

/**
 * @brief Handle device-to-host USB vendor requests for keyboard matrix state.
 *
 * Processes @ref USB_REQ_KBD_GET_STATE by populating @p buf with a
 * @ref usb_kbd_state structure containing the raw logic levels of KSO[17:0]
 * and KSI[7:0]. Unrelated request indices return 0.
 *
 * @param index USB vendor request ID (wIndex).
 * @param value Unused request value (wValue).
 * @param buf   Output buffer to receive @ref usb_kbd_state.
 * @param size  Size of @p buf in bytes.
 *
 * @return Number of bytes written to @p buf on success, 0 if @p index does not
 *         match, or a negative errno value on error.
 */
static int kbd_to_host(uint16_t index, uint16_t value, uint8_t *buf,
		       size_t size)
{
	struct usb_kbd_state *state = (struct usb_kbd_state *)buf;
	int ret;

	ARG_UNUSED(value);

	if (index != USB_REQ_KBD_GET_STATE) {
		return 0;
	}

	if (size < sizeof(*state)) {
		return -ENOMEM;
	}

	memset(state, 0, sizeof(*state));
	ret = kbd_get_state(&state->kso, &state->ksi);
	if (ret < 0) {
		return ret;
	}

	return sizeof(*state);
}

USB_REQUEST_CALLBACK_DEFINE(kbd_to_dev, kbd_to_host);

static int kbd_init(void)
{
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(kbd_kso_gpios); i++) {
		if (!gpio_is_ready_dt(&kbd_kso_gpios[i])) {
			LOG_ERR_DEVICE_NOT_READY(kbd_kso_gpios[i].port);
			return -ENODEV;
		}
		ret = gpio_pin_configure_dt(&kbd_kso_gpios[i],
					    GPIO_INPUT | GPIO_PULL_UP);
		if (ret < 0) {
			LOG_ERR("failed to init KSO%zu: %d", i, ret);
			return ret;
		}
	}

	/*
	 * Verify KSI GPIO controllers are ready and leave all KSI pins
	 * high-Z; individual KSI pins are configured on demand as outputs or
	 * high-Z inputs by the USB RPC and shell commands via kbd_set_ksi().
	 */
	for (size_t i = 0; i < ARRAY_SIZE(kbd_ksi_gpios); i++) {
		if (!gpio_is_ready_dt(&kbd_ksi_gpios[i])) {
			LOG_ERR_DEVICE_NOT_READY(kbd_ksi_gpios[i].port);
			return -ENODEV;
		}
	}

	ret = kbd_set_ksi(0);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

SYS_INIT(kbd_init, APPLICATION, 99);
