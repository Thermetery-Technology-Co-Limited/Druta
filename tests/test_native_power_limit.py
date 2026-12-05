# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
"""The native board power limit, increment A8: nvbackend.GPU.POWER_LIMIT_XOC_MAX_MW,
_normal_power_bounds_mw, _power_request_bounds_mw, power_limit_bounds_mw, _read_power_limit_nvml,
read_power_limit_mw, set_power_limit_mw and _set_power_limit_nvml against the real Python methods.

native.Gpu's methods run dc_pl_*; the Python originals are the real nvbackend.GPU methods on the
nvbackend.GPU twin of the same fake driver. Two rigs:

1. NVML only (PowerLimitReadbackTests of tests/test_power_limit_readback.py): the PowerDriver model
   (a configured request distinct from a lagging enforced limit, a setter that may fail or not
   echo) served as NVML exports through dc_set_export_resolver; the twin is the identity rig's
   nvbackend.GPU over the same exports (its nvml.dll is the export table), NVAPI down on both
   sides, statics {"pl_min_mw": 100000, "pl_max_mw": 400000} on both.
2. The live rig (tests/test_live_power_backend.py's BackendGpu): the metadata rig of
   tests/test_native_client_power_metadata.py (MetaRig: one of the Python tests' own wire models as
   the responder of the fake gdi32 escape, each side with a fresh fake) plus NVML's configured-limit
   getter and setter over the same fake, as BackendGpu's nvml_get / nvml_set. BackendGpu replaces
   _reapply_power_policy_pins with a Mock; here the REAL pin re-application runs on BOTH sides (the
   B3 original on the twin, the B3 port in the core). With no pins (the default) it returns before
   any read, as the Mock's (True, ""); cases that pin a policy read the policy table through the
   current-limit transport the fake serves (no layout choice is seeded on either side, so both
   probe it) and, with PeerCoupledGpu, the writer's SET.

Parity cases compare outputs, driver logs, statics, live bookkeeping and pins. Native-only
cases assert the board request contract where probe and ownership behavior differs from Python.

Recorded divergences (asserted below as the binding's behaviour where reachable):
- A failed native current edit reads back a previously above-maximum request without replaying it.
- A static pl_* value that is not equal to an int64 is None to the core (B2's _cl_statics_fill);
  Python compares or returns it as given (AbiTests.test_a_non_integer_static_is_none).
- The live back-fill comes from the core's capability store (A6's contract): where that store
  already held an NVML value and the dict held None, the store's value is used, Python takes the
  live binding's. The capability fixtures specify explicitly when NVML constraints are available.
- _set_power_limit_nvml takes only an int within int64 (TypeError / ValueError), and a dead NVML or
  a missing setter export is AttributeError before any call.
- The stock_* cases of tests/test_live_power_backend.py belong to increment B4 and are not here.
- After every coupled (v30) live board request, and on a fresh match on that route (which can then
  write policies), the core reads the policy table and returns every unnamed mA policy above its
  own maximum to that maximum, pinned or not; the write adds no pin. The generation's named
  currents keep the driver's derived value, and the core reads them as a confirmed derived clamp on
  every generation with a descriptor. Turing and Ampere are excluded from the repair as whole
  generations. A table it cannot read (unsupported) is not a failure; a failed check or write makes
  ok False and keeps the board request. nvbackend repairs nothing and confirms a derived clamp on
  Turing and Ampere only (DerivedCurrentTests.test_nvbackend_does_not_repair and
  test_nvbackend_does_not_read_a_derived_named_current_on_other_generations).

Uncovered paths (no rig reaches them on both sides):
- The IndexError escape of the pin re-application through set_power_limit_mw (dc_pl_set's
  DC_E_RANGE, the binding's IndexError), on the NVML and the live route: it needs a row walk outside
  a policy block, which no table the core accepts produces (B3's measured layouts), so it is
  defensive code. The mutation that survives: dropping `if (!pins.in_bounds)` (both routes) in
  PowerLimit::set.
"""
import ctypes
import math
import struct
import unittest

from druta import client_power_runtime as cp
from druta import native
from druta import nvbackend as NV
from tests.test_client_power_runtime import FakeGpu, put
from tests.test_native_client_power_metadata import MODERN, MetadataCase, MetaNative, MetaRig, commands, store
from tests.test_native_client_power_set import COUPLED_ACCEPTED, PeerCoupledGpu, SetRig
from tests.test_native_identity import CDECL, write_u32
from tests.test_native_live_power import LivePython
from tests.test_native_target_binding import Card
from tests.test_native_transport import install

if not native.available():
    raise unittest.SkipTest("native core not built (native/build.sh linux)")

PL = ("pl_min_mw", "pl_def_mw", "pl_max_mw")
GET, SET_LIMIT, ENFORCED = ("nvmlDeviceGetPowerManagementLimit", "nvmlDeviceSetPowerManagementLimit",
                            "nvmlDeviceGetEnforcedPowerLimit")
CONSTRAINTS = "nvmlDeviceGetPowerManagementLimitConstraints"
INVALID = "power limit must be a finite number in whole milliwatts"
BACKEND_STATIC = {"pl_min_mw": 200000, "pl_def_mw": 321000, "pl_max_mw": 550000}


def outcome(call):
    try:
        return ("ok", call())
    except Exception as exc:  # noqa: BLE001 - compared on both sides
        return (type(exc).__name__, str(exc))


def py_g(value):
    return f"{value:g}"


# ---- NVML's configured limit over a driver model ----------------------------------------------------

