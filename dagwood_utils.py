#!/usr/bin/env python3
# Copyright 2025 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import argparse
import os
from pathlib import Path
import shutil
import struct
import time

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection
import serial.tools.list_ports
import usb


DAGWOOD_BOARD_ID_ENV = "DAGWOOD_BOARD_ID"
DAGWOOD_USB_VID = 0x18D1
DAGWOOD_USB_PID = 0x5214
DFU_USB_VID = 0x0483
DFU_USB_PID = 0xDF11
DFU_USB_ID = f"{DFU_USB_VID:04x}:{DFU_USB_PID:04x}"
DAGWOOD_PORT_INFO = "Dagwood - Dagwood shell"
DAGWOOD_EC_PORT_INFO = "Dagwood - EC shell"
DAGWOOD_EC_ALT_PORT_INFO = "Dagwood - EC UART programming"


class DeviceNotFoundError(ValueError):
    """Raised when no matching Dagwood USB device is connected."""


class MultipleBoardsError(ValueError):
    """Raised when multiple Dagwood boards are connected without a board_id."""


def resolve_board_id(board_id=None):
    """Return explicit board_id or DAGWOOD_BOARD_ID environment default."""
    return board_id or os.environ.get(DAGWOOD_BOARD_ID_ENV) or None


def get_usb_serial(dev):
    """Return a Dagwood USB device's serial number, failing if unreadable."""
    try:
        serial = dev.serial_number
    except (ValueError, usb.core.USBError) as e:
        raise ValueError(
            f"Failed to read USB serial number from Dagwood device ({e})"
        ) from e
    if not serial:
        raise ValueError(
            "Connected Dagwood USB device reported an empty serial number"
        )
    return serial


def get_usb_port_path(dev):
    """Return topological USB path (e.g. '3-2.4.1') for dfu-util -p."""
    bus = getattr(dev, "bus", None)
    if bus is None:
        return None
    port_numbers = getattr(dev, "port_numbers", None)
    if port_numbers:
        ports = ".".join(str(p) for p in port_numbers)
        return f"{bus}-{ports}"
    port_number = getattr(dev, "port_number", None)
    if port_number:
        return f"{bus}-{port_number}"
    return None


def print_board_id(dev):
    version = dw_version(dev)
    print(f"Board id: {get_usb_serial(dev)} version: {version}")


def find_usb_devices(board_id=None, port_path=None, dfu=False):
    """Return connected Dagwood (or STM32 DFU) USB devices."""
    device_spec = {
        "find_all": True,
        "idVendor": DFU_USB_VID if dfu else DAGWOOD_USB_VID,
        "idProduct": DFU_USB_PID if dfu else DAGWOOD_USB_PID,
    }
    if board_id:
        device_spec["serial_number"] = board_id
    if port_path is not None:
        device_spec["custom_match"] = (
            lambda dev: get_usb_port_path(dev) == port_path
        )

    try:
        return list(usb.core.find(**device_spec))
    except usb.core.USBError as e:
        raise ValueError(f"USB enumeration failed ({e})") from e


