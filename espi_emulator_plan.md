# Dagwood eSPI Controller Emulator: Implementation Plan & Design Decisions

This document captures the technical design decisions, hardware constraints,
and phased implementation plan for the Dagwood eSPI Controller Emulator. For
the higher-level theory of operation of what is currently implemented, see
[`espi_emulator.md`](espi_emulator.md).

---

# Part 1: Technical Background & Design Decisions

## 1. Physical Layer (PHY) Analysis on STM32H743

### 1.1 Why Standard STM32 `SPI1`–`SPI6` Cannot Be Used

A natural first question is whether STM32's standard `SPI5` peripheral can drive
the eSPI pins in Single I/O mode:

- On STM32H743, `PF6`, `PF7`, `PF8`, `PF9` map to `SPI5_NSS`, `SPI5_SCK`,
  `SPI5_MISO`, `SPI5_MOSI` (AF5).
- **However**, `SPI5_SCK` is on **`PF7`** (wired to `ESPI_IO[2]`, MECC Pin 177),
  whereas `ESPI_CLK` (MECC Pin 199) is wired to **`PF10`**.
- **`PF10` has no `SPIx_SCK` alternate function** on the STM32H743 (`PF10` only
  supports `QUADSPI_CLK` on AF9, `TIM16_BKIN` on AF1, `SAI1_D3` on AF6, and
  `LTDC_DE` on AF14).
- Instead, the Dagwood board intentionally wired the eSPI bus to the
  **STM32H743 `QUADSPI` (Bank 1) controller** (`PF6`–`PF10`, `PG6`).

### 1.2 Evaluating STM32H743 `QUADSPI` vs. Fast GPIO Bit-Banging

The STM32H743 `QUADSPI` peripheral (`0x52005000`) is a half-duplex serial flash
controller with five sequential hardware phases configured via `QUADSPI_CCR`:

```text
Instruction (0-1 B) -> Address (0-4 B) -> Alternate Bytes (0-4 B)
  -> Turn-Around Cycles (DCYC = 0-31 clocks) -> Data (TX or RX)
```

Every eSPI transaction is half-duplex and maps directly to this structure:

```text
Command Phase (Controller -> Target):
  Opcode (1 B) + Header / TxData (0-7 B) + CRC8 (1 B)
    -> Turn-Around Phase:
         TAR (2 clocks, DCYC = 2)
    -> Response Phase (Target -> Controller):
         [WAIT_STATE...] + Response (1 B) + RxData (0-N B) + Status (2 B) + CRC8 (1 B)
```

- **Single I/O Mode (`1-line`)**: Shifts Command Phase out on `BK1_IO0` (`PF8` =
  `ESPI_IO[0]`), clocks 2 turn-around cycles (`DCYC = 2`), and shifts Response
  Phase in on `BK1_IO1` (`PF9` = `ESPI_IO[1]`).
- **Dual (`2-line`) and Quad (`4-line`) Modes**: Shifts Command Phase out on
  `IO[1:0]` / `IO[3:0]`, clocks 2 turn-around cycles with `IO[3:0]` hi-Z, and
  shifts Response Phase in on `IO[1:0]` / `IO[3:0]`.

#### Command Phase Length Analysis

In a single `QUADSPI` Indirect Read transfer, up to `1 B (Instruction) + 4 B
(Address) + 4 B (Alternate Bytes) = 9 Bytes` can be transmitted before `DCYC`.
Every Phase 1 eSPI command and every Short I/O Peripheral command fits within
<= 9 TX bytes:

| eSPI Command | Opcode | Command Phase Breakdown | Total TX Bytes |
| :--- | :---: | :--- | :---: |
| `GET_STATUS` | `0x25` | Opcode (1B) + CRC (1B) | **2 B** |
| `GET_VWIRE` | `0x05` | Opcode (1B) + CRC (1B) | **2 B** |
| `RESET` (In-Band) | `0xFF` | `0xFF` (1B) + `0xFF` (1B) | **2 B** |
| `GET_CONFIGURATION` | `0x21` | Opcode (1B) + Addr (2B) + CRC (1B) | **4 B** |
| `PUT_IORD_SHORT` (1/2/4B) | `0x40`/`0x41`/`0x43` | Opcode (1B) + Addr (2B) + CRC (1B) | **4 B** |
| `PUT_VWIRE` (1 VW group) | `0x04` | Opcode (1B) + Count=0 (1B) + Idx (1B) + Data (1B) + CRC (1B) | **5 B** |
| `SET_CONFIGURATION` | `0x22` | Opcode (1B) + Addr (2B) + Data (4B) + CRC (1B) | **8 B** |
| `PUT_IOWR_SHORT` (1–4B) | `0x44`/`0x45`/`0x47` | Opcode (1B) + Addr (2B) + Data (1–4B) + CRC (1B) | **5–8 B** |

