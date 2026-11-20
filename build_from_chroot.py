#!/usr/bin/env python3
# Copyright 2025 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Build and flash the Dagwood firmware from inside a ChromiumOS SDK chroot / Docker

This builds and optionally flashes a Dagwood firmware from a ChromiumOS SDK
chroot or Docker container, using zmake for setting up the toolchain,
configuring and starting the build.

Flashing is supported using openocd (default, single board via ST-Link) or
dfu-util (targets --board-id / $DAGWOOD_BOARD_ID or the sole connected board,
pinned by USB port path and serialized via a host DFU lock).
"""

import argparse
import contextlib
import errno
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import time

import dagwood_utils


SELF_PATH = Path(__file__).parent.resolve()
DFU_UTIL = "dfu-util"
# Leading NUL places the socket in Linux's abstract namespace: no filesystem
# path or permissions needed, and the kernel releases it on process exit.
DFU_LOCK_SOCKET = "\0dagwood-dfu.lock"
PROJECT_NAME = "dagwood"
OPENOCD_CFG = (
    SELF_PATH
    / "firmware"
    / "boards"
    / "google"
    / "dagwood"
    / "support"
    / "openocd-stlink.cfg"
)

args = None

# Valid log level strings, should match zmake -l option
log_levels = ["DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"]


def build_firmware(build_path, args):
    """Build the firmware using zmake."""
    checkout = args.checkout
    if not checkout and Path("/workspace").is_dir():
        checkout = Path("/workspace")

    zmake_cmd = ["zmake"]
    if checkout:
        zmake_cmd.extend(["--checkout", str(checkout)])
    zmake_cmd.extend(["--projects-dir", str(SELF_PATH)])
    zmake_cmd.extend(["--log-level", args.log_level.upper()])

    if args.integration:
        zmake_cmd.append("-D")

    zmake_cmd.extend(["build", "-B", str(build_path), PROJECT_NAME])

    if args.clobber:
        zmake_cmd.append("--clobber")

    env = os.environ.copy()
    env["ZMAKE_WORKSPACE_PREPARED"] = "1"

    subprocess.run(
        zmake_cmd,
        check=True,
        env=env,
    )


def flash_openocd(build_path):
    """Flash the firmware using OpenOCD."""
    if not shutil.which("openocd"):
        raise RuntimeError(
            "openocd not found in PATH. OpenOCD is required for flashing. "
            "Please run inside the EC Docker container or install openocd."
        )

    elf_path = (
        build_path
        / PROJECT_NAME
        / "build-singleimage"
        / "zephyr"
        / "zephyr.elf"
    )
    if not elf_path.is_file():
        raise FileNotFoundError(f"Could not find firmware binary: {elf_path}")

    openocd_cmd = [
        "openocd",
        "-f",
        str(OPENOCD_CFG),
        "-c",
        f"program {elf_path} verify reset exit",
    ]
    print(f"Flashing Dagwood via OpenOCD & ST-Link: {' '.join(openocd_cmd)}")
    subprocess.run(
        openocd_cmd,
        check=True,
        env=os.environ,
    )


@contextlib.contextmanager
def dfu_lock(timeout_s=120.0):
    """Acquire an exclusive host lock across DFU mode entry and programming."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    deadline = time.monotonic() + timeout_s
    waited = False
    try:
        while True:
            try:
                sock.bind(DFU_LOCK_SOCKET)
                break
            except OSError as e:
                if e.errno != errno.EADDRINUSE:
                    raise
                if time.monotonic() >= deadline:
                    raise RuntimeError(
                        f"Timed out after {timeout_s:.0f}s waiting for DFU "
                        "lock."
                    ) from e
                if not waited:
                    print("Waiting for active Dagwood DFU lock...")
                    waited = True
                time.sleep(0.2)
        yield
    finally:
        sock.close()


