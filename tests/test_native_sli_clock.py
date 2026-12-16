# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
"""Max it must establish frequency-lock ownership on the selected Turing SLI member."""
import ctypes

import pytest

from druta import native, nvbackend
from tests import test_native_sli_power as sli
from tests.fake_driver import BOOST_LOCK, LockRig, u32
from tests.test_native_legacy_clk import AMBIGUOUS, RECORDS_GET, records
from tests.test_native_rm_transport import FIELDS, GETTER, VOLT_RAILS_CTL_GET

rig = sli.rig
hidden = sli.hidden
RAILS_GET = 0x2080B213


@pytest.fixture(params=[976, 1104])
def clock(request, hidden):
    size = request.param
    driver = hidden
    driver.rows = records(mode=0)
    driver.rm = 0
    driver.peer = driver.peers[-1]
    driver.captures = []

    @GETTER
    def rails(handle, block):
        try:
            version, mask = (u32 * 2).from_address(block)
            assert version == 0x20AC8 and mask == 1 and driver.probe()
            driver.captures.append(handle)
            packet = (u32 * (size // 4))()
            packet[:5] = (0x4E564441, 0x10002, size, 0x4E562A2A, 0x0500002B)
            packet[12:16] = (0xABCD, driver.objects[handle], RAILS_GET, size - 68)
            packet[18] = 1
            escape = nvbackend.GPU._Escape(**FIELDS, pPrivateDriverData=ctypes.addressof(packet),
                                           PrivateDriverDataSize=size)
            return driver.enter(ctypes.addressof(escape))
        except Exception as exc:
            driver.errors.append(repr(exc))
            return -1

    def respond(address, length, fields):
        packet = (u32 * (length // 4)).from_address(address)
        if packet[14] == RAILS_GET:
            packet[5], packet[11] = 1, 1
            if driver.peer_fault == "incomplete" and driver.captures[-1] == driver.peer:
                packet[11] = 0
            return 0
        assert length == 84 and packet[14] == RECORDS_GET and packet[17] == 2
        driver.replays.append((fields["hAdapter"], packet[12], packet[13]))
        packet[11], packet[16] = 1, driver.rm
        if not driver.rm:
            target = ((u32 * 82) * 2).from_address(packet[19] | packet[20] << 32)
            for row, values in zip(target, driver.rows, strict=True):
                row[:] = values
        return 0

    driver.respond = respond
    interfaces = driver.card.nvapi.interfaces
    interfaces.pop(sli.POWER_POL_INFO)  # clock checks need their own verified capture
    interfaces[BOOST_LOCK] = LockRig(arch=6).nvapi.interfaces[BOOST_LOCK]
    interfaces[VOLT_RAILS_CTL_GET] = rails
    return driver


def test_max_it_lock_check_distinguishes_idle_active_and_unreadable(clock):
    with native.Gpu(clock.slot) as gpu:
        assert gpu.read_clk_lock_status() == (None, None)
        clock.rows = records(1200, 1500)
        assert gpu.read_clk_lock_status() == ((1200, 1500), None)
        clock.rm = 0x56  # This driver uses only the validated BoostLock domains.
        assert gpu.read_clk_lock_status() == (None, None)
        clock.rm = 0x23
        assert gpu.read_clk_lock_status() == (None, AMBIGUOUS)
    assert set(clock.captures) == set(clock.members)
    assert set(clock.replays) == {(12, 0xABCD, clock.objects[clock.selected])}


@pytest.mark.parametrize("fault", ["shared-object", "incomplete"])
def test_max_it_never_infers_unlocked_from_an_unverified_route(clock, fault):
    if fault == "shared-object":
        clock.objects[clock.peer] = clock.objects[clock.selected]
    else:
        clock.peer_fault = fault
    with native.Gpu(clock.slot) as gpu:
        assert gpu.read_clk_lock_status() == (None, AMBIGUOUS)
    assert clock.peer in clock.captures
    assert not clock.replays