class NvmlPower:
    """NVML's configured-limit getter and setter (and the enforced getter) as exports. `model()` is the
    current driver state: an object with .requested (and _update(value) for the live fakes). The log
    holds ("get", status) for each getter read and ("set", value) for each write."""

    def __init__(self, model, *, enforced=None):
        self.model = model
        self.log = []
        self.read_status = self.after_status = self.write_status = 0
        self.echo = True
        self.reported_mw = None
        self.constraints_status = 0
        self.writes = 0

        @CDECL(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
        def get(_device, pointer):
            status, value = self.read()
            if not status:
                write_u32(pointer, value)
            return status

        @CDECL(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32)
        def put_limit(_device, value):
            return self.write(int(getattr(value, "value", value)))

        @CDECL(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
        def get_enforced(_device, pointer):
            self.log.append(("enforced",))
            write_u32(pointer, enforced)
            return 0

        self.exports = {GET: get, SET_LIMIT: put_limit}
        if enforced is not None:
            self.exports[ENFORCED] = get_enforced

    def add_constraints(self, low, high):
        @CDECL(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)
        def constraints(_device, minimum, maximum):
            write_u32(minimum, low)
            write_u32(maximum, high)
            return self.constraints_status
        self.exports[CONSTRAINTS] = constraints

    def read(self):
        """(status, value) of one getter read, logged."""
        status = self.after_status if self.writes else self.read_status
        self.log.append(("get", status))
        value = self.model().requested if self.reported_mw is None else self.reported_mw
        return status, (0 if status else value & 0xFFFFFFFF)

    def write(self, value):
        """The setter's status for one write of value, logged."""
        self.log.append(("set", value))
        self.writes += 1
        if not self.write_status and self.echo:
            fake = self.model()
            if hasattr(fake, "_update"):
                fake._update(value)
            else:
                fake.requested = value
        return self.write_status

    def python_dll(self):
        """The same getter and setter as nvbackend's ctypes calls them (byref(c_uint), c_uint)."""
        def get(_device, pointer):
            status, value = self.read()
            if not status:
                pointer._obj.value = value
            return status
        return {GET: get, SET_LIMIT: lambda _device, value: self.write(int(value.value))}

    def reset(self):
        self.log, self.writes = [], 0


# ---- rig 1: NVML only (tests/test_power_limit_readback.py) -----------------------------------------

class PowerDriver:
    """tests/test_power_limit_readback.PowerDriver's state."""

    def __init__(self):
        self.requested = 360000


READBACK_STATIC = {"pl_min_mw": 100000, "pl_max_mw": 400000}


def set_static(gpu, static):
    """The pl_* keys exactly as `static` has them (absent keys removed)."""
    gpu.static.get("pl_min_mw")  # the binding merges its capability keys on first use
    for key in PL:
        gpu.static.pop(key, None)
    gpu.static.update(static)


def static_of(gpu):
    return {key: gpu.static[key] for key in PL if key in gpu.static}


class NvmlOnlyCase(unittest.TestCase):
    def tearDown(self):
        native.set_export_resolver(None)

    def both(self, action, *, setup=None, remove=(), native_only=False):
        """action(gpu) on the twin, then on the core, each over a fresh PowerDriver and NVML table."""
        runs = []
        for kind in (("native",) if native_only else ("python", "native")):
            driver = PowerDriver()
            power = NvmlPower(lambda driver=driver: driver, enforced=349200)
            power.add_constraints(100000, 400000)
            card = Card(with_nvapi=False)
            card.nvml.exports.update(power.exports)
            for name in remove:
                card.nvml.exports.pop(name, None)
            if setup:
                setup(power, card)
            install(card.nvml, None, None)
            opened = native.Gpu()
            try:
                if kind == "python":
                    gpu = card.python_twin(opened)
                    gpu.static = dict(READBACK_STATIC)
                    for name in ("PowerTopo", "PowerPolStatus", "VoltRailsStatus"):
                        setattr(gpu.nvapi, name, None)
                else:
                    gpu = opened
                    set_static(gpu, READBACK_STATIC)
                power.reset()
                result = action(gpu)
                runs.append((result, list(power.log), driver.requested, static_of(gpu), bookkeeping(gpu)))
            finally:
                opened.close()
        if not native_only:
            self.assertEqual(runs[0], runs[1])
        return runs[0]


def bookkeeping(gpu):
    """The live bookkeeping (_live_power_last, _live_power_error, _live_power_error_kind, _board_policy)."""
    return tuple(getattr(gpu, name, None) for name in ("_live_power_last", "_live_power_error",
                                                       "_live_power_error_kind", "_board_policy"))


def sweep_power(gpu):
    """pl_requested_mw / pl_now_mw of one telemetry tick."""
    if isinstance(gpu, native.Gpu):
        d = gpu.read()
    else:
        d = {}
        gpu._read_power(d)
    return {key: d[key] for key in ("pl_requested_mw", "pl_now_mw") if key in d}


class PowerLimitReadbackTests(NvmlOnlyCase):
    def test_telemetry_preserves_requested_and_enforced_as_distinct_values(self):
        result, log, *_ = self.both(sweep_power)
        self.assertEqual(result, {"pl_requested_mw": 360000, "pl_now_mw": 349200})

    def test_configured_getter_never_falls_back_to_enforced_on_error(self):
        def status(power, _card):
            power.read_status = 4

        def zero(power, _card):
            power.model = lambda: type("Zero", (), {"requested": 0})()

        def action(gpu):
            return (gpu.read_power_limit_mw(), gpu._read_power_limit_nvml(), sweep_power(gpu),
                    outcome(lambda: gpu.set_power_limit_mw(350000)))
        for name, setup, remove in (("status", status, ()), ("missing", None, (GET,)), ("zero", zero, ())):
            with self.subTest(failure=name):
                (value, nvml, swept, (_, (ok, message))), log, requested, *_ = self.both(action, setup=setup,
                                                                                    remove=remove, native_only=True)
                self.assertIsNone(value)
                self.assertIsNone(nvml)
                self.assertEqual(swept, {"pl_now_mw": 349200})
                self.assertFalse(ok)
                self.assertEqual(message, "configured power-limit readback is unavailable; no write issued")
                self.assertNotIn("set", [entry[0] for entry in log])

    def test_exact_configured_request_verifies_despite_lagging_enforced_limit(self):
        for request in (350000, 349200, 349000, 355000, 350001, 100000, 400000):
            with self.subTest(request=request):
                (ok, message), log, requested, *_ = self.both(lambda gpu, r=request: gpu.set_power_limit_mw(r), native_only=True)
                self.assertTrue(ok, message)
                self.assertEqual(requested, request)
                self.assertEqual(message, f"power limit configured to {request/1000:g} W")
                self.assertEqual([e for e in log if e[0] == "set"], [("set", request)])

    def test_failed_or_unverified_write_never_reports_requested_value_as_applied(self):
        for setting, value, expected in (
                ("write_status", 4, "power limit failed: 4"),
                ("after_status", 4, "configured power-limit readback is unavailable; no write issued"),
                ("echo", False, "power limit requested 350 W, but the driver reports a configured limit of 360 W")):
            with self.subTest(setting=setting):
                def setup(power, _card, setting=setting, value=value):
                    setattr(power, setting, value)
                (ok, message), log, *_ = self.both(lambda gpu: gpu.set_power_limit_mw(350000), setup=setup, native_only=True)
                self.assertFalse(ok)
                if setting == "after_status":  # the readback failed: NVML-only, no live fallback
                    expected = "power limit was sent, but configured-limit readback failed"
                self.assertEqual(message, expected)
                self.assertEqual([e for e in log if e[0] == "set"], [("set", 350000)])

    def test_invalid_or_out_of_range_inputs_do_not_write(self):
        values = (None, True, False, "350000", float("nan"), float("inf"), -float("inf"), 10**1000, 350000.5,
                  99999, 400001, 0, -1, 1 << 32, (1 << 32) - 1, 2.0**32, 1e300, 10**30)
        for value in values:
            with self.subTest(value=repr(value)[:40]):
                (ok, message), log, requested, *_ = self.both(lambda gpu, v=value: gpu.set_power_limit_mw(v), native_only=True)
                self.assertFalse(ok)
                self.assertNotIn("set", [entry[0] for entry in log])
                self.assertEqual(requested, 360000)

    def test_a_whole_float_is_written_as_its_int(self):
        (ok, message), log, requested, *_ = self.both(lambda gpu: gpu.set_power_limit_mw(350000.0), native_only=True)
        self.assertTrue(ok, message)
        self.assertEqual(requested, 350000)

    def test_set_power_limit_nvml_direct(self):
        def action(gpu):
            return [outcome(lambda v=v: gpu._set_power_limit_nvml(v)) for v in (350000, 549999, 1999000)]
        result, log, *_ = self.both(action)
        self.assertEqual(result[0], ("ok", (True, "power limit configured to 350 W", 350000)))
        self.assertEqual(result[1], ("ok", (True, "power limit configured to 549.999 W", 549999)))

    def test_unreadable_getter_with_nvapi_down_leaves_the_live_state_untouched(self):
        def status(power, _card):
            power.read_status = 4
        result, log, requested, static, kept = self.both(
            lambda gpu: (gpu.read_power_limit_mw(), sweep_power(gpu)), setup=status)
        self.assertEqual(result, (None, {"pl_now_mw": 349200}))
        self.assertEqual(kept, (None, None, None, None))  # NVAPI is down: no live read was tried
        self.assertEqual(static, READBACK_STATIC)

    def test_set_power_limit_nvml_at_and_above_2_31(self):
        # nvmlDeviceSetPowerManagementLimit takes a u32: ctypes packs mw modulo 2**32, and the
        # configured read-back is compared with the caller's mw (an int64 here, Python's int there)
        values = (1 << 31, (1 << 31) + 5, (1 << 32) - 1, (1 << 32) + 350000, (1 << 33) + (1 << 31))

        def action(gpu):
            return [outcome(lambda v=v: gpu._set_power_limit_nvml(v)) for v in values]
        result, log, requested, *_ = self.both(action)
        self.assertEqual(result[0], ("ok", (True, "power limit configured to 2.14748e+06 W", 1 << 31)))
        self.assertEqual(result[1], ("ok", (True, "power limit configured to 2.14748e+06 W", (1 << 31) + 5)))
        self.assertEqual(result[2], ("ok", (True, "power limit configured to 4.29497e+06 W", (1 << 32) - 1)))
        self.assertEqual(result[3], ("ok", (False, "power limit requested 4.29532e+06 W, but the driver reports a "
                                                   "configured limit of 350 W", 350000)))
        self.assertEqual(result[4][1][2], 1 << 31)
        self.assertFalse(result[4][1][0])
        self.assertEqual([v for kind, v in log if kind == "set"], [v & 0xFFFFFFFF for v in values])

    def test_bounds_without_nvapi(self):
        def action(gpu):
            return (gpu._normal_power_bounds_mw(), gpu.power_limit_bounds_mw(), gpu.power_limit_bounds_mw(xoc=True),
                    getattr(gpu, "_live_power_error_kind", None), getattr(gpu, "_live_power_last", None))
        result, log, *_ = self.both(action, native_only=True)
        self.assertEqual(result[0], (100000, 400000))
        self.assertEqual(result[1:], ((100000, 400000), (100000, 400000), None, None))

    def test_placeholder_does_not_supply_missing_hardware_constraints(self):
        def action(gpu):
            return gpu.read_power_limit_mw(), outcome(gpu.power_limit_bounds_mw), gpu.set_power_limit_mw(350000)
        (requested, bounds, (ok, message)), log, *_ = self.both(
            action, remove=(CONSTRAINTS,), native_only=True)
        self.assertEqual(requested, 360000)
        self.assertEqual(bounds[0], "NotImplementedError")
        self.assertFalse(ok)
        self.assertIn("bounds unavailable", message)
        self.assertNotIn("set", [entry[0] for entry in log])

    def test_zero_nvml_constraints_are_visible_but_not_writable(self):
        def setup(power, card):
            power.add_constraints(0, 0)
            card.nvml.exports[CONSTRAINTS] = power.exports[CONSTRAINTS]

        def action(gpu):
            capabilities = gpu.capabilities()
            return ((capabilities["pl_min_mw"], capabilities["pl_max_mw"]),
                    outcome(gpu.power_limit_bounds_mw), gpu.set_power_limit_mw(350000))

        (reported, bounds, (ok, message)), log, *_ = self.both(action, setup=setup, native_only=True)
        self.assertEqual(reported, (0, 0))
        self.assertEqual(bounds[0], "NotImplementedError")
        self.assertFalse(ok)
        self.assertIn("bounds unavailable", message)
        self.assertFalse(nvml_writes(log))

    def test_temporary_constraints_are_retried_without_authorizing_the_placeholder(self):
        fixture = []
        def setup(power, _card):
            fixture.append(power)
            power.constraints_status = 9

        def action(gpu):
            first = outcome(gpu.power_limit_bounds_mw)
            refused = gpu.set_power_limit_mw(350000)
            fixture[0].constraints_status = 0
            return first, refused, gpu.power_limit_bounds_mw(), gpu.set_power_limit_mw(350000)

        (first, refused, recovered, written), log, *_ = self.both(action, setup=setup, native_only=True)
        self.assertEqual(first[0], "RuntimeError")
        self.assertIn("temporarily unreadable", first[1])
        self.assertFalse(refused[0])
        self.assertEqual(recovered, (100000, 400000))
        self.assertTrue(written[0])
        self.assertEqual([entry for entry in log if entry[0] == "set"], [("set", 350000)])


# ---- rig 2: the live rig (tests/test_live_power_backend.py) ----------------------------------------

def live_state(gpu):
    return {"last": getattr(gpu, "_live_power_last", None), "error": getattr(gpu, "_live_power_error", None),
            "kind": getattr(gpu, "_live_power_error_kind", None), "board": getattr(gpu, "_board_policy", None),
            "static": static_of(gpu), "pins": dict(getattr(gpu, "_power_policy_pins", None) or {})}


def faults(*events):
    def configure(fake):
        for key, event in events:
            fake.faults[key] = event
    return configure


def chain(*configures):
    def configure(fake):
        for c in configures:
            if c:
                c(fake)
    return configure


def limits(minimum, rated, maximum):
    """BackendGpu.limits on the fake's rows (the static side is the case's)."""
    def configure(fake):
        at = cp.INFO_BASE + fake.client_index * cp.INFO_STRIDE
        native_at = cp.NATIVE_INFO_BASE + fake.native_index * cp.NATIVE_INFO_STRIDE
        struct.pack_into("<III", fake.info, at + 4, minimum, rated, maximum)
        struct.pack_into("<III", fake.native_info, native_at + 8, minimum, rated, maximum)
    return configure


class LiveRig(MetaRig):
    pass


class LiveSetRig(SetRig):
    pass


class LiveCase(MetadataCase):
    def run_both(self, rig, action, *, static=BACKEND_STATIC, xoc=False, pins=None, nvml=None, remove=(),
                 native_only=False, python_only=False):
        """action(side, power) on the twin, then on the core, each with a fresh fake. pins: the session
        pins (none by default: the re-application returns before any read, as BackendGpu's Mock).
        native_only / python_only run one side and compare nothing."""
        runs = []
        kinds = ("native",) if native_only else ("python",) if python_only else ("python", "native")
        for kind in kinds:
            rig.fresh()
            rig.calls = []
            power = NvmlPower(lambda: rig.fake)
            low, high = static.get("pl_min_mw"), static.get("pl_max_mw")
            if type(low) is int and type(high) is int and 0 < low <= high < cp.MISSING:
                power.add_constraints(low, high)
            exports = dict(rig.card.nvml.exports)
            rig.card.nvml.exports.update(power.exports)
            for name in remove:
                rig.card.nvml.exports.pop(name, None)
            if nvml:
                nvml(power)
            install(rig.card.nvml, rig.card.nvapi, rig.gdi())
            opened = native.Gpu()
            try:
                peer = rig.fake.native_peer
                session_pins = {} if pins is None else dict(pins(rig.fake) if callable(pins) else pins)
                if kind == "python":
                    twin = rig.card.python_twin(opened)
                    twin.static = dict(static)
                    twin.voltage_xoc_enabled = xoc
                    twin._power_policy_pins = session_pins
                    for name in ("PowerTopo", "PowerPolStatus", "VoltRailsStatus"):
                        setattr(twin.nvapi, name, None)
                    if rig.recapture:
                        twin.nvapi.PowerPolInfo = rig.getter
                    side = LivePython(twin)
                    windll, winfunctype = rig.python_patches()
                    with windll, winfunctype:
                        store(side, rig, choice=False)
                        result = action(side, power)
                else:
                    rig.probe = lambda: native.hook_test_state()["patched"]
                    rig.enter = native.hook_test_entry
                    set_static(opened, static)
                    opened.voltage_xoc_enabled = xoc
                    opened._power_policy_pins = session_pins
                    side = MetaNative(opened)
                    store(side, rig, choice=False)
                    result = action(side, power)
                runs.append((result, list(power.log), list(rig.calls), list(rig.fake.calls), rig.fake.requested,
                             dict(live_state(side.gpu), counts=dict(rig.fake.counts))))
            finally:
                opened.close()
                rig.card.nvml.exports.clear()
                rig.card.nvml.exports.update(exports)
            self.assertEqual(rig.errors, [], f"the {kind} run raised inside the fake driver")
        if len(kinds) == 2:
            for name, python, core in zip(("result", "nvml log", "gdi calls", "fake calls", "requested", "state"),
                                          *runs, strict=True):
                self.assertEqual(python, core, f"Python and native {name} differ")
        result, nvml_log, _, fake_calls, requested, state = runs[0]
        return result, nvml_log, fake_calls, requested, state

    def run_native(self, rig, action, **kwargs):
        return self.run_both(rig, action, native_only=True, **kwargs)


def nvml_writes(log):
    return [value for kind, value in log if kind == "set"]


def sets(fake_calls):
    return [request for command, request in fake_calls if command == cp.SET]


def has_command(fake_calls, command):
    return any(c == command for c, _ in fake_calls)


def steps(*calls):
    def action(side, power):
        return [outcome(lambda c=c: c(side.gpu, power)) for c in calls]
    return action


def set_mw(value):
    return lambda gpu, _power: gpu.set_power_limit_mw(value)


def bounds(**kwargs):
    return lambda gpu, _power: gpu.power_limit_bounds_mw(**kwargs)


def read_limit(gpu, _power):
    return gpu.read_power_limit_mw()


def read_live(gpu, _power):
    return gpu.read_live_power_request()


def live_rig(factory=FakeGpu, configure=None, recapture=False, accepted=MODERN):
    return LiveRig(factory, configure=configure, accepted=accepted, recapture=recapture)


class NormalRouteTests(LiveCase):
    def test_normal_requests_keep_nvml_and_pin_reapplication_without_live_probe(self):
        for requested in (200000, 321000, 549999, 550000):
            with self.subTest(requested=requested):
                result, log, fake_calls, now, state = self.run_both(
                    live_rig(), steps(set_mw(requested)), pins=lambda fake: {fake.native_peer: 87654})
                self.assertEqual(result, [("ok", (True, f"power limit configured to {requested/1000:g} W"))])
                self.assertEqual(nvml_writes(log), [requested])
                self.assertFalse(has_command(fake_calls, cp.INFO) or sets(fake_calls))  # no live probe
                self.assertEqual(now, requested)
                # the real re-application read the table and stored the board candidate
                self.assertTrue(has_command(fake_calls, cp.NATIVE_CONTROL))
                self.assertEqual(state["board"], 31)

    def test_a_moved_pin_is_reapplied_by_the_real_writer_on_both_sides(self):
        # FakeGpu does not answer the policy writer's SET, so the note reports the failure. RECORDED
        # DIVERGENCE: after the refused replay the core looks for another in-range current policy to
        # re-send unchanged (test_native_power_policy_write.RefusalTests); this table has none.
        messages = []
        for side in ("python_only", "native_only"):
            result, log, fake_calls, now, state = self.run_both(live_rig(), steps(set_mw(322000)),
                                                                pins=lambda fake: {fake.native_peer: 87000},
                                                                **{side: True})
            (status, (ok, message)), = result
            self.assertFalse(ok)
            self.assertTrue(message.startswith("power limit configured to 322 W; the driver recalculated policies 2"),
                            message)
            self.assertEqual(nvml_writes(log), [322000])
            messages.append(message)
        self.assertEqual(messages[1], messages[0] + "; no other in-range current policy to re-send; " + HOLD)

    def test_failed_extension_probe_keeps_ordinary_nvml(self):
        for event in ({"rm": 0x56}, {"rm": 0x55}, {"guard": "after"}):
            with self.subTest(event=event):
                rig = live_rig(configure=faults(((cp.INFO, 1), event), ((cp.INFO, 2), event)))
                result, log, fake_calls, *_ = self.run_both(rig, steps(bounds(xoc=True), set_mw(322000)))
                self.assertEqual(result[0], ("ok", (200000, 550000)))
                self.assertTrue(result[1][1][0], result[1])
                self.assertEqual(nvml_writes(log), [322000])
                self.assertFalse(sets(fake_calls))

    def test_partial_static_set_uses_actual_range_before_route_selection(self):
        rig = live_rig(configure=limits(180123, 321000, 680456))
        result, log, fake_calls, now, state = self.run_both(rig, steps(set_mw(600000)), static={}, native_only=True)
        self.assertTrue(result[0][1][0], result)
        self.assertFalse(nvml_writes(log))
        self.assertEqual(len(sets(fake_calls)), 1)
        self.assertEqual(state["static"], {"pl_min_mw": 180123, "pl_def_mw": 321000, "pl_max_mw": 680456})


class BoundsTests(LiveCase):
    def test_bounds_default_to_existing_xoc_flag_and_override_does_not_change_it(self):
        def action(side, power):
            gpu = side.gpu
            out = [gpu.power_limit_bounds_mw(), gpu.power_limit_bounds_mw(xoc=True), gpu.voltage_xoc_enabled]
            gpu.voltage_xoc_enabled = True
            out += [gpu.power_limit_bounds_mw(), gpu.power_limit_bounds_mw(xoc=False), gpu.voltage_xoc_enabled]
            return out
        result, _, fake_calls, *_ = self.run_both(live_rig(), action)
        self.assertEqual(result, [(200000, 550000), (1, 1999000), False, (1, 1999000), (200000, 550000), True])

    def test_software_xoc_cap_never_shrinks_a_larger_normal_range(self):
        rig = live_rig(configure=limits(180001, 321000, 2200123))
        result, *_ = self.run_both(rig, steps(bounds(xoc=True), bounds(xoc=False)),
                                   static={"pl_min_mw": 180001, "pl_def_mw": 321000, "pl_max_mw": 2200123})
        self.assertEqual(result, [("ok", (1, 2200123)), ("ok", (180001, 2200123))])

    def test_transient_live_read_returns_error_not_stale_observation_but_retains_range(self):
        # INFO 3 / 4 (the second read's pair) and INFO 5 / 6 (the third's) fail transiently
        events = [((cp.INFO, k), {"nt": -1}) for k in (3, 4, 5, 6)]
        rig = live_rig(configure=faults(*events), recapture=True)
        result, _, _, _, state = self.run_both(rig, steps(bounds(xoc=True), read_live, bounds(xoc=True)))
        self.assertEqual(result[0], ("ok", (1, 1999000)))
        self.assertIsNone(result[1][1][0])
        self.assertEqual(result[2], ("ok", (1, 1999000)))
        self.assertEqual(state["kind"], "transient")
        self.assertIsNotNone(state["last"])

    def test_transient_live_bounds_stay_nominal_when_nvml_moves(self):
        # The live route owns the request. Its last metadata still supplies nominal bounds.
        def move(_gpu, power):
            power.model()._update(600000)
        rig = live_rig(lambda: FakeGpu(requested=800000),
                       configure=faults(((cp.INFO, 3), {"nt": -1}), ((cp.INFO, 4), {"nt": -1})), recapture=True)
        result, log, fake_calls, now, state = self.run_both(rig, steps(bounds(), move, bounds()), native_only=True)
        self.assertEqual(result, [("ok", (200000, 550000)), ("ok", None), ("ok", (200000, 550000))])
        self.assertEqual(state["kind"], "transient")
        self.assertEqual(state["last"]["requested_mw"], 800000)

    def test_bounds_retain_nominal_limits_during_transient_loss_of_both_getters(self):
        rig = live_rig(lambda: FakeGpu(requested=800000),
                       configure=faults(*[((cp.INFO, k), {"nt": -1}) for k in (3, 4, 5, 6)]), recapture=True)

        def lose(_gpu, power):
            power.read_status = 9
        result, log, fake_calls, *_ = self.run_both(
            rig, steps(bounds(xoc=False), lose, bounds(xoc=False), read_limit), native_only=True)
        self.assertEqual(result[0], ("ok", (200000, 550000)))
        self.assertEqual(result[2], ("ok", (200000, 550000)))
        self.assertEqual(result[3], ("ok", None))
        self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_unrestorable_fe_keeps_normal_bounds_and_prevents_extended_set(self):
        for prior in (0, cp.MISSING):
            with self.subTest(prior=prior):
                rig = live_rig(lambda prior=prior: FakeGpu(requested=prior))
                result, log, fake_calls, *_ = self.run_native(rig, steps(bounds(), set_mw(600000)), xoc=True)
                self.assertEqual(result[0], ("ok", (200000, 550000)))
                ok, message = result[1][1]
                self.assertFalse(ok)
                self.assertIn("no write", message)
                self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_successful_live_binding_supplies_missing_static_range_and_default(self):
        for static in ({}, {"pl_min_mw": None, "pl_max_mw": None}, {"pl_def_mw": 321000}):
            with self.subTest(static=static):
                rig = live_rig(lambda: FakeGpu(client_index=63, native_index=29),
                               configure=limits(180123, 321000, 680456))
                result, log, fake_calls, _, state = self.run_both(rig, steps(bounds(xoc=False)), static=static)
                self.assertEqual(result, [("ok", (180123, 680456))])
                self.assertEqual(state["static"], {"pl_min_mw": 180123, "pl_def_mw": 321000, "pl_max_mw": 680456})
                self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_live_metadata_does_not_replace_existing_normal_static_values(self):
        result, _, _, _, state = self.run_both(live_rig(), steps(read_live, bounds()), native_only=True,
                                               static=dict(BACKEND_STATIC, pl_min_mw=0))
        self.assertEqual(state["static"]["pl_min_mw"], 0)
        self.assertEqual(result[1], ("ok", (200000, 550000)))  # usable client hardware range

    def test_refresh_releases_sticky_power_capability_without_a_write(self):
        def refresh(gpu, _power):
            if not isinstance(gpu, native.Gpu):
                gpu._refresh_volt_rail_capabilities = lambda: None
            gpu.refresh_capabilities()
            return live_state(gpu)["last"]
        result, log, fake_calls, *_ = self.run_both(live_rig(), steps(bounds(xoc=True), refresh, bounds(xoc=True)))
        self.assertEqual(result[1], ("ok", None))
        self.assertEqual(result[2], ("ok", (1, 1999000)))
        self.assertFalse(nvml_writes(log) or sets(fake_calls))


class LiveRouteTests(LiveCase):
    def test_transient_first_probe_recovers_and_optional_status_does_not_gate_extension(self):
        events = [((cp.INFO, 1), {"nt": -1})] + [((cp.NATIVE_STATUS, k), {"rm": 0x56}) for k in range(1, 9)]
        rig = live_rig(configure=faults(*events), recapture=True)
        result, log, fake_calls, now, state = self.run_native(rig, steps(bounds(), set_mw(600001)), xoc=True)
        self.assertEqual(result[0], ("ok", (1, 1999000)))
        self.assertTrue(result[1][1][0], result[1])
        self.assertIsNone(state["last"]["arbitration"])
        self.assertTrue(state["last"]["arbitration_error"])
        self.assertEqual(now, 600001)
        self.assertFalse(nvml_writes(log))

    def test_xoc_extended_request_changes_only_source_and_never_reapplies_pins(self):
        for requested in (1, 199999, 550001, 999000, 1000000, 1999000):
            with self.subTest(requested=requested):
                def configure(fake):
                    fake.lower_pmu = 450000
                rig = live_rig(configure=configure)
                result, log, fake_calls, now, state = self.run_both(
                    rig, steps(set_mw(requested)), xoc=True, pins=lambda fake: {fake.native_peer: 87000})
                self.assertEqual(result, [("ok", (True, f"power request configured to {requested/1000:g} W; "
                                                        "downstream power/current limits can be lower"))])
                self.assertEqual(now, requested)
                self.assertEqual(len(sets(fake_calls)), 1)
                self.assertFalse(nvml_writes(log))
                self.assertEqual(state["pins"], {2: 87000})  # never re-applied
                self.assertFalse(has_command(fake_calls, 0x2080E61B))

    def test_client_owner_beats_stale_nvml_and_recovers_without_writing(self):
        def action(side, power):
            gpu = side.gpu
            power.reported_mw = 321000  # NVML is readable and never echoes client SETs
            self.assertEqual(gpu.read_power_limit_mw(), 321000)
            self.assertTrue(gpu.set_power_limit_mw(999000)[0])
            self.assertEqual(gpu.read_power_limit_mw(), 999000)
            self.assertEqual(sweep_power(gpu)["pl_requested_mw"], 999000)
            gpu.voltage_xoc_enabled = False
            self.assertEqual(gpu.power_limit_bounds_mw(), (180123, 680456))
            fake = power.model()
            for k in range(1, 5):
                fake.faults[(cp.INFO, fake.counts[cp.INFO] + k)] = {"nt": -1}
            self.assertIsNone(gpu.read_power_limit_mw())
            self.assertFalse(gpu.set_power_limit_mw(625001)[0])  # no fresh owner reading
            self.assertEqual(gpu.read_power_limit_mw(), 999000)
            self.assertFalse(gpu.set_power_limit_mw(900000)[0])
            self.assertTrue(gpu.set_power_limit_mw(999000)[0])
            self.assertTrue(gpu.set_power_limit_mw(625001)[0])
            self.assertEqual(gpu.read_power_limit_mw(), 625001)
            self.assertEqual(gpu._read_power_limit_nvml(), 321000)

        rig = live_rig(configure=limits(180123, 321000, 680456), recapture=True)
        _, log, fake_calls, now, _ = self.run_native(rig, action, xoc=True)
        self.assertEqual(now, 625001)
        self.assertEqual(len(sets(fake_calls)), 2)
        self.assertFalse(nvml_writes(log))

    def test_nvml_verification_cannot_use_an_echo_from_the_client_route(self):
        def action(side, power):
            power.after_status = 9
            ok, message = side.gpu.set_power_limit_mw(322001)
            self.assertFalse(ok)
            self.assertIn("readback failed", message)
            self.assertIsNone(side.gpu.read_power_limit_mw())
            power.after_status = 0
            self.assertEqual(side.gpu.read_power_limit_mw(), 322001)

        _, log, fake_calls, now, _ = self.run_native(live_rig(), action)
        self.assertEqual(now, 322001)
        self.assertEqual(nvml_writes(log), [322001])
        self.assertFalse(has_command(fake_calls, cp.INFO) or sets(fake_calls))

    def test_nvml_permission_refusal_keeps_live_readback_available(self):
        def action(side, power):
            gpu = side.gpu
            observed, error = gpu.read_live_power_request()
            self.assertIsNone(error)
            power.write_status = 4  # NVML_ERROR_NO_PERMISSION
            power.after_status = 9  # the configured NVML getter is temporarily unreadable
            self.assertFalse(gpu.set_power_limit_mw(322001)[0])
            self.assertEqual(gpu.read_power_limit_mw(), observed["requested_mw"])

        _, log, fake_calls, now, _ = self.run_native(live_rig(), action)
        self.assertEqual(now, 321000)
        self.assertEqual(nvml_writes(log), [322001])
        self.assertFalse(sets(fake_calls))

    def test_v30_unpinned_policy_stays_driver_derived(self):
        def action(side, power):
            fake = power.model()
            self.assertTrue(side.gpu.set_power_limit_mw(600000)[0])
            self.assertFalse(fake.peer_writes)

        rig = LiveSetRig(PeerCoupledGpu, accepted=COUPLED_ACCEPTED, recapture=True)
        _, log, fake_calls, now, state = self.run_native(rig, action, xoc=True)
        self.assertEqual(now, 600000)
        self.assertEqual(state["pins"], {})
        self.assertEqual(len(sets(fake_calls)), 1)
        self.assertFalse(nvml_writes(log))

    def test_v30_live_request_reapplies_user_pins_and_reports_failure(self):
        # the definition is a v30 role (ROLE_INFO byte 4 == 0x30): the real writer re-applies the
        # pinned peers after the board SET (the fake recalculates them); a refused writer SET is a
        # failure note
        for name, event in (("restored", {}), ("refused", {"rm": 0x55})):
            with self.subTest(name):
                rig = LiveSetRig(PeerCoupledGpu, accepted=COUPLED_ACCEPTED, recapture=True,
                                 configure=faults(((0x2080E61B, 1), event)) if event else None)
                pins = lambda fake: {p: base for p, (base, _) in fake.peer_requests.items()}  # noqa: E731
                result, log, fake_calls, now, state = self.run_both(
                    rig, steps(set_mw(600000)), xoc=True, pins=pins, native_only=name == "refused",
                    static={"pl_min_mw": 200000, "pl_def_mw": 321000, "pl_max_mw": 550000})
                (_, (ok, message)), = result
                self.assertTrue(message.startswith("power request configured to 600 W; the driver may recalculate "
                                                   "other policies; downstream power/current limits can be lower"),
                                message)
                self.assertEqual(ok, name == "restored", message)
                if name == "refused":
                    # This mock applies the pin and then returns an RM refusal.
                    self.assertIn("RM 0x55", message)
                    self.assertIn("restoration could not be verified: restoration read-back disagrees", message)
                    self.assertEqual(rig.fake.peer_writes, list(state["pins"].items()))
                self.assertIn("the driver recalculated policies", message)
                self.assertEqual(now, 600000)
                self.assertFalse(nvml_writes(log))
                self.assertEqual(state["board"], 29)

    def test_v30_reapplication_is_given_the_requested_board_limit(self):
        # board_mw=mw: the re-application finds the board policy as the one mW row whose request
        # equals the new limit, stores it and drops a pin on it (the write itself set the board)
        rig = LiveSetRig(PeerCoupledGpu, accepted=COUPLED_ACCEPTED, recapture=True)
        board = {}

        def pins(fake):
            board["policy"] = fake.native_index
            return {**{p: base for p, (base, _) in fake.peer_requests.items()}, fake.native_index: 555000}
        result, log, fake_calls, now, state = self.run_both(
            rig, steps(set_mw(600000)), xoc=True, pins=pins,
            static={"pl_min_mw": 200000, "pl_def_mw": 321000, "pl_max_mw": 550000})
        (_, (ok, message)), = result
        self.assertEqual(now, 600000)
        self.assertEqual(state["board"], board["policy"])
        self.assertNotIn(board["policy"], state["pins"])  # the board pin was dropped, never re-written
        self.assertTrue(state["pins"])
        self.assertFalse(nvml_writes(log))

    def test_static_values_cannot_widen_a_qualified_client_range(self):
        static = dict(BACKEND_STATIC, pl_max_mw=1 << 33)
        result, log, fake_calls, now, _ = self.run_both(
            live_rig(), steps(bounds(), set_mw(0xFFFFFFFF)), static=static, remove=(SET_LIMIT,), native_only=True)
        self.assertEqual(result, [("ok", (200000, 550000)), ("ok", (False, INVALID))])
        self.assertFalse(sets(fake_calls) or nvml_writes(log))
        self.assertEqual(now, 321000)

    def test_first_extension_requires_existing_xoc_opt_in(self):
        for requested in (199999, 550001, 999000, 1999000):
            with self.subTest(requested=requested):
                result, log, fake_calls, *_ = self.run_native(live_rig(), steps(set_mw(requested)))
                (_, (ok, message)), = result
                self.assertFalse(ok)
                self.assertEqual(message, f"power request {requested/1000:g} W out of [200..550] W; "
                                          "extended requests require XOC")
                self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_requests_above_software_envelope_do_not_dispatch(self):
        for requested in (1999001, 0xFFFFFFFE, 0xFFFFFFFF):
            with self.subTest(requested=requested):
                result, log, fake_calls, *_ = self.run_native(live_rig(), steps(set_mw(requested)), xoc=True)
                self.assertFalse(result[0][1][0])
                self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_malformed_requests_make_no_calls(self):
        for value in (None, True, "600000", float("inf"), float("nan"), 600000.5, 0, -1):
            with self.subTest(value=value):
                result, log, fake_calls, *_ = self.run_both(live_rig(), steps(set_mw(value)))
                self.assertEqual(result, [("ok", (False, INVALID))])
                self.assertEqual(log, [])
                self.assertEqual(fake_calls, [])

    def test_xoc_off_retains_the_exact_request_and_rejects_other_outside_values(self):
        for current, outside in ((999000, 900000), (1999000, 1500000), (100000, 150000)):
            with self.subTest(current=current):
                rig = live_rig(lambda: FakeGpu(requested=current))
                result, log, fake_calls, now, _ = self.run_both(rig, steps(
                    bounds(), read_limit, set_mw(outside), set_mw(current), set_mw(321001), read_limit),
                    native_only=True)
                self.assertEqual(result[:2], [("ok", (200000, 550000)), ("ok", current)])
                self.assertFalse(result[2][1][0])
                self.assertTrue(result[3][1][0] and result[4][1][0])
                self.assertEqual(result[5], ("ok", 321001))
                self.assertEqual(now, 321001)
                self.assertEqual(len(sets(fake_calls)), 1)
                self.assertFalse(nvml_writes(log))

    def test_live_return_to_normal_does_not_depend_on_nvml_getter_or_setter(self):
        def nvml(power):
            power.read_status = 9
        rig = live_rig(lambda: FakeGpu(requested=800000))
        result, log, fake_calls, now, _ = self.run_native(rig, steps(read_limit, set_mw(321000)), nvml=nvml,
                                                        remove=(SET_LIMIT,))
        self.assertEqual(result[0], ("ok", 800000))
        self.assertTrue(result[1][1][0], result[1])
        self.assertEqual(len(sets(fake_calls)), 1)
        self.assertEqual(now, 321000)

    def test_normal_request_uses_live_path_when_nvml_capability_is_partial(self):
        for missing in ("getter", "setter", "both"):
            with self.subTest(missing=missing):
                remove = {"getter": (GET,), "setter": (SET_LIMIT,), "both": (GET, SET_LIMIT)}[missing]
                result, log, fake_calls, now, state = self.run_native(
                    live_rig(), steps(set_mw(322001)), remove=remove, pins=lambda fake: {fake.native_peer: 87000})
                self.assertTrue(result[0][1][0], result)
                self.assertEqual(now, 322001)
                self.assertEqual(len(sets(fake_calls)), 1)
                self.assertFalse(nvml_writes(log))
                self.assertFalse(has_command(fake_calls, 0x2080E61B))  # no pin re-application

    def test_live_failure_uses_one_compensation_and_never_falls_back_to_nvml(self):
        for event in ({"ignore": True}, {"rm": 0x55}, {"raise": RuntimeError("partial SET")}):
            with self.subTest(event=repr(event)):
                rig = LiveSetRig(FakeGpu, accepted=MODERN, recapture=True, configure=faults(((cp.SET, 1), event)))
                result, log, fake_calls, now, state = self.run_native(rig, steps(set_mw(600000), read_limit), xoc=True)
                (_, (ok, message)), read = result
                self.assertFalse(ok)
                self.assertTrue(message.startswith("live power request failed: "), message)
                self.assertIn("Original request restored and verified", message)
                self.assertEqual(len(sets(fake_calls)), 2)
                self.assertFalse(nvml_writes(log))
                self.assertEqual(now, 321000)
                self.assertEqual(state["last"]["requested_mw"], 321000)  # the verified readback

    def test_failed_live_rollback_is_reported_without_an_extra_nvml_write(self):
        rig = LiveSetRig(FakeGpu, accepted=MODERN, recapture=True,
                         configure=faults(((cp.SET, 1), {"rm": 0x55}), ((cp.SET, 2), {"ignore": True, "rm": 0x56})))
        result, log, fake_calls, now, state = self.run_native(rig, steps(set_mw(600000), read_limit), xoc=True)
        (_, (ok, message)), read = result
        self.assertFalse(ok)
        self.assertIn("restoration was not verified", message)
        self.assertEqual(len(sets(fake_calls)), 2)
        self.assertFalse(nvml_writes(log))
        self.assertEqual(read, ("ok", 600000))

    def test_transient_write_preflight_does_not_use_cached_capability_as_a_request(self):
        rig = live_rig(configure=faults(((cp.INFO, 3), {"nt": -1}), ((cp.INFO, 4), {"nt": -1})), recapture=True)
        result, log, fake_calls, *_ = self.run_native(rig, steps(bounds(), set_mw(600000)), xoc=True)
        self.assertEqual(result[0], ("ok", (1, 1999000)))
        (_, (ok, message)) = result[1]
        self.assertFalse(ok)
        self.assertTrue(message.startswith("live power request not available; no write issued: "), message)
        self.assertFalse(nvml_writes(log) or sets(fake_calls))

    def test_missing_nvml_getter_and_failed_live_probe_are_not_retried_by_route_selection(self):
        for target in (322000, 600000):
            with self.subTest(target=target):
                rig = live_rig(configure=faults(((cp.INFO, 1), {"nt": -1}), ((cp.INFO, 2), {"nt": -1})),
                               recapture=True)
                result, log, fake_calls, _, state = self.run_native(rig, steps(set_mw(target)), xoc=True,
                                                                 remove=(GET,))
                (_, (ok, message)), = result
                self.assertFalse(ok)
                self.assertIn("no write issued", message)
                # one live probe (its bounded transport recovery included), not retried by route selection
                self.assertEqual(state["counts"][cp.INFO], 2)
                self.assertFalse(nvml_writes(log) or sets(fake_calls))


# ---- currents a coupled board request derives above their own maximum (issue 103) ---------------

POLICY_SET = 0x2080E61B
# the generation's named-current descriptors {policy: (type, channel)} in power_layouts.cpp, by NVML
# architecture; Volta (5) has none there, and its row 13 here is only one more peer
NAMED_CURRENTS = {4: {13: (0x0B, 11)}, 5: {13: (0x0B, 11)}, 6: {13: (0x0B, 19)}, 7: {13: (0x0F, 19)},
                  8: {13: (0x0F, 19)}, 10: {13: (0x12, 13), 14: (0x12, 12)}}
NAMED_RANGES = {13: (150000, 190000, 400000), 14: (100000, 120000, 300000)}  # default, maximum, roomy maximum
MW_UNIT, MA_UNIT = 0, 1
NOMINAL = 321000  # the fake's original board request, from which its peers are derived
COUPLED = ("power request configured to 600 W; the driver may recalculate other policies; "
           "downstream power/current limits can be lower")
RETURNED = "returned current policies above their own maximum to it: "
THROTTLE = "; the card may throttle under load"
HOLD = "a refused request can hold the clock down until the driver accepts one"
REPAIRED_ARCHES = (4, 8, 10)  # Pascal, Ada, Blackwell: not excluded from the repair
SECOND_PEER = {3: (MA_UNIT, 9, 12, 1000, 30000, 35000)}  # a second unnamed mA peer, returned after 2


def derived_peers(arch, *, roomy=False):
    """{policy: (unit, type, channel, minimum, default, maximum)}: an unnamed mA peer (2), a watt peer
    (7), an mA peer that stays within its range (8) and the generation's named currents (13, and 14
    on Blackwell). The ranges are not any measured board's; roomy maxima are not crossed by a 600 W
    request."""
    peers = {2: (MA_UNIT, 3, 12, 1000, 20000, 60000 if roomy else 23000),
             7: (MW_UNIT, 10, 12, 1000, 80000, 200000 if roomy else 85000),
             8: (MA_UNIT, 4, 12, 1000, 10000, 40000)}
    for policy, (kind, channel) in NAMED_CURRENTS[arch].items():
        default, maximum, spacious = NAMED_RANGES[policy]
        peers[policy] = (MA_UNIT, kind, channel, 1000, default, spacious if roomy else maximum)
    return peers


def derive(default, mw):
    return default * mw // NOMINAL


def named_derived(arch, mw=600000):
    """The named currents' derived requests at mw: {policy: request}, each above its maximum at 600 W."""
    return {policy: derive(NAMED_RANGES[policy][0], mw) for policy in NAMED_CURRENTS[arch]}


class DerivedPeersGpu(PeerCoupledGpu):
    """PeerCoupledGpu on a chosen generation whose board request re-derives every peer request by
    linear extrapolation from the board value, unclamped to the peer's own range. start: the board
    request it starts at, its peers derived from it. fixed: {policy: request} kept, not derived.
    table_faults: how many policy-table INFO GETs fail with table_event (NTSTATUS -1 by default),
    after the first table_skip of them; they are counted from the first board SET, or from the
    start with before_set (a fresh match has no board SET). The controller's own INFO follows its
    ROLE_INFO and is not counted. moves: {policy: (peer, request)}: the first single-policy SET of
    policy also sets peer's request, as a driver that re-derives a peer from it. retype: {read:
    (policy, type)}: before that counted table read, policy's INFO and CONTROL records take this
    type, as a driver that identifies the row differently from then on."""

    def __init__(self, arch=8, *, peers=None, start=None, table_faults=0, fixed=None, table_event=None,
                 table_skip=0, before_set=False, moves=None, retype=None):
        super().__init__()
        self.architecture = arch
        self.peer_requests = {}  # ModernCoupledGpu's two-value derivation is replaced below
        self.peer_rows = derived_peers(arch) if peers is None else peers
        self.fixed = dict(fixed or {})
        self.table_faults, self.table_reads, self.after_role = table_faults, 0, False
        self.table_event, self.table_skip = dict(table_event or {"nt": -1}), table_skip
        self.before_set, self.moves, self.retype = before_set, dict(moves or {}), dict(retype or {})
        for policy, (unit, kind, channel, minimum, default, maximum) in self.peer_rows.items():
            self.native_mask |= 1 << policy
            at = cp.NATIVE_INFO_BASE + policy * cp.NATIVE_INFO_STRIDE
            self.native_info[at:at + 7] = bytes([0x30, 0x12, 0x23, 0x34, kind, channel, unit])
            struct.pack_into("<III", self.native_info, at + 8, minimum, default, maximum)
            row = cp.NATIVE_CONTROL_BASE + policy * cp.NATIVE_CONTROL_STRIDE
            put(self.native_control, row, kind)
            self.native_control[row + 13] = 0xA7
        put(self.native_info, 4, self.native_mask)
        put(self.native_control, 16, self.native_mask)
        self._update(self.original if start is None else start)

    def _update(self, value):
        super()._update(value)
        fixed = getattr(self, "fixed", {})
        for policy, (*_, default, _maximum) in getattr(self, "peer_rows", {}).items():
            put(self.native_control, cp.NATIVE_CONTROL_BASE + policy * cp.NATIVE_CONTROL_STRIDE + 4,
                fixed.get(policy, derive(default, value)))

    def _legacy_clk_escape(self, packet, fields):
        command = int(packet[14])
        if command == cp.ROLE_INFO:
            self.after_role = True
        elif command == cp.NATIVE_INFO:
            if not self.after_role and (self.counts[cp.SET] or self.before_set):
                self.table_reads += 1
                if self.table_reads in self.retype:
                    policy, kind = self.retype.pop(self.table_reads)
                    self.native_info[cp.NATIVE_INFO_BASE + policy * cp.NATIVE_INFO_STRIDE + 4] = kind
                    put(self.native_control, cp.NATIVE_CONTROL_BASE + policy * cp.NATIVE_CONTROL_STRIDE, kind)
                if self.table_faults and self.table_reads > self.table_skip:
                    self.table_faults -= 1
                    self.faults[(command, self.counts[command] + 1)] = dict(self.table_event)
            self.after_role = False
        status = super()._legacy_clk_escape(packet, fields)
        if command == POLICY_SET and self.peer_writes[-1][0] in self.moves:
            peer, request = self.moves.pop(self.peer_writes[-1][0])
            put(self.native_control, cp.NATIVE_CONTROL_BASE + peer * cp.NATIVE_CONTROL_STRIDE + 4, request)
        return status

    def requests(self):
        return {policy: cp._u32(self.native_control, cp.NATIVE_CONTROL_BASE + policy * cp.NATIVE_CONTROL_STRIDE + 4)
                for policy in self.peer_rows}


def derived_rig(arch=8, configure=None, **fake):
    return LiveSetRig(lambda: DerivedPeersGpu(arch, **fake), configure=configure, accepted=COUPLED_ACCEPTED,
                      recapture=True)


def board_sets(*requests, extra=None):
    """One (set_power_limit_mw's result, every policy write so far, the peers' requests) per request;
    extra(side, fake) is appended after them."""
    def action(side, power):
        fake = power.model()
        out = []
        for mw in requests:
            out.append((side.gpu.set_power_limit_mw(mw), list(fake.peer_writes), fake.requests()))
        if extra:
            out.append(extra(side, fake))
        return out
    return action


class DerivedCurrentTests(LiveCase):
    """Issue 103: a coupled (v30) board request makes the driver re-derive its peers' requests without
    clamping them to their own ranges. The core reads the policy table after every coupled live SET
    (after the pin re-application) and on a fresh match on that route, which can write policies, and
    returns every unnamed mA policy above its own maximum to that maximum, pinned or not: the write
    adds no pin and leaves the pins map as it was. The generation's named currents (a descriptor's
    index and type, in mA, on any channel) keep the driver's value, and get_current_limits reads them
    as the confirmed derived clamp. The evidence is one Pascal adapter, where only unnamed peers above
    their maxima collapsed a reported power limit; the rule is by role on every repaired generation.
    Turing and Ampere are excluded as whole generations: there an extended request's derived
    above-maximum currents are documented operative headroom, qualified as observations; nothing was
    measured there for issue 103. Watt policies stay as derived. A first table read that fails for a
    non-transient reason is not a failure; a first read still transient after the bounded retry, any
    failed re-read once an unnamed current above its maximum was found, or a failed write makes ok
    False and keeps the board request. The ranges, identities and generations here are alternates,
    not one measured adapter's."""

    def assert_named_kept(self, arch, after, mw=600000):
        """Every named current of arch holds the request the driver derived at mw (above its maximum)."""
        self.assertEqual({policy: after[policy] for policy in NAMED_CURRENTS[arch]}, named_derived(arch, mw))

    def test_no_current_above_its_maximum_writes_no_policy(self):
        for arch in REPAIRED_ARCHES:
            with self.subTest(arch=arch):
                rig = derived_rig(arch, peers=derived_peers(arch, roomy=True))
                result, log, fake_calls, now, _ = self.run_native(
                    rig, board_sets(600000, extra=lambda _side, fake: fake.table_reads), xoc=True)
                ((ok, message), writes, after), reads = result
                self.assertEqual((ok, message), (True, COUPLED))
                self.assertFalse(writes or has_command(fake_calls, POLICY_SET))
                self.assertGreaterEqual(reads, 1)  # the table was read after the SET and found nothing
                self.assertEqual(after[2], derive(20000, 600000))
                self.assertEqual(now, 600000)

    def test_unnamed_currents_above_their_maximum_return_to_it_without_a_pin(self):
        for arch in REPAIRED_ARCHES:
            with self.subTest(arch=arch):
                rig = derived_rig(arch)
                result, log, fake_calls, now, state = self.run_native(rig, board_sets(600000, 321000), xoc=True)
                ((ok, message), writes, after), ((back_ok, back), back_writes, nominal) = result
                self.assertTrue(ok, message)
                self.assertEqual(message, COUPLED + "; " + RETURNED + "policy 2 to 23 A")
                # the unnamed current once, to its own maximum; the named currents (both rails on
                # Blackwell) keep the request the driver derived, above their maxima
                self.assertEqual(writes, [(2, 23000)])
                self.assertEqual(after[2], 23000)
                self.assert_named_kept(arch, after)
                # a watt peer above its own maximum and a current within its range stay as derived
                self.assertEqual(after[7], derive(80000, 600000))
                self.assertGreater(after[7], 85000)
                self.assertEqual(after[8], derive(10000, 600000))
                self.assertEqual(state["pins"], {})  # the repair adds no pin: the nominal request re-derives them all
                self.assertEqual(back, "power request configured to 321 W; the driver may recalculate other "
                                       "policies; downstream power/current limits can be lower")
                self.assertTrue(back_ok)
                self.assertEqual(back_writes, writes)
                self.assertEqual(nominal, {p: row[4] for p, row in derived_peers(arch).items()})
                self.assertEqual(now, 321000)
                self.assertFalse(nvml_writes(log))

    def test_only_named_currents_above_their_maximum_write_nothing(self):
        # Every unnamed peer stays inside its range: nothing is written and the message is the board
        # request's alone, after a board SET (XOC) or on a fresh match, with or without a transient
        # table read before the repair.
        for arch in REPAIRED_ARCHES:
            tight = derived_peers(arch)
            peers = {**derived_peers(arch, roomy=True), **{p: tight[p] for p in NAMED_CURRENTS[arch]}}
            for xoc in (True, False):
                for transient in (0, 1):
                    with self.subTest(arch=arch, xoc=xoc, transient=transient):
                        rig = derived_rig(arch, peers=peers, table_faults=transient, before_set=not xoc,
                                          start=None if xoc else 600000)
                        result, _, fake_calls, now, _ = self.run_native(
                            rig, board_sets(600000, extra=lambda _side, fake: fake.table_reads), xoc=xoc)
                        ((ok, message), writes, after), reads = result
                        self.assertEqual((ok, message),
                                         (True, COUPLED if xoc else "power request already configured to 600 W"))
                        self.assertFalse(writes or has_command(fake_calls, POLICY_SET))
                        self.assert_named_kept(arch, after)
                        self.assertGreater(reads, transient)  # read (again after the transient one)
                        self.assertEqual(len(sets(fake_calls)), 1 if xoc else 0)
                        self.assertEqual(now, 600000)

    def test_a_pinned_current_keeps_its_pin(self):
        rig = derived_rig(8, peers={**derived_peers(8), **SECOND_PEER})
        result, _, _, now, state = self.run_native(rig, board_sets(600000), xoc=True, pins={2: 21000})
        ((ok, message), writes, after), = result
        self.assertTrue(ok, message)
        # the re-applied pin puts policy 2 back inside its range, so only the other unnamed peer is returned
        self.assertEqual(writes, [(2, 21000), (3, 35000)])
        self.assertEqual((after[2], after[3]), (21000, 35000))
        self.assert_named_kept(8, after)
        self.assertEqual(state["pins"], {2: 21000})
        self.assertEqual(message, COUPLED + "; the driver recalculated policies 2; re-applied your values; " +
                         RETURNED + "policy 3 to 35 A")
        self.assertEqual(now, 600000)

    def test_a_current_whose_pin_failed_returns_to_its_maximum(self):
        rig = derived_rig(8, configure=faults(((POLICY_SET, 1), {"rm": 0x1F, "ignore": True})))
        result, _, _, now, state = self.run_native(rig, board_sets(600000, 600000), xoc=True, pins={2: 21000})
        ((ok, message), writes, after), ((again_ok, again), again_writes, again_after) = result
        self.assertFalse(ok)  # the pin failure is still reported
        self.assertIn("; the driver recalculated policies 2; re-applying your values FAILED: policy 2: ", message)
        self.assertTrue(message.endswith("; " + RETURNED + "policy 2 to 23 A"), message)
        # after the refusal, the in-range current 8 is re-sent unchanged before the repair
        self.assertIn("; original limit unchanged and verified; policy 8 re-sent unchanged and verified, since "
                      + HOLD + "; ", message)
        # The refused pin is retained. The repair can still write the row's legal maximum.
        self.assertEqual(writes, [(2, 21000), (8, derive(10000, 600000)), (2, 23000)])
        self.assertEqual(after[2], 23000)
        self.assert_named_kept(8, after)
        # the pins map is unchanged, so the next board SET re-applies the user's value
        self.assertEqual(state["pins"], {2: 21000})
        self.assertEqual((again_ok, again), (True, COUPLED + "; the driver recalculated policies 2; re-applied "
                                                           "your values"))
        self.assertEqual(again_writes[len(writes):], [(2, 21000)])
        self.assertEqual(again_after[2], 21000)
        self.assert_named_kept(8, again_after)
        self.assertEqual(now, 600000)

    def test_a_fresh_match_returns_a_pinned_current_above_its_maximum(self):
        # a fresh match re-applies no pin: the pinned row above its maximum returns to that maximum
        result, _, fake_calls, now, state = self.run_native(derived_rig(10, start=600000), board_sets(600000),
                                                            xoc=False, pins={2: 21000})
        ((ok, message), writes, after), = result
        self.assertEqual((ok, message), (True, "power request already configured to 600 W; " + RETURNED +
                                         "policy 2 to 23 A"))
        self.assertEqual(writes, [(2, 23000)])
        self.assertEqual(after[2], 23000)
        self.assert_named_kept(10, after)  # both Blackwell named currents
        self.assertEqual(sets(fake_calls), [])  # no board SET
        self.assertEqual(state["pins"], {2: 21000})
        self.assertEqual(now, 600000)

    def test_rows_that_are_not_self_consistent_are_left_alone(self):
        # 9: its default lies above its own maximum. 10: its CONTROL type differs from INFO and STATUS.
        # 11: it holds the 0xFFFFFFFF sentinel. 12: its range is 0/0/0 with a non-zero request.
        # The controller's read-back refuses a board SET that moves such a row, so each holds a request
        # above its maximum that the board request does not re-derive.
        peers = {**derived_peers(8), 9: (MA_UNIT, 5, 12, 1000, 30000, 25000),
                 10: (MA_UNIT, 6, 12, 1000, 20000, 23000), 11: (MA_UNIT, 7, 12, 1000, 20000, 23000),
                 12: (MA_UNIT, 8, 12, 0, 0, 0)}
        mismatch = cp.NATIVE_CONTROL_BASE + 10 * cp.NATIVE_CONTROL_STRIDE
        rig = derived_rig(8, configure=lambda fake: put(fake.native_control, mismatch, 7), peers=peers,
                          fixed={9: 30000, 10: 30000, 11: 0xFFFFFFFF, 12: 30000})
        result, _, _, now, _ = self.run_native(rig, board_sets(600000), xoc=True)
        ((ok, message), writes, after), = result
        self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + "policy 2 to 23 A"))
        self.assertEqual(writes, [(2, 23000)])
        self.assertEqual((after[9], after[10], after[11], after[12]), (30000, 30000, 0xFFFFFFFF, 30000))
        self.assert_named_kept(8, after)
        self.assertEqual(now, 600000)

    def test_a_named_current_on_another_channel_is_left_alone(self):
        # A channel that differs from the descriptor only relabels the named current (as state()
        # does): it is still named, so it keeps the driver's value and is read as the confirmed clamp
        # under its channel label, while the unnamed peer is still returned.
        def currents(side, _fake):
            return {row["policy"]: (row["label"], row["requested_ma"]) for row in side.gpu.get_current_limits()}
        for arch in REPAIRED_ARCHES:
            with self.subTest(arch=arch):
                peers = derived_peers(arch)
                for policy in NAMED_CURRENTS[arch]:
                    unit, kind, channel, *rest = peers[policy]
                    peers[policy] = (unit, kind, channel + 1, *rest)
                result, _, _, now, _ = self.run_native(derived_rig(arch, peers=peers),
                                                       board_sets(600000, extra=currents), xoc=True)
                ((ok, message), writes, after), rows = result
                self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + "policy 2 to 23 A"))
                self.assertEqual(writes, [(2, 23000)])
                self.assert_named_kept(arch, after)
                self.assertEqual(rows, {p: (f"Policy {p} current (channel {peers[p][2]})", request)
                                        for p, request in named_derived(arch).items()})
                self.assertEqual(now, 600000)

    def test_naming_follows_the_generations_descriptors(self):
        # By role, not by index: a row at a named index with another type, and a row at an index only
        # another generation names, are unnamed peers and are returned; a Blackwell table that lacks
        # its second named current still leaves the first as derived.
        other_type = {**derived_peers(8), 13: (MA_UNIT, 0x0B, 19, 1000, 150000, 190000)}  # Pascal's type on Ada
        rail = {**derived_peers(4), 14: (MA_UNIT, 0x12, 12, 1000, 100000, 120000)}  # Blackwell's rail 14 on Pascal
        only_core = {p: row for p, row in derived_peers(10).items() if p != 14}
        for name, arch, peers, expected, kept in (
                ("another type at the named index", 8, other_type, [(2, 23000), (13, 190000)], {}),
                ("an index another generation names", 4, rail, [(2, 23000), (14, 120000)], named_derived(4)),
                ("blackwell", 10, derived_peers(10), [(2, 23000)], named_derived(10)),
                ("blackwell without its second rail", 10, only_core, [(2, 23000)], {13: named_derived(10)[13]})):
            with self.subTest(name):
                result, _, _, now, _ = self.run_native(derived_rig(arch, peers=peers), board_sets(600000), xoc=True)
                ((ok, message), writes, after), = result
                returned = ", ".join(f"policy {p} to {v // 1000:g} A" for p, v in expected)
                self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + returned))
                self.assertEqual(writes, expected)
                self.assertEqual({p: after[p] for p in kept}, kept)
                self.assertEqual(now, 600000)

    def test_the_named_currents_are_read_as_the_confirmed_derived_clamp(self):
        # After the repair the named currents above their maxima are rows of get_current_limits (the
        # fresh paired confirmation agrees), not invalid records: no read error.
        def currents(side, _fake):
            return {row["policy"]: row for row in side.gpu.get_current_limits()}, side.gpu._current_limit_read_error
        for arch in REPAIRED_ARCHES:
            with self.subTest(arch=arch):
                result, _, _, now, _ = self.run_native(derived_rig(arch), board_sets(600000, extra=currents), xoc=True)
                ((ok, message), writes, after), (rows, read_error) = result
                self.assertEqual((ok, writes), (True, [(2, 23000)]))
                self.assertEqual(read_error, "")
                self.assertEqual({p: (row["requested_ma"], row["limit_ma"], row["maximum_ma"]) for p, row in rows.items()},
                                 {p: (request, request, NAMED_RANGES[p][1]) for p, request in named_derived(arch).items()})
                self.assertEqual(now, 600000)

    def test_a_named_current_above_its_maximum_under_an_ordinary_board_request(self):
        # The named current held above its maximum (fixed: the driver does not re-derive it) once the
        # board request is back inside its ordinary range: the repair leaves it, and the confirmation
        # refuses it (the board request is not above its maximum), so it is an invalid current record.
        def currents(side, _fake):
            return [row["policy"] for row in side.gpu.get_current_limits()], side.gpu._current_limit_read_error
        result, _, _, now, _ = self.run_native(derived_rig(4, fixed={13: 250000}),
                                               board_sets(600000, NOMINAL, extra=currents), xoc=True)
        ((ok, message), _, _), ((back_ok, back), writes, after), (rows, read_error) = result
        self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + "policy 2 to 23 A"))
        self.assertEqual((back_ok, back), (True, "power request configured to 321 W; the driver may recalculate "
                                                 "other policies; downstream power/current limits can be lower"))
        self.assertEqual(writes, [(2, 23000)])  # policy 13 is never written
        self.assertEqual(after[13], 250000)
        self.assertEqual((rows, read_error), ([], "policy 13: invalid current record (type=0xB, channel=11, unit=1, "
                                                  "min/default/max=1000/150000/190000)"))
        self.assertEqual(now, NOMINAL)

    def test_turing_and_ampere_keep_the_confirmed_derived_clamp(self):
        def currents(side, _fake):
            return {row["policy"]: row for row in side.gpu.get_current_limits()}
        for arch in (6, 7):
            with self.subTest(arch=arch):
                result, _, fake_calls, now, _ = self.run_native(derived_rig(arch),
                                                                board_sets(600000, extra=currents), xoc=True)
                ((ok, message), writes, after), rows = result
                self.assertEqual((ok, message), (True, COUPLED))
                self.assertFalse(writes or has_command(fake_calls, POLICY_SET))
                self.assertEqual(after[2], derive(20000, 600000))
                # the named current above its maximum is still read as the confirmed derived clamp
                self.assertEqual(rows[13]["requested_ma"], derive(150000, 600000))
                self.assertEqual(rows[13]["maximum_ma"], 190000)
                self.assertEqual(now, 600000)

    def test_a_generation_without_a_current_profile_reads_no_table(self):
        rig = derived_rig(5)  # Volta: no current-policy generation profile
        result, _, fake_calls, now, _ = self.run_native(
            rig, board_sets(600000, extra=lambda _side, fake: fake.table_reads), xoc=True)
        ((ok, message), writes, after), reads = result
        self.assertEqual((ok, message, writes, reads), (True, COUPLED, [], 0))
        self.assertEqual(now, 600000)

    def test_a_refused_repair_is_reported_and_keeps_the_board_request(self):
        for arch in (4, 10):
            with self.subTest(arch=arch):
                rig = derived_rig(arch, configure=faults(((POLICY_SET, 1), {"rm": 0x1F, "ignore": True})),
                                  peers={**derived_peers(arch), **SECOND_PEER})
                result, _, _, now, state = self.run_native(rig, board_sets(600000), xoc=True)
                ((ok, message), writes, after), = result
                self.assertFalse(ok)
                self.assertTrue(message.startswith(COUPLED + "; " + RETURNED + "policy 3 to 35 A; "), message)
                self.assertIn("returning policy 2 to its maximum 23 A FAILED (policy 2: policy request failed "
                              "(NTSTATUS 0, RM 0x1F); direct restoration skipped: previous current exceeded its "
                              "reported maximum; original limit unchanged and verified; policy 8 re-sent unchanged "
                              "and verified, since " + HOLD + ")", message)
                self.assertTrue(message.endswith(THROTTLE), message)
                # The in-range current 8 is re-sent unchanged after the refusal (3 is above its maximum
                # then), and the repair continues with the other unnamed current.
                self.assertEqual(writes, [(2, 23000), (8, derive(10000, 600000)), (3, 35000)])
                self.assertEqual((after[2], after[3]), (derive(20000, 600000), 35000))
                self.assert_named_kept(arch, after)
                self.assertEqual(now, 600000)  # the board request is not rolled back
                self.assertEqual(state["pins"], {})

    def test_a_transient_table_read_is_retried_before_the_repair(self):
        for arch in REPAIRED_ARCHES:
            with self.subTest(arch=arch):
                result, _, _, now, _ = self.run_native(
                    derived_rig(arch, table_faults=1), board_sets(600000, extra=lambda _side, fake: fake.table_reads),
                    xoc=True)
                ((ok, message), writes, after), reads = result
                self.assertTrue(ok, message)
                self.assertTrue(message.endswith(RETURNED + "policy 2 to 23 A"), message)
                self.assertEqual(writes, [(2, 23000)])
                self.assert_named_kept(arch, after)
                self.assertGreater(reads, 1)
                self.assertEqual(now, 600000)

    def test_an_unreadable_table_fails_without_undoing_the_board_request(self):
        result, _, fake_calls, now, _ = self.run_native(
            derived_rig(8, table_faults=1000), board_sets(600000, extra=lambda _side, fake: fake.table_reads),
            xoc=True)
        ((ok, message), writes, after), reads = result
        self.assertFalse(ok)
        self.assertTrue(message.startswith(COUPLED + "; current policies could not be checked against their own "
                                           "maximum ("), message)
        self.assertTrue(message.endswith(THROTTLE), message)
        self.assertFalse(writes or has_command(fake_calls, POLICY_SET))
        self.assertTrue(1 < reads <= 3, reads)  # a bounded retry
        self.assertEqual(after[2], derive(20000, 600000))
        self.assertEqual(now, 600000)

    def test_a_table_this_layout_cannot_read_is_not_a_failure(self):
        # The policy-table INFO GET refused for its size (RM 0x3A): an unsupported table, read once
        # (not retried) and not a failure, whether or not a current lies above its maximum, after a
        # board SET (XOC) or on a fresh match. Unseeded, the layout probe finds no layout the driver
        # takes; seeded by an earlier read, the chosen layout's INFO GET is refused.
        def seeded_sets(seeded):
            action = board_sets(600000, extra=lambda _side, fake: fake.table_reads)
            def run(side, power):
                if seeded:
                    side.gpu.get_current_limits()  # stores the layout choice (two reads: probe and INFO)
                return action(side, power)
            return run
        for arch in REPAIRED_ARCHES:
            for roomy in (True, False):
                for xoc in (True, False):
                    for seeded in (False, True):
                        with self.subTest(arch=arch, roomy=roomy, xoc=xoc, seeded=seeded):
                            skip = 2 if seeded and not xoc else 0  # the seeding read, counted without a SET
                            rig = derived_rig(arch, peers=derived_peers(arch, roomy=roomy), table_faults=1000,
                                              table_event={"rm": 0x3A}, table_skip=skip, before_set=not xoc,
                                              start=None if xoc else 600000)
                            result, _, fake_calls, now, _ = self.run_native(rig, seeded_sets(seeded), xoc=xoc)
                            ((ok, message), writes, after), reads = result
                            self.assertEqual((ok, message),
                                             (True, COUPLED if xoc else "power request already configured to 600 W"))
                            self.assertFalse(writes or has_command(fake_calls, POLICY_SET))
                            self.assertEqual(reads, skip + 1)  # the repair's read, once
                            self.assertEqual(len(sets(fake_calls)), 1 if xoc else 0)
                            self.assertEqual(after[2], derive(20000, 600000))  # left as derived
                            self.assertEqual(now, 600000)

    def test_a_peer_a_repair_write_moves_is_judged_again(self):
        # writing policy 2 makes the driver re-derive another policy: an unnamed peer moved into its
        # own range is neither written nor named, one still above its maximum is returned to it, and a
        # named current moved elsewhere above its maximum keeps the driver's value
        for arch, moves, expected in ((4, {2: (3, 30000)}, [(2, 23000)]), (10, {2: (3, 35000)}, [(2, 23000)]),
                                      (8, {2: (3, 40000)}, [(2, 23000), (3, 35000)]),
                                      (8, {2: (13, 250000)}, [(2, 23000), (3, 35000)])):
            moved_policy, moved = moves[2]
            with self.subTest(arch=arch, moved_policy=moved_policy, moved=moved):
                rig = derived_rig(arch, peers={**derived_peers(arch), **SECOND_PEER}, moves=moves)
                result, _, _, now, _ = self.run_native(rig, board_sets(600000), xoc=True)
                ((ok, message), writes, after), = result
                named = ", ".join(f"policy {p} to {v // 1000:g} A" for p, v in expected)
                self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + named))
                self.assertEqual(writes, expected)
                self.assertEqual(after[2], 23000)
                self.assertEqual(after[moved_policy], dict(expected).get(moved_policy, moved))
                self.assertEqual(now, 600000)

    def test_a_row_named_at_the_re_read_is_left_alone(self):
        # The rule applies at both judging points: policy 13 is first read with a type no descriptor
        # has (an unnamed candidate), then, at the re-read before its write (the fifth table read: the
        # repair's probe and INFO GET, policy 2's read and read-back), with Ada's named-current type.
        peers = {**derived_peers(8), 13: (MA_UNIT, 0x21, 19, 1000, 150000, 190000)}
        for retype, expected in (({5: (13, 0x0F)}, [(2, 23000)]), ({}, [(2, 23000), (13, 190000)])):
            with self.subTest(retype=retype):
                rig = derived_rig(8, peers=peers, retype=retype)
                result, _, _, now, _ = self.run_native(
                    rig, board_sets(600000, extra=lambda _side, fake: fake.table_reads), xoc=True)
                ((ok, message), writes, after), reads = result
                returned = ", ".join(f"policy {p} to {v // 1000:g} A" for p, v in expected)
                self.assertEqual((ok, message), (True, COUPLED + "; " + RETURNED + returned))
                self.assertEqual(writes, expected)
                self.assertEqual(after[13], derive(150000, 600000) if retype else 190000)
                self.assertEqual(reads, 5 if retype else 7)
                self.assertEqual(now, 600000)

    def test_a_failed_read_between_repair_writes_stops_there(self):
        # Table reads after the SET: the repair's (the layout probe and the INFO GET), then policy 2's
        # write (its read and read-back); the re-check before policy 3 (the second unnamed peer) fails.
        # Still transient after the retry, or refused for its size (RM 0x3A, read once): once a current
        # above its maximum was found, an unchecked re-read stops the pass and fails. Either way policy
        # 2 stays named as returned and 3 is not written; the named current is never a candidate.
        unchecked_note = "; current policies could not be checked against their own maximum ("
        for event, retried in (({"nt": -1}, True), ({"rm": 0x3A}, False)):
            with self.subTest(event=event):
                rig = derived_rig(8, peers={**derived_peers(8), **SECOND_PEER}, table_faults=1000, table_skip=4,
                                  table_event=event)
                result, _, _, now, _ = self.run_native(
                    rig, board_sets(600000, extra=lambda _side, fake: fake.table_reads), xoc=True)
                ((ok, message), writes, after), reads = result
                prefix = COUPLED + "; " + RETURNED + "policy 2 to 23 A"
                self.assertFalse(ok)
                self.assertTrue(message.startswith(prefix + unchecked_note), message)
                self.assertTrue(message.endswith(THROTTLE), message)
                self.assertEqual(message.count(THROTTLE), 1, message)
                self.assertNotIn("policy 3", message)
                self.assertNotIn("policy 13", message)
                if retried:
                    self.assertTrue(5 < reads <= 7, reads)  # a bounded retry
                else:
                    self.assertEqual(reads, 5)  # not retried
                self.assertEqual(writes, [(2, 23000)])
                self.assertEqual((after[2], after[3]), (23000, derive(30000, 600000)))
                self.assert_named_kept(8, after)
                self.assertEqual(now, 600000)

    def test_the_same_request_again_repairs_a_card_left_above_its_maximum(self):
        for xoc in (True, False):
            with self.subTest(xoc=xoc):
                rig = derived_rig(4, start=600000)
                result, _, fake_calls, now, _ = self.run_native(rig, board_sets(600000), xoc=xoc)
                ((ok, message), writes, after), = result
                self.assertTrue(ok, message)
                self.assertEqual(writes, [(2, 23000)])
                self.assertTrue(message.endswith("; " + RETURNED + "policy 2 to 23 A"), message)
                self.assert_named_kept(4, after)
                # with XOC off the configured request is a fresh match: no board SET, still repaired
                self.assertEqual(len(sets(fake_calls)), 1 if xoc else 0)
                if not xoc:
                    self.assertTrue(message.startswith("power request already configured to 600 W; "), message)
                self.assertEqual(now, 600000)

    def test_nvbackend_does_not_repair(self):
        # Recorded divergence: nvbackend.set_power_limit_mw leaves the derived currents above their own
        # maximum; the shipping C++ core returns the unnamed ones (Python is not changed).
        rig = derived_rig(4)
        python, _, python_calls, python_now, _ = self.run_both(rig, board_sets(600000), xoc=True, python_only=True)
        ((ok, message), writes, after), = python
        self.assertEqual((ok, message), (True, COUPLED))
        self.assertFalse(writes or has_command(python_calls, POLICY_SET))
        self.assertEqual((after[2], after[13]), (derive(20000, 600000), derive(150000, 600000)))
        self.assertEqual(python_now, 600000)
        core, *_ = self.run_native(rig, board_sets(600000), xoc=True)
        self.assertEqual(core[0][1], [(2, 23000)])
        self.assertEqual(core[0][2][13], derive(150000, 600000))

    def test_nvbackend_does_not_read_a_derived_named_current_on_other_generations(self):
        # Recorded divergence: nvbackend consults the derived-clamp confirmation on Turing and Ampere
        # only, so after the same extended request Pascal's named current above its maximum is an
        # invalid current record there; the core reads it as the confirmed clamp (Python is not changed).
        def currents(side, _fake):
            return ([(row["policy"], row["requested_ma"]) for row in side.gpu.get_current_limits()],
                    side.gpu._current_limit_read_error)
        rig = derived_rig(4)
        python, *_ = self.run_both(rig, board_sets(600000, extra=currents), xoc=True, python_only=True)
        self.assertEqual(python[1], ([], "policy 13: invalid current record (type=0xB, channel=11, unit=1, "
                                         "min/default/max=1000/150000/190000)"))
        core, *_ = self.run_native(rig, board_sets(600000, extra=currents), xoc=True)
        self.assertEqual(core[1], ([(13, derive(150000, 600000))], ""))


