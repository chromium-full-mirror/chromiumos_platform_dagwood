#!/usr/bin/env python3
# Copyright 2026 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Unit tests for dagwood_utils.py and build_from_chroot.py."""

import os
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest
from unittest import mock

import build_from_chroot
import dagwood_utils


def _make_usb_dev(serial="DAGWOOD00001", bus=3, port_numbers=(2, 4)):
    """Create a mock pyusb Device."""
    dev = mock.Mock()
    dev.serial_number = serial
    dev.bus = bus
    dev.port_numbers = port_numbers
    dev.port_number = port_numbers[-1] if port_numbers else None
    return dev


class TestDagwoodUtils(unittest.TestCase):
    """Tests for board selection and USB path helpers in dagwood_utils."""

    @mock.patch("dagwood_utils.print_board_id")
    @mock.patch("dagwood_utils.usb.core.find")
    def test_find_usb_device_single_board_auto_select(
        self, mock_find, _mock_print
    ):
        """Auto-selects the sole connected board when board_id is unset."""
        dev = _make_usb_dev("SN_ONLY")
        mock_find.return_value = [dev]

        with mock.patch.dict(os.environ, {}, clear=True):
            got = dagwood_utils.find_usb_device(None)

        self.assertIs(got, dev)
        mock_find.assert_called_once_with(
            find_all=True,
            idVendor=dagwood_utils.DAGWOOD_USB_VID,
            idProduct=dagwood_utils.DAGWOOD_USB_PID,
        )

    @mock.patch("dagwood_utils.print_board_id")
    @mock.patch("dagwood_utils.usb.core.find")
    def test_find_usb_device_multiple_boards_fails_fast(
        self, mock_find, _mock_print
    ):
        """Raises MultipleBoardsError listing serials when >1 board is attached."""
        mock_find.return_value = [
            _make_usb_dev("SN_ONE"),
            _make_usb_dev("SN_TWO"),
        ]

        with mock.patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(dagwood_utils.MultipleBoardsError) as ctx:
                dagwood_utils.find_usb_device(None)

        self.assertIn("SN_ONE, SN_TWO", str(ctx.exception))
        self.assertIn("DAGWOOD_BOARD_ID", str(ctx.exception))

    @mock.patch("dagwood_utils.print_board_id")
    @mock.patch("dagwood_utils.usb.core.find")
    def test_find_usb_device_honors_env_default(self, mock_find, _mock_print):
        """Uses DAGWOOD_BOARD_ID when explicit board_id is None."""
        dev = _make_usb_dev("SN_ENV")
        mock_find.return_value = [dev]

        with mock.patch.dict(
            os.environ, {"DAGWOOD_BOARD_ID": "SN_ENV"}, clear=True
        ):
            got = dagwood_utils.find_usb_device(None)

        self.assertIs(got, dev)
        mock_find.assert_called_once_with(
            find_all=True,
            idVendor=dagwood_utils.DAGWOOD_USB_VID,
            idProduct=dagwood_utils.DAGWOOD_USB_PID,
            serial_number="SN_ENV",
        )

    @mock.patch("dagwood_utils.usb.core.find")
    def test_find_usb_devices_passes_custom_match_for_port_path(
        self, mock_find
    ):
        """Uses pyusb custom_match to filter devices by USB port path."""
        dev_a = _make_usb_dev("SN_A", bus=3, port_numbers=(2, 1))
        dev_b = _make_usb_dev("SN_B", bus=3, port_numbers=(2, 4))

        def fake_find(**kwargs):
            custom_match = kwargs.get("custom_match")
            return [
                d
                for d in (dev_a, dev_b)
                if custom_match is None or custom_match(d)
            ]

        mock_find.side_effect = fake_find
        matched = dagwood_utils.find_usb_devices(port_path="3-2.4", dfu=True)
        self.assertEqual(matched, [dev_b])
        self.assertEqual(
            mock_find.call_args.kwargs["idVendor"], dagwood_utils.DFU_USB_VID
        )
        self.assertEqual(
            mock_find.call_args.kwargs["idProduct"], dagwood_utils.DFU_USB_PID
        )
        self.assertTrue(callable(mock_find.call_args.kwargs["custom_match"]))

    def test_get_usb_port_path(self):
        """Formats topological bus-port path matching dfu-util -p."""
        dev = _make_usb_dev(bus=3, port_numbers=(2, 4, 1))
        self.assertEqual(dagwood_utils.get_usb_port_path(dev), "3-2.4.1")

        fallback_dev = mock.Mock(bus=5, port_numbers=None, port_number=2)
        self.assertEqual(dagwood_utils.get_usb_port_path(fallback_dev), "5-2")

        no_bus_dev = mock.Mock(bus=None, port_numbers=(1,), port_number=1)
        self.assertIsNone(dagwood_utils.get_usb_port_path(no_bus_dev))

    @mock.patch("dagwood_utils.usb.core.find")
    def test_find_usb_device_raises_device_not_found_error(self, mock_find):
        """Raises DeviceNotFoundError (subclass of ValueError) when absent."""
        mock_find.return_value = []

        with mock.patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(dagwood_utils.DeviceNotFoundError) as ctx:
                dagwood_utils.find_usb_device("SN_MISSING")

        self.assertIsInstance(ctx.exception, ValueError)
        self.assertIn("SN_MISSING", str(ctx.exception))


