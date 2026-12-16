# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
"""Power requests on physical GPUs sharing one Windows adapter, using only fake drivers."""
import ctypes

import pytest

from druta import native
from druta.client_power_runtime import NATIVE_STATUS, ClientPowerError
from tests.fake_driver import ENUM2, KMT, TITAN, Enum2, FakeNvapi, install, slot_of, u32
from tests.test_client_power_runtime import FakeGpu
from tests.test_native_client_power_metadata import GETTER, MODERN, POWER_POL_INFO
from tests.test_native_power_limit import LiveRig, NvmlPower, limits

PRIMARY, SECONDARY = 0x2000, 0x2001
LOGICAL, LUID = 0x3000, (0xABC, 0xFEDCBA98)
FROM_PHYSICAL, LOGICAL_INFO = 0xADD604D1, 0x842B066E
NOMINAL, EXTENDED = (100000, 320000), (1, 1999000)


class LogicalGpuData(ctypes.Structure):
    _fields_ = [("version", u32), ("adapter_id", ctypes.POINTER(u32)), ("count", u32),
                ("members", ctypes.c_void_p * 64), ("reserved", u32 * 8)]


class LinkedRig(LiveRig):
    def __init__(self):
        super().__init__(lambda: FakeGpu(architecture=6, requested=280000), accepted=MODERN,
                         configure=limits(100000, 280000, 320000), recapture=True)
        self.fresh()
        self.members = (PRIMARY, SECONDARY)
        self.header[12] = 0xCAFE
        self.objects = {PRIMARY: 0x1111, SECONDARY: 0x2222}
        self.peer_fault = None
        self.fail_next_info = False
        self.luid, self.info_status = LUID, 0
        self.adapters = [(111, 8, 0, 0), (12, 1, 0, 0)]
        self.adapter_ids = [(123, 0), LUID]
        self.fields["hAdapter"] = 987  # NVAPI's handle must never be used for replay.
        self.probe = lambda: native.hook_test_state()["patched"]
        self.enter = native.hook_test_entry
        self.replays = []

        @GETTER
        def logical(handle, out):
            if handle not in self.objects:
                return -1
            ctypes.c_void_p.from_address(out).value = LOGICAL
            return 0

        @GETTER
        def info(handle, out):
            data = LogicalGpuData.from_address(out)
            if handle != LOGICAL or data.version != 0x10000 + ctypes.sizeof(data) or not data.adapter_id:
                return -1
            data.adapter_id[0], data.adapter_id[1] = self.luid
            data.count = len(self.members)
            if data.count <= len(data.members):
                data.members[:data.count] = self.members
            if self.fail_next_info:
                self.fail_next_info = False
                return -1
            return self.info_status  # a failed call can still leave a plausible result

        self.cards = [TITAN, dict(TITAN, bus=2, uuid="GPU-bbbb")]
        self.card.nvapi = FakeNvapi(self.cards)
        self.card.nvapi.interfaces.update({POWER_POL_INFO: self.getter, FROM_PHYSICAL: logical, LOGICAL_INFO: info})
        self.card.nvml.devices[:] = self.cards[::-1]
        self.power = NvmlPower(lambda: self.fake)
        self.power.add_constraints(*NOMINAL)
        self.card.nvml.exports.update(self.power.exports)

    def _getter(self):
        capture = super()._getter()
        envelope = self.header[4]

        @GETTER
        def getter(handle, block):
            if handle not in self.objects:
                return -1
            if handle == PRIMARY and self.peer_fault == "missing":
                return 0  # getter succeeded without an observable power GET
            self.header[4] = 0 if handle == PRIMARY and self.peer_fault == "envelope" else envelope
            self.header[13] = self.objects[handle]
            return capture(handle, block)

        return getter

    def _fake_gdi(self):
        table = super()._fake_gdi()
        enumerate_adapters = table[ENUM2]

        @KMT
        def enum2(pointer):
            status = enumerate_adapters(pointer)
            request = Enum2.from_address(pointer)
            for i, luid in enumerate(self.adapter_ids[:request.count]):
                request.items[i].luid[:] = luid
            return status

        table[ENUM2] = enum2
        return table

    def respond(self, address, size, fields):
        packet = (u32 * 17).from_address(address)
        if packet[14] == self.header[14]:  # the driver's original GET
            packet[5], packet[11], packet[16] = 1, 1, 0
            if packet[13] == self.objects[PRIMARY]:
                if self.peer_fault == "completion":
                    packet[11] = 0
                if self.peer_fault == "reply-flags":
                    packet[5] = 2
                if self.peer_fault == "rm":
                    packet[16] = 0x23
                if self.peer_fault == "nt":
                    return -1
            return 0
        self.replays.append((fields["hAdapter"], packet[12], packet[13]))
        if fields["hAdapter"] != 12:
            return -1  # only adapter 12 hosts this model
        return super().respond(address, size, fields)


