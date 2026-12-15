# Dagwood eSPI Controller Emulator: Theory of Operation

This document describes the architecture and operation of the implemented
**eSPI Controller Emulator** on the Dagwood EC Add-In Card (AIC) tester. For
the phased implementation plan and background on PHY/driver trade-offs, see
[`espi_emulator_plan.md`](espi_emulator_plan.md).

---

## 1. System Overview

The **Dagwood EC Add-In Card (AIC) Tester**
([`dagwood.dts`](firmware/boards/google/dagwood/dagwood.dts)) uses an
**STM32H743BGT6** microcontroller running Zephyr RTOS to test ChromeOS EC AICs
(`ite-aic`, `npcx-aic`, `rtk-aic`) across the 200-pin MECC connector.

On x86 ChromeOS platforms, the Application Processor (AP / PCH) communicates
with the EC over the **Enhanced Serial Peripheral Interface (eSPI)** bus (Intel
eSPI Base Specification Rev 1.5). Because the STM32H743 does not include a
hardware eSPI Host Controller IP block, Dagwood emulates an eSPI Controller in
firmware using the STM32H743 `QUADSPI` peripheral and Zephyr GPIOs.

### Implemented Capabilities

- **Physical & Link Layer**
  ([`espi_emulator.c`](firmware/src/emul_ap_host/espi/espi_emulator.c)):
  - Hardware-assisted Single, Dual, and Quad I/O transfers via STM32 `QUADSPI`
    (`HAL_QSPI_*`) with manual GPIO `eSPI_CS0_N` framing.
  - 2-clock Turn-Around (`TAR`), `WAIT_STATE` (`0x0F`) skipping, and Command /
    Response CRC-8 CCITT generation and verification.
  - `ESPI_RST_N` reset pulsing and full eSPI R1.5 link initialization handshake
    (`GET_CONFIGURATION`, `SET_CONFIGURATION`, `GET_STATUS`).
- **Virtual Wire Channel (Channel 1)**:
  - `PUT_VWIRE` (`0x04`) and `GET_VWIRE` (`0x05`) with shared-index state
    caching across Controller-to-Target and Target-to-Controller system event
    groups.
  - Active-low pulse counters for transient `SCI#`, `SMI#`, and `WAKE#` events.
  - Falling-edge GPIO interrupt (`PG3`, `eSPI_ALERT0_N`) and `k_work` servicing
    to automatically drain pending Target-to-Controller Virtual Wires.
- **Peripheral Channel Short I/O Helpers (Channel 0)**:
  - 1-, 2-, and 4-byte `PUT_IORD_SHORT` (`0x40`/`0x41`/`0x43`) and
    `PUT_IOWR_SHORT` (`0x44`/`0x45`/`0x47`) helpers for future EC ACPI / Host
    Command port access.
- **Host & Interactive Interfaces**:
  - Interactive Zephyr `espi` shell commands
    ([`espi_shell.c`](firmware/src/emul_ap_host/espi/espi_shell.c)).
  - USB vendor control requests
    ([`usb_request.h`](firmware/src/usb_request.h)) and Python host helpers
    ([`dagwood_utils.py`](dagwood_utils.py)) used by the Twister/pytest suite
    in `src/platform/ec/zephyr/test/ec-aic/espi`.

```mermaid
flowchart LR
    subgraph Host["Test Host (Twister / pytest)"]
        Pytest["test_espi.py\n(dagwood_utils.py)"]
    end

    subgraph Dagwood["Dagwood Tester (STM32H743)"]
        USB["USB Control Requests\n& espi Shell CLI"]
        eSPICtrl["eSPI Controller Emulator\n(espi_emulator.c)"]
        PHY["eSPI PHY Layer\n(STM32 QUADSPI + Zephyr GPIOs)"]
        USB --> eSPICtrl
        eSPICtrl --> PHY
    end

    subgraph AIC["EC Add-In Card (ITE / NPCX / RTK)"]
        Target["Hardware eSPI Target IP\n(espi_it8xxx2 / npcx / rts5912)"]
        TestApp["EC Test App\n(zephyr/test/ec-aic/espi)"]
        Target <--> TestApp
    end

    Pytest <-->|"USB Vendor Req"| USB
    Pytest <-->|"CDC-ACM UART"| TestApp
    PHY <-->|"MECC 1.8V eSPI Bus\nCLK, CS0#, IO[3:0], RST#, ALERT0#"| Target
```