def enter_dfu_if_needed(board_id=None, timeout_s=5.0):
    """Ensure the target Dagwood board is in STM32 DFU mode.

    Returns:
        The target board's topological USB port path (e.g. '3-2.4'), or None if
        unavailable.
    """
    target_id = dagwood_utils.resolve_board_id(board_id)
    try:
        dfu_devs = dagwood_utils.find_usb_devices(dfu=True)
    except ValueError as e:
        raise RuntimeError(str(e)) from e

    try:
        usb_dev = dagwood_utils.find_usb_device(target_id)
    except dagwood_utils.DeviceNotFoundError as lookup_error:
        if not dfu_devs:
            raise RuntimeError(
                "Neither a running Dagwood device nor an STM32 DFU device "
                f"({dagwood_utils.DFU_USB_ID}) was found ({lookup_error})."
            ) from lookup_error
        if target_id is not None:
            raise RuntimeError(
                f"Dagwood device {target_id} was not found in application "
                f"mode, and pre-existing STM32 DFU device "
                f"({dagwood_utils.DFU_USB_ID}) cannot be verified by serial "
                "number."
            ) from lookup_error
        if len(dfu_devs) > 1:
            raise RuntimeError(
                f"Multiple STM32 DFU devices ({len(dfu_devs)}) connected; "
                "disconnect extra DFU devices before flashing."
            ) from lookup_error

        print(
            "Found device already in STM32 DFU mode "
            f"({dagwood_utils.DFU_USB_ID})."
        )
        return dagwood_utils.get_usb_port_path(dfu_devs[0])
    except ValueError as e:
        raise RuntimeError(str(e)) from e

    if target_id is None and dfu_devs:
        raise RuntimeError(
            "Both a running Dagwood board and an STM32 DFU device "
            f"({dagwood_utils.DFU_USB_ID}) are connected; specify --board-id "
            f"or set {dagwood_utils.DAGWOOD_BOARD_ID_ENV}."
        )

    try:
        resolved_id = dagwood_utils.get_usb_serial(usb_dev)
    except ValueError as e:
        raise RuntimeError(str(e)) from e

    port_path = dagwood_utils.get_usb_port_path(usb_dev)
    if port_path is None:
        if dfu_devs:
            raise RuntimeError(
                f"Dagwood ({resolved_id}) USB port path is unavailable; "
                f"cannot isolate DFU flash while another "
                f"{dagwood_utils.DFU_USB_ID} device is connected."
            )
        try:
            connected_boards = dagwood_utils.find_usb_devices()
        except ValueError as e:
            raise RuntimeError(str(e)) from e
        if len(connected_boards) > 1:
            raise RuntimeError(
                f"Dagwood ({resolved_id}) USB port path is unavailable; "
                f"cannot isolate DFU flash across {len(connected_boards)} "
                "connected Dagwood boards."
            )

    port_label = f" on USB path {port_path}" if port_path else ""
    print(
        f"Requesting Dagwood ({resolved_id}){port_label} to reboot into "
        "STM32 DFU mode..."
    )
    dagwood_utils.dw_dfu(usb_dev)

    if not dagwood_utils.wait_for_usb_device(
        port_path=port_path, dfu=True, timeout_s=timeout_s
    ):
        raise RuntimeError(
            f"Timed out waiting for Dagwood ({resolved_id}) to enter DFU mode "
            f"({dagwood_utils.DFU_USB_ID}){port_label}."
        )
    time.sleep(0.2)
    return port_path


def flash_dfu(build_path, board_id=None):
    """Flash the firmware using dfu-util."""
    if not shutil.which(DFU_UTIL):
        raise RuntimeError(
            f"{DFU_UTIL} not found in PATH. Please install {DFU_UTIL}."
        )

    bin_path = (
        build_path
        / PROJECT_NAME
        / "build-singleimage"
        / "zephyr"
        / "zephyr.bin"
    )
    if not bin_path.is_file():
        raise FileNotFoundError(f"Could not find firmware binary: {bin_path}")

    target_id = dagwood_utils.resolve_board_id(board_id)
    with dfu_lock():
        port_path = enter_dfu_if_needed(target_id)

        dfu_cmd = [
            DFU_UTIL,
            f"-d,{dagwood_utils.DFU_USB_ID}",
            "-s",
            "0x8000000:leave",
            "-a",
            "0",
            "-D",
            str(bin_path),
        ]
        if port_path:
            dfu_cmd.extend(["-p", port_path])
        proc = subprocess.run(
            dfu_cmd,
            check=False,
            env=os.environ,
        )
        # The STM32H7 ROM bootloader jumps to the application during the final
        # DFU_GETSTATUS poll on ":leave", which can cause dfu-util to exit with
        # 74 (EX_IOERR) even though manifestation succeeded.
        if proc.returncode not in (0, 74):
            raise subprocess.CalledProcessError(proc.returncode, dfu_cmd)

        if not dagwood_utils.wait_for_usb_device(
            board_id=target_id, port_path=port_path
        ):
            if proc.returncode != 0:
                raise subprocess.CalledProcessError(proc.returncode, dfu_cmd)
            print(
                "Warning: Timed out waiting for Dagwood USB device to "
                "re-enumerate."
            )


