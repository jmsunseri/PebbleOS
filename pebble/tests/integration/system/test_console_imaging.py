# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

"""Flash imaging over the serial console, end to end on the emulator."""

import pytest
from harness.connections import Capability
from pblconsole.imaging import Imager

pytestmark = [
    pytest.mark.device_types("qemu"),
    pytest.mark.requires_config("CONFIG_CONSOLE_IMAGING"),
]


def test_image_recovery_over_console(dut):
    link = dut._connection(Capability.PROMPT)._link
    firmware = bytes((i * 29 + 3) & 0xFF for i in range(2048))
    imager = Imager(link)
    try:
        address, size = imager.region(1)
        assert address > 0
        assert size >= 12 + len(firmware)
        imager.load_recovery(firmware)
    finally:
        imager.close()
