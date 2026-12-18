# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

pbl_unit_test(test_musb
  SOURCES
    drivers/base/device.c
    drivers/usb/udc/udc.c
    drivers/usb/udc/musb.c
  OVERRIDES
    musb_test
  DEFINES
    CONFIG_DEVICE_LOG_LEVEL=0
    CONFIG_DRIVER_UDC_LOG_LEVEL=0
)
