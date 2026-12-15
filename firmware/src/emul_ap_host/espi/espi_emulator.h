/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef DAGWOOD_ESPI_EMULATOR_H_
#define DAGWOOD_ESPI_EMULATOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

/* eSPI Command Opcodes (Intel eSPI Base Specification Rev 1.5) */
#define ESPI_CMD_PUT_PC 0x00
#define ESPI_CMD_GET_PC 0x01
#define ESPI_CMD_PUT_NP 0x02
#define ESPI_CMD_GET_NP 0x03
#define ESPI_CMD_PUT_VWIRE 0x04
#define ESPI_CMD_GET_VWIRE 0x05
#define ESPI_CMD_PUT_OOB 0x06
#define ESPI_CMD_GET_OOB 0x07
#define ESPI_CMD_GET_CONFIGURATION 0x21
#define ESPI_CMD_SET_CONFIGURATION 0x22
#define ESPI_CMD_GET_STATUS 0x25
#define ESPI_CMD_PUT_IORD_SHORT_1B 0x40
#define ESPI_CMD_PUT_IORD_SHORT_2B 0x41
#define ESPI_CMD_PUT_IORD_SHORT_4B 0x43
#define ESPI_CMD_PUT_IOWR_SHORT_1B 0x44
#define ESPI_CMD_PUT_IOWR_SHORT_2B 0x45
#define ESPI_CMD_PUT_IOWR_SHORT_4B 0x47
#define ESPI_CMD_RESET 0xFF

/* eSPI Response Codes (bits [3:0]) */
#define ESPI_RSP_TYPE_MASK 0x0F
#define ESPI_RSP_DEFER 0x01
#define ESPI_RSP_NON_FATAL_ERROR 0x02
#define ESPI_RSP_FATAL_ERROR 0x03
#define ESPI_RSP_ACCEPT 0x08
#define ESPI_RSP_WAIT_STATE 0x0F
#define ESPI_RSP_NO_RESPONSE 0xFF

/* eSPI 16-bit Target Status Register Bits */
#define ESPI_STATUS_PC_FREE BIT(0)
#define ESPI_STATUS_NP_FREE BIT(1)
#define ESPI_STATUS_VWIRE_FREE BIT(2)
#define ESPI_STATUS_OOB_FREE BIT(3)
#define ESPI_STATUS_PC_AVAIL BIT(4)
#define ESPI_STATUS_NP_AVAIL BIT(5)
#define ESPI_STATUS_VWIRE_AVAIL BIT(6)
#define ESPI_STATUS_OOB_AVAIL BIT(7)
#define ESPI_STATUS_FLASH_C_FREE BIT(8)
#define ESPI_STATUS_FLASH_NP_FREE BIT(9)
#define ESPI_STATUS_FLASH_C_AVAIL BIT(12)
#define ESPI_STATUS_FLASH_NP_AVAIL BIT(13)

/* Target Configuration Space Registers */
#define ESPI_REG_DEVICE_ID 0x0004
#define ESPI_REG_GEN_CAP_CFG 0x0008
#define ESPI_REG_CH0_CAP_CFG 0x0010
#define ESPI_REG_CH1_CAP_CFG 0x0020
#define ESPI_REG_CH2_CAP_CFG 0x0030
#define ESPI_REG_CH3_CAP_CFG 0x0040