class TelemetryTests(LiveCase):
    """nvbackend's _read_power calls read_power_limit_mw inside the sweep (NVML up): the live fallback,
    its RM escapes and its bookkeeping run there, on both sides."""

    def test_the_sweep_falls_back_to_the_live_request(self):
        result, log, fake_calls, _, state = self.run_both(live_rig(lambda: FakeGpu(requested=800000)), steps(tick),
                                                          nvml=failing_getter)
        self.assertEqual(result, [("ok", 800000)])
        self.assertEqual(state["last"]["requested_mw"], 800000)
        self.assertTrue(has_command(fake_calls, cp.INFO))

    def test_the_sweep_uses_nvml_without_an_escape(self):
        result, log, fake_calls, *_ = self.run_both(live_rig(), steps(tick))
        self.assertEqual(result, [("ok", 321000)])
        self.assertEqual(fake_calls, [])

    def test_a_live_sweep_back_fills_static_and_later_calls_read_alike(self):
        # NVML's getter failing, NVAPI live, static pl_* None (or absent): the sweep's live read
        # fills self.static on both sides, so the bounds and the set that follow (getter restored)
        # see the same statics and issue the same reads
        for static in (NONE_STATIC, {}):
            for after in (bounds(), set_mw(322000)):
                with self.subTest(static=static, after=after):
                    result, log, fake_calls, now, state = self.run_native(
                        live_rig(lambda: FakeGpu(requested=321000)), steps(tick, statics_now, heal, after, statics_now),
                        nvml=failing_getter, static=static)
                    self.assertEqual(result[0], ("ok", 321000))
                    self.assertEqual(result[1], ("ok", {"pl_min_mw": 200000, "pl_def_mw": 321000, "pl_max_mw": 550000}))
                    self.assertTrue(result[3][1])
                    self.assertEqual(result[4], result[1])

    def test_a_failed_live_sweep_leaves_static_none(self):
        rig = live_rig(lambda: FakeGpu(requested=321000),
                       configure=faults(((cp.INFO, 1), {"nt": -1}), ((cp.INFO, 2), {"nt": -1})), recapture=True)
        result, log, fake_calls, now, state = self.run_both(rig, steps(tick, statics_now), nvml=failing_getter,
                                                            static=NONE_STATIC)
        self.assertEqual(result, [("ok", None), ("ok", NONE_STATIC)])
        self.assertEqual(state["static"], NONE_STATIC)

    def test_a_readable_getter_neither_reads_live_nor_back_fills(self):
        result, log, fake_calls, now, state = self.run_both(live_rig(), steps(tick, statics_now), static=NONE_STATIC)
        self.assertEqual(result, [("ok", 321000), ("ok", NONE_STATIC)])
        self.assertEqual(fake_calls, [])

    def test_a_key_cleared_after_a_live_sweep_stays_none_through_an_nvml_sweep(self):
        def clear(gpu, _power):
            gpu.static["pl_def_mw"] = None
        result, log, fake_calls, now, state = self.run_both(
            live_rig(lambda: FakeGpu(requested=321000)), steps(tick, clear, heal, tick, statics_now),
            nvml=failing_getter, static=NONE_STATIC)
        self.assertEqual(result[3], ("ok", 321000))
        self.assertEqual(result[4], ("ok", {"pl_min_mw": 200000, "pl_def_mw": None, "pl_max_mw": 550000}))


