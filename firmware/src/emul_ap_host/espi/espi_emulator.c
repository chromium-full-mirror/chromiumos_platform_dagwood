/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#define DT_DRV_COMPAT cros_espi_emulator

#include "espi_emulator.h"
#include "usb_request.h"

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

#include <soc.h>

LOG_MODULE_REGISTER(espi_emulator, LOG_LEVEL_INF);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "only one 'cros,espi-emulator' compatible node may be present");
BUILD_ASSERT(!IS_ENABLED(CONFIG_FLASH_STM32_QSPI) &&
		     !IS_ENABLED(CONFIG_MSPI_STM32_QSPI),
	     "Zephyr STM32 QSPI drivers must be disabled for espi-emulator");

#define ESPI_QSPI_BUS_FREQ_HZ 10000000U
#define ESPI_MAX_CMD_BUF_LEN 16U
#define ESPI_MAX_WAIT_STATES 16U
#define ESPI_MAX_VW_GROUPS_PER_PKT 16U
/*
 * Worst-case GET_VWIRE response:
 * 16 WAIT_STATE + 1 ACCEPT + 1 count + 2 * 16 VW pairs + 2 Status + 1 CRC = 53.
 */
#define ESPI_MAX_RX_BUF_LEN 64U

struct espi_emulator_config {
	struct stm32_pclken pclken;
	const struct pinctrl_dev_config *pcfg;
	struct gpio_dt_spec cs;
	struct gpio_dt_spec rst;
	struct gpio_dt_spec alert;
};

struct espi_emulator_data {
	const struct device *dev;
	QSPI_HandleTypeDef hqspi;
	struct k_mutex lock;
	struct gpio_callback alert_cb;
	struct k_work alert_work;

	enum espi_io_mode io_mode;
	bool link_ready;
	atomic_t reset_deasserted;

	uint8_t last_rsp_code;
	uint16_t target_status;
	atomic_t alert_count;

	uint32_t dev_id;
	uint32_t gen_cfg;
	uint32_t ch0_cfg;
	uint32_t vw_cfg;

	/* Target-to-Controller Virtual Wire states: [7:4] valid_seen, [3:0]
	 * level */
	uint8_t vw_rx_idx04;
	uint8_t vw_rx_idx05;
	uint8_t vw_rx_idx06;
	uint8_t vw_rx_idx40;

	/* Controller-to-Target Virtual Wire states: [7:4] valid_sent, [3:0]
	 * level */
	uint8_t vw_tx_idx02;
	uint8_t vw_tx_idx03;
	uint8_t vw_tx_idx07;
	uint8_t vw_tx_idx41;
	uint8_t vw_tx_idx42;
	uint8_t vw_tx_idx47;

	/* Pulse counters for active-low Target->Controller events */
	uint16_t sci_pulse_count;
	uint16_t smi_pulse_count;
	uint16_t wake_pulse_count;
};

static const struct device *const espi_emul_dev = DEVICE_DT_INST_GET(0);

static inline void espi_cs_assert(const struct espi_emulator_config *cfg)
{
	gpio_pin_set_dt(&cfg->cs, 1);
}

static inline void espi_cs_deassert(const struct espi_emulator_config *cfg)
{
	gpio_pin_set_dt(&cfg->cs, 0);
}

static uint32_t espi_qspi_data_mode(enum espi_io_mode mode)
{
	switch (mode) {
	case ESPI_IO_MODE_DUAL:
		return QSPI_DATA_2_LINES;
	case ESPI_IO_MODE_QUAD:
		return QSPI_DATA_4_LINES;
	case ESPI_IO_MODE_SINGLE:
	default:
		return QSPI_DATA_1_LINE;
	}
}

