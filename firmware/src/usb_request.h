/* Copyright 2025 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef DAGWOOD_USB_REQUEST_H_
#define DAGWOOD_USB_REQUEST_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#define USB_REQ_EC_RESET 0
#define USB_REQ_POWER 1
#define USB_REQ_NPCX_BOOT 2
#define USB_REQ_EC_UART_SELECT_ALT 3
#define USB_REQ_REBOOT 4
#define USB_REQ_FAN_GET_PWM 5
#define USB_REQ_FAN_SET_TACH 6
#define USB_REQ_IDENTIFY 7
#define USB_REQ_VERSION 8
#define USB_REQ_I2C_MUX_A 9
#define USB_REQ_I2C_MUX_B 10
#define USB_REQ_AP_GET_STATUS 11
#define USB_REQ_AP_SET_MODE 12
#define USB_REQ_AP_PWRBTN 13
#define USB_REQ_AP_SET_ACOK 14
#define USB_REQ_AP_SET_SIGNAL 15
#define USB_REQ_DFU 16
#define USB_REQ_AP_GET_TIMINGS 17
#define USB_REQ_KBD_SET_KSI 18
#define USB_REQ_KBD_GET_STATE 19
#define USB_REQ_ESPI_RESET 20
#define USB_REQ_ESPI_INIT 21
#define USB_REQ_ESPI_GET_STATUS 22
#define USB_REQ_ESPI_VW_SET 23
#define USB_REQ_ESPI_VW_GET 24
#define USB_REQ_ESPI_CFG_GET 25
#define USB_REQ_ESPI_CFG_SET 26

#define USB_REQUEST_MAX_BUF_SIZE 128

enum ap_state {
	AP_STATE_G3 = 0,
	AP_STATE_S5 = 1,
	AP_STATE_S4 = 2,
	AP_STATE_S3 = 3,
	AP_STATE_S0 = 4,
};

enum ap_mode {
	AP_MODE_AUTO = 0,
	AP_MODE_MANUAL = 1,
};

enum ap_output_signal {
	AP_OUT_RSMRST_PWRGD = 0,
	AP_OUT_ALL_SYS_PWRGD = 1,
	AP_OUT_SLP_S5 = 2,
	AP_OUT_SLP_S4 = 3,
	AP_OUT_SLP_S3 = 4,
	AP_OUT_SLP_S0 = 5,
};

/* Signal bit flags */
#define AP_SIG_EN_S5 BIT(0)
#define AP_SIG_RSMRST BIT(1)
#define AP_SIG_SOC_PWRBTN BIT(2)
#define AP_SIG_SYS_PWROK BIT(3)
#define AP_SIG_RSMRST_PWRGD BIT(4)
#define AP_SIG_ALL_SYS_PWRGD BIT(5)
#define AP_SIG_SLP_S5 BIT(6)
#define AP_SIG_SLP_S4 BIT(7)
#define AP_SIG_SLP_S3 BIT(8)
#define AP_SIG_SLP_S0 BIT(9)
#define AP_SIG_EC_PWRBTN BIT(10)
#define AP_SIG_ACOK BIT(11)
#define AP_SIG_PCH_PWROK BIT(12)

struct usb_ap_status {
	uint8_t state;
	uint8_t mode;
	uint16_t signals;
};

struct usb_ap_timings {
	uint32_t rsmrst_pwrgd_to_rsmrst_deassert_us;
	uint32_t slp_s3_to_plt_pwrok_us;
	uint32_t all_sys_pwrgd_to_plt_pwrok_us;
	uint32_t all_sys_pwrgd_to_sys_pwrok_us;
	uint32_t plt_pwrok_to_sys_pwrok_us;
	uint32_t slp_s3_assert_to_plt_pwrok_deassert_us;
	uint32_t rsmrst_assert_to_en_s5_deassert_ns;
	uint32_t pwrbtn_pulse_width_us;
};

struct usb_fan_pwm {
	uint32_t frequency;
	uint32_t duty_cycle;
};

struct usb_kbd_state {
	uint32_t kso;
	uint8_t ksi;
	uint8_t reserved[3];
};

struct usb_espi_status {
	uint8_t link_ready;
	uint8_t reset_deasserted;
	uint8_t alert_pin;
	uint8_t last_rsp_code;
	uint16_t target_status;
	uint16_t alert_count;
	uint32_t dev_id;
	uint32_t gen_cfg;
	uint32_t vw_cfg;
	/* Target-to-Controller Virtual Wire group states (bits [3:0] data,
	 * [7:4] valid_seen) */
	uint8_t vw_rx_idx04;
	uint8_t vw_rx_idx05;
	uint8_t vw_rx_idx06;
	uint8_t vw_rx_idx40;
	/* Controller-to-Target Virtual Wire group states */
	uint8_t vw_tx_idx02;
	uint8_t vw_tx_idx03;
	uint8_t vw_tx_idx07;
	uint8_t vw_tx_idx41;
	uint8_t vw_tx_idx42;
	uint8_t vw_tx_idx47;
	/* Transition counters for low-going pulses on SCI#, SMI#, WAKE# */
	uint16_t sci_pulse_count;
	uint16_t smi_pulse_count;
	uint16_t wake_pulse_count;
} __packed;

struct usb_request_callback {
	void (*to_dev)(uint16_t index, uint16_t value, const uint8_t *buf,
		       size_t size);
	int (*to_host)(uint16_t index, uint16_t value, uint8_t *buf,
		       size_t size);
};

#define USB_REQUEST_CALLBACK_DEFINE(_to_dev, _to_host)             \
	static const STRUCT_SECTION_ITERABLE(                      \
		usb_request_callback,                              \
		_usb_request_callback__##_to_dev##_##_to_host) = { \
		.to_dev = _to_dev,                                 \
		.to_host = _to_host,                               \
	}

#endif /* DAGWOOD_USB_REQUEST_H_ */