---

## 2. Hardware Topology & MECC Pin Mapping

All eSPI signals between Dagwood and the AIC pass through the MECC connector and
operate on the **1.8V rail (`+V1P8A`)**, powered by `pp1800_mecc_z` (`PB12`) and
`pp1800_mecc_s` (`PB13`) in
[`dagwood.dts`](firmware/boards/google/dagwood/dagwood.dts).

> [!IMPORTANT] The 1.8V MECC rails (`pp1800_mecc_z` and `pp1800_mecc_s`) must be
> enabled (via `ec power on` / `dw_req_power(dev, True)`) before driving eSPI
> transactions so unpowered EC I/O pads are not back-powered through ESD
> protection diodes.

Cross-referencing [`mecc_to_mcu_mapping.md`](mecc_to_mcu_mapping.md),
[`mecc_to_ite_mapping.md`](mecc_to_ite_mapping.md),
[`mecc_to_npcx_mapping.md`](mecc_to_npcx_mapping.md), and
[`mecc_to_rtk_mapping.md`](mecc_to_rtk_mapping.md):

| MECC Pin | MECC Signal | Direction (Ctrl <-> Target) | Dagwood STM32H743 Pin | STM32 Function Used | ITE AIC (`it82002aw`) | NPCX AIC (`npcx9m7f`) | Realtek AIC (`rts5912`) |
| :---: | :--- | :---: | :---: | :--- | :--- | :--- | :--- |
| **199** | `ESPI_CLK` | Out (->) | **PF10** | `QUADSPI_CLK` (AF9) | `SCK` (`GPM4`) | `ESPI_CLK` (`GPIO55`) | `ESPI_CLK` (`GPIO009`) |
| **163** | `eSPI_CS0_N` | Out (->) | **PG6** | GPIO (`cs-gpios`) | `SSCE0#` (`GPM5`) | `ESPI_CS#` (`GPIO46`) | `ESPI_CS#` (`GPIO004`) |
| **190** | `ESPI_IO[0]` | In/Out (<->) | **PF8** | `QUADSPI_BK1_IO0` (AF10, PU) | `SIO0` (`GPM0`) | `ESPI_IO0` (`GPIO51`) | `ESPI_IO0` (`GPIO008`) |
| **184** | `ESPI_IO[1]` | In/Out (<->) | **PF9** | `QUADSPI_BK1_IO1` (AF10, PU) | `SIO1` (`GPM1`) | `ESPI_IO1` (`GPIO52`) | `ESPI_IO1` (`GPIO007`) |
| **177** | `ESPI_IO[2]` | In/Out (<->) | **PF7** | `QUADSPI_BK1_IO2` (AF9, PU) | `SIO2` (`GPM2`) | `ESPI_IO2` (`GPIO53`) | `ESPI_IO2` (`GPIO006`) |
| **198** | `ESPI_IO[3]` | In/Out (<->) | **PF6** | `QUADSPI_BK1_IO3` (AF9, PU) | `SIO3` (`GPM3`) | `ESPI_IO3` (`GPIO54`) | `ESPI_IO3` (`GPIO005`) |
| **111** | `ESPI_RST_N` | Out (->) | **PF11** | GPIO (`rst-gpios`) | `GPG2` (see plan) | `ESPI_RST#` (`GPIO57`) | `ESPI_RST#` (`GPIO020`) |
| **142** | `eSPI_ALERT0_N` | In (<-, OD) | **PG3** | GPIO / `EXTI3` (`alert-gpios`) | `GPG0` (`SSCE1#`) | `ESPI_ALERT#` (`GPIO47`) | `ESPI_ALERT#` (`GPIO003`) |

---

## 3. Physical & Transaction Layer

### 3.1 STM32 `QUADSPI` + Zephyr GPIO PHY

The emulator is bound to the `cros,espi-emulator` devicetree node
([`cros,espi-emulator.yaml`](firmware/dts/bindings/cros,espi-emulator.yaml)) and
directly owns the STM32H743 `QUADSPI` peripheral via `HAL_QSPI_*` alongside
Zephyr `pinctrl`, `clock_control`, and `gpio_dt_spec`. Compile-time guards in
[`firmware/Kconfig`](firmware/Kconfig) and `espi_emulator.c` ensure `&quadspi`
and Zephyr's `FLASH_STM32_QSPI` / `MSPI_STM32_QSPI` drivers remain disabled.