NONE_STATIC = {"pl_min_mw": None, "pl_def_mw": None, "pl_max_mw": None}


def tick(gpu, _power):
    """One telemetry sweep's pl_requested_mw (nvbackend's _read_power on the twin)."""
    if isinstance(gpu, native.Gpu):
        return gpu.read().get("pl_requested_mw")
    d = {}
    gpu._read_power(d)
    return d.get("pl_requested_mw")


def statics_now(gpu, _power):
    return {key: gpu.static.get(key) for key in PL}


def failing_getter(power):
    power.read_status = 9


def heal(_gpu, power):
    power.read_status = 0


def policies(gpu, _power):
    rows, error = gpu.read_power_policies()
    return [(r["policy"], r["board"], r["maybe_board"], r.get("writable"), r.get("requested")) for r in rows], error


class PowerPoliciesReaderTests(LiveCase):
    """read_power_policies with the REAL read_power_limit_mw on both sides (the native inputs callback
    calls the binding's, which runs dc_pl_read): the board candidate, _board_policy, the rows and
    the statics (back-filled by a live fallback before the rows are built) agree."""

    def test_with_the_real_reader(self):
        for static in (NONE_STATIC, {}, BACKEND_STATIC):
            for name, nvml, remove in (("failing", failing_getter, ()), ("working", None, ()),
                                       ("missing", None, (GET,))):
                with self.subTest(static=static, getter=name):
                    result, log, fake_calls, now, state = self.run_both(
                        live_rig(), steps(policies, statics_now), static=static, nvml=nvml, remove=remove)
                    (status, (rows, error)), (_, static_after) = result
                    self.assertEqual(status, "ok")
                    if name == "working" or static == BACKEND_STATIC:
                        self.assertEqual(static_after, {**{k: None for k in PL}, **static})
                    else:  # the live fallback filled the statics before the rows were built
                        self.assertEqual(static_after, BACKEND_STATIC)
                        self.assertIsNotNone(state["last"])
                    if name == "working":
                        self.assertFalse(has_command(fake_calls, cp.INFO))