#### Why Manual GPIO `CS0#` Is Used Instead of Hardware `QUADSPI_BK1_NCS`

1. **`WAIT_STATE` (`0x0F`) Padding in Response Phase**:
   - Per eSPI Spec §4.5, a Target may insert `WAIT_STATE` (`0x0F`) bytes before
     `ACCEPT` (`0x08`).
   - Hardware `NCS` (`PG6` in AF10) deasserts as soon as `DLR` (`NbData`) bytes
     complete, and cannot keep `CS0#` asserted across separate TX (`Indirect
     Write`) and RX (`Indirect Read`) transfers.
   - Controlling `PG6` (`eSPI_CS0_N`) as a **manual Zephyr GPIO output** keeps
     `CS0#` continuously asserted across the Command Phase (`HAL_QSPI_Transmit`)
     and the Turn-Around + Response Phase (`HAL_QSPI_Receive` with `DCYC = 2`),
     allowing arbitrary-length Command Phases and dynamic `WAIT_STATE` /
     `GET_VWIRE` parsing.
2. **STM32H7 `QUADSPI` Indirect Read Quirk**:
   - STM32H7 `QUADSPI` Indirect Read requires at least one preceding phase
     (such as `DCYC > 0`) to trigger the data shifter. Passing `DCYC = 2` on the
     `HAL_QSPI_Receive` transfer satisfies both the hardware trigger requirement
     and the eSPI 2-clock `TAR` window in a single RX transfer.

### 1.3 Why Zephyr's `flash_stm32_qspi` / `mspi_stm32_qspi` Drivers Cannot Be Used

1. **`flash_stm32_qspi.c` (`st,stm32-qspi-nor`, `CONFIG_FLASH_STM32_QSPI`)**:
   - Exposes only the `<zephyr/drivers/flash.h>` NOR flash API and hardcodes
     SPI NOR opcodes.
2. **`mspi_stm32_qspi.c` (`st,stm32-qspi-controller`, `CONFIG_MSPI_STM32_QSPI`)**:
   - **Unconditional 1-byte `Instruction` phase on every packet**:
     `mspi_stm32_qspi_prepare_cmd()` always sets `InstructionMode` to
     1/2/4-line and ignores `xfer.cmd_length = 0`, so an `MSPI_RX` packet cannot
     clock `DCYC = 2` + Response Phase without first shifting out a spurious
     8-bit `Instruction` byte.
   - **Address length restricted to `0`, `3`, or `4` bytes (no
     `AlternateBytes`)**: `mspi_stm32_qspi_hal_address_size()` cannot frame
     2-byte (`GET_STATUS`, `GET_VWIRE`) or 8-byte (`SET_CONFIGURATION`, 4-byte
     `PUT_IOWR_SHORT`) eSPI command headers in a single combined transfer.

Therefore, `espi_emulator.c` directly owns `QUADSPI` via `HAL_QSPI_*` and
enforces `!FLASH_STM32_QSPI && !MSPI_STM32_QSPI` in Kconfig plus
`BUILD_ASSERT(!DT_NODE_HAS_STATUS_OKAY(ESPI_QSPI_NODE(n)))`.

---

## 2. Hardware Nuance on `ite-aic`: `ESPI_RST_N` (`GPG2` vs. `GPD2`)

On the ITE IT82002AW SoC, the hardware `LPCRST# / ESPI_RST#` function in
`GPIO_GCR` bits `[2:1]` (`espi_it8xxx2.c`) can only be muxed to **`GPD2`**
(`10b`) or **`GPB7`** (`01b`). On `ite-aic`
([`mecc_to_ite_mapping.md`](mecc_to_ite_mapping.md)), **`GPD2`** is routed to
MECC Pin 63 (`MECC_EC_RST_L`, driven by Dagwood `PE3`) / MECC Pin 116
(`PM_SLP_A_N`, driven by Dagwood `PD4`), whereas MECC Pin 111 (`ESPI_RST_N`,
driven by Dagwood `PF11`) is routed to **`GPG2`**.

