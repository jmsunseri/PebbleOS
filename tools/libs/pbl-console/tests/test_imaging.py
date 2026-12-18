# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

"""The host-side flash imager against a simulated console firmware."""

import struct
import zlib

import pytest
from pblconsole.imaging import (
    CMD_CRC,
    CMD_ERASE,
    CMD_FINALIZE_REGION,
    CMD_QUERY_REGION,
    CMD_WRITE,
    CHANNEL,
    REGION_RECOVERY,
    REGION_RESOURCES,
    RESP_CRC,
    RESP_ERASE_DONE,
    RESP_ERROR,
    RESP_FINALIZED,
    RESP_REGION,
    FIRMWARE_DESCRIPTION,
    ImagingError,
    Imager,
)


class FakeConsole:
    """The console-imaging side of the firmware, with regions in host memory."""

    def __init__(self, regions, fail_crc=False, error_on=None):
        self.regions = {
            ident: {"addr": addr, "data": bytearray(b"\xff" * size)}
            for ident, (addr, size) in regions.items()
        }
        self.fail_crc = fail_crc
        self.error_on = error_on or set()
        self.finalized = []
        self.erases = 0
        self.writes = 0
        self._handler = None

    def set_channel(self, channel, handler):
        assert channel == CHANNEL
        self._handler = handler

    def _respond(self, payload):
        self._handler(payload)

    def send_frame(self, channel, payload, timeout=None):
        assert channel == CHANNEL
        opcode = payload[0]
        if opcode in self.error_on:
            self._respond(bytes([RESP_ERROR]))
            return

        if opcode == CMD_QUERY_REGION:
            region = self.regions.get(payload[1])
            if region is None:
                self._respond(bytes([RESP_ERROR]))
                return
            self._respond(
                bytes([RESP_REGION])
                + struct.pack("<II", region["addr"], len(region["data"]))
            )
        elif opcode == CMD_ERASE:
            _, address, length = struct.unpack("<BII", payload)
            self._erase(address, length)
            self._respond(bytes([RESP_ERASE_DONE]))
        elif opcode == CMD_WRITE:
            (address,) = struct.unpack_from("<I", payload, 1)
            self._write(address, payload[5:])
        elif opcode == CMD_CRC:
            _, address, length = struct.unpack("<BII", payload)
            crc = self._crc(address, length)
            if self.fail_crc:
                crc ^= 1
            self._respond(bytes([RESP_CRC]) + struct.pack("<I", crc))
        elif opcode == CMD_FINALIZE_REGION:
            self.finalized.append(payload[1])
            self._respond(bytes([RESP_FINALIZED]))
        else:
            self._respond(bytes([RESP_ERROR]))

    def _region_of(self, address):
        for region in self.regions.values():
            base = region["addr"]
            if base <= address < base + len(region["data"]):
                return region, address - base
        raise AssertionError(f"address {address:#x} is outside every region")

    def _erase(self, address, length):
        self.erases += 1
        for off in range(0, length, 0x1000):
            region, base = self._region_of(address + off)
            region["data"][base : base + 0x1000] = b"\xff" * 0x1000

    def _write(self, address, data):
        self.writes += 1
        region, base = self._region_of(address)
        for i, byte in enumerate(data):
            region["data"][base + i] &= byte

    def _crc(self, address, length):
        region, base = self._region_of(address)
        return zlib.crc32(region["data"][base : base + length])


def test_load_recovery_writes_description_image_crc_and_finalize():
    regions = {REGION_RECOVERY: (0x1000, 0x2000)}
    console = FakeConsole(regions)
    firmware = bytes((i * 13 + 7) & 0xFF for i in range(1500))
    imager = Imager(console)
    progress = []

    imager.load_recovery(firmware)

    expected = FIRMWARE_DESCRIPTION.pack(12, len(firmware), zlib.crc32(firmware)) + firmware
    region = console.regions[REGION_RECOVERY]
    assert region["data"][: len(expected)] == expected
    assert region["data"][len(expected)] == 0xFF
    assert console.finalized == [REGION_RECOVERY]
    assert console.erases == 1
    assert console.writes > 1  # longer than one frame


def test_load_resources_checks_fit_and_writes_region():
    regions = {REGION_RESOURCES: (0x3000, 0x1000)}
    console = FakeConsole(regions)
    pack = bytes(range(256)) * 3
    imager = Imager(console)

    imager.load_resources(pack)

    region = console.regions[REGION_RESOURCES]
    assert region["data"][: len(pack)] == pack
    assert console.finalized == [REGION_RESOURCES]

    with pytest.raises(ImagingError, match="do not fit"):
        Imager(console).load_resources(b"\x00" * 0x1001)


def test_crc_mismatch_is_reported():
    console = FakeConsole({REGION_RECOVERY: (0x1000, 0x1000)}, fail_crc=True)
    with pytest.raises(ImagingError, match="CRC is"):
        Imager(console).load_recovery(b"\x12" * 32)


def test_firmware_error_raises():
    console = FakeConsole(
        {REGION_RECOVERY: (0x1000, 0x1000)}, error_on={CMD_ERASE}
    )
    with pytest.raises(ImagingError, match="failed imaging opcode"):
        Imager(console).load_recovery(b"\x12" * 32)


def test_unknown_region_raises():
    console = FakeConsole({REGION_RECOVERY: (0x1000, 0x1000)})
    imager = Imager(console)
    with pytest.raises(ImagingError, match="failed imaging opcode"):
        imager.region(9)