# ---- the pure helpers -----------------------------------------------------------------------------

class PureTests(unittest.TestCase):
    """_normal_power_bounds_mw and _power_request_bounds_mw on a bare twin and a bare handle."""

    def setUp(self):
        self.rig = MetaRig(FakeGpu, accepted=MODERN)
        install(self.rig.card.nvml, self.rig.card.nvapi, self.rig.gdi())
        self.native = native.Gpu()
        self.twin = self.rig.card.python_twin(self.native)

    def tearDown(self):
        self.native.close()
        native.set_export_resolver(None)

    def both(self, static, call):
        self.twin.static = dict(static)
        set_static(self.native, static)
        return outcome(lambda: call(self.twin)), outcome(lambda: call(self.native))

    def test_constant(self):
        self.assertEqual(native.Gpu.POWER_LIMIT_XOC_MAX_MW, NV.GPU.POWER_LIMIT_XOC_MAX_MW)

    def test_normal_bounds_fallbacks_are_pythons(self):
        for static in ({}, {"pl_min_mw": None}, {"pl_max_mw": 7}, {"pl_min_mw": 0, "pl_max_mw": 0},
                       {"pl_min_mw": -5, "pl_max_mw": 1 << 40}, BACKEND_STATIC):
            with self.subTest(static=static):
                python, core = self.both(static, lambda g: g._normal_power_bounds_mw())
                self.assertEqual(python, core)

    def test_request_bounds(self):
        currents = (None, 0, 1, 199999, 200000, 800000, 1999001, 0xFFFFFFFE, 0xFFFFFFFF, -1, 1 << 40, 1 << 70,
                    True, 600000.0, "600000")
        for static in ({}, BACKEND_STATIC, {"pl_min_mw": 0, "pl_max_mw": 2200123}, {"pl_min_mw": -9, "pl_max_mw": 1},
                       {"pl_min_mw": 100000, "pl_max_mw": 0xFFFFFFFF}, {"pl_min_mw": 100000, "pl_max_mw": 1 << 40}):
            for current in currents:
                for xoc in (False, True, 0, 1, None, "x"):
                    for live in (False, True):
                        _, core = self.both(static, lambda g, c=current, x=xoc, lv=live:
                                            g._power_request_bounds_mw(c, xoc=x, live=lv))
                        low = max(1, static.get("pl_min_mw", 50000))
                        high = static.get("pl_max_mw", 400000)
                        expected = (1, min(0xFFFFFFFE, max(high, 1999000))) if xoc and live else (low, high)
                        self.assertEqual(core, ("ok", expected), (static, current, xoc, live))
        # the extended envelope is capped at 0xFFFFFFFE however large the normal maximum
        for high in (0xFFFFFFFF, 1 << 40):
            python, core = self.both({"pl_min_mw": 100000, "pl_max_mw": high},
                                     lambda g: g._power_request_bounds_mw(None, xoc=True, live=True))
            self.assertEqual(core, python)
            self.assertEqual(core, ("ok", (1, 0xFFFFFFFE)))