> [!WARNING] Design considerations for `ite-aic` enablement:
> 1. **Keep `GPD2` deasserted (high)**: `PE3` (`MECC_EC_RST_L`) is already high
>    when the EC is out of reset. If `GPD2` is strapped to MECC Pin 116
>    (`PM_SLP_A_N`, Dagwood `PD4`), `PD4` must remain high (`1`) while eSPI is
>    active so the ITE hardware eSPI controller is not held in reset.
> 2. **Signaling `ESPI_BUS_RESET` on `ite-aic`**:
>    - **Option A (Software GPIO callback in `ite-aic` test overlay)**: Add a
>      GPIO callback on `GPG2` that invokes `espi_it8xxx2_espi_reset_isr()` when
>      `PF11` toggles MECC Pin 111.
>    - **Option B (Co-drive `PD4` on Dagwood)**: Drive `PD4` (`PM_SLP_A_N`)
>      alongside `PF11` (`ESPI_RST_N`) if `GPD2` is strapped to Pin 116.
>    - Supporting Option A in the `ite-aic` test overlay while keeping `PD4`
>      high by default works regardless of the `ite-aic` resistor strap.

---

## 3. Long-Term Architecture: EC Host Commands over Peripheral Channel

To support **ChromeOS EC Host Commands (Protocol v3)** over eSPI in a future
phase, the emulator can build on the already-implemented Peripheral Channel
Short I/O helpers (`espi_emul_iord_short()` / `espi_emul_iowr_short()`):

1. **Enable Peripheral Channel & Deassert `PLTRST#`**:
   - Set Channel 0 Enable (`0x0010` bit 0 = `1`) and send `PUT_VWIRE` with
     `PLTRST# = 1` (`Index 0x03`, `0x22`).
2. **Write Request Packet to Shared Memory (`0x0800`–`0x08FF`)**:
   - Write `struct ec_host_request` (8-byte header + request payload) to
     `EC_LPC_ADDR_HOST_ARGS` (`0x0800`) using 4-byte `PUT_IOWR_SHORT` (`0x47`)
     cycles.
3. **Trigger Host Command Execution (`0x0200`)**:
   - Write `EC_COMMAND_PROTOCOL_3` (`0xDA`) to `EC_LPC_ADDR_HOST_CMD` (`0x0200`)
     via 1-byte `PUT_IOWR_SHORT` (`0x44`).
   - On the EC, the PMC2 / Host Command IBF interrupt fires `handle_host_write()`
     in `zephyr/shim/src/espi.c` and dispatches `host_packet_receive()`.
4. **Poll Status & Read Response (`0x0200` & `0x0800`–`0x08FF`)**:
   - Poll `0x0200` via 1-byte `PUT_IORD_SHORT` (`0x40`) until
     `EC_LPC_STATUS_BUSY_MASK` (`0x01`) clears.
   - Read `struct ec_host_response` + response payload from `0x0800` via 4-byte
     `PUT_IORD_SHORT` (`0x43`) cycles.

---

# Part 2: Implementation Plan Phases

## Phase 1: Dagwood Firmware eSPI Controller Emulator (`src/platform/dagwood`) — Implemented

### 1.1 Documentation
- [`espi_emulator.md`](espi_emulator.md) — High-level Theory of Operation for
  the implemented emulator.
- [`espi_emulator_plan.md`](espi_emulator_plan.md) — Implementation plan phases
  and technical design decisions.
- [`README.md`](README.md) — Links to both documents.

### 1.2 Devicetree Binding, Board DT Node & Kconfig
- `firmware/dts/bindings/cros,espi-emulator.yaml` — Binding with `qspi` phandle
  (`&quadspi`), `pinctrl-0`/`pinctrl-names`, `cs-gpios` (`PG6`), `rst-gpios`
  (`PF11`), and `alert-gpios` (`PG3`).
- `firmware/boards/google/dagwood/dagwood.dts` — `espi_emulator: espi-emulator`
  node and `bias-pull-up` on `QUADSPI` `IO[3:0]`.
- `firmware/Kconfig` — `DT_HAS_CROS_ESPI_EMULATOR_ENABLED` depending on
  `!FLASH_STM32_QSPI && !MSPI_STM32_QSPI` and selecting `PINCTRL` and
  `USE_STM32_HAL_QSPI`.
- `firmware/CMakeLists.txt` & `firmware/prj.conf` — Enable `CONFIG_CRC=y` and
  add `src/emul_ap_host`.

