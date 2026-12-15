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

enum espi_io_mode {
	ESPI_IO_MODE_SINGLE = 0,
	ESPI_IO_MODE_DUAL = 1,
	ESPI_IO_MODE_QUAD = 2,
};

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

#endif /* DAGWOOD_ESPI_EMULATOR_H_ */
