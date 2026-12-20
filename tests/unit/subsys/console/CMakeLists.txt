# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

pbl_unit_test(test_console_frame
  SOURCES
    subsys/console/frame.c
    lib/util/base64.c
    subsys/crc/crc32.c
  DEFINES
    CONFIG_CONSOLE_INPUT
    CONFIG_PP_TRANSPORT_CONSOLE
)

pbl_unit_test(test_console_imaging
  SOURCES
    subsys/console/frame.c
    subsys/console/imaging.c
    lib/util/base64.c
    subsys/crc/crc32.c
  DEFINES
    CONFIG_CONSOLE_INPUT
    CONFIG_CONSOLE_IMAGING
)
