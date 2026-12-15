# Copyright 2026 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

zephyr_include_directories(${CMAKE_CURRENT_SOURCE_DIR}/..)

target_sources_ifdef(CONFIG_DT_HAS_CROS_ESPI_EMULATOR_ENABLED app PRIVATE
  espi/espi_emulator.c
  espi/espi_shell.c
)
