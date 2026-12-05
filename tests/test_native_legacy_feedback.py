# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the legacy feedback C export through fake public getters and the hook resolver."""
import ctypes
import unittest

from tests.test_native_rm_transport import ESCAPE, FIELDS, GETTER, HANDLE, KMT, NV, HookRig, native, u32


class Receipt(ctypes.Structure):
    _fields_ = [("size", u32), ("version", u32), ("board_policy", u32),
                ("info", u32 * 865), ("control", u32 * 207)]


ROLE, INFO, CONTROL = 0x20802612, 0x20802618, 0x2080261a
BOARD, PEER = 2, 15
BOARD_MASK = 1 << BOARD
MASK = BOARD_MASK | (1 << PEER)


class FeedbackRig(HookRig):
    def __init__(self, fault):
        super().__init__()
        self.fault = fault
        self.commands = []
        self.requests = []
        for interface, name in [(0x34206d86, "info"), (0x70916171, "status"), (0x8b3e7343, "peers")]:
            if fault != "missing" or name != "peers":
                self.nvapi.interfaces[interface] = self.vendor_getter(name)

    def issue(self, handle, command, mask=0):
        words = (u32 * (0x3518 // 4))()
        words[:5] = (0x4e564441, 0x10002, 0x3518, 0x4e562a2a, 0x07000047)
        words[12:15] = (handle, command, mask)
        if self.fault == "foreign object" or (self.fault == "target" and mask == MASK):
            words[12] += 1
        fields = dict(FIELDS, hAdapter=77 + len(self.commands))
        e = NV.GPU._Escape(**fields, pPrivateDriverData=ctypes.addressof(words), PrivateDriverDataSize=0x3518)
        self.requests.append(bytes(words))
        return self.enter(ctypes.addressof(e))

    def vendor_getter(self, name):
        @GETTER
        def get(handle, pointer):
            try:
                if handle != HANDLE:
                    raise AssertionError("wrong public handle")
                if name != "peers":
                    self.issue(handle, ROLE)
                    self.issue(handle, INFO)
                if name == "info":
                    block = NV._PwrPolInfo.from_address(pointer)
                    block.valid = block.count = 1
                    row = block.entries[0]
                    row.min_pcm, row.def_pcm, row.max_pcm = 50000, 100000, 150000
                elif name == "status":
                    self.issue(handle, CONTROL, BOARD_MASK)
                    block = (u32 * 18).from_address(pointer)
                    block[1], block[4] = 1, 100000
                else:
                    block = (u32 * 166).from_address(pointer)
                    if (block[0], block[1]) != (0x10298, MASK) or any(block[2:]):
                        raise AssertionError("unexpected full getter input")
                    self.issue(handle, CONTROL, block[1])
                    block[6 + 10*BOARD + 1] = 2000
                    start = 6 + 10*PEER
                    block[start:start+2] = [6, 109]
                    block[start+6] = 0 if self.fault == "projection" else 0xfa01
                    if self.fault == "version":
                        block[0] += 1
                    if self.fault == "uuid changed":
                        self.nvml.devices[0]["uuid"] = "GPU-replaced"
                return 0
            except BaseException as exc:
                self.errors.append(repr(exc))
                return -1
        return get

    def _fake_gdi(self):
        handlers = super()._fake_gdi()

        @KMT
        def reply(pointer):
            e = NV.GPU._Escape.from_address(pointer)
            words = (u32 * (0x3518 // 4)).from_address(e.pPrivateDriverData)
            if not self.requests or bytes(words) != self.requests[-1]:
                self.errors.append("observer changed or generated a request")
                return -1
            cmd, mask = words[13:15]
            self.commands.append(cmd)
            words[11] = 1
            if cmd == ROLE:
                words[14] = 1
            elif cmd == INFO:
                words[14:16] = [0x130, MASK | (1 << 16) if self.fault == "high bit" else MASK]
                words[21] = 0xff00 | BOARD
                start = 28 + 17*BOARD
                words[start:start+5] = [0x30, 0, 1000, 2000, 3000]
                start = 28 + 17*PEER
                words[start:start+2] = [0x30, 7 if self.fault == "unknown class" else 11]
            elif cmd == CONTROL:
                words[16 + 3*BOARD] = 2000
                if mask == MASK:
                    start = 15 + 3*PEER
                    words[start:start+3] = [11, 109, 0xfa01]
                    if self.fault == "mask":
                        words[14] ^= BOARD_MASK
                    if self.fault == "completion":
                        words[11] = 0
            else:
                self.errors.append("unexpected escape command")
                return -1
            return 0
        handlers[ESCAPE] = reply
        return handlers


class LegacyFeedbackTests(unittest.TestCase):
    def test_public_getters_and_passive_receipt(self):
        self.addCleanup(native.set_export_resolver, None)
        read = native.load().dc_cl_legacy_feedback_read
        read.argtypes = [ctypes.c_void_p, ctypes.POINTER(Receipt), ctypes.c_void_p]
        for fault in (None, "missing", "target", "foreign object", "mask", "completion", "high bit",
                      "unknown class", "projection", "version", "uuid changed", "caller version"):
            with self.subTest(fault=fault):
                rig = FeedbackRig(fault)
                with rig.native_gpu() as gpu:
                    out = Receipt(size=ctypes.sizeof(Receipt), version=2 if fault == "caller version" else 1)
                    status = read(gpu._handle, ctypes.byref(out), None)
                    self.assertEqual(rig.errors, [])
                    self.assertTrue(all(c in (ROLE, INFO, CONTROL) for c in rig.commands))
                    if fault:
                        self.assertNotEqual(status, 0)
                        self.assertFalse(any(out.info) or any(out.control))
                        if fault in ("missing", "caller version"):
                            self.assertFalse(rig.commands)
                        if fault in ("high bit", "unknown class"):
                            self.assertNotIn(CONTROL, rig.commands)
                    else:
                        self.assertEqual(status, 0)
                        self.assertEqual(rig.commands, [ROLE, INFO, ROLE, INFO, CONTROL, CONTROL])
                        self.assertEqual((out.board_policy, out.info[1], out.control[0]), (BOARD, MASK, MASK))
                        self.assertEqual(out.control[1+3*PEER:4+3*PEER], [11, 109, 0xfa01])