def wait_for_usb_device(
    board_id=None, port_path=None, dfu=False, timeout_s=5.0
):
    """Poll until a matching Dagwood or STM32 DFU USB device enumerates."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            if find_usb_devices(
                board_id=board_id, port_path=port_path, dfu=dfu
            ):
                return True
        except ValueError:
            pass
        time.sleep(0.1)
    return False


def find_usb_device(board_id=None):
    """Find the target Dagwood USB device.

    Uses explicit board_id or DAGWOOD_BOARD_ID when set. When unset, selects
    the sole connected Dagwood board or raises MultipleBoardsError if multiple
    boards are connected.
    """
    target_id = resolve_board_id(board_id)
    devs = find_usb_devices(board_id=target_id)
    if not devs:
        if target_id:
            raise DeviceNotFoundError(
                f"Device not found (board_id={target_id})"
            )
        raise DeviceNotFoundError("Device not found")

    if target_id is None and len(devs) > 1:
        serials = []
        for dev in devs:
            try:
                serials.append(dev.serial_number or "<empty>")
            except (ValueError, usb.core.USBError):
                serials.append("<unreadable>")
        joined = ", ".join(serials)
        raise MultipleBoardsError(
            f"Multiple Dagwood boards connected ({joined}); "
            f"specify --board-id or set {DAGWOOD_BOARD_ID_ENV}"
        )

    print_board_id(devs[0])

    return devs[0]


def list_usb_devices():
    for dev in find_usb_devices():
        print_board_id(dev)


def find_programming_port(dev):
    for port in serial.tools.list_ports.comports():
        if (
            port.serial_number == dev.serial_number
            and port.usb_description() == DAGWOOD_EC_ALT_PORT_INFO
        ):
            return port.device

    raise ValueError(f"No port found for device serial={dev.serial_number}")


def find_ec_port(dev):
    for port in serial.tools.list_ports.comports():
        if (
            port.serial_number == dev.serial_number
            and port.usb_description() == DAGWOOD_EC_PORT_INFO
        ):
            return port.device

    raise ValueError(f"No port found for device serial={dev.serial_number}")


def verify_file(*filepaths):
    """Check if any of the specified files exists, returns the first match."""
    for filepath in filepaths:
        if os.path.isfile(filepath):
            return filepath
    raise ValueError(f"No such file {filepaths}")


def verify_executable(*filepaths):
    """Check if any of the specified commands exists, returns the first match."""
    for filepath in filepaths:
        if shutil.which(filepath):
            return filepath

        if os.path.isfile(filepath) and os.access(filepath, os.X_OK):
            return Path(filepath).resolve()

    raise ValueError(f"No such executable {filepaths}")


def elf_offsets(elf_file):
    """Find the ROM start and entry point for the specified elf_file"""
    with open(elf_file, "rb") as file:
        elf = ELFFile(file)
        entry = hex(elf.header["e_entry"])
        for section in elf.iter_sections():
            if isinstance(section, SymbolTableSection):
                symbols = {
                    s.name: s.entry.st_value for s in section.iter_symbols()
                }
                break

    rom_start = symbols.get("__rom_start_address")
    if rom_start is None:
        raise LookupError("__rom_start_address symbol not found")

    return entry, hex(rom_start)


def parse_arguments(argv):
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "-b",
        "--board",
        type=str,
        required=False,
        help="zmake board name, this is typically a zmake project, the script "
        "is going to look for a build/zephyr/<board-dir> path in the current "
        "directory.",
    )
    parser.add_argument(
        "-d",
        "--build-dir",
        type=Path,
        required=False,
        help="Build directory path, this points to the output directory of a "
        "Zephyr build, can be used to flash an application that has not been "
        "build with zmake, or to only flash a ro image by pointing at the "
        "build-ro directory from a zmake build.",
    )
    parser.add_argument(
        "--ro",
        action="store_true",
        help="Flash a zephyr_ro.bin image if available. This is much faster "
        "than flashing the whole ro/rw ec.bin file, can be useful for "
        "debugging.",
    )
    parser.add_argument(
        "--board-id",
        type=str,
        default=os.environ.get(DAGWOOD_BOARD_ID_ENV),
        required=False,
        help=(
            "Dagwood board serial number "
            f"(defaults to ${DAGWOOD_BOARD_ID_ENV} if set)"
        ),
    )
    parser.add_argument(
        "-r",
        "--run",
        action="store_true",
        help="Load and run the image from SRAM instead of flash, ignored if not supported",
    )
    parser.add_argument(
        "--reboot",
        action="store_true",
        help="Reboot the dagwood board",
    )
    parser.add_argument(
        "--dfu",
        action="store_true",
        help="Reboot the dagwood board into STM32 DFU bootloader mode",
    )
    parser.add_argument(
        "-i",
        "--identify",
        action="store_true",
        help="Put the Dagwood board in identify mode",
    )
    parser.add_argument(
        "--no-preserve",
        action="store_true",
        help="Avoid preserving the sections of firmware image with preserve property",
    )
    parser.add_argument(
        "-l",
        "--list",
        action="store_true",
        help="List connected Dagwood boards",
    )

    args = parser.parse_args(argv)

    return args


# bRequest values:
# bit 7 = 0: host to device
# bit 6..5 = vendor
# bit 4..0 = device
TO_DEV_REQ_TYPE = 0x40
# bit 7 = 0: device to host
# bit 6..5 = vendor
# bit 4..0 = device
TO_HOST_REQ_TYPE = 0xC0

# Must match the definitions in firmware/src/usb_request.h
USB_REQ_EC_RESET = 0
USB_REQ_POWER = 1
USB_REQ_NPCX_BOOT = 2
USB_REQ_EC_UART_SELECT = 3
USB_REQ_REBOOT = 4
USB_REQ_FAN_GET_PWM = 5
USB_REQ_FAN_SET_TACH = 6
USB_REQ_IDENTIFY = 7
USB_REQ_VERSION = 8
USB_REQ_I2C_MUX_A = 9
USB_REQ_I2C_MUX_B = 10
USB_REQ_AP_GET_STATUS = 11
USB_REQ_AP_SET_MODE = 12
USB_REQ_AP_PWRBTN = 13
USB_REQ_AP_SET_ACOK = 14
USB_REQ_AP_SET_SIGNAL = 15
USB_REQ_DFU = 16
USB_REQ_AP_GET_TIMINGS = 17
USB_REQ_KBD_SET_KSI = 18
USB_REQ_KBD_GET_STATE = 19

# AP signals bitmask
AP_SIG_EN_S5 = 1 << 0
AP_SIG_RSMRST = 1 << 1
AP_SIG_SOC_PWRBTN = 1 << 2
AP_SIG_SYS_PWROK = 1 << 3
AP_SIG_RSMRST_PWRGD = 1 << 4
AP_SIG_ALL_SYS_PWRGD = 1 << 5
AP_SIG_SLP_S5 = 1 << 6
AP_SIG_SLP_S4 = 1 << 7
AP_SIG_SLP_S3 = 1 << 8
AP_SIG_SLP_S0 = 1 << 9
AP_SIG_EC_PWRBTN = 1 << 10
AP_SIG_ACOK = 1 << 11
AP_SIG_PCH_PWROK = 1 << 12

# AP output signal IDs (enum ap_output_signal)
AP_OUT_RSMRST_PWRGD = 0
AP_OUT_ALL_SYS_PWRGD = 1
AP_OUT_SLP_S5 = 2
AP_OUT_SLP_S4 = 3
AP_OUT_SLP_S3 = 4
AP_OUT_SLP_S0 = 5


def dw_req_power(dev, enable):
    """Control the EC board power"""
    if enable:
        value = 1
    else:
        value = 0

    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, value, USB_REQ_POWER, 0)


def dw_ec_reset(dev):
    """Resets the EC board"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, 0, USB_REQ_EC_RESET, 0)