/* 0x0008: General Capabilities and Configurations */
#define ESPI_GEN_CRC_EN BIT(31)
#define ESPI_GEN_RESP_MOD_EN BIT(30)
#define ESPI_GEN_ALERT_MODE_PIN BIT(28)
#define ESPI_GEN_IO_MODE_SEL_SHIFT 26
#define ESPI_GEN_IO_MODE_SEL_MASK (0x3U << ESPI_GEN_IO_MODE_SEL_SHIFT)
#define ESPI_GEN_IO_MODE_SUPP_SHIFT 24
#define ESPI_GEN_IO_MODE_SUPP_MASK (0x3U << ESPI_GEN_IO_MODE_SUPP_SHIFT)
#define ESPI_GEN_OD_ALERT_SEL BIT(23)
#define ESPI_GEN_OP_FREQ_SEL_SHIFT 20
#define ESPI_GEN_OP_FREQ_SEL_MASK (0x7U << ESPI_GEN_OP_FREQ_SEL_SHIFT)
#define ESPI_GEN_OP_FREQ_20MHZ (0x0U << ESPI_GEN_OP_FREQ_SEL_SHIFT)
#define ESPI_GEN_OD_ALERT_SUPP BIT(19)

/* 0x0010: Channel 0 (Peripheral) Capabilities and Configurations */
#define ESPI_CH0_EN BIT(0)
#define ESPI_CH0_READY BIT(1)
#define ESPI_CH0_BUS_CTRL_EN BIT(2)

/* 0x0020: Channel 1 (Virtual Wire) Capabilities and Configurations */
#define ESPI_CH1_EN BIT(0)
#define ESPI_CH1_READY BIT(1)
#define ESPI_CH1_MAX_VW_SUPP_SHIFT 8
#define ESPI_CH1_MAX_VW_SUPP_MASK (0x3FU << ESPI_CH1_MAX_VW_SUPP_SHIFT)
#define ESPI_CH1_OP_MAX_VW_SHIFT 16
#define ESPI_CH1_OP_MAX_VW_MASK (0x3FU << ESPI_CH1_OP_MAX_VW_SHIFT)

/* System Event Virtual Wire Indices */
/* Ctrl->Target: SLP_S5#[2], SLP_S4#[1], SLP_S3#[0] */
#define ESPI_VW_IDX_02 0x02
/* Ctrl->Target: OOB_RST_WARN[2], PLTRST#[1], SUS_STAT#[0] */
#define ESPI_VW_IDX_03 0x03
/* Target->Ctrl: PME#[3], WAKE#[2], OOB_RST_ACK[0] */
#define ESPI_VW_IDX_04 0x04
/* Target->Ctrl: BOOT_STATUS[3], ERR_NF[2], ERR_F[1], BOOT_DONE[0] */
#define ESPI_VW_IDX_05 0x05
/* Target->Ctrl: HOST_RST_ACK[3], RCIN#[2], SMI#[1], SCI#[0] */
#define ESPI_VW_IDX_06 0x06
/* Ctrl->Target: NMIOUT#[2], SMIOUT#[1], HOST_RST_WARN[0] */
#define ESPI_VW_IDX_07 0x07
/* Target->Ctrl: DNX_ACK[1], SUS_ACK#[0] */
#define ESPI_VW_IDX_40 0x40
/* Ctrl->Target: SLP_A#[3], SUS_PWRDN_ACK[1], SUS_WARN#[0] */
#define ESPI_VW_IDX_41 0x41
/* Ctrl->Target: SLP_WLAN#[1], SLP_LAN#[0] */
#define ESPI_VW_IDX_42 0x42
/* Ctrl->Target: HOST_C10[0] */
#define ESPI_VW_IDX_47 0x47

/* Helper to construct a single-wire VW data byte: Valid bit (b+4) | Level bit
 * (b) */
#define ESPI_VW_WIRE_BYTE(bit_pos, level) \
	((uint8_t)(BIT((bit_pos) + 4) | (((level) ? 1U : 0U) << (bit_pos))))

enum espi_io_mode {
	ESPI_IO_MODE_SINGLE = 0,
	ESPI_IO_MODE_DUAL = 1,
	ESPI_IO_MODE_QUAD = 2,
};