static int espi_qspi_tx(struct espi_emulator_data *data, const uint8_t *buf,
			size_t len)
{
	QSPI_CommandTypeDef cmd = {
		.InstructionMode = QSPI_INSTRUCTION_NONE,
		.AddressMode = QSPI_ADDRESS_NONE,
		.AlternateByteMode = QSPI_ALTERNATE_BYTES_NONE,
		.DataMode = espi_qspi_data_mode(data->io_mode),
		.NbData = len,
		.DdrMode = QSPI_DDR_MODE_DISABLE,
		.DdrHoldHalfCycle = QSPI_DDR_HHC_ANALOG_DELAY,
		.SIOOMode = QSPI_SIOO_INST_EVERY_CMD,
	};

	if (HAL_QSPI_Command(&data->hqspi, &cmd,
			     HAL_QPSI_TIMEOUT_DEFAULT_VALUE) != HAL_OK) {
		return -EIO;
	}

	if (HAL_QSPI_Transmit(&data->hqspi, (uint8_t *)buf,
			      HAL_QPSI_TIMEOUT_DEFAULT_VALUE) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int espi_qspi_rx(struct espi_emulator_data *data, uint8_t *buf,
			size_t len, uint32_t tar_cycles)
{
	QSPI_CommandTypeDef cmd = {
		.InstructionMode = QSPI_INSTRUCTION_NONE,
		.AddressMode = QSPI_ADDRESS_NONE,
		.AlternateByteMode = QSPI_ALTERNATE_BYTES_NONE,
		.DummyCycles = tar_cycles, /* nocheck */
		.DataMode = espi_qspi_data_mode(data->io_mode),
		.NbData = len,
		.DdrMode = QSPI_DDR_MODE_DISABLE,
		.DdrHoldHalfCycle = QSPI_DDR_HHC_ANALOG_DELAY,
		.SIOOMode = QSPI_SIOO_INST_EVERY_CMD,
	};

	if (HAL_QSPI_Command(&data->hqspi, &cmd,
			     HAL_QPSI_TIMEOUT_DEFAULT_VALUE) != HAL_OK) {
		return -EIO;
	}

	if (HAL_QSPI_Receive(&data->hqspi, buf,
			     HAL_QPSI_TIMEOUT_DEFAULT_VALUE) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

/*
 * Execute a complete eSPI frame (Command Phase + TAR + Response Phase).
 *
 * If dynamic_vw_rx is true (used for GET_VWIRE 0x05), rx_buf[0] receives the
 * VW count byte (N - 1), followed by 2 * N bytes of (Index, Data) pairs, and
 * *actual_rx_len is set to 1 + 2 * N.
 */
static int espi_transceive_frame(struct espi_emulator_data *data,
				 const uint8_t *tx_buf, size_t tx_len,
				 uint8_t *rx_buf, size_t rx_expected_len,
				 bool dynamic_vw_rx, size_t *actual_rx_len,
				 uint8_t *out_rsp_code, uint16_t *out_status)
{
	const struct espi_emulator_config *cfg = data->dev->config;
	uint8_t cmd_frame[ESPI_MAX_CMD_BUF_LEN];
	uint8_t raw_rx[ESPI_MAX_RX_BUF_LEN];
	uint8_t rsp_code = ESPI_RSP_NO_RESPONSE;
	uint8_t status_bytes[2] = { 0, 0 };
	uint8_t rx_crc = 0;
	uint8_t calc_crc = 0;
	size_t rx_len = rx_expected_len;
	size_t total_rx_len;
	size_t offset = 0;
	int ret;

	if (tx_len + 1U > sizeof(cmd_frame)) {
		return -EINVAL;
	}

	if (dynamic_vw_rx) {
		/*
		 * For GET_VWIRE (0x05), read enough bytes for up to
		 * ESPI_MAX_WAIT_STATES WAIT_STATEs + ACCEPT(1B) + count(1B) +
		 * ESPI_MAX_VW_GROUPS_PER_PKT pairs + Status(2B) + CRC(1B).
		 */
		total_rx_len = ESPI_MAX_WAIT_STATES + 1U + 1U +
			       (2U * ESPI_MAX_VW_GROUPS_PER_PKT) + 3U;
	} else {
		/*
		 * Read up to ESPI_MAX_WAIT_STATES WAIT_STATE bytes +
		 * ACCEPT(1B) + rx_expected_len + Status(2B) + CRC(1B).
		 */
		total_rx_len = ESPI_MAX_WAIT_STATES + 1U + rx_expected_len + 3U;
	}

	if (total_rx_len > sizeof(raw_rx)) {
		return -ENOMEM;
	}

	memcpy(cmd_frame, tx_buf, tx_len);
	cmd_frame[tx_len] = crc8_ccitt(0x00, tx_buf, tx_len);

	espi_cs_assert(cfg);

	/* 1. Command Phase: Transmit payload bytes + CRC-8 */
	ret = espi_qspi_tx(data, cmd_frame, tx_len + 1U);
	if (ret < 0) {
		goto out_cs;
	}

	/*
	 * 2. Turn-Around (TAR, 2 clock cycles) + 3. Response Phase.
	 * Note: STM32H7 QUADSPI Indirect Read requires at least one preceding
	 * phase (such as DCYC > 0) to trigger the data phase shifter, so the
	 * entire response is read in a single QSPI transfer starting with the
	 * 2 TAR clock cycles.
	 */
	ret = espi_qspi_rx(data, raw_rx, total_rx_len, 2U);

out_cs:
	espi_cs_deassert(cfg);
	if (ret < 0) {
		LOG_ERR("eSPI QSPI xfer failed: %d", ret);
		return ret;
	}

	/* Skip leading WAIT_STATE (0x0F) bytes */
	while (offset < total_rx_len && raw_rx[offset] == ESPI_RSP_WAIT_STATE) {
		offset++;
	}

	if (offset < total_rx_len) {
		rsp_code = raw_rx[offset++];
	}

	data->last_rsp_code = rsp_code;
	if (out_rsp_code) {
		*out_rsp_code = rsp_code;
	}

	if ((rsp_code & ESPI_RSP_TYPE_MASK) != ESPI_RSP_ACCEPT) {
		LOG_WRN("eSPI cmd 0x%02x failed: rsp=0x%02x "
			"(raw=%02x %02x %02x %02x %02x %02x %02x %02x)",
			tx_buf[0], rsp_code, raw_rx[0], raw_rx[1], raw_rx[2],
			raw_rx[3], raw_rx[4], raw_rx[5], raw_rx[6], raw_rx[7]);
		return -EIO;
	}

	size_t rx_data_offset;

	if (dynamic_vw_rx) {
		if (offset >= total_rx_len) {
			return -EBADMSG;
		}
		uint8_t count_minus_1 = raw_rx[offset];
		size_t num_groups = (count_minus_1 & 0x3FU) + 1U;

		if (num_groups > ESPI_MAX_VW_GROUPS_PER_PKT) {
			return -EBADMSG;
		}
		rx_len = 1U + (2U * num_groups);
		if (offset + rx_len + 3U > total_rx_len) {
			return -EBADMSG;
		}
		if (rx_buf != NULL && rx_expected_len < rx_len) {
			return -ENOMEM;
		}
		rx_data_offset = offset;
		if (rx_buf != NULL) {
			memcpy(rx_buf, &raw_rx[rx_data_offset], rx_len);
		}
		offset += rx_len;
	} else {
		if (offset + rx_len + 3U > total_rx_len) {
			return -EBADMSG;
		}
		rx_data_offset = offset;
		if (rx_buf != NULL && rx_len > 0) {
			memcpy(rx_buf, &raw_rx[rx_data_offset], rx_len);
		}
		offset += rx_len;
	}

	status_bytes[0] = raw_rx[offset];
	status_bytes[1] = raw_rx[offset + 1U];
	rx_crc = raw_rx[offset + 2U];

	/* Verify Response Phase CRC-8: covers [rsp_code] + rx_data +
	 * status[0..1] */
	calc_crc = crc8_ccitt(0x00, &rsp_code, 1);
	if (rx_len > 0) {
		calc_crc =
			crc8_ccitt(calc_crc, &raw_rx[rx_data_offset], rx_len);
	}
	calc_crc = crc8_ccitt(calc_crc, status_bytes, sizeof(status_bytes));

	if (calc_crc != rx_crc) {
		LOG_WRN("eSPI cmd 0x%02x RX CRC mismatch: calc=0x%02x rx=0x%02x "
			"(rsp=0x%02x sts=0x%02x%02x)",
			tx_buf[0], calc_crc, rx_crc, rsp_code, status_bytes[1],
			status_bytes[0]);
		return -EBADMSG;
	}

	data->target_status = sys_get_le16(status_bytes);
	if (out_status) {
		*out_status = data->target_status;
	}
	if (actual_rx_len) {
		*actual_rx_len = rx_len;
	}

	return 0;
}

static void espi_merge_vw_byte(uint8_t *cached, uint8_t rx_data)
{
	uint8_t valid_mask = (rx_data >> 4) & 0x0FU;
	uint8_t wire_vals = rx_data & 0x0FU;
	uint8_t old_vals = *cached & 0x0FU;
	uint8_t old_valid = (*cached >> 4) & 0x0FU;
	uint8_t new_vals = (old_vals & ~valid_mask) | (wire_vals & valid_mask);
	uint8_t new_valid = (old_valid | valid_mask) & 0x0FU;

	*cached = (uint8_t)((new_valid << 4) | new_vals);
}

static void espi_record_rx_vwire(struct espi_emulator_data *data, uint8_t index,
				 uint8_t vw_data)
{
	uint8_t valid_mask = (vw_data >> 4) & 0x0FU;
	uint8_t wire_vals = vw_data & 0x0FU;

	LOG_DBG("RX VWIRE idx=0x%02x data=0x%02x", index, vw_data);

	switch (index) {
	case ESPI_VW_IDX_04:
		/*
		 * TODO(b/597037686): Remove this workaround once Zephyr's
		 * espi_realtek_rts5912 driver sets valid bits [7:4] on Index
		 * 0x04 (OOB_RST_ACK, WAKE#, PME#). All targets maintain the
		 * full 4-bit wire state in bits [3:0].
		 */
		vw_data |= 0xF0U;
		/* Bit 2 is WAKE# (active low) */
		if ((wire_vals & BIT(2)) == 0U) {
			data->wake_pulse_count++;
		}
		espi_merge_vw_byte(&data->vw_rx_idx04, vw_data);
		break;
	case ESPI_VW_IDX_05:
		espi_merge_vw_byte(&data->vw_rx_idx05, vw_data);
		break;
	case ESPI_VW_IDX_06:
		/* Bit 0 is SCI# (active low), Bit 1 is SMI# (active low) */
		if ((valid_mask & BIT(0)) && !(wire_vals & BIT(0))) {
			data->sci_pulse_count++;
		}
		if ((valid_mask & BIT(1)) && !(wire_vals & BIT(1))) {
			data->smi_pulse_count++;
		}
		espi_merge_vw_byte(&data->vw_rx_idx06, vw_data);
		break;
	case ESPI_VW_IDX_40:
		espi_merge_vw_byte(&data->vw_rx_idx40, vw_data);
		break;
	default:
		LOG_INF("RX VWIRE other idx=0x%02x data=0x%02x", index,
			vw_data);
		break;
	}
}

static int espi_get_vwire_locked(struct espi_emulator_data *data)
{
	uint8_t tx_buf[1] = { ESPI_CMD_GET_VWIRE };
	uint8_t rx_buf[1 + 2 * ESPI_MAX_VW_GROUPS_PER_PKT];
	size_t rx_len = 0;
	int ret;

	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), rx_buf,
				    sizeof(rx_buf), true, &rx_len, NULL, NULL);
	if (ret < 0) {
		return ret;
	}

	if (rx_len >= 3) {
		size_t num_groups = (rx_len - 1U) / 2U;

		for (size_t i = 0; i < num_groups; i++) {
			uint8_t idx = rx_buf[1U + 2U * i];
			uint8_t val = rx_buf[2U + 2U * i];

			espi_record_rx_vwire(data, idx, val);
		}
	}

	return 0;
}

/* Drain all pending Target->Controller Virtual Wires if ALERT# or VWIRE_AVAIL
 * is set */
static int espi_service_pending_vwires_locked(struct espi_emulator_data *data)
{
	const struct espi_emulator_config *cfg = data->dev->config;
	int ret = 0;

	if (atomic_get(&data->reset_deasserted) == 0) {
		return 0;
	}

	for (int iter = 0; iter < 16; iter++) {
		int alert_level = gpio_pin_get_dt(&cfg->alert);

		if ((iter == 0 || alert_level == 0) &&
		    !(data->target_status & ESPI_STATUS_VWIRE_AVAIL)) {
			uint8_t tx_sts[1] = { ESPI_CMD_GET_STATUS };

			ret = espi_transceive_frame(data, tx_sts,
						    sizeof(tx_sts), NULL, 0,
						    false, NULL, NULL, NULL);
			if (ret < 0) {
				break;
			}
		}

		if (!(data->target_status & ESPI_STATUS_VWIRE_AVAIL)) {
			break;
		}

		ret = espi_get_vwire_locked(data);
		if (ret < 0) {
			break;
		}
	}

	return ret;
}

int espi_emul_get_status(uint16_t *status)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[1] = { ESPI_CMD_GET_STATUS };
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), NULL, 0,
				    false, NULL, NULL, status);
	if (ret == 0 && (data->target_status & ESPI_STATUS_VWIRE_AVAIL)) {
		(void)espi_service_pending_vwires_locked(data);
		if (status) {
			*status = data->target_status;
		}
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_get_config(uint16_t reg_addr, uint32_t *val)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[3];
	uint8_t rx_buf[4] = { 0 };
	int ret;

	tx_buf[0] = ESPI_CMD_GET_CONFIGURATION;
	tx_buf[1] = (uint8_t)((reg_addr >> 8) & 0x0FU);
	tx_buf[2] = (uint8_t)(reg_addr & 0xFFU);

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), rx_buf,
				    sizeof(rx_buf), false, NULL, NULL, NULL);
	if (ret == 0 && val) {
		*val = sys_get_le32(rx_buf);
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_set_config(uint16_t reg_addr, uint32_t val)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[7];
	int ret;

	tx_buf[0] = ESPI_CMD_SET_CONFIGURATION;
	tx_buf[1] = (uint8_t)((reg_addr >> 8) & 0x0FU);
	tx_buf[2] = (uint8_t)(reg_addr & 0xFFU);
	sys_put_le32(val, &tx_buf[3]);

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), NULL, 0,
				    false, NULL, NULL, NULL);
	if (ret == 0 && reg_addr == ESPI_REG_GEN_CAP_CFG) {
		uint32_t mode_sel = (val & ESPI_GEN_IO_MODE_SEL_MASK) >>
				    ESPI_GEN_IO_MODE_SEL_SHIFT;
		if (mode_sel <= ESPI_IO_MODE_QUAD) {
			data->io_mode = (enum espi_io_mode)mode_sel;
		}
		data->gen_cfg = val;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_put_vwire(uint8_t index, uint8_t vw_data)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[4];
	uint8_t tx_data = vw_data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);

	switch (index) {
	case ESPI_VW_IDX_02:
		espi_merge_vw_byte(&data->vw_tx_idx02, vw_data);
		tx_data = data->vw_tx_idx02;
		break;
	case ESPI_VW_IDX_03:
		espi_merge_vw_byte(&data->vw_tx_idx03, vw_data);
		tx_data = data->vw_tx_idx03;
		break;
	case ESPI_VW_IDX_07:
		espi_merge_vw_byte(&data->vw_tx_idx07, vw_data);
		tx_data = data->vw_tx_idx07;
		break;
	case ESPI_VW_IDX_41:
		espi_merge_vw_byte(&data->vw_tx_idx41, vw_data);
		tx_data = data->vw_tx_idx41;
		break;
	case ESPI_VW_IDX_42:
		espi_merge_vw_byte(&data->vw_tx_idx42, vw_data);
		tx_data = data->vw_tx_idx42;
		break;
	case ESPI_VW_IDX_47:
		espi_merge_vw_byte(&data->vw_tx_idx47, vw_data);
		tx_data = data->vw_tx_idx47;
		break;
	default:
		break;
	}

	tx_buf[0] = ESPI_CMD_PUT_VWIRE;
	tx_buf[1] = 0x00; /* Count = 0 -> 1 Virtual Wire group */
	tx_buf[2] = index;
	tx_buf[3] = tx_data;

	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), NULL, 0,
				    false, NULL, NULL, NULL);
	if (ret == 0) {
		/*
		 * Some Virtual Wires (SUS_WARN#, HOST_RST_WARN, OOB_RST_WARN)
		 * cause the EC to immediately enqueue an ACK Virtual Wire.
		 */
		k_busy_wait(100);
		(void)espi_service_pending_vwires_locked(data);
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_get_vwire(void)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_service_pending_vwires_locked(data);
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_iord_short(uint16_t io_addr, uint8_t *buf, size_t len)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[3];
	uint8_t opcode;
	int ret;

	if (buf == NULL) {
		return -EINVAL;
	}

	if (len == 1) {
		opcode = ESPI_CMD_PUT_IORD_SHORT_1B;
	} else if (len == 2) {
		opcode = ESPI_CMD_PUT_IORD_SHORT_2B;
	} else if (len == 4) {
		opcode = ESPI_CMD_PUT_IORD_SHORT_4B;
	} else {
		return -EINVAL;
	}

	tx_buf[0] = opcode;
	sys_put_be16(io_addr, &tx_buf[1]);

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_transceive_frame(data, tx_buf, sizeof(tx_buf), buf, len,
				    false, NULL, NULL, NULL);
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_iowr_short(uint16_t io_addr, const uint8_t *buf, size_t len)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint8_t tx_buf[7];
	uint8_t opcode;
	int ret;

	if (buf == NULL) {
		return -EINVAL;
	}

	if (len == 1) {
		opcode = ESPI_CMD_PUT_IOWR_SHORT_1B;
	} else if (len == 2) {
		opcode = ESPI_CMD_PUT_IOWR_SHORT_2B;
	} else if (len == 4) {
		opcode = ESPI_CMD_PUT_IOWR_SHORT_4B;
	} else {
		return -EINVAL;
	}

	tx_buf[0] = opcode;
	sys_put_be16(io_addr, &tx_buf[1]);
	memcpy(&tx_buf[3], buf, len);

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = espi_transceive_frame(data, tx_buf, 3U + len, NULL, 0, false,
				    NULL, NULL, NULL);
	k_mutex_unlock(&data->lock);

	return ret;
}