def get_built_version(build_path):
    """Read the target firmware version from the generated version.h header."""
    version_h = (
        build_path
        / PROJECT_NAME
        / "build-singleimage"
        / "zephyr"
        / "include"
        / "generated"
        / "dagwood"
        / "version.h"
    )
    if not version_h.is_file():
        return None

    content = version_h.read_text(encoding="utf-8")
    match = re.search(r'#define\s+DW_VERSION\s+"([^"]+)"', content)
    if match:
        return match.group(1)
    return None


def get_running_version(board_id=None):
    """Query the firmware version currently running on the Dagwood board."""
    try:
        usb_dev = dagwood_utils.find_usb_device(board_id)
        return dagwood_utils.dw_version(usb_dev)
    except dagwood_utils.MultipleBoardsError as e:
        raise RuntimeError(str(e)) from e
    except ValueError as e:
        print(
            f"Warning: Could not query running Dagwood firmware version ({e})."
        )
        return None


def should_flash(build_path, board_id=None, force=False):
    """Check running vs built firmware version and return True if flash should proceed."""
    built_version = get_built_version(build_path)
    running_version = get_running_version(board_id)

    board_label = f" ({board_id})" if board_id else ""
    print(
        f"Dagwood{board_label} firmware version: "
        f"running={running_version}, target={built_version}"
    )

    if (
        running_version
        and built_version
        and running_version != "unknown"
        and built_version != "dagwood-unknown"
        and running_version == built_version
    ):
        if not force:
            print(
                f"Dagwood{board_label} is already running {running_version}; "
                "skipping flash (use --force to override)."
            )
            return False
        print(
            f"Dagwood{board_label} is already running {running_version}; "
            "flashing anyway (--force)."
        )

    return True


def main(argv):
    global args

    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--output-dir",
        required=False,
        help="Full pathname for the directory in which to bundle build artifacts.",
    )
    parser.add_argument(
        "-c",
        "--checkout",
        type=Path,
        required=False,
        help="Path to ChromeOS checkout or workspace directory.",
    )
    parser.add_argument(
        "-f",
        "--flash",
        action="store_true",
        help="Flash the firmware after the build",
    )
    parser.add_argument(
        "--flash-only",
        action="store_true",
        help="Flash existing firmware without building",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Force flashing even if the running firmware version matches the build",
    )
    parser.add_argument(
        "--board-id",
        type=str,
        default=None,
        required=False,
        help=(
            "Dagwood board USB serial number "
            f"(defaults to ${dagwood_utils.DAGWOOD_BOARD_ID_ENV} if set)"
        ),
    )
    parser.add_argument(
        "--flasher",
        choices=["openocd", "dfu"],
        default="openocd",
        help="Tool to use for flashing (default: openocd)",
    )
    parser.add_argument(
        "--integration",
        action="store_true",
        help="Tweak few zmake flags for the CI integration run",
    )

    parser.add_argument(
        "-l",
        "--log-level",
        choices=log_levels,
        default="INFO",
        help="Set the logging level (default=INFO)",
    )

    parser.add_argument(
        "--clobber",
        action="store_true",
        dest="clobber",
        help="Delete existing build directories, even if configuration is unchanged",
    )

    args = parser.parse_args(argv)

    if not args.output_dir:
        build_path = SELF_PATH / "build"
    else:
        build_path = Path(args.output_dir)

    if not args.flash_only:
        build_firmware(build_path, args)

    if args.flash or args.flash_only:
        board_id = dagwood_utils.resolve_board_id(args.board_id)
        try:
            if not should_flash(build_path, board_id, args.force):
                return 0
            if args.flasher == "openocd":
                flash_openocd(build_path)
            elif args.flasher == "dfu":
                flash_dfu(build_path, board_id)
        except RuntimeError as e:
            print(f"Error: {e}", file=sys.stderr)
            return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