| Component | Implementation |
| :--- | :--- |
| **Pin Multiplexing** | Zephyr `pinctrl` (`quadspi_clk_pf10`, `quadspi_bk1_io0_pf8`..`quadspi_bk1_io3_pf6` with `bias-pull-up`) |
| **Clock Generation** | `QUADSPI_CLK` on `PF10`, `10 MHz` default (`ESPI_QSPI_BUS_FREQ_HZ`), `QSPI_CLOCK_MODE_0`, half-cycle sample shifting |
| **Chip Select (`CS0#`)** | Manual Zephyr GPIO (`PG6`, `GPIO_ACTIVE_LOW`) held asserted across Command, TAR, and Response phases |
| **Command Phase (TX)** | `HAL_QSPI_Command` + `HAL_QSPI_Transmit` (`DCYC = 0`, payload + CRC-8) |
| **TAR + Response Phase (RX)** | Single `HAL_QSPI_Command` + `HAL_QSPI_Receive` (`DCYC = 2` for the 2-clock `TAR` window) |
| **I/O Widths** | Single (`QSPI_DATA_1_LINE`), Dual (`QSPI_DATA_2_LINES`), and Quad (`QSPI_DATA_4_LINES`) |

### 3.2 Frame Timing & CRC-8

Out of reset, the bus operates in **Single I/O Mode** (`IO[0]` = Controller Out,
`IO[1]` = Controller In) in **SPI Mode 0** (`CPOL = 0, CPHA = 0`):

```mermaid
flowchart TD
    Idle["Bus Idle: CS0# = 1, CLK = 0, ALERT0# = 1 (Pull-up)"]
    CS0["Controller asserts CS0# = 0"]
    Cmd["Command Phase on IO[0]\nOpcode (1B) + Header/Data + CRC-8 (1B)"]
    TAR["Turn-Around (TAR)\n2 Clock Cycles (QUADSPI DCYC = 2)"]
    Wait["Target shifts 0..N WAIT_STATE (0x0F) on IO[1]"]
    Rsp["Response Code on IO[1]\n0x08 (ACCEPT) or Error"]
    Data["Optional Response Data on IO[1]\n(1..N Bytes)"]
    Sts["Target Status (2B, LSB first) + CRC-8 (1B) on IO[1]"]
    Done["Controller deasserts CS0# = 1"]

    Idle --> CS0 --> Cmd --> TAR --> Wait --> Rsp
    Rsp -->|"Has RxData"| Data --> Sts
    Rsp -->|"No RxData"| Sts
    Sts --> Done
```

- **CRC-8**: Polynomial `x^8 + x^2 + x + 1` (`0x07`, MSB-first, seed `0x00`),
  computed via Zephyr's `crc8_ccitt(0x00, buf, len)`.
  - Command CRC covers `Opcode + Header + TxData`.
  - Response CRC covers `Response Code + RxData + Status[7:0] + Status[15:8]`
    (leading `0x0F` `WAIT_STATE` bytes are skipped and excluded from the CRC).

### 3.3 Response Codes & 16-bit Target Status Register

| Response Code (`[3:0]`) | Name | Meaning |
| :---: | :--- | :--- |
| `0x0F` | `WAIT_STATE` | Target needs more time; skipped before parsing response code |
| `0x08` | `ACCEPT` | Command accepted; followed by optional `RxData`, 2-byte `Status`, and 1-byte `CRC8` |
| `0x01` | `DEFER` | Split completion (non-posted transactions) |
| `0x02` | `NON_FATAL_ERROR` | Non-fatal error response |
| `0x03` | `FATAL_ERROR` | Fatal error response |
| `0xFF` | `NO_RESPONSE` | Bus floating / Target did not respond |

Every accepted response appends the 16-bit **Target Status Register** (LSB
first):