int espi_emul_reset(void)
{
	const struct espi_emulator_config *cfg = espi_emul_dev->config;
	struct espi_emulator_data *data = espi_emul_dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);

	/* Ensure CS# is deasserted (high) */
	espi_cs_deassert(cfg);
	data->io_mode = ESPI_IO_MODE_SINGLE;
	data->link_ready = false;
	atomic_set(&data->reset_deasserted, 0);
	data->last_rsp_code = 0;
	data->target_status = 0;
	atomic_set(&data->alert_count, 0);
	data->dev_id = 0;
	data->gen_cfg = 0;
	data->ch0_cfg = 0;
	data->vw_cfg = 0;

	data->vw_rx_idx04 = 0;
	data->vw_rx_idx05 = 0;
	data->vw_rx_idx06 = 0;
	data->vw_rx_idx40 = 0;

	data->vw_tx_idx02 = 0;
	data->vw_tx_idx03 = 0;
	data->vw_tx_idx07 = 0;
	data->vw_tx_idx41 = 0;
	data->vw_tx_idx42 = 0;
	data->vw_tx_idx47 = 0;

	data->sci_pulse_count = 0;
	data->smi_pulse_count = 0;
	data->wake_pulse_count = 0;

	/* Assert ESPI_RST_N (low) for 1 ms, then deassert (high) */
	gpio_pin_set_dt(&cfg->rst, 0);
	k_msleep(1);
	gpio_pin_set_dt(&cfg->rst, 1);
	k_msleep(1);

	atomic_set(&data->reset_deasserted, 1);

	k_mutex_unlock(&data->lock);

	LOG_INF("eSPI bus reset complete");
	return 0;
}