struct espi_emul_status {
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

/**
 * @brief Pulse ESPI_RST_N and reset the eSPI controller emulator state.
 *
 * Clears cached target configuration, Virtual Wire states, and pulse counters,
 * reverts to Single I/O mode, and pulses ESPI_RST_N low for 1 ms.
 *
 * @return 0 on success, or a negative errno value on failure.
 */
int espi_emul_reset(void);

/**
 * @brief Initialize the eSPI link and enable the Virtual Wire channel.
 *
 * Resets the bus, reads target capabilities, enables CRC checking, dedicated
 * ALERT# pin, Peripheral channel (Ch0), and Virtual Wire channel (Ch1), then
 * waits for VW channel ready and drains initial Target->Controller VWs.
 *
 * @return 0 on success, -ETIMEDOUT if VW channel ready times out, or a
 *         negative errno value on transfer error.
 */
int espi_emul_init_link(void);

/**
 * @brief Issue a GET_STATUS command to the eSPI target.
 *
 * Also drains any pending Virtual Wires if VWIRE_AVAIL is reported.
 *
 * @param status Optional pointer to receive the 16-bit target status word.
 *
 * @return 0 on success, or a negative errno value on error.
 */
int espi_emul_get_status(uint16_t *status);

/**
 * @brief Read a 32-bit eSPI target configuration register.
 *
 * @param reg_addr 12-bit target configuration register address.
 * @param val      Optional pointer to receive the 32-bit register value.
 *
 * @return 0 on success, or a negative errno value on error.
 */
int espi_emul_get_config(uint16_t reg_addr, uint32_t *val);

/**
 * @brief Write a 32-bit eSPI target configuration register.
 *
 * Updates local I/O mode state when writing @ref ESPI_REG_GEN_CAP_CFG.
 *
 * @param reg_addr 12-bit target configuration register address.
 * @param val      32-bit value to write.
 *
 * @return 0 on success, or a negative errno value on error.
 */
int espi_emul_set_config(uint16_t reg_addr, uint32_t val);

/**
 * @brief Send a Controller-to-Target Virtual Wire group via PUT_VWIRE.
 *
 * Merges valid wire updates into the cached group state before transmitting
 * and drains any immediate Target->Controller ACK Virtual Wires.
 *
 * @param index Virtual Wire group index (e.g., @ref ESPI_VW_IDX_02).
 * @param data  Virtual Wire data byte (Valid[7:4] | Level[3:0]).
 *
 * @return 0 on success, or a negative errno value on error.
 */
int espi_emul_put_vwire(uint8_t index, uint8_t data);

/**
 * @brief Drain pending Target-to-Controller Virtual Wires via GET_VWIRE.
 *
 * @return 0 on success, or a negative errno value on error.
 */
int espi_emul_get_vwire(void);

/**
 * @brief Perform a Peripheral Channel Short I/O read (PUT_IORD_SHORT).
 *
 * @param io_addr 16-bit target I/O port address.
 * @param buf     Destination buffer of at least @p len bytes.
 * @param len     Transfer length in bytes (must be 1, 2, or 4).
 *
 * @return 0 on success, -EINVAL for invalid arguments, or a negative errno
 *         value on transfer error.
 */
int espi_emul_iord_short(uint16_t io_addr, uint8_t *buf, size_t len);

/**
 * @brief Perform a Peripheral Channel Short I/O write (PUT_IOWR_SHORT).
 *
 * @param io_addr 16-bit target I/O port address.
 * @param buf     Source buffer of at least @p len bytes.
 * @param len     Transfer length in bytes (must be 1, 2, or 4).
 *
 * @return 0 on success, -EINVAL for invalid arguments, or a negative errno
 *         value on transfer error.
 */
int espi_emul_iowr_short(uint16_t io_addr, const uint8_t *buf, size_t len);

/**
 * @brief Populate a snapshot of the eSPI controller emulator status.
 *
 * Drains any pending Virtual Wires before copying the current link state,
 * cached registers, Virtual Wire states, and pulse counters into @p out.
 *
 * @param out Output structure to populate (ignored if NULL).
 */
void espi_emul_fill_status(struct espi_emul_status *out);

#endif /* DAGWOOD_ESPI_EMULATOR_H_ */