class FormattingTests(LiveCase):
    def test_out_of_envelope_messages_format_as_pythons_g(self):
        values = (1999001, 2000000, 12345678, 123456789, 4294967294, 2147483647, 99999999, 2345678)
        result, *_ = self.run_native(live_rig(), steps(*[set_mw(v) for v in values]), xoc=True)
        for value, (_, (ok, message)) in zip(values, result, strict=True):
            self.assertFalse(ok)
            self.assertEqual(message, f"power request {value/1000:g} W out of [0.001..1999] W; extended requests require XOC")

    def test_in_range_figures(self):
        values = (549999, 1234567, 100000, 1999000)
        result, *_ = self.run_both(
            live_rig(configure=limits(1, 321000, 4000000)), steps(*[set_mw(v) for v in values]),
            static={"pl_min_mw": 1, "pl_def_mw": 321000, "pl_max_mw": 4000000})
        for value, (_, (ok, message)) in zip(values, result, strict=True):
            self.assertTrue(ok, message)
            self.assertEqual(message, f"power limit configured to {value/1000:g} W")
        self.assertEqual([m for _, (_, m) in result][0], "power limit configured to 549.999 W")
        self.assertEqual([m for _, (_, m) in result][1], "power limit configured to 1234.57 W")


# ---- the binding and the ABI -------------------------------------------------------------------------