| Bit(s) | Name | Description |
| :---: | :--- | :--- |
| `0` | `PC_FREE` | Peripheral Channel Posted/Completion RX queue free |
| `1` | `NP_FREE` | Peripheral Channel Non-Posted RX queue free |
| `2` | `VWIRE_FREE` | Target Virtual Wire RX free (always `1`) |
| `3` | `OOB_FREE` | OOB Channel Posted RX queue free |
| `4` | `PC_AVAIL` | Target has a Peripheral Channel packet queued |
| `5` | `NP_AVAIL` | Target has a Non-Posted request queued |
| `6` | **`VWIRE_AVAIL`** | **Target has Virtual Wire group(s) queued (`GET_VWIRE` needed)** |
| `7` | `OOB_AVAIL` | Target has an OOB message queued |
| `8` | `FLASH_C_FREE` | Flash Access Channel Completion RX queue free |
| `9` | `FLASH_NP_FREE` | Flash Access Channel Non-Posted RX queue free |
| `12` | `FLASH_C_AVAIL` | Target has a Flash Access Completion queued |
| `13` | `FLASH_NP_AVAIL` | Target has a Flash Access Non-Posted request queued |

### 3.4 `ALERT#` Pin Servicing (`PG3`)

When the EC Target queues a Virtual Wire:

1. The Target sets `Status[6]` (`VWIRE_AVAIL`) and pulls `eSPI_ALERT0_N` (`PG3`)
   low.
2. `espi_alert_isr()` increments the atomic `alert_count` and submits
   `alert_work` to the system workqueue when `reset_deasserted` is set.
3. `espi_service_pending_vwires_locked()` issues `GET_STATUS` (`0x25`) if
   needed, and loops issuing `GET_VWIRE` (`0x05`) while `VWIRE_AVAIL` remains
   set, updating the cached Target-to-Controller Virtual Wire state and pulse
   counters.

---

## 4. Link Initialization & Virtual Wire Channel

### 4.1 Link Initialization Sequence (`espi_emul_init_link()`)

```mermaid
flowchart TD
    A["1. espi_emul_reset()\nClear state, Single I/O mode\nPulse ESPI_RST_N low 1 ms, high 1 ms"] --> B["2. GET_CONFIGURATION(0x0004)\nRead Device ID"]
    B --> C["3. GET_CONFIGURATION(0x0008)\nRead General Capabilities"]
    C --> D["4. SET_CONFIGURATION(0x0008)\nCRC_EN=1, ALERT_MODE=PIN\nOD_ALERT_SEL=1 (if supported)\nSingle I/O, 20 MHz"]
    D --> E["5. Enable Ch0 (0x0010)\nCH0_EN=1, BUS_CTRL_EN=1"]
    E --> F["6. Enable Ch1 VW (0x0020)\nOP_MAX_VW = min(MAX_VW_SUPP, 15)\nCH1_EN=1"]
    F --> G["7. Poll GET_CONFIGURATION(0x0020)\nWait up to 50 ms for CH1_READY (bit 1)"]
    G --> H["8. Drain Initial Virtual Wires\nPoll up to 40 ms for Index 0x05\nTARGET_BOOT_LOAD_DONE (0x11)"]
```

Per eSPI Spec §4.4.4, 12-bit configuration register addresses in
`GET_CONFIGURATION` (`0x21`) and `SET_CONFIGURATION` (`0x22`) are transmitted
**MSB first**, while 32-bit register values are transmitted **LSB first**:

- **`0x0004` (Device ID)**: Version ID in bits `[7:0]`.
- **`0x0008` (General Capabilities & Config)**: `CRC_EN` (bit 31), `ALERT_MODE`
  (bit 28), `IO_MODE_SEL` (bits 27:26), `OD_ALERT_SEL` (bit 23, gated on
  `OD_ALERT_SUPP` bit 19), `OP_FREQ_SEL` (bits 22:20).
- **`0x0010` (Channel 0 — Peripheral)**: `CH0_EN` (bit 0), `CH0_READY` (bit 1),
  `CH0_BUS_CTRL_EN` (bit 2).
- **`0x0020` (Channel 1 — Virtual Wire)**: `CH1_EN` (bit 0), `CH1_READY`
  (bit 1), `MAX_VW_SUPP` (bits 13:8), `OP_MAX_VW` (bits 21:16).

### 4.2 Virtual Wire Packet Format & State Caching

Each Virtual Wire group `(Index, Data)` encodes 4 wire levels in bits `[3:0]`
and their corresponding valid bits in bits `[7:4]`:

```text
Data Byte = (Valid[3:0] << 4) | WireState[3:0]
ESPI_VW_WIRE_BYTE(bit_pos, level) = BIT(bit_pos + 4) | ((level ? 1 : 0) << bit_pos)
```