@pytest.fixture
def rig():
    driver = LinkedRig()
    install(driver.card.nvml, driver.card.nvapi, driver.gdi())
    try:
        yield driver
    finally:
        native.set_export_resolver(None)
        assert not driver.errors
        assert not native.hook_test_state()["installed"]
        enumerations = driver.calls.count(("EnumAdapters2",))
        for adapter, *_ in driver.adapters:
            assert driver.calls.count(("CloseAdapter", adapter)) == enumerations


@pytest.mark.parametrize("linked", [True, False], ids=["shared-adapter", "direct-pci-without-logical-api"])
def test_secondary_xoc_uses_only_the_selected_physical_route(rig, linked):
    if not linked:
        rig.adapters[1] = (12, 2, 0, 0)
        del rig.card.nvapi.interfaces[LOGICAL_INFO]
    with native.Gpu("0000:02:00.0") as gpu:
        assert gpu.power_limit_bounds_mw() == NOMINAL
        gpu.voltage_xoc_enabled = True
        assert gpu.power_limit_bounds_mw() == EXTENDED
        ok, message = gpu.set_power_limit_mw(1999000)
        assert ok, message
        assert gpu.read_power_limit_mw() == 1999000
    assert set(rig.replays) == {(12, rig.header[12], rig.objects[SECONDARY])}
    assert len(rig.fake.set_payloads) == 1
    assert rig.power.writes == 0


BUSES = (1, 0x71, 0x19, 0x40)


@pytest.fixture(params=[pytest.param((size, node), id=f"{size}-way-gpu-{node+1}")
                        for size in range(2, len(BUSES) + 1) for node in range(1, size)])
def hidden(request, rig):
    # Exercise every non-primary member. Neither PCI sort order nor NVML
    # enumeration determines the physical handle used to capture its target.
    size, node = request.param
    rig.members = tuple(PRIMARY + i for i in range(size))
    rig.objects = {handle: (i + 1) * 0x1111 for i, handle in enumerate(rig.members)}
    rig.cards[:] = [dict(TITAN, bus=bus, devid=0x1E07, subsys=0x12345678, uuid=f"GPU-{bus}")
                    for bus in BUSES[:size]]
    rig.card.nvml.devices[:] = rig.cards[::-1]
    rig.selected = rig.members[node]
    rig.slot = slot_of(BUSES[node], 0)
    rig.peers = [member for member in rig.members if member != rig.selected]
    return rig


def test_xoc_policy_snapshot_and_restore_target_only_the_selected_member(hidden):
    with native.Gpu(hidden.slot) as gpu:
        gpu.voltage_xoc_enabled = True
        assert gpu.power_limit_bounds_mw() == EXTENDED
        original = gpu.read_power_limit_mw()
        assert original == 280000
        # Max it needs a reversible native policy snapshot in addition to
        # the slider's live request bounds.
        rows, error = gpu.read_power_policies()
        assert error is None
        assert [row["requested"] for row in rows if row["board"]] == [original]
        for request in (1999000, original):
            ok, message = gpu.set_power_limit_mw(request)
            assert ok, message
            assert gpu.read_power_limit_mw() == request
            rows, error = gpu.read_power_policies()
            assert error is None
            assert [row["requested"] for row in rows if row["board"]] == [request]
    assert set(hidden.replays) == {(12, hidden.header[12], hidden.objects[hidden.selected])}
    assert len(hidden.fake.set_payloads) == 2
    assert hidden.power.writes == 0


def test_rejects_an_object_shared_with_any_peer(hidden):
    for peer in hidden.peers:
        original = hidden.objects[peer]
        hidden.objects[peer] = hidden.objects[hidden.selected]
        with native.Gpu(hidden.slot) as gpu:
            gpu.voltage_xoc_enabled = True
            assert gpu.power_limit_bounds_mw() == NOMINAL
            assert not gpu.set_power_limit_mw(1999000)[0]
        hidden.objects[peer] = original
    assert not hidden.replays
    assert hidden.power.writes == 0