class AbiTests(unittest.TestCase):
    def tearDown(self):
        native.set_export_resolver(None)

    def open(self):
        rig = MetaRig(FakeGpu, accepted=MODERN)
        install(rig.card.nvml, rig.card.nvapi, rig.gdi())
        return native.Gpu()

    def test_argument_refusals(self):
        lib = native.load()
        statics = native._ClStatics()
        low, high, has, mw = ctypes.c_int64(), ctypes.c_int64(), ctypes.c_int32(), ctypes.c_uint32()
        self.assertEqual(lib.dc_pl_normal_bounds(ctypes.byref(statics), ctypes.byref(low), ctypes.byref(high)),
                         native.DC_E_ARGUMENT)  # size unset
        statics.size = ctypes.sizeof(statics)
        statics.pl_min_state = 7
        self.assertEqual(lib.dc_pl_normal_bounds(ctypes.byref(statics), ctypes.byref(low), ctypes.byref(high)),
                         native.DC_E_ARGUMENT)
        statics.pl_min_state = 0
        self.assertEqual(lib.dc_pl_normal_bounds(None, ctypes.byref(low), ctypes.byref(high)), native.DC_E_ARGUMENT)
        self.assertEqual(lib.dc_pl_normal_bounds(ctypes.byref(statics), None, ctypes.byref(high)), native.DC_E_ARGUMENT)
        self.assertEqual(lib.dc_pl_read_nvml(None, ctypes.byref(has), ctypes.byref(mw)), native.DC_E_ARGUMENT)
        with self.open() as gpu:
            ok, needed = ctypes.c_int32(), ctypes.c_size_t()
            self.assertEqual(lib.dc_pl_set(gpu._handle, None, 300000, 0, ctypes.byref(ok), None, 0,
                                           ctypes.byref(needed)), native.DC_E_ARGUMENT)
            self.assertEqual(lib.dc_pl_set(gpu._handle, ctypes.byref(statics), 300000, 0, None, None, 0,
                                           ctypes.byref(needed)), native.DC_E_ARGUMENT)
            error = native._Error()
            self.assertEqual(lib.dc_pl_read(gpu._handle, ctypes.byref(statics), ctypes.byref(has), ctypes.byref(mw),
                                            ctypes.byref(error)), native.DC_E_ARGUMENT)  # error size unset
            self.assertEqual(lib.dc_pl_bounds(gpu._handle, ctypes.byref(statics), 0, ctypes.byref(low), None, None),
                             native.DC_E_ARGUMENT)

    def test_core_range_check_and_the_kept_message(self):
        # the binding refuses first; the core refuses the same values itself with Python's text
        lib = native.load()
        with self.open() as gpu:
            statics = gpu._pl_statics()
            ok, needed = ctypes.c_int32(), ctypes.c_size_t()
            for value in (0, -1, 1 << 32, -(1 << 63)):
                buffer = ctypes.create_string_buffer(8)
                self.assertEqual(lib.dc_pl_set(gpu._handle, ctypes.byref(statics), value, 0, ctypes.byref(ok), buffer,
                                               len(buffer), ctypes.byref(needed)), native.DC_OK)
                self.assertEqual((ok.value, needed.value), (0, len(INVALID) + 1))
                self.assertEqual(buffer.value, INVALID[:7].encode())  # truncated, NUL-terminated
                full = ctypes.create_string_buffer(needed.value)
                self.assertEqual(lib.dc_pl_message_get(gpu._handle, full, len(full), ctypes.byref(needed)), native.DC_OK)
                self.assertEqual(full.value.decode(), INVALID)

    def test_set_power_limit_nvml_refusals(self):
        with self.open() as gpu:
            for value, error in ((1.5, TypeError), ("1", TypeError), (1 << 63, ValueError)):
                with self.subTest(value=value), self.assertRaises(error):
                    gpu._set_power_limit_nvml(value)
            with self.assertRaises(AttributeError):  # the card exports no setter
                gpu._set_power_limit_nvml(300000)

    def test_a_non_integer_static_is_none(self):
        # recorded divergence: Python returns the float itself as the bound
        with self.open() as gpu:
            set_static(gpu, {"pl_min_mw": 150000.5, "pl_max_mw": 400000.0})
            self.assertEqual(gpu._normal_power_bounds_mw(), (50000, 400000))

    def test_the_sweep_without_the_live_layer_is_unchanged(self):
        # a handle whose NVML request reads: no escape in the sweep (the reader is NVML first)
        with self.open() as gpu:
            self.assertNotIn("pl_requested_mw", gpu.read())  # this card exports no NVML limit getter


if __name__ == "__main__":
    unittest.main()