int espi_emul_init_link(void)
{
	struct espi_emulator_data *data = espi_emul_dev->data;
	uint32_t dev_id = 0;
	uint32_t gen_cap = 0;
	uint32_t gen_cfg = 0;
	uint32_t gen_cfg_readback = 0;
	uint32_t vw_cap = 0;
	uint32_t vw_cfg = 0;
	uint32_t vw_cfg_readback = 0;
	uint32_t ch0_cap = 0;
	uint32_t ch0_cfg_readback = 0;
	bool link_ready;
	uint8_t idx05;
	int ret;

	/* Always start from a clean ESPI_RESET# pulse */
	espi_emul_reset();

	/* 1. Read Device Identification (0x0004) */
	ret = espi_emul_get_config(ESPI_REG_DEVICE_ID, &dev_id);
	if (ret < 0) {
		LOG_ERR("Failed to read ESPI_REG_DEVICE_ID: %d", ret);
		return ret;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	data->dev_id = dev_id;
	k_mutex_unlock(&data->lock);

	/* 2. Read & Configure General Capabilities (0x0008) */
	ret = espi_emul_get_config(ESPI_REG_GEN_CAP_CFG, &gen_cap);
	if (ret < 0) {
		LOG_ERR("Failed to read ESPI_REG_GEN_CAP_CFG: %d", ret);
		return ret;
	}

	/*
	 * Configure Target for:
	 * - CRC Checking Enabled (bit 31 = 1)
	 * - Dedicated ALERT# Pin (bit 28 = 1)
	 * - Open-Drain ALERT# Select (bit 23 = 1, if supported)
	 * - Single I/O Mode (bits 27:26 = 00b)
	 * - 20 MHz Operating Frequency (bits 22:20 = 000b)
	 */
	gen_cfg = (gen_cap &
		   ~(ESPI_GEN_IO_MODE_SEL_MASK | ESPI_GEN_OP_FREQ_SEL_MASK |
		     ESPI_GEN_OD_ALERT_SEL)) |
		  ESPI_GEN_CRC_EN | ESPI_GEN_ALERT_MODE_PIN |
		  ESPI_GEN_OP_FREQ_20MHZ;
	if ((gen_cap & ESPI_GEN_OD_ALERT_SUPP) != 0U) {
		gen_cfg |= ESPI_GEN_OD_ALERT_SEL;
	}

	ret = espi_emul_set_config(ESPI_REG_GEN_CAP_CFG, gen_cfg);
	if (ret < 0) {
		LOG_ERR("Failed to write ESPI_REG_GEN_CAP_CFG: %d", ret);
		return ret;
	}
	if (espi_emul_get_config(ESPI_REG_GEN_CAP_CFG, &gen_cfg_readback) ==
	    0) {
		k_mutex_lock(&data->lock, K_FOREVER);
		data->gen_cfg = gen_cfg_readback;
		k_mutex_unlock(&data->lock);
	}

	/* 3. Enable Channel 0 (Peripheral Channel, 0x0010) */
	ret = espi_emul_get_config(ESPI_REG_CH0_CAP_CFG, &ch0_cap);
	if (ret == 0) {
		uint32_t ch0_cfg = ch0_cap | ESPI_CH0_EN | ESPI_CH0_BUS_CTRL_EN;

		(void)espi_emul_set_config(ESPI_REG_CH0_CAP_CFG, ch0_cfg);
		if (espi_emul_get_config(ESPI_REG_CH0_CAP_CFG,
					 &ch0_cfg_readback) == 0) {
			k_mutex_lock(&data->lock, K_FOREVER);
			data->ch0_cfg = ch0_cfg_readback;
			k_mutex_unlock(&data->lock);
		}
	}

	/* 4. Read & Enable Channel 1 (Virtual Wire Channel, 0x0020) */
	ret = espi_emul_get_config(ESPI_REG_CH1_CAP_CFG, &vw_cap);
	if (ret < 0) {
		LOG_ERR("Failed to read ESPI_REG_CH1_CAP_CFG: %d", ret);
		return ret;
	}

	uint32_t max_vw = (vw_cap & ESPI_CH1_MAX_VW_SUPP_MASK) >>
			  ESPI_CH1_MAX_VW_SUPP_SHIFT;
	uint32_t op_max_vw = min(max_vw, ESPI_MAX_VW_GROUPS_PER_PKT - 1U);

	vw_cfg = (vw_cap & ~ESPI_CH1_OP_MAX_VW_MASK) |
		 ((op_max_vw << ESPI_CH1_OP_MAX_VW_SHIFT) &
		  ESPI_CH1_OP_MAX_VW_MASK) |
		 ESPI_CH1_EN;

	ret = espi_emul_set_config(ESPI_REG_CH1_CAP_CFG, vw_cfg);
	if (ret < 0) {
		LOG_ERR("Failed to enable VW channel (0x0020): %d", ret);
		return ret;
	}

	/* 5. Poll until Virtual Wire Channel Ready (bit 1 == 1) */
	link_ready = WAIT_FOR(espi_emul_get_config(ESPI_REG_CH1_CAP_CFG,
						   &vw_cfg_readback) == 0 &&
				      (vw_cfg_readback & ESPI_CH1_READY),
			      50 * USEC_PER_MSEC, k_msleep(1));

	k_mutex_lock(&data->lock, K_FOREVER);
	data->vw_cfg = vw_cfg_readback;
	data->link_ready = link_ready;
	k_mutex_unlock(&data->lock);

	/* 6. Service initial ALERT# / TARGET_BOOT_LOAD_DONE Virtual Wires */
	(void)WAIT_FOR(espi_emul_get_status(NULL) == 0 &&
			       (data->vw_rx_idx05 & 0x11U) == 0x11U,
		       40 * USEC_PER_MSEC, k_msleep(2));

	k_mutex_lock(&data->lock, K_FOREVER);
	dev_id = data->dev_id;
	gen_cfg_readback = data->gen_cfg;
	vw_cfg_readback = data->vw_cfg;
	idx05 = data->vw_rx_idx05;
	k_mutex_unlock(&data->lock);

	LOG_INF("eSPI link initialized: dev_id=0x%08x gen_cfg=0x%08x "
		"vw_cfg=0x%08x ready=%d idx05=0x%02x",
		dev_id, gen_cfg_readback, vw_cfg_readback, link_ready, idx05);

	return link_ready ? 0 : -ETIMEDOUT;
}

void espi_emul_fill_status(struct usb_espi_status *out)
{
	const struct espi_emulator_config *cfg = espi_emul_dev->config;
	struct espi_emulator_data *data = espi_emul_dev->data;

	if (out == NULL) {
		return;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	/* Drain any pending ALERT# / VWIRE_AVAIL before snapshotting status */
	(void)espi_service_pending_vwires_locked(data);

	out->link_ready = data->link_ready ? 1U : 0U;
	out->reset_deasserted = atomic_get(&data->reset_deasserted) != 0 ? 1U :
									   0U;
	out->alert_pin = (uint8_t)gpio_pin_get_dt(&cfg->alert);
	out->last_rsp_code = data->last_rsp_code;
	out->target_status = data->target_status;
	out->alert_count = (uint16_t)atomic_get(&data->alert_count);
	out->dev_id = data->dev_id;
	out->gen_cfg = data->gen_cfg;
	out->vw_cfg = data->vw_cfg;

	out->vw_rx_idx04 = data->vw_rx_idx04;
	out->vw_rx_idx05 = data->vw_rx_idx05;
	out->vw_rx_idx06 = data->vw_rx_idx06;
	out->vw_rx_idx40 = data->vw_rx_idx40;

	out->vw_tx_idx02 = data->vw_tx_idx02;
	out->vw_tx_idx03 = data->vw_tx_idx03;
	out->vw_tx_idx07 = data->vw_tx_idx07;
	out->vw_tx_idx41 = data->vw_tx_idx41;
	out->vw_tx_idx42 = data->vw_tx_idx42;
	out->vw_tx_idx47 = data->vw_tx_idx47;

	out->sci_pulse_count = data->sci_pulse_count;
	out->smi_pulse_count = data->smi_pulse_count;
	out->wake_pulse_count = data->wake_pulse_count;

	k_mutex_unlock(&data->lock);
}

static void espi_alert_work_handler(struct k_work *work)
{
	struct espi_emulator_data *data =
		CONTAINER_OF(work, struct espi_emulator_data, alert_work);

	k_mutex_lock(&data->lock, K_FOREVER);
	(void)espi_service_pending_vwires_locked(data);
	k_mutex_unlock(&data->lock);
}

static void espi_alert_isr(const struct device *port, struct gpio_callback *cb,
			   uint32_t pins)
{
	struct espi_emulator_data *data = espi_emul_dev->data;

	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	atomic_inc(&data->alert_count);
	if (atomic_get(&data->reset_deasserted) != 0) {
		k_work_submit(&data->alert_work);
	}
}

/* USB vendor control request handlers */

/**
 * @brief Handle host-to-device USB vendor requests for eSPI control.
 *
 * Processes @ref USB_REQ_ESPI_RESET, @ref USB_REQ_ESPI_INIT,
 * @ref USB_REQ_ESPI_VW_SET, and @ref USB_REQ_ESPI_CFG_SET. Unrelated request
 * indices are ignored.
 *
 * @param index USB vendor request ID (wIndex).
 * @param value Request-specific argument (wValue).
 * @param buf   Optional request data payload.
 * @param size  Length of @p buf in bytes.
 */
static void espi_usb_to_dev(uint16_t index, uint16_t value, const uint8_t *buf,
			    size_t size)
{
	switch (index) {
	case USB_REQ_ESPI_RESET:
	case USB_REQ_ESPI_INIT:
	case USB_REQ_ESPI_VW_SET:
	case USB_REQ_ESPI_CFG_SET:
		if (!device_is_ready(espi_emul_dev)) {
			LOG_WRN("eSPI emulator device not ready (req=%u)",
				index);
			return;
		}
		break;
	default:
		return;
	}

	switch (index) {
	case USB_REQ_ESPI_RESET:
		(void)espi_emul_reset();
		break;
	case USB_REQ_ESPI_INIT:
		(void)espi_emul_init_link();
		break;
	case USB_REQ_ESPI_VW_SET: {
		uint8_t vw_idx = (uint8_t)((value >> 8) & 0xFFU);
		uint8_t vw_data = (uint8_t)(value & 0xFFU);

		(void)espi_emul_put_vwire(vw_idx, vw_data);
		break;
	}
	case USB_REQ_ESPI_CFG_SET:
		if (buf == NULL || size != sizeof(uint32_t)) {
			LOG_WRN("USB_REQ_ESPI_CFG_SET invalid payload size: %zu",
				size);
			break;
		}
		if (value > 0x0FFFU) {
			LOG_WRN("USB_REQ_ESPI_CFG_SET invalid reg addr: 0x%04x",
				value);
			break;
		}
		(void)espi_emul_set_config(value, sys_get_le32(buf));
		break;
	default:
		break;
	}
}

/**
 * @brief Handle device-to-host USB vendor requests for eSPI status and config.
 *
 * Processes @ref USB_REQ_ESPI_GET_STATUS, @ref USB_REQ_ESPI_VW_GET, and
 * @ref USB_REQ_ESPI_CFG_GET (using @p value as the 12-bit register address).
 * Unrelated request indices return 0.
 *
 * @param index USB vendor request ID (wIndex).
 * @param value Request-specific argument (wValue, 12-bit reg_addr for CFG_GET).
 * @param buf   Output buffer for response data.
 * @param size  Size of @p buf in bytes.
 *
 * @return Number of bytes written to @p buf on success, 0 if @p index does not
 *         match, or a negative errno value on error.
 */
static int espi_usb_to_host(uint16_t index, uint16_t value, uint8_t *buf,
			    size_t size)
{
	switch (index) {
	case USB_REQ_ESPI_GET_STATUS:
	case USB_REQ_ESPI_VW_GET:
	case USB_REQ_ESPI_CFG_GET:
		if (!device_is_ready(espi_emul_dev)) {
			return -ENODEV;
		}
		break;
	default:
		return 0;
	}

	switch (index) {
	case USB_REQ_ESPI_GET_STATUS:
	case USB_REQ_ESPI_VW_GET: {
		struct usb_espi_status st;

		if (size < sizeof(st)) {
			return -ENOMEM;
		}
		espi_emul_fill_status(&st);
		memcpy(buf, &st, sizeof(st));
		return sizeof(st);
	}
	case USB_REQ_ESPI_CFG_GET: {
		uint32_t cfg_val = 0;
		int ret;

		if (size < sizeof(cfg_val)) {
			return -ENOMEM;
		}
		if (value > 0x0FFFU) {
			return -EINVAL;
		}

		ret = espi_emul_get_config(value, &cfg_val);
		if (ret < 0) {
			return ret;
		}
		sys_put_le32(cfg_val, buf);
		return sizeof(cfg_val);
	}
	default:
		break;
	}

	return 0;
}

USB_REQUEST_CALLBACK_DEFINE(espi_usb_to_dev, espi_usb_to_host);

static int espi_emulator_init(const struct device *dev)
{
	const struct espi_emulator_config *cfg = dev->config;
	struct espi_emulator_data *data = dev->data;
	const struct device *clk_dev = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	const struct gpio_dt_spec *const gpios[] = {
		&cfg->cs,
		&cfg->rst,
		&cfg->alert,
	};
	uint32_t ahb_clock_freq = 0;
	uint32_t prescaler = 23U;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(gpios); i++) {
		if (!gpio_is_ready_dt(gpios[i])) {
			LOG_ERR_DEVICE_NOT_READY(gpios[i]->port);
			return -ENODEV;
		}
	}

	data->dev = dev;
	k_mutex_init(&data->lock);
	k_work_init(&data->alert_work, espi_alert_work_handler);

	/* Configure CS0# inactive (high) and RST# high initially */
	ret = gpio_pin_configure_dt(&cfg->cs, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure CS0# GPIO: %d", ret);
		return ret;
	}
	ret = gpio_pin_configure_dt(&cfg->rst, GPIO_OUTPUT_HIGH);
	if (ret < 0) {
		LOG_ERR("Failed to configure RST# GPIO: %d", ret);
		return ret;
	}
	atomic_set(&data->reset_deasserted, 1);

	/* Apply QUADSPI pinmux for ESPI_CLK (PF10) and ESPI_IO[3:0] */
	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply QUADSPI pinctrl: %d", ret);
		return ret;
	}

	/* Enable QUADSPI peripheral clock */
	if (!device_is_ready(clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(clk_dev);
		return -ENODEV;
	}

	ret = clock_control_on(clk_dev, (clock_control_subsys_t)&cfg->pclken);
	if (ret < 0) {
		LOG_ERR("Failed to enable QUADSPI clock: %d", ret);
		return ret;
	}

	if (clock_control_get_rate(clk_dev,
				   (clock_control_subsys_t)&cfg->pclken,
				   &ahb_clock_freq) == 0 &&
	    ahb_clock_freq > 0) {
		prescaler = DIV_ROUND_UP(ahb_clock_freq, ESPI_QSPI_BUS_FREQ_HZ);
		if (prescaler > 0) {
			prescaler -= 1U;
		}
	}

	data->hqspi.Init.ClockPrescaler = prescaler;
	data->hqspi.Init.FifoThreshold = 1;
	data->hqspi.Init.SampleShifting = QSPI_SAMPLE_SHIFTING_HALFCYCLE;
	data->hqspi.Init.FlashSize = 23;
	data->hqspi.Init.ChipSelectHighTime = QSPI_CS_HIGH_TIME_1_CYCLE;
	data->hqspi.Init.ClockMode = QSPI_CLOCK_MODE_0;
	data->hqspi.Init.FlashID = QSPI_FLASH_ID_1;
	data->hqspi.Init.DualFlash = QSPI_DUALFLASH_DISABLE;

	if (HAL_QSPI_Init(&data->hqspi) != HAL_OK) {
		LOG_ERR("Failed to initialize STM32 QUADSPI controller");
		return -EIO;
	}

	/* Configure ALERT0# (PG3) open-drain input with pull-up and
	 * falling-edge IRQ */
	ret = gpio_pin_configure_dt(&cfg->alert, GPIO_INPUT | GPIO_PULL_UP);
	if (ret < 0) {
		LOG_ERR("Failed to configure ALERT0# GPIO: %d", ret);
		return ret;
	}
	gpio_init_callback(&data->alert_cb, espi_alert_isr,
			   BIT(cfg->alert.pin));
	ret = gpio_add_callback(cfg->alert.port, &data->alert_cb);
	if (ret < 0) {
		LOG_ERR("Failed to add ALERT0# GPIO callback: %d", ret);
		return ret;
	}
	ret = gpio_pin_interrupt_configure_dt(&cfg->alert,
					      GPIO_INT_EDGE_FALLING);
	if (ret < 0) {
		LOG_ERR("Failed to configure ALERT0# IRQ: %d", ret);
		return ret;
	}

	LOG_INF("Dagwood eSPI controller emulator initialized (prescaler=%u)",
		prescaler);
	return 0;
}

#define ESPI_QSPI_NODE(n) DT_INST_PHANDLE(n, qspi)

#define ESPI_EMULATOR_INIT(n)                                                  \
	BUILD_ASSERT(!DT_NODE_HAS_STATUS_OKAY(ESPI_QSPI_NODE(n)),              \
		     "QUADSPI node must be disabled in DT for espi-emulator"); \
	PINCTRL_DT_INST_DEFINE(n);                                             \
	static const struct espi_emulator_config espi_emul_cfg_##n = {       \
		.pclken = {                                                  \
			.enr = DT_CLOCKS_CELL(ESPI_QSPI_NODE(n), bits),      \
			.bus = DT_CLOCKS_CELL(ESPI_QSPI_NODE(n), bus),       \
		},                                                           \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                   \
		.cs = GPIO_DT_SPEC_INST_GET(n, cs_gpios),                    \
		.rst = GPIO_DT_SPEC_INST_GET(n, rst_gpios),                  \
		.alert = GPIO_DT_SPEC_INST_GET(n, alert_gpios),              \
	}; \
	static struct espi_emulator_data espi_emul_data_##n = {              \
		.hqspi = {                                                   \
			.Instance = (QUADSPI_TypeDef *)DT_REG_ADDR(          \
				ESPI_QSPI_NODE(n)),                          \
		},                                                           \
		.io_mode = ESPI_IO_MODE_SINGLE,                              \
	}; \
	DEVICE_DT_INST_DEFINE(n, espi_emulator_init, NULL,                     \
			      &espi_emul_data_##n, &espi_emul_cfg_##n,         \
			      POST_KERNEL, CONFIG_APPLICATION_INIT_PRIORITY,   \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(ESPI_EMULATOR_INIT)