@pytest.mark.parametrize("field,value", [
    pytest.param("luid", (LUID[0], 0), id="wrong-high-word"),
    pytest.param("luid", (0, 0), id="empty-luid"),
    pytest.param("adapter_ids", [LUID, LUID], id="duplicate-luid"),
    pytest.param("members", (PRIMARY,), id="not-linked"),
    pytest.param("members", (PRIMARY, 0x2002), id="missing-selected"),
    pytest.param("members", (SECONDARY, SECONDARY), id="duplicate-member"),
    pytest.param("members", (PRIMARY,) * 65, id="invalid-count"),
    pytest.param("adapters", [(111, 8, 0, 0), (12, 7, 0, 0)], id="unrelated-pci-address"),
    pytest.param("adapters", [(111, 2, 0, 0), (12, 1, 0, 0)], id="conflicting-direct-address"),
    *[pytest.param("peer_fault", fault, id=f"peer-{fault}")
      for fault in ("missing", "envelope", "completion", "reply-flags", "rm", "nt")],
])
def test_unverified_or_ambiguous_link_cannot_enable_xoc(rig, field, value):
    setattr(rig, field, value)
    with native.Gpu("0000:02:00.0") as gpu:
        gpu.voltage_xoc_enabled = True
        assert gpu.power_limit_bounds_mw() == NOMINAL
        assert not gpu.set_power_limit_mw(1999000)[0]
    assert not rig.replays
    assert rig.power.writes == 0


def test_failed_topology_read_recovers_and_a_changed_link_cannot_reuse_old_proof(rig):
    with native.Gpu("0000:02:00.0") as gpu:
        gpu.voltage_xoc_enabled = True
        rig.info_status = -1
        assert gpu.power_limit_bounds_mw() == NOMINAL
        assert not rig.replays
        rig.info_status = 0
        assert gpu.power_limit_bounds_mw() == EXTENDED
        rig.luid = (0xBEE, 0)
        assert not gpu.set_power_limit_mw(1999000)[0]
    assert not rig.fake.set_payloads
    assert rig.power.writes == 0


def test_primary_direct_address_survives_loss_of_logical_info(rig):
    with native.Gpu("0000:01:00.0") as gpu:
        assert gpu.power_limit_bounds_mw(xoc=True) == EXTENDED
        rig.info_status = -1
        request, error = gpu.read_live_power_request()
        assert error is None
        assert request["requested_mw"] == 280000
    assert set(rig.replays) == {(12, rig.header[12], rig.objects[PRIMARY])}


def test_raw_caller_cannot_borrow_the_internal_linked_route(rig):
    with native.Gpu("0000:02:00.0") as gpu:
        assert gpu.power_limit_bounds_mw(xoc=True) == EXTENDED
        header, fields = gpu._current_limit_transport
        packet = (u32 * (header[2] // 4))(*header)
        assert gpu._legacy_clk_escape(packet, fields) is None


def test_enumeration_can_include_an_unrelated_card_and_a_different_node_order(rig):
    rig.cards.append(dict(TITAN, bus=8, uuid="GPU-unrelated"))
    rig.card.nvml.devices[:] = rig.cards[::-1]
    rig.members = (SECONDARY, PRIMARY)
    with native.Gpu("0000:02:00.0") as gpu:
        assert gpu.power_limit_bounds_mw(xoc=True) == EXTENDED
    assert set(rig.replays) == {(12, rig.header[12], rig.objects[SECONDARY])}


@pytest.mark.parametrize("fault", ["lookup", "membership-order"])
def test_link_failure_before_set_never_writes_a_compensation(rig, fault):
    def after_preflight(_gpu, _request):
        if fault == "lookup":
            rig.fail_next_info = True  # recover immediately after the SET's adapter lookup fails
        else:
            rig.members = rig.members[::-1]  # same LUID, changed physical node indices

    rig.fake.faults[NATIVE_STATUS, 1] = after_preflight
    with native.Gpu("0000:02:00.0") as gpu, pytest.raises(ClientPowerError) as error:
        gpu._cp_set_request(1999000)
    assert rig.fake.counts[NATIVE_STATUS] and not rig.fail_next_info
    assert not rig.fake.set_payloads
    assert error.value.rollback is None