def dw_req_npcx_boot(dev):
    """Put an NPCX EC board in boot mode"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, 0, USB_REQ_NPCX_BOOT, 0)


def dw_ec_uart_select_alt(dev, enable):
    if enable:
        value = 1
    else:
        value = 0

    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, value, USB_REQ_EC_UART_SELECT, 0)


def dw_reboot(dev):
    """Reboot the Dagwood board"""
    try:
        dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, 0, USB_REQ_REBOOT, 0)
    except usb.USBError as e:
        # This is expected, ignore
        pass


def dw_dfu(dev):
    """Reboot the Dagwood board into STM32 DFU bootloader mode"""
    try:
        dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, 0, USB_REQ_DFU, 0)
    except usb.USBError:
        # This is expected, ignore
        pass


def dw_fan_get_pwm(dev):
    """Get the fan PWM frequency and duty cycle"""
    buf = dev.ctrl_transfer(TO_HOST_REQ_TYPE, 0, 0, USB_REQ_FAN_GET_PWM, 8)
    freq, dc = struct.unpack("<II", buf)
    return freq, dc


def dw_fan_set_tach(dev, rpm):
    """Set the fan tachometer RPM"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, rpm, USB_REQ_FAN_SET_TACH, 0)


def dw_identify(dev):
    """Put the Dagwood board in identify mode"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, 0, USB_REQ_IDENTIFY, 0)


def dw_version(dev):
    """Get the Dagwood firmware version"""
    try:
        buf = dev.ctrl_transfer(TO_HOST_REQ_TYPE, 0, 0, USB_REQ_VERSION, 64)
        return bytes(buf).decode("utf-8")
    except usb.core.USBError:
        return "unknown"


def dw_i2c_mux_a(dev, port):
    """Set I2C multiplexer A port"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, port, USB_REQ_I2C_MUX_A, 0)