### 1.3 Emulator Core, Virtual Wires, Short I/O & Shell
- `firmware/src/emul_ap_host/CMakeLists.txt`
- `firmware/src/emul_ap_host/espi/espi_emulator.h`
- `firmware/src/emul_ap_host/espi/espi_emulator.c`:
  - `QUADSPI` PHY (`HAL_QSPI_*`), 2-clock `TAR`, `WAIT_STATE` skipping, CRC-8.
  - `espi_emul_reset()` (1 ms `ESPI_RST_N` pulse), `espi_emul_init_link()`,
    `espi_emul_get_status()`, `espi_emul_get_config()`, `espi_emul_set_config()`.
  - `espi_emul_put_vwire()`, `espi_emul_get_vwire()`, `PG3` `ALERT#` ISR +
    `k_work` servicing, shared-index VW caching, and active-low pulse counters.
  - `espi_emul_iord_short()` and `espi_emul_iowr_short()` (1/2/4-byte).
- `firmware/src/emul_ap_host/espi/espi_shell.c`:
  - `espi reset|init|status|cfg get/set|vw set/get|iord|iowr`.

### 1.4 USB Control Requests & Python Host Interface
- `firmware/src/usb_request.h`:
  - `USB_REQ_ESPI_RESET` (`20`) through `USB_REQ_ESPI_CFG_SET` (`26`) and
    `struct usb_espi_status`.
- `dagwood_utils.py`:
  - `dw_espi_reset()`, `dw_espi_init()`, `dw_espi_get_status()`,
    `dw_espi_vw_get()`, `dw_espi_vw_set_raw()`, `dw_espi_vw_set()`,
    `dw_espi_cfg_get()`, `dw_espi_cfg_set()`.

---

## Phase 2: ChromeOS EC AIC eSPI Twister Test Suite (`src/platform/ec`) — Implemented for RTK & NPCX

### 2.1 Twister Test Target (`zephyr/test/ec-aic/espi/`)
- `testcase.yaml` — `aic.espi` with `harness: pytest`,
  `pytest_dut_scope: session`, `platform_allow: [npcx9/npcx9m7f, realtek/rts5912]`.
- `CMakeLists.txt`, `prj.conf`, and `src/main.c` — Enables `CONFIG_ESPI=y`,
  `CONFIG_ESPI_VWIRE_CHANNEL=y`, `CONFIG_ESPI_AUTOMATIC_WARNING_ACKNOWLEDGE=y`,
  `CONFIG_ESPI_AUTOMATIC_BOOT_DONE_ACKNOWLEDGE=y`, and registers `espi_test`
  shell commands (`status`, `get_vw`, `send_vw`, `pulse_vw`).
- Board overlays:
  - `boards/realtek_rts5912.overlay` — Verified on hardware (12/12 tests pass).
  - `boards/npcx9_npcx9m7f.overlay` — Added and build-verified.

### 2.2 Pytest Verification Suite (`pytest/test_espi.py`)
Uses the shared `zephyr/test/ec-aic/conftest.py` (`dagwood_dev` fixture) and
verifies:
1. `test_espi_reset_and_init` — `ESPI_RESET#`, link config handshake, and
   `TARGET_BOOT_LOAD_DONE` / `TARGET_BOOT_LOAD_STATUS`.
2. `test_espi_vw_controller_to_target` — Parametrized across `slp_s5`, `slp_s4`,
   `slp_s3`, `sus_stat`, `pltrst`, `slp_a`, `sus_pwrdn_ack`, `slp_lan`,
   `slp_wlan`.
3. `test_espi_vw_warning_handshakes` — `SUS_WARN#` -> `SUS_ACK#`,
   `OOB_RST_WARN` -> `OOB_RST_ACK`, and `HOST_RST_WARN` -> `HOST_RST_ACK`.
4. `test_espi_vw_target_to_controller` — `WAKE#`, `PME#`, and `SCI#` / `SMI#`
   pulses.

---

## Phase 3: Future Work

1. **`ite-aic` (`it8xxx2/it82002aw`) Support**:
   - Add `boards/it8xxx2_it82002aw.overlay` with `GPG2` `ESPI_RST_N` handling
     (see §2 above) and add `it8xxx2/it82002aw` to `platform_allow`.
2. **Dual / Quad I/O Mode Testing**:
   - Exercise `ESPI_IO_MODE_DUAL` and `ESPI_IO_MODE_QUAD` negotiation and
     throughput testing in `test_espi.py`.
3. **Peripheral Channel & EC Host Commands (Protocol v3)**:
   - Add USB control requests / Python helpers for `espi_emul_iord_short()` and
     `espi_emul_iowr_short()`, plus Host Command v3 helper and pytest coverage.
4. **AP Power Sequencing Integration**:
   - Optionally connect `x86_mtl_emulator` to drive `SLP_S5#`/`SLP_S4#`/
     `SLP_S3#`/`PLTRST#` over eSPI Virtual Wires in addition to discrete GPIOs.