class TestBuildFromChrootDfu(unittest.TestCase):
    """Tests for USB-port-pinned DFU flashing and host lock isolation."""

    def setUp(self):
        self.tmp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp_dir.cleanup)
        self.build_path = Path(self.tmp_dir.name) / "build"
        zephyr_dir = (
            self.build_path / "dagwood" / "build-singleimage" / "zephyr"
        )
        zephyr_dir.mkdir(parents=True)
        self.bin_path = zephyr_dir / "zephyr.bin"
        self.bin_path.write_bytes(b"\x00\x01\x02\x03")

        self.lock_socket = f"\0dagwood-dfu-test-{os.getpid()}-{id(self)}"
        lock_patcher = mock.patch(
            "build_from_chroot.DFU_LOCK_SOCKET", self.lock_socket
        )
        lock_patcher.start()
        self.addCleanup(lock_patcher.stop)

    @mock.patch("build_from_chroot.time.sleep")
    @mock.patch("dagwood_utils.time.sleep")
    @mock.patch("build_from_chroot.subprocess.run")
    @mock.patch(
        "build_from_chroot.shutil.which", return_value="/usr/bin/dfu-util"
    )
    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.dw_dfu")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_flash_dfu_pins_target_usb_port_even_with_other_dfu_board(
        self,
        mock_find_dagwood,
        mock_dw_dfu,
        mock_usb_find,
        _mock_which,
        mock_subproc_run,
        _mock_utils_sleep,
        _mock_chroot_sleep,
    ):
        """Triggers dw_dfu on SN2 and passes -p 3-2.4 to dfu-util."""
        other_dev = _make_usb_dev("SN_ONE", bus=3, port_numbers=(2, 1))
        target_dev = _make_usb_dev("SN_TWO", bus=3, port_numbers=(2, 4))
        other_dfu_dev = _make_usb_dev(None, bus=3, port_numbers=(2, 1))
        target_dfu_dev = _make_usb_dev(None, bus=3, port_numbers=(2, 4))
        mock_find_dagwood.return_value = target_dev

        def fake_usb_find(**kwargs):
            custom_match = kwargs.get("custom_match")
            serial_number = kwargs.get("serial_number")
            if (
                kwargs.get("idVendor") == dagwood_utils.DFU_USB_VID
                and kwargs.get("idProduct") == dagwood_utils.DFU_USB_PID
            ):
                devs = [other_dfu_dev, target_dfu_dev]
            elif (
                kwargs.get("idVendor") == dagwood_utils.DAGWOOD_USB_VID
                and kwargs.get("idProduct") == dagwood_utils.DAGWOOD_USB_PID
            ):
                devs = [other_dev, target_dev]
            else:
                devs = []
            return [
                d
                for d in devs
                if (serial_number is None or d.serial_number == serial_number)
                and (custom_match is None or custom_match(d))
            ]

        mock_usb_find.side_effect = fake_usb_find
        mock_subproc_run.return_value = subprocess.CompletedProcess(
            args=[], returncode=0
        )

        build_from_chroot.flash_dfu(self.build_path, board_id="SN_TWO")

        mock_dw_dfu.assert_called_once_with(target_dev)
        dfu_cmd = mock_subproc_run.call_args[0][0]
        self.assertEqual(
            dfu_cmd,
            [
                "dfu-util",
                "-d,0483:df11",
                "-s",
                "0x8000000:leave",
                "-a",
                "0",
                "-D",
                str(self.bin_path),
                "-p",
                "3-2.4",
            ],
        )

    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_enter_dfu_refuses_unverified_dfu_when_board_id_set(
        self, mock_find_dagwood, mock_usb_find
    ):
        """Refuses to flash an anonymous 0483:df11 device when board_id is set."""
        mock_find_dagwood.side_effect = dagwood_utils.DeviceNotFoundError(
            "Device not found (board_id=SN_TWO)"
        )
        mock_usb_find.return_value = [
            _make_usb_dev(None, bus=3, port_numbers=(2, 1))
        ]

        with self.assertRaises(RuntimeError) as ctx:
            build_from_chroot.enter_dfu_if_needed(board_id="SN_TWO")

        self.assertIn("SN_TWO", str(ctx.exception))
        self.assertIn("cannot be verified by serial number", str(ctx.exception))

    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_enter_dfu_allows_single_dfu_board_when_unscoped(
        self, mock_find_dagwood, mock_usb_find
    ):
        """Supports single-board bench recovery when already in ROM DFU mode."""
        mock_find_dagwood.side_effect = dagwood_utils.DeviceNotFoundError(
            "Device not found"
        )
        dfu_dev = _make_usb_dev(None, bus=1, port_numbers=(5,))
        mock_usb_find.return_value = [dfu_dev]

        with mock.patch.dict(os.environ, {}, clear=True):
            port_path = build_from_chroot.enter_dfu_if_needed(None)

        self.assertEqual(port_path, "1-5")

    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_enter_dfu_does_not_fallback_on_serial_or_usb_error(
        self, mock_find_dagwood, mock_usb_find
    ):
        """Fails fast on serial/USB errors instead of flashing a DFU device."""
        mock_find_dagwood.side_effect = ValueError(
            "Failed to read USB serial number from Dagwood device"
        )
        mock_usb_find.return_value = [
            _make_usb_dev(None, bus=1, port_numbers=(5,))
        ]

        with mock.patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(RuntimeError) as ctx:
                build_from_chroot.enter_dfu_if_needed(None)

        self.assertIn("Failed to read USB serial number", str(ctx.exception))

    @mock.patch("build_from_chroot.dagwood_utils.dw_dfu")
    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_enter_dfu_fails_fast_without_port_path_when_other_dfu_present(
        self, mock_find_dagwood, mock_usb_find, mock_dw_dfu
    ):
        """Refuses DFU reboot when port_path is None and a DFU device exists."""
        target_dev = _make_usb_dev("SN_TWO", bus=None, port_numbers=None)
        other_dfu_dev = _make_usb_dev(None, bus=3, port_numbers=(2, 1))
        mock_find_dagwood.return_value = target_dev
        mock_usb_find.return_value = [other_dfu_dev]

        with self.assertRaises(RuntimeError) as ctx:
            build_from_chroot.enter_dfu_if_needed(board_id="SN_TWO")

        self.assertIn("USB port path is unavailable", str(ctx.exception))
        mock_dw_dfu.assert_not_called()

    @mock.patch("build_from_chroot.dagwood_utils.dw_dfu")
    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_enter_dfu_fails_fast_without_port_path_on_multiple_boards(
        self, mock_find_dagwood, mock_usb_find, mock_dw_dfu
    ):
        """Refuses DFU reboot without port_path when >1 board is attached."""
        other_dev = _make_usb_dev("SN_ONE", bus=None, port_numbers=None)
        target_dev = _make_usb_dev("SN_TWO", bus=None, port_numbers=None)
        mock_find_dagwood.return_value = target_dev

        def fake_usb_find(**kwargs):
            if kwargs.get("idVendor") == dagwood_utils.DFU_USB_VID:
                return []
            return [other_dev, target_dev]

        mock_usb_find.side_effect = fake_usb_find

        with self.assertRaises(RuntimeError) as ctx:
            build_from_chroot.enter_dfu_if_needed(board_id="SN_TWO")

        self.assertIn("USB port path is unavailable", str(ctx.exception))
        mock_dw_dfu.assert_not_called()

    @mock.patch("dagwood_utils.time.monotonic")
    @mock.patch("dagwood_utils.time.sleep")
    @mock.patch("build_from_chroot.subprocess.run")
    @mock.patch(
        "build_from_chroot.shutil.which", return_value="/usr/bin/dfu-util"
    )
    @mock.patch("dagwood_utils.usb.core.find")
    @mock.patch("build_from_chroot.dagwood_utils.dw_dfu")
    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_flash_dfu_verifies_board_id_on_post_flash_reenumeration(
        self,
        mock_find_dagwood,
        _mock_dw_dfu,
        mock_usb_find,
        _mock_which,
        mock_subproc_run,
        mock_utils_sleep,
        mock_utils_monotonic,
    ):
        """Fails if a different board returns after dfu-util exits 74."""
        fake_time = [0.0]
        mock_utils_monotonic.side_effect = lambda: fake_time[0]
        mock_utils_sleep.side_effect = lambda secs: fake_time.__setitem__(
            0, fake_time[0] + secs
        )

        other_dev_same_port = _make_usb_dev(
            "SN_ONE", bus=3, port_numbers=(2, 4)
        )
        target_dev = _make_usb_dev("SN_TWO", bus=3, port_numbers=(2, 4))
        target_dfu_dev = _make_usb_dev(None, bus=3, port_numbers=(2, 4))
        mock_find_dagwood.return_value = target_dev

        def fake_usb_find(**kwargs):
            custom_match = kwargs.get("custom_match")
            serial_number = kwargs.get("serial_number")
            if kwargs.get("idVendor") == dagwood_utils.DFU_USB_VID:
                devs = [target_dfu_dev]
            elif kwargs.get("idVendor") == dagwood_utils.DAGWOOD_USB_VID:
                # Only SN_ONE is visible after flashing; SN_TWO never returns.
                devs = [other_dev_same_port]
            else:
                devs = []
            return [
                d
                for d in devs
                if (serial_number is None or d.serial_number == serial_number)
                and (custom_match is None or custom_match(d))
            ]

        mock_usb_find.side_effect = fake_usb_find
        mock_subproc_run.return_value = subprocess.CompletedProcess(
            args=["dfu-util"], returncode=74
        )

        with self.assertRaises(subprocess.CalledProcessError) as ctx:
            build_from_chroot.flash_dfu(self.build_path, board_id="SN_TWO")

        self.assertEqual(ctx.exception.returncode, 74)

    def test_dfu_lock_times_out_when_held(self):
        """Raises RuntimeError when the abstract DFU lock is already held."""
        holder = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(holder.close)
        holder.bind(self.lock_socket)

        with self.assertRaises(RuntimeError) as ctx:
            with build_from_chroot.dfu_lock(timeout_s=0.05):
                pass

        self.assertIn("Timed out", str(ctx.exception))

        holder.close()
        with build_from_chroot.dfu_lock(timeout_s=0.05):
            pass

    @mock.patch("build_from_chroot.dagwood_utils.find_usb_device")
    def test_main_fails_fast_on_multiple_boards(self, mock_find_dagwood):
        """Exits 1 before flashing when multiple boards are connected unscoped."""
        mock_find_dagwood.side_effect = dagwood_utils.MultipleBoardsError(
            "Multiple Dagwood boards connected (SN1, SN2); "
            "specify --board-id or set DAGWOOD_BOARD_ID"
        )

        with mock.patch.dict(os.environ, {}, clear=True):
            rc = build_from_chroot.main(
                [
                    "--flash-only",
                    "--flasher",
                    "dfu",
                    "--output-dir",
                    str(self.build_path),
                ]
            )

        self.assertEqual(rc, 1)


if __name__ == "__main__":
    unittest.main()