def dw_i2c_mux_b(dev, port):
    """Set I2C multiplexer B port"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, port, USB_REQ_I2C_MUX_B, 0)


dw_i2c_mux_a_set = dw_i2c_mux_a
dw_i2c_mux_b_set = dw_i2c_mux_b


def dw_ap_get_status(dev):
    """Get AP status: returns (state, mode, signals)"""
    buf = dev.ctrl_transfer(TO_HOST_REQ_TYPE, 0, 0, USB_REQ_AP_GET_STATUS, 4)
    state, mode, signals = struct.unpack("<BBH", buf)
    return state, mode, signals


def dw_ap_set_mode(dev, mode):
    """Set AP mode: 0 for AUTO, 1 for MANUAL"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, mode, USB_REQ_AP_SET_MODE, 0)


def dw_ap_pwrbtn(dev, duration_ms=200):
    """Press the EC power button for duration_ms"""
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, duration_ms, USB_REQ_AP_PWRBTN, 0)


def dw_ap_set_acok(dev, enable):
    """Set ACOK signal (True for 1, False for 0)"""
    val = 1 if enable else 0
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, val, USB_REQ_AP_SET_ACOK, 0)


def dw_ap_set_signal(dev, signal_id, val):
    """Set individual output signal in manual mode.

    signal_id:
      AP_OUT_RSMRST_PWRGD (0): RSMRST_PWRGD_L
      AP_OUT_ALL_SYS_PWRGD (1): ALL_SYS_PWRGD
      AP_OUT_SLP_S5 (2): SLP_S5_L
      AP_OUT_SLP_S4 (3): SLP_S4_L
      AP_OUT_SLP_S3 (4): SLP_S3_L
      AP_OUT_SLP_S0 (5): SLP_S0_L
    """
    arg = ((signal_id & 0xFF) << 8) | (val & 0xFF)
    dev.ctrl_transfer(TO_DEV_REQ_TYPE, 0, arg, USB_REQ_AP_SET_SIGNAL, 0)


def dw_ap_get_timings(dev):
    """Get AP power sequencing timings in microseconds/nanoseconds."""
    buf = dev.ctrl_transfer(TO_HOST_REQ_TYPE, 0, 0, USB_REQ_AP_GET_TIMINGS, 32)
    (
        rsmrst_pwrgd_to_rsmrst_deassert_us,
        slp_s3_to_plt_pwrok_us,
        all_sys_pwrgd_to_plt_pwrok_us,
        all_sys_pwrgd_to_sys_pwrok_us,
        plt_pwrok_to_sys_pwrok_us,
        slp_s3_assert_to_plt_pwrok_deassert_us,
        rsmrst_assert_to_en_s5_deassert_ns,
        pwrbtn_pulse_width_us,
    ) = struct.unpack("<IIIIIIII", buf)
    return {
        "rsmrst_pwrgd_to_rsmrst_deassert_us": (
            rsmrst_pwrgd_to_rsmrst_deassert_us
        ),
        "slp_s3_to_plt_pwrok_us": slp_s3_to_plt_pwrok_us,
        "all_sys_pwrgd_to_plt_pwrok_us": all_sys_pwrgd_to_plt_pwrok_us,
        "all_sys_pwrgd_to_sys_pwrok_us": all_sys_pwrgd_to_sys_pwrok_us,
        "plt_pwrok_to_sys_pwrok_us": plt_pwrok_to_sys_pwrok_us,
        "slp_s3_assert_to_plt_pwrok_deassert_us": (
            slp_s3_assert_to_plt_pwrok_deassert_us
        ),
        "rsmrst_assert_to_en_s5_deassert_ns": (
            rsmrst_assert_to_en_s5_deassert_ns
        ),
        "pwrbtn_pulse_width_us": pwrbtn_pulse_width_us,
    }


def dw_kbd_set_ksi(dev, drive_low_mask):
    """Set keyboard KSI drive-low bitmask (bit i == 1 pulls KSIi low)."""
    dev.ctrl_transfer(
        TO_DEV_REQ_TYPE, 0, drive_low_mask & 0xFF, USB_REQ_KBD_SET_KSI, 0
    )


def dw_kbd_get_state(dev):
    """Read keyboard matrix pin levels from Dagwood: returns (kso_mask, ksi_mask)."""
    buf = dev.ctrl_transfer(TO_HOST_REQ_TYPE, 0, 0, USB_REQ_KBD_GET_STATE, 8)
    kso_mask, ksi_mask = struct.unpack("<IB3x", buf)
    return kso_mask, ksi_mask