- **`PUT_VWIRE` (`0x04`)**: Sends 1 group (`Count = 0`). Before transmitting,
  `espi_emul_put_vwire()` merges the updated wire into the cached TX group byte
  so sibling wires in the same index retain their levels, then waits `100 us`
  and drains any immediate Target ACK Virtual Wires.
- **`GET_VWIRE` (`0x05`)**: Reads the dynamic `Count` (`N - 1`) byte followed by
  `N` `(Index, Data)` pairs, merges each group into the cached RX state, and
  increments `sci_pulse_count`, `smi_pulse_count`, or `wake_pulse_count` on
  active-low (`0`) observations.

> [!NOTE] On Realtek RTS5912, the hardware omits valid bits `[7:4]` on Index
> `0x04` (`OOB_RST_ACK`, `WAKE#`, `PME#`) while maintaining the full 4-bit wire
> state in bits `[3:0]`. `espi_record_rx_vwire()` treats all 4 bits of Index
> `0x04` as valid (`vw_data |= 0xF0U`) to handle this cleanly across all targets.

### 4.3 Supported Virtual Wire Index Map

#### Controller-to-Target (`PUT_VWIRE`: Dagwood -> EC)

| VW Index | Bit 0 (`Valid = BIT(4)`) | Bit 1 (`Valid = BIT(5)`) | Bit 2 (`Valid = BIT(6)`) | Bit 3 (`Valid = BIT(7)`) | Reset Event |
| :---: | :--- | :--- | :--- | :--- | :--- |
| **`0x02`** | `SLP_S3#` (`slp_s3`) | `SLP_S4#` (`slp_s4`) | `SLP_S5#` (`slp_s5`) | Reserved | `ESPI_RESET#` |
| **`0x03`** | `SUS_STAT#` (`sus_stat`) | `PLTRST#` (`pltrst`) | `OOB_RST_WARN` (`oob_rst_warn`) | Reserved | `ESPI_RESET#` |
| **`0x07`** | `HOST_RST_WARN` (`host_rst_warn`) | `SMIOUT#` (`smiout`) | `NMIOUT#` (`nmiout`) | Reserved | `PLTRST#` |
| **`0x41`** | `SUS_WARN#` (`sus_warn`) | `SUS_PWRDN_ACK` (`sus_pwrdn_ack`) | Reserved | `SLP_A#` (`slp_a`) | `ESPI_RESET#` |
| **`0x42`** | `SLP_LAN#` (`slp_lan`) | `SLP_WLAN#` (`slp_wlan`) | Reserved | Reserved | `ESPI_RESET#` |
| **`0x47`** | `HOST_C10` (`host_c10`) | Reserved | Reserved | Reserved | `PLTRST#` |

#### Target-to-Controller (`GET_VWIRE`: EC -> Dagwood)

| VW Index | Bit 0 (`Valid = BIT(4)`) | Bit 1 (`Valid = BIT(5)`) | Bit 2 (`Valid = BIT(6)`) | Bit 3 (`Valid = BIT(7)`) | Reset Event |
| :---: | :--- | :--- | :--- | :--- | :--- |
| **`0x04`** | `OOB_RST_ACK` | Reserved | `WAKE#` | `PME#` | `ESPI_RESET#` |
| **`0x05`** | `TARGET_BOOT_LOAD_DONE` | `ERROR_FATAL` | `ERROR_NONFATAL` | `TARGET_BOOT_LOAD_STATUS` | `ESPI_RESET#` |
| **`0x06`** | `SCI#` | `SMI#` | `RCIN#` | `HOST_RST_ACK` | `PLTRST#` |
| **`0x40`** | `SUS_ACK#` | `DNX_ACK` | Reserved | Reserved | `ESPI_RESET#` |

Active-low signals (`#` suffix) are transmitted in pin polarity (`0` = asserted,
`1` = deasserted); active-high signals (`OOB_RST_WARN`, `HOST_RST_WARN`,
`HOST_C10`) use `1` = asserted, `0` = deasserted.

### 4.4 Verified EC Virtual Wire Handshakes

1. **Boot Load Done**: After Ch1 enable, the EC transmits Index `0x05` with
   `TARGET_BOOT_LOAD_STATUS = 1` and `TARGET_BOOT_LOAD_DONE = 1`.
2. **`SUS_WARN#` -> `SUS_ACK#`**: Driving `SUS_WARN#` (`0x41` bit 0) low/high
   causes the EC to echo `SUS_ACK#` (`0x40` bit 0) low/high.
3. **`OOB_RST_WARN` -> `OOB_RST_ACK`**: Driving `OOB_RST_WARN` (`0x03` bit 2)
   high/low causes the EC to echo `OOB_RST_ACK` (`0x04` bit 0) high/low.
4. **`HOST_RST_WARN` -> `HOST_RST_ACK`**: With `PLTRST# = 1`, driving
   `HOST_RST_WARN` (`0x07` bit 0) high/low causes the EC to echo `HOST_RST_ACK`
   (`0x06` bit 3) high/low.
5. **Target-to-Controller Events & Pulses**: `WAKE#`, `PME#`, and active-low
   `SCI#` / `SMI#` pulses are captured via `ALERT#` + `GET_VWIRE` and tracked in
   the status snapshot and pulse counters.

---

## 5. Peripheral Channel Short I/O Helpers

`espi_emul_iord_short()` and `espi_emul_iowr_short()` implement 1-, 2-, and
4-byte Short I/O cycles on Channel 0 (16-bit I/O address transmitted MSB first):

| Length | Read Opcode (`PUT_IORD_SHORT`) | Write Opcode (`PUT_IOWR_SHORT`) |
| :---: | :---: | :---: |
| 1 byte | `0x40` | `0x44` |
| 2 bytes | `0x41` | `0x45` |
| 4 bytes | `0x43` | `0x47` |

---

## 6. Interfaces & Verification

### 6.1 Dagwood Zephyr Shell (`espi ...`)

Implemented in [`espi_shell.c`](firmware/src/emul_ap_host/espi/espi_shell.c):

- `espi reset` — Pulse `ESPI_RST_N` and reset emulator state.
- `espi init` — Run full link initialization and enable the VW channel.
- `espi status` — Issue `GET_STATUS` and print link state, registers, VW caches,
  and pulse counters.
- `espi cfg get <addr>` / `espi cfg set <addr> <val>` — Read/write 32-bit target
  configuration registers.
- `espi vw set <name|idx> <level|data>` — Drive a named Controller->Target VW
  (e.g., `espi vw set pltrst 1`) or raw `(index, data)` byte.
- `espi vw get` — Service pending `GET_VWIRE` packets and print decoded RX VWs.
- `espi iord <addr> [1|2|4]` / `espi iowr <addr> <val> [1|2|4]` — Issue Short
  I/O read/write cycles.

### 6.2 USB Control Requests & Python Helpers

Defined in [`usb_request.h`](firmware/src/usb_request.h) and wrapped in
[`dagwood_utils.py`](dagwood_utils.py):

| Request ID | Constant | Direction | Python Helper |
| :---: | :--- | :---: | :--- |
| `20` | `USB_REQ_ESPI_RESET` | Host -> Dev | `dw_espi_reset(dev)` |
| `21` | `USB_REQ_ESPI_INIT` | Host -> Dev | `dw_espi_init(dev)` |
| `22` | `USB_REQ_ESPI_GET_STATUS` | Dev -> Host | `dw_espi_get_status(dev)` |
| `23` | `USB_REQ_ESPI_VW_SET` | Host -> Dev | `dw_espi_vw_set_raw(dev, idx, data)` / `dw_espi_vw_set(dev, name, level)` |
| `24` | `USB_REQ_ESPI_VW_GET` | Dev -> Host | `dw_espi_vw_get(dev)` |
| `25` | `USB_REQ_ESPI_CFG_GET` | Host -> Dev, Dev -> Host | `dw_espi_cfg_get(dev, reg_addr)` |
| `26` | `USB_REQ_ESPI_CFG_SET` | Host -> Dev | `dw_espi_cfg_set(dev, reg_addr, val)` |

### 6.3 Running the On-Device Test Suite

End-to-end verification is implemented in `src/platform/ec/zephyr/test/ec-aic/espi`:

```bash
# Build & flash Dagwood firmware (DFU on host)
./build_from_chroot.py
./build_from_chroot.py --flash-only --flasher dfu --board-id <BOARD_ID>

# Run the Twister/pytest eSPI test suite against a connected AIC
cd ../ec
./dagwood --board-id <BOARD_ID> -p realtek/rts5912 -T zephyr/test/ec-aic/espi -s aic.espi
```
