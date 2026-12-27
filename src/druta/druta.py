# Druta - a monitor and tuner for NVIDIA GPUs.
# Copyright (C) 2026 Thermetery Technology Co Limited
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# SPDX-License-Identifier: GPL-3.0-or-later

"""
Druta (Dear PyGui edition) - GPU monitor & tuner for NVIDIA cards.

WHY THIS EXISTS: the original Tk UI dragged in slow motion and stalled the whole
desktop. Root cause, measured: Tk creates a native HWND per widget (~50 on the
control page) and, on WM_ENTERSIZEMOVE, drains its entire idle queue + after()
timers synchronously inside Windows' modal move loop. Dear ImGui renders the
whole UI as GPU geometry inside ONE window - measured 0 child HWNDs and ~120 FPS
while dragging, versus ~50 HWNDs and heavy lag under Tk.

The GPU layer (nvbackend.py) is reused VERBATIM: every NVAPI id, struct layout
and the 15 MHz quantisation law in it was verified against this card, and it is
the last code worth rewriting.

Safety model, carried over from the Tk version:
  * telemetry is read on a background thread; the UI never blocks on the driver
  * every write is behind the "Unlock controls" gate, except the two that only
    ever move toward stock: reset-to-stock, and releasing this app's own clock
    lock on exit (see release_on_exit - the lock is the one write that would
    otherwise outlive the process unseen)
  * footgun knobs (force P-state, TCC, CUDA clocks) are documented in
    README.md, never wired to a button. The per-domain V/F point lock used to
    be on that list and has come off it: it was validated end to end on this
    card (id resolves -> identity write -> single-field read-modify-write, each
    rung checked before the next), so Ctrl+H now drives it. See README.
  * Tk's modal confirmations have no ImGui equivalent. A press-again arm stood
    in for them, but a plan that only appears once the user has already pressed
    is a RECEIPT, not a warning. So the two curve writes - 'Apply to GPU' and
    'Reset curve to stock' - are one click, and the consequence is on screen
    continuously BEFORE the click, in the plan banner above them (see
    update_plan_banner). What pays for the missing second press is
    profiles.autosave(): every write that touches the VF delta
    table - 'Apply to GPU', 'Reset curve to stock', 'Re-phase', the CORE
    offset Apply (it is the same table), 'Reset all to stock' and a profile
    Load - takes an undo point immediately beforehand, restorable from
    Profiles > Undo last write. Those are the writes whose previous state is
    nowhere on screen. Ordinary tuning actions now save scoped Undo
    snapshots: selected clock/boost requests, complete fan policies, or
    the coupled power requests and pin intent. The clock lock still uses
    Release / Ctrl+H rather than profile restoration. A snapshot
    that failed to capture the curve says so and is NOT called an undo
    point (see autosave_before).
    'Reset all to stock' is the ONE exception and still arms on the first
    press - it discards every knob at once (offsets, voltage boost, power
    limit, fan and every delta), so a stray click there costs a whole tune
    rather than one table.
    De-flatten is not a write at all - where Tk previewed it on a canvas, it
    STAGES onto the working curve, so the plan is visible on the plot and only
    'Apply to GPU' can commit it. The same is true of the other two planners,
    which are opposites of each other: 'Ramp <= cap' (vf_ramp) makes a band
    strictly increasing so a THROTTLING card has fine steps to descend
    through, and 'Hard de-flatten' (vf_hard_deflatten) makes everything above
    a floor completely FLAT so the arbiter parks at that floor and the power
    estimator is deceived into not throttling at all. Both push a note into
    the plan banner, because the generic sentence describes every plan in
    terms that read as good news - top, peak, park - and cannot say "this
    drops the floor 120 MHz", "the driver will drag 16 points below the floor
    up with it" or "this crashes any card without an external voltage mod".
    Hard de-flatten is additionally gated on an explicit acknowledgement
    checkbox that no tooltip can substitute for.
"""
import ctypes
import contextlib
import json
import math
import os
from collections import namedtuple
import statistics
import subprocess
import sys
import threading
import time

import dearpygui.dearpygui as dpg

from . import (gpuload, paths, profiles, startup, shuntmod, timings, timingwrite,
               timingprofiles, devicerecovery, nct3933_board, i2c_cache, policynames,
               vfheadroom, realclock, windowidle, refreshpolicy)
from .nvbackend import (GPU, EVENT_REASONS, PERF_DECREASE_BITS, VF_STEP_KHZ, VF_LOCK_DOMAIN,
                        VFP_POINTS, below_cap, is_admin,
                        same_slot,
                        PRIV_A_STRIDE, PRIV_CONFIRMED, PRIV_DOMAIN_ID, PRIV_FREQ,
                        PRIV_LIKELY, PRIV_N_DOMAINS, PRIV_PCIE_GEN, PRIV_SLOT,
                        PRIV_UNNAMED, PRIV_UNPOPULATED)
# Every backend object comes from the factory (native/DESIGN-FRONTEND.md (a)). GPU above stays
# imported only as the namespace for class constants and static helpers.
from .gpu_backend import (BackendRefused, consume_argv, describe as describe_backend,
                          enumerate_gpus, open_gpu)
from . import gpu_backend

__version__ = "1.9.1"

# ---- palette (ImGui takes 0-255 RGBA) ------------------------------------- #
TEXT = (230, 232, 236)
DIM = (139, 144, 153)
ACCENT = (74, 163, 255)
GOOD = (70, 209, 122)
WARN = (255, 203, 71)
BAD = (255, 92, 92)

# Risk tints for the Control tab. The tab changes colour with what the knobs can
# actually DO, not with which boxes are ticked - the point is that a glance tells
# you which guardrails are underneath you.
#
# Risk is a SCORE, not a mode. Each feature that removes a guardrail is worth
# points, and the banner colour is whichever band the TOTAL lands in. Two amber
# features together are genuinely worse than either alone, and a fixed set of
# named modes cannot say that; a sum can, and it keeps working when the next
# feature is added.
RISK_STOCK, RISK_AMBER, RISK_RED, RISK_CRIMSON = 0, 1, 2, 3

# What each feature costs. Adding a feature is one line here plus one probe in
# risk_features() - the bands below never change.
#   1  an envelope enforced in SOFTWARE is removed; firmware still clamps
#   2  the write reaches hardware with NO firmware clamp anywhere on the path
RISK_WEIGHT = {
    "xoc": 1,
    "volt_limits": 1,
    "i2c": 2,
}
RISK_TINT = {
    RISK_AMBER:   ((58, 34, 10), (196, 108, 24), (255, 176, 64)),
    RISK_RED:     ((60, 16, 16), (208, 56, 56), (255, 120, 120)),
    RISK_CRIMSON: ((72, 6, 26), (220, 20, 60), (255, 96, 140)),
}
RISK_BAND_NAME = {RISK_AMBER: "AMBER", RISK_RED: "RED",
                  RISK_CRIMSON: "CRIMSON"}

# Per-wire current bands for a row marked as a connector (Power policies): the
# connector's current divided over its 12 V wires. Up to 5 A white (18 AWG
# continuous with poor ventilation), to 10 A yellow (18 AWG's upper limit), to
# 13 A red (16 AWG), above that crimson (14 AWG or strong airflow). Upper bound
# inclusive, colours from the palette and the risk tints above.
WIRE_BANDS = ((5.0, TEXT), (10.0, WARN), (13.0, RISK_TINT[RISK_RED][2]),
              (math.inf, RISK_TINT[RISK_CRIMSON][1]))
# The PCIe slot's 12 V current as a whole (its current comes through board
# pins, not a cable): up to 5.5 A white (66 W, the slot's 12 V rating), to
# 6.25 A yellow (75 W), to 7 A red (84 W), above that crimson.
SLOT_BANDS = ((5.5, TEXT), (6.25, WARN), (7.0, RISK_TINT[RISK_RED][2]),
              (math.inf, RISK_TINT[RISK_CRIMSON][1]))


def band_colour(amps, bands):
    """The colour of the band (upper bound inclusive) this current falls in."""
    return next(colour for top, colour in bands if amps <= top)
# Says what the SCORE means. What each individual feature does is in
# RISK_FEATURE_TEXT, and the banner shows both.
RISK_BAND_TEXT = {
    RISK_AMBER: (
        "A software envelope has been removed. Requests still go through the "
        "driver, so the GPU's own reliability ceiling is still underneath "
        "you."),
    RISK_RED: (
        "A write on this path reaches hardware with no firmware clamp on it, "
        "or two software envelopes are off at once."),
    RISK_CRIMSON: (
        "NOTHING MEANINGFUL IS BETWEEN THESE SLIDERS AND YOUR HARDWARE. A "
        "wrong number here kills the card."),
}
RISK_FEATURE_TEXT = {
    "xoc": (
        "XOC: expanded voltage and clock ranges; current limits use the "
        "API ceilings. Supported GPUs also expose live extended power requests; "
        "the 1999 W software request cap does not raise firmware limits. "
        "Native policy limits can wrap at high requests."),
    "volt_limits": (
        "RAIL LIMITS: the driver-held per-rail voltage ceilings are being "
        "written directly. EXPERIMENTAL."),
    "i2c": (
        "I2C: direct board-controller writes bypass the GPU's voltage "
        "request limits. Register readback is not a physical rail-voltage "
        "measurement; changes may persist through a reboot."),
}


def risk_band(score):
    """Which colour band a total score falls in."""
    if score <= 0:
        return RISK_STOCK
    return min(score, RISK_CRIMSON)

# Optional: direct regulator control only matters on a board whose I2C links are
# fitted AND for which a profile identifies, and Druta must run normally
# everywhere else. See i2c/PROFILES.md - the guards are in railctl, the board
# data is in i2c/*.toml, and a profile never chooses whether it is checked.
try:
    from . import railctl
except ImportError:                                          # pragma: no cover
    railctl = None
IDLE_COL = (58, 63, 75)
VIOLET = (160, 108, 255)

# One per-domain offset knob. `ctrl` indexes the CONTROL BLOCK, `priv` the
# private clock getter - two different numberings for the same clock, and the
# pair is measured, not assumed (see App.DOMAIN_KNOBS).
DomainKnob = namedtuple("DomainKnob", "key ctrl fallback note xoc_only",
                        defaults=(False,))

# What one knob is allowed to ask for, normally and under XOC. Named rather
# than a bare 5-tuple for the same reason DomainKnob is (see App.DOMAIN_KNOBS):
# it is unpacked in two places, and a bare tuple lets a field be added or
# dropped in one of them and only fail at runtime. xoc_lo/xoc_hi are None for
# knobs that have no wider legal range - a percentage does not gain one by
# ticking a box.
KnobRange = namedtuple("KnobRange", "label lo hi xoc_lo xoc_hi")


def dpi_scale():
    """Real desktop scale (1.5 at 150%). Read only AFTER declaring DPI
    awareness - Windows reports 96 dpi to unaware processes."""
    for fn in (lambda: ctypes.windll.shcore.SetProcessDpiAwareness(1),
               lambda: ctypes.windll.user32.SetProcessDPIAware()):
        try:
            fn()
            break
        except Exception:
            continue
    try:
        return ctypes.windll.user32.GetDpiForSystem() / 96.0
    except Exception:
        return 1.0


class Druta:
    def __init__(self, slot=None):
        # Every GPU object remains bound to one PCI slot. swap_gpu constructs
        # a replacement and rebuilds the controls, curve and per-card caches
        # only after that replacement has initialized successfully.
        self.gpu = open_gpu(slot)
        self.gpu_list = enumerate_gpus()
        # Shunt-mod correction. Held as (rails, folded correction) so the 4 Hz
        # tile update multiplies by a number rather than re-folding the rail
        # list on every frame.
        self.shunt_rails = shuntmod.load()
        self.shunt = shuntmod.correction(self.shunt_rails)
        # Bench-side helper state. This is intentionally not saved with the
        # rails: it only calculates the effective value the user may choose
        # to enter for a rail, and must never alter a correction by itself.
        self.shunt_parallel_resistors = [shuntmod.DEFAULT_MOHM,
                                         shuntmod.DEFAULT_MOHM]
        self.scale = dpi_scale()
        self.log_lines = []
        self.vf_points = None
        self.vf_work = {}          # idx -> working delta (editor)
        self.vf_orig = {}
        self.vf_by_idx = {}        # idx -> the hardware point, rebuilt by vf_read
        self.vf_sel = None
        self._fitted = False
        self._discard_armed = False
        # 'Reset all to stock' is the only write left that arms: it is the one
        # click with no per-knob undo of its own (see reset_all).
        self._reset_armed = False
        # slot awaiting a second click in the Card menu, or None (see switch_gpu)
        self._switch_armed = None
        # Bumped by every card switch. A worker can be several seconds inside
        # timings.snapshot() or a CUDA induce when the card changes underneath
        # it; it captured self.gpu when it started, so its result describes the
        # card it STARTED on. Each worker stamps this counter on entry and
        # drops its result if the stamp is stale, which is the difference
        # between a discarded capture and one card's registers filed under
        # another card's tab.
        self._gpu_gen = 0
        # ids the last build created outside the window tree - themes and
        # handler registries, which no delete of the tree can reach. See
        # build_ui.
        self._orphans = []
        # True only while the item tree is being torn down and rebuilt. log()
        # honours it: a worker thread writing to "log" during the window where
        # the tab holding it does not exist would be writing to a dead tag.
        self._rebuilding = False
        self._dpg_ready = False
        # The poll worker only records that a bounded backend retry learned a
        # new, understood clock control. Adding widgets is deliberately a
        # main-thread job, and the tuple prevents an old card (or a result that
        # raced a manual refresh) from changing the current card's UI.
        self._clock_capability_recovery = None
        self._clock_capability_recovery_token = 0
        self._clock_capability_recovery_logged = False
        self._drag_idx = None
        # THE record of what this app is holding the card with, and how:
        #   None, or {"kind": LOCK_NVML|LOCK_VF, ...per-mechanism fields}
        # There are now TWO unrelated driver mechanisms behind this (see
        # LOCK_NAME): the Clocks menu's frequency lock and Ctrl+H's V/F point
        # lock. One record, carrying which - because a second source of truth
        # would let an on-screen hold outlive a Release that already dropped
        # it, and because releasing the WRONG mechanism returns OK while the
        # card stays pinned.
        self._clk_lock = None
        # Session-only PMBus manual requests retain their entry control and
        # the exact command this window owns. Restore the controller before
        # allowing its protective clock clamp to be released.
        self._i2c_manual_voltage = None
        self._i2c_manual_clock_for = None
        # V/F hold headroom (GPU.apply_hold_headroom). Per-user, default on:
        # a hold on the effective voltage ceiling runs below its programmed
        # clock, so the protection must not depend on the user finding it.
        self.headroom_on, self.headroom_mv = vfheadroom.load()
        self._lockable = None      # cached top-mem-row lockable clock list
        self._hold_t = 0.0         # last accepted Ctrl+H (key auto-repeat)
        self._undo_t = 0.0         # last accepted Ctrl+Z/Y (same reason)
        self._undo = []            # [(label, vf_work snapshot)], oldest first
        self._redo = []            # the branch Ctrl+Z walked back out of
        self._snap = None
        self._snap_err = None
        self._snap_t = None        # when the last GOOD read landed
        self._stale = False
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._poll_wake = threading.Event()
        self._monitoring_paused = False
        self._always_refresh = False
        self._manual_display_pause = False
        self._window_minimized = False
        self._monitoring_epoch = 0
        self._maintenance_snap = None
        self._window_idle = None
        self._fonts = {}
        self._once = {}            # log-dedup state, keyed per source
        self._ctl_widgets = []     # write widgets greyed out while locked
        self._slider_ranges = {}   # knob key -> KnobRange, filled by slider_row
        self._knob_decimals = {}
        self._current_limits = {}
        # Observed requests outside normal bounds must survive narrowing.
        # Each knob keeps the applicable endpoint; see ov_carryover().
        self._carryover_hi = {}
        self._carryover_lo = {}
        self._knob_cb = {}         # knob key -> its apply callback, for Stock
        self._xoc_bounds = False   # are the XOC bounds the ones on the knobs?
        # The slider and its text box write each other. DPG does not fire a
        # callback for set_value, so the loop cannot close today - this makes
        # that a property of THIS code rather than of a DPG implementation
        # detail nothing here controls.
        self._knob_sync = False
        self._bar_themes = {}
        self._risk_themes = {}     # Control-tab tint, one per risk state
        # The I2C rail knob stays inert until the staircase has been WATCHED to
        # move the rail on this card, in this session. Not persisted on
        # purpose: the thing it certifies is a solder joint on a hand-modified
        # board, and a cached pass from last week is exactly the claim that
        # would survive a link coming off.
        self._i2c_verified = False
        self._i2c_verified_for = None
        self._icx_armed = set()
        self._i2c_busy = False
        self._i2c_thread = None
        self._i2c_cancel = threading.Event()
        # Discovery checks a remembered route or the manually selected scope.
        # Only a scan button starts it. It never writes a controller, and a
        # late result is tied to the GPU that requested it.
        self._i2c_scan_busy = False
        self._i2c_scan_thread = None
        self._i2c_scan_cancel = threading.Event()
        self._i2c_scan_token = 0
        self._i2c_scan_result = None
        self._i2c_scan_started = 0.0
        self._i2c_scan_status = ""
        self._i2c_scan_work = (0, 0, "")
        self._i2c_controller_choice = "Unknown -- Full Scan"
        self._i2c_scan_scope = None
        self._i2c_discovery_complete = False
        self._i2c_modes = {}
        self._i2c_ui_pending = False
        self._i2c_restore_failed = False
        self._closing = False
        # The regulator this card actually has, or None. Discovered by an
        # identity read on the bus rather than by card name, so it is a
        # property of the board in the slot and must be re-found on a swap.
        self.rail = None
        self._rail_candidates = []
        self._bar_band = {}
        self._dom_band = {}        # per-domain A-vs-B divergence colour band
        self._dom_name = {}        # per-domain (label, grade) actually drawn
        self._dom_shown = set()    # domains whose table row is currently shown
        # the measured line under the clock tiles (see refresh_real_clocks)
        self._real = realclock.ClockEvidence()
        self._real_last_d, self._real_col, self._real_sub_base = None, {}, "P?"
        self._plan_themes = {}     # plan-banner box themes, one per band
        self._plan_band = None
        # What a staged RAMP or HARD DE-FLATTEN is, in the plan banner's own
        # words, or None. apply_plan() describes any staged edit generically -
        # point count, top ≤cap, peak, park - and none of those words can say
        # "this plan lowers the floor by 120 MHz", "the driver will drag 16
        # points below the floor up with it" or "without the voltage mod this
        # crashes". The note is cleared wherever the working copy is reset
        # (vf_read, vf_revert), so it can never outlive the edits it describes.
        self._plan_note = None     # None, or {"text": str, "hard": bool}
        self._pending_load = None  # (name, why) awaiting a cross-card confirm
        self._profile_pending = None  # waiting for fresh I2C verification
        self._profile_applying = False
        self._startup_manager = None
        self._startup_request = None
        # ---- Timings tab (read-only; see the TIMINGS section) ------------- #
        self._tim_lock = threading.Lock()
        self._tim = None           # latest timings.Snapshot
        self._tim_avail = None     # latest timings.Availability
        self._tim_busy = False     # a capture thread is running
        self._tim_new = False      # there is a result the UI has not drawn
        self._tim_caps = {}        # memory clock -> Snapshot, the comparison
        self._tim_p0_in = False    # card is inside its top memory state now
        self._tim_note = ""        # where the last induced load landed
        self._tim_what = ""        # what the worker is doing, for the button
        self._tim_auto_t = 0.0     # last AUTOMATIC capture (anti-thrash)
        self._tim_ft = None        # timings.FieldTable, once nvtune has answered
        self._tw_pending = {}      # staged timing writes, field -> new value
        self._tw_base = {}         # field -> cycle count actually in the reg
        self._tw_themes = {}       # cached text-colour themes for the cells
        self._tw_btn = None        # Apply button's colour band and staged count
        self._tim_profile_dialog = False
        self._tim_profile_result = None
        self._recovery_result = None

    # ---- helpers ---------------------------------------------------------- #
    def s(self, n):
        return int(round(n * self.scale))

    def section(self, label, level=0, **kwargs):
        """A collapsing section styled for its nesting level (see ui_sections)."""
        from . import ui_sections
        return ui_sections.section(label, level=level, scale=self.s(1000) / 1000, ui=dpg, **kwargs)

    def step_khz(self):
        """This card's core-clock grid in kHz - 15000 on TU102, 12657 on GP102.

        Everything in the editor that moves a point by 'one bin' has to ask,
        because a bin is a per-card quantity. VF_STEP_KHZ is only the fallback
        the backend uses when the driver's table cannot be measured."""
        gpu = getattr(self, "gpu", None)
        return gpu.clock_step_khz() if gpu is not None else VF_STEP_KHZ

    def step_mhz(self):
        """The grid in whole MHz, for widgets that can only hold integers.

        Rounded, and on a non-integer grid that rounding is real: GP102's
        12.657 shows here as 13, so a nudge is 'about a bin'. The planners use
        the exact kHz value; only the arrow keys and the sliders see this."""
        return max(1, int(round(self.step_khz() / 1000.0)))

    def vf_applicable(self):
        return profiles.vf_applicable(self.gpu)

    def vf_freq_div(self):
        """Raw V/F delta units per physical core kHz (2 on Pascal)."""
        gpu = getattr(self, "gpu", None)
        lay = gpu.vfp_layout() if gpu is not None else None
        return lay.freq_div if lay is not None else 1

    def vf_delta_step_khz(self):
        """One physical clock bin expressed in the delta table's wire units."""
        return self.step_khz() * self.vf_freq_div()

    def n_vf_rows(self):
        """How many V/F delta rows THIS card has, for text that quotes a count.

        Not VFP_POINTS: that is the 128-entry capacity of the NVAPI struct, and
        it is the GPU point count on Turing only by coincidence. GP102 has 80
        GPU points inside an 84-entry table whose last four rows are the memory
        V/F points. Falls back to whatever the editor is currently holding, then
        to the struct capacity, so this can never raise inside a tooltip."""
        if not self.vf_applicable():
            return 0
        gpu = getattr(self, "gpu", None)
        lay = gpu.vfp_layout() if gpu is not None else None
        if lay is not None:
            return lay.n_gpu
        return len(getattr(self, "vf_points", ()) or ()) or VFP_POINTS

    def series_theme(self, marker, size, weight):
        """Marker/line style for one plot series. DPG's default marker radius
        is 4 px, which is nearly invisible on a 4K/150% desktop - and these
        dots are the drag targets, so they have to scale with the DPI."""
        with dpg.theme() as th:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_style(dpg.mvPlotStyleVar_Marker, marker,
                                    category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_MarkerSize,
                                    self.s(size), category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_LineWeight,
                                    self.s(weight),
                                    category=dpg.mvThemeCat_Plots)
        return th

    def log(self, msg, ok=None):
        tag = "" if ok is None else ("[ok] " if ok else "[!!] ")
        self.log_lines.append(tag + msg)
        del self.log_lines[:-200]
        # Before dpg.create_context() there is no DPG context, and
        # does_item_exist below is a call into native code that SEGFAULTS
        # without one - no Python exception, just a dead process. __init__ runs
        # entirely before the context exists and already logs from it (the i2c
        # profile scan does), so this guard is what makes log() safe to call
        # from anywhere. The line is still recorded above and repaint_log()
        # replays it once the widget exists.
        if not self._dpg_ready:
            return
        # The list above is the real log and is always appended to; only the
        # DRAWING is skipped mid-rebuild, and repaint_log() replays it once the
        # new items exist. Worker threads call this, so without the flag a
        # capture finishing during a card switch would write to a tag that is
        # being deleted on the main thread.
        if self._rebuilding:
            return
        if dpg.does_item_exist("log"):
            # NEWEST FIRST. A readonly multiline input_text keeps its own scroll
            # offset, DPG has no scroll-to-end (Tk called log.see('end')) and
            # only ~9 rows are visible, so anything appended below the fold
            # would never be read - and this log is the only receipt a write
            # leaves anywhere in the app.
            dpg.set_value("log", "\n".join(reversed(self.log_lines[-40:])))
        # mirror onto the V/F tab: its buttons write to the GPU, and the log
        # lives on the Control tab - without this a refused write is silent
        # and the same for the Advanced tab, whose writes also log there.
        for mirror in ("vf_status", "adv_status"):
            if dpg.does_item_exist(mirror):
                dpg.set_value(mirror, self.log_lines[-1])
                dpg.configure_item(mirror,
                                   color=BAD if ok is False
                                   else (GOOD if ok else DIM))

    def report(self, res):
        ok, msg = res
        self.log(msg, ok)

    def log_once(self, key, msg):
        """Tk's _log_once. A stuck driver re-raises the same error on every
        250 ms tick; without this it writes 4 lines/sec and flushes the write
        receipts - the thing the log exists for - out of the buffer in seconds."""
        if self._once.get(key) != msg:
            self._once[key] = msg
            self.log(msg, False)

    def clear_once(self, key):
        """Re-arm a deduplicated source once it recovers."""
        self._once.pop(key, None)

    def set_stale(self, err, snap_t):
        """Mark the telemetry stale in the header. log_once means a stuck driver
        says so exactly ONCE and then goes quiet, while every panel keeps
        redrawing the last good snapshot - so without this a frozen readout is
        indistinguishable from a live one, and this app exists to be believed
        about clocks and temperatures. The age counter is the cheap part: one
        set_value per tick, and only while the fault lasts."""
        if not dpg.does_item_exist("stale"):
            return
        if not err:
            if self._stale:
                self._stale = False
                dpg.set_value("stale", "")
            return
        self._stale = True
        age = (time.monotonic() - snap_t) if snap_t else None
        dpg.set_value("stale", "   ⚠ TELEMETRY STALE - "
                      + (f"last good read {age:.0f}s ago" if age is not None
                         else "no reading yet"))

    def unlocked(self):
        return dpg.does_item_exist("unlock") and dpg.get_value("unlock")

    def guard(self):
        """True if writes are permitted."""
        if (getattr(self, "_closing", False)
                or getattr(getattr(self, "_startup_manager", None), "ending", False)):
            return False
        if getattr(self, "_profile_pending", None):
            self.log("profile load is waiting for I2C verification", False)
            return False
        if getattr(self, "_i2c_busy", False):
            self.log("wait for I2C verification and restoration to finish", False)
            return False
        if not self.unlocked():
            self.log("locked - tick 'Unlock controls' first", False)
            return False
        return True

    # ---- telemetry thread ------------------------------------------------- #
    def set_monitoring_paused(self, paused):
        """Invalidate in-flight observations at both edges of a display pause."""
        with self._lock:
            if bool(paused) == getattr(self, "_monitoring_paused", False):
                return
            self._monitoring_paused = bool(paused)
            self._monitoring_epoch = getattr(self, "_monitoring_epoch", 0) + 1
            self._maintenance_snap = None
            if not paused:
                # Keep the last values, but do not present them as a new read.
                self._snap_err = "Waiting for fresh telemetry after pause"
        wake = getattr(self, "_poll_wake", None)
        if wake is not None:
            wake.set()

    def pause_display(self, *_args):
        """Minimizing keeps taskbar restore available even without the hotkey."""
        idle = getattr(self, "_window_idle", None)
        if idle is None:
            self.log("Display pause is unavailable for this window.", False)
            return
        try:
            if idle.pause():
                self._manual_display_pause = True
                self._window_minimized = True
                self.set_monitoring_paused(True)
            else:
                self.log("Windows did not minimize the display; monitoring continues.", False)
        except Exception as exc:
            self.log(f"Could not pause the display: {exc}", False)

    def set_always_refresh(self, _sender, enabled, _user_data=None):
        """A per-window display preference, never a saved tuning request."""
        self._always_refresh = bool(enabled)
        self.update_display_pause(getattr(self, "_window_minimized", False))
        self.note_ui_activity()

    def update_display_pause(self, minimized):
        self._window_minimized = bool(minimized)
        if not minimized:
            self._manual_display_pause = False
        self.set_monitoring_paused(minimized and (
            getattr(self, "_manual_display_pause", False)
            or not getattr(self, "_always_refresh", False)))

    def note_ui_activity(self):
        pacer = getattr(self, "_frame_pacer", None)
        if pacer is not None:
            pacer.note_activity()

    def idle_maintenance(self):
        """Finish owned work; do not run ordinary panels or start new probes."""
        if (getattr(self, "_profile_pending", None)
                or getattr(self, "_i2c_ui_pending", False)):
            self.poll_profile_load()
        gpu = self.headroom_backend()
        if not gpu or not isinstance(gpu.hold_headroom_record(), dict):
            return
        with self._lock:
            snapshot = getattr(self, "_maintenance_snap", None)
            current = (self._gpu_gen, self.gpu,
                       getattr(self, "_monitoring_epoch", 0))
        data, stamp = ({}, None)
        if snapshot is not None and snapshot[:3] == current:
            data, stamp = snapshot[3:]
        # This watcher also retries unfinished raises when no record exists.
        # Only its owned-record path belongs in paused maintenance.
        self.watch_hold_headroom(data, stamp)

    def poll_loop(self):
        while not self._stop.is_set():
            wake = getattr(self, "_poll_wake", self._stop)
            if wake is not self._stop:
                wake.clear()
            with self._lock:
                gen, gpu = self._gpu_gen, self.gpu
                recovery_token = getattr(self, "_clock_capability_recovery_token", 0)
                epoch = getattr(self, "_monitoring_epoch", 0)
                paused = getattr(self, "_monitoring_paused", False)
            if paused:
                # A hardware hold can require live-voltage supervision. Read
                # only that rail, using the same API as the ordinary watcher;
                # never replace the full telemetry snapshot with sparse data.
                data, stamp = {}, time.monotonic()
                try:
                    owned = (gpu.hold_headroom_record()
                             if callable(getattr(type(gpu), "apply_hold_headroom", None))
                             else None)
                    if isinstance(owned, dict):
                        data["nvvdd_live_mv"] = gpu.read_rail_live_mv(owned.get("rail", 0))
                        stamp = time.monotonic()
                except Exception:
                    # An unreadable live value is unknown, not zero. The
                    # existing watcher still checks ownership and restoration.
                    data = {}
                with self._lock:
                    if (gen == self._gpu_gen and gpu is self.gpu
                            and epoch == getattr(self, "_monitoring_epoch", 0)):
                        self._maintenance_snap = (gen, gpu, epoch, data, stamp)
                if not self._stop.is_set():
                    wake.wait(1.0)
                continue
            try:
                d = gpu.read()
                with self._lock:
                    # A driver read may finish after a card switch. Never
                    # display that card's measurements under the new card's
                    # name, or decode them with the new memory divisor.
                    if (gen == self._gpu_gen and gpu is self.gpu
                            and not self._rebuilding
                            and epoch == getattr(self, "_monitoring_epoch", 0)):
                        self._snap, self._snap_err = d, None
                        self._snap_t = time.monotonic()
            except Exception as e:
                with self._lock:
                    if (gen == self._gpu_gen and gpu is self.gpu
                            and not self._rebuilding
                            and epoch == getattr(self, "_monitoring_epoch", 0)):
                        self._snap_err = str(e)
            # Startup capability probes can lose a transiently unavailable
            # XBAR/SYS domain.  The backend bounds this to its scheduled,
            # read-only retries; this worker merely publishes a successful
            # change for the UI thread.  It must never use the manual refresh,
            # which also rearms that bounded budget.
            retry = getattr(gpu, "retry_clock_capabilities", None)
            if (retry is not None and not getattr(self, "_monitoring_paused", False)
                    and epoch == getattr(self, "_monitoring_epoch", 0)):
                try:
                    recovered = bool(retry())
                except Exception:
                    recovered = False
                if recovered:
                    with self._lock:
                        if (gen == self._gpu_gen and gpu is self.gpu
                                and epoch == getattr(self, "_monitoring_epoch", 0)
                                and recovery_token == getattr(
                                    self, "_clock_capability_recovery_token", 0)):
                            self._clock_capability_recovery = (gen, gpu, recovery_token)
            if not self._stop.is_set():
                wake.wait(1.0)

    # ---- fonts ------------------------------------------------------------ #
    def load_fonts(self):
        fdir = os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts")
        ui = os.path.join(fdir, "segoeui.ttf")
        sb = os.path.join(fdir, "seguisb.ttf")
        mono = os.path.join(fdir, "consola.ttf")
        with dpg.font_registry():
            if os.path.exists(ui):
                self._fonts["ui"] = dpg.add_font(ui, self.s(16))
            if os.path.exists(sb):
                self._fonts["big"] = dpg.add_font(sb, self.s(26))
                # The card selector's own size. Between the title and body
                # text on purpose: which GPU every control on screen is
                # pointed at should be readable without looking for it.
                self._fonts["sel"] = dpg.add_font(sb, self.s(21))
            if os.path.exists(mono):
                self._fonts["mono"] = dpg.add_font(mono, self.s(14))
        if "ui" in self._fonts:
            dpg.bind_font(self._fonts["ui"])

    def bind(self, tag, name):
        if name in self._fonts and dpg.does_item_exist(tag):
            dpg.bind_item_font(tag, self._fonts[name])

    # ====================================================================== #
    #  MONITOR                                                               #
    # ====================================================================== #
    # The clock tiles' big number is the PROGRAMMED figure (what GPU-Z and
    # NVML show); the line under it is the measured one (REAL_TILES).
    # Dragging a Control, Monitor, or Timings label tears that page into a
    # floating window. Dear PyGui has one OS viewport, so the page stays in
    # this process instead of becoming a second taskbar window.
    TEAR_PAGES = (
        ("tab_control", "page_control", "Control"),
        ("tab_advanced", "page_advanced", "Advanced"),
        ("tab_monitor", "page_monitor", "Monitor"),
        ("tab_tim", "page_timings", "Timings"),
    )

    TILES = [("core", "CORE CLOCK", "MHz programmed", ACCENT),
             ("xbar", "XBAR CLOCK", "MHz programmed", VIOLET),
             ("mem", "MEM CLOCK", "MHz programmed", ACCENT),
             ("edge", "EDGE TEMP", "\u00b0C", GOOD),
             ("hot", "HOTSPOT", "\u00b0C", WARN),
             ("pwr", "POWER", "W", ACCENT),
             ("vcore", "VCORE", "mV", ACCENT)]

    # The tiles that carry a measured line: array B of the same private row the
    # tile's programmed number stands for (see realclock and real_clock_row).
    REAL_TILES = ("core", "xbar", "mem")
    # The XBAR tile's number IS array A of this private domain (PRIV_SLOT is in
    # array-A dwords), so its measured line pairs with the same slot.
    XBAR_TILE_DOMAIN = PRIV_SLOT["xbar"] // PRIV_A_STRIDE
    # A row whose A differs from the tile's number by this much is not the
    # tile's clock: its delta is shown against A and never coloured.
    REAL_PAIR_TOL_MHZ = 1.0
    # every shape the measured line takes, so the tile never grows when it
    # changes state ("+" is wider than "-" in the UI font)
    REAL_TEMPLATES = ("measured 0000  Δ -00.0", "measured 0000  Δ +00.0",
                      "measured 0000  Δ -0000", "measured 0000  Δ +0000",
                      "unproven 0000  Δ +00.0", "last 0000  Δ +0000",
                      "measured: none (B = A)", "measured: not read yet",
                      "measured: checking B", "measured: same as A", "measured: n/a")
    # a memory clock with no known divisor is shown raw, and can have five digits
    REAL_TEMPLATES_RAW = ("measured 00000  Δ +00000",)
    # every word the core subtitle can take, so the tile never grows with it
    REAL_SUB_TOKENS = (" · steady at load", " · varying", " · settling",
                       " · load 100 %", " · load unread", " · stale",
                       " · read failed", " · checking", " · same as A",
                       " · B = A", " · unproven", " · clock moving",
                       " · not refreshing", " · vs A 0000")
    REAL_COL = {"text": TEXT, "warn": WARN, "bad": BAD, "dim": DIM}

    BARS = [("gpu", "GPU", ACCENT), ("board", "Board", VIOLET),
            ("tdp", "TDP used", WARN), ("ugpu", "GPU util", GOOD),
            ("ufb", "FB util", GOOD), ("uvid", "VID util", GOOD),
            ("ubus", "BUS util", GOOD)]

    # A tile's own item gap and padding, in UNSCALED px, set by its theme so
    # tile_height() can add them up exactly. Left to the default style, every
    # text item also advanced by twice the frame padding (6 px) and the gap
    # was the default 4, none of which the estimate counted: each tile clipped
    # its bottom line (the subtitle) out of sight.
    TILE_GAP, TILE_PAD = 4, 8

    def build_monitor(self):
        with dpg.theme() as tile_theme:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_style(dpg.mvStyleVar_ItemSpacing, self.s(8), self.s(self.TILE_GAP))
                dpg.add_theme_style(dpg.mvStyleVar_WindowPadding, self.s(8), self.s(self.TILE_PAD))
                # text lines advance by their own height only
                dpg.add_theme_style(dpg.mvStyleVar_FramePadding, self.s(4), 0)
        dpg.add_tab(label="  Monitor  ", tag="tab_monitor")
        dpg.add_child_window(tag="page_monitor", parent="tab_monitor",
                             width=-1, height=-1, border=False)
        dpg.push_container_stack("page_monitor")
        try:
            with dpg.group(horizontal=True, tag="tile_row"):
                for key, label, unit, col in self.TILES:
                    # no_scrollbar: the tile is sized to its content in
                    # relayout(), so a scrollbar here would only ever be a
                    # rounding artefact on a box with nothing to scroll to.
                    with dpg.child_window(tag=f"tile_{key}", width=self.s(180),
                                          height=self.s(104), border=True,
                                          no_scrollbar=True,
                                          no_scroll_with_mouse=True):
                        dpg.bind_item_theme(f"tile_{key}", tile_theme)
                        dpg.add_text(label, color=DIM)
                        dpg.add_text("--", tag=f"t_{key}", color=col)
                        self.bind(f"t_{key}", "big")
                        dpg.add_text(unit, tag=f"u_{key}", color=DIM, wrap=self.s(165))
                        if key in self.REAL_TILES:
                            # directly under the programmed number it qualifies;
                            # a rebuilt line starts dim, so its colour cache must
                            # too (Refresh capabilities rebuilds the tab)
                            self._real_col = {**(getattr(self, "_real_col", None) or {}),
                                              key: "dim"}
                            dpg.add_text("measured: --", tag=f"r_{key}", color=DIM,
                                         wrap=self.s(165))
                            with dpg.tooltip(f"r_{key}"):
                                dpg.add_text("", tag=f"rt_{key}", wrap=self.s(520))
                        dpg.add_text("", tag=f"s_{key}", color=DIM, wrap=self.s(165))
            dpg.add_spacer(height=self.s(6))

            # Directly under the tiles on purpose: the clock tiles above show
            # the PROGRAMMED target with the measured figure under it, and this
            # panel shows both arrays for every domain. Put it at the bottom of
            # the page and the numbers it qualifies are off screen.
            self.build_domains()
            dpg.add_spacer(height=self.s(6))

            with dpg.group(horizontal=True):
                with dpg.child_window(tag="pan_thr", width=self.s(430),
                                      height=self.s(300)):
                    dpg.add_text("THROTTLE / CLOCKS-EVENT REASONS", color=ACCENT)
                    dpg.add_separator()
                    for _b, name in EVENT_REASONS:
                        dpg.add_text(f"  \u25cf  {name}", tag=f"lamp_{name}",
                                     color=IDLE_COL)
                    dpg.add_spacer(height=self.s(4))
                    dpg.add_text("perf-decrease (NVAPI)", color=DIM)
                    for _b, name in PERF_DECREASE_BITS:
                        dpg.add_text(f"  \u25cf  {name}", tag=f"pd_{name}",
                                     color=IDLE_COL)
                with dpg.child_window(tag="pan_pwr", width=self.s(430),
                                      height=self.s(300)):
                    dpg.add_text("POWER SPLIT & UTILIZATION", color=ACCENT)
                    dpg.add_separator()
                    for key, label, col in self.BARS:
                        dpg.add_text(label, color=DIM)
                        # three themes per bar, built ONCE: the fill escalates
                        # amber at >=80% and red at >=95% like Tk's Bar._paint,
                        # and a theme created per frame would leak items
                        self._bar_themes[key] = {
                            "ok": self.bar_theme(col),
                            "warn": self.bar_theme(WARN),
                            "bad": self.bar_theme(BAD)}
                        self._bar_band[key] = "ok"
                        dpg.add_progress_bar(tag=f"bar_{key}", default_value=0.0,
                                             width=-1, overlay="--")
                        dpg.bind_item_theme(f"bar_{key}",
                                            self._bar_themes[key]["ok"])

            dpg.add_spacer(height=self.s(6))
            with dpg.group(horizontal=True):
                with dpg.child_window(tag="pan_pcie", width=self.s(430),
                                      height=self.s(120)):
                    dpg.add_text("PCIE LINK", color=ACCENT)
                    dpg.add_separator()
                    dpg.add_text("--", tag="pcie", wrap=self.s(400))
                with dpg.child_window(tag="pan_state", width=self.s(430),
                                      height=self.s(120)):
                    dpg.add_text("STATE", color=ACCENT)
                    dpg.add_separator()
                    dpg.add_text("--", tag="state", wrap=self.s(400))
        finally:
            dpg.pop_container_stack()

    def bar_theme(self, col):
        with dpg.theme() as th:
            with dpg.theme_component(dpg.mvProgressBar):
                dpg.add_theme_color(dpg.mvThemeCol_PlotHistogram, col)
        return th

    # ---- all clock domains ------------------------------------------------ #
    # header / width in UNSCALED px. The unit lives in the CELL, not the
    # header, because the column is not homogeneous: domain 31 is a PCIe link
    # generation and prints "gen 3" where every other row prints MHz.
    DOM_COLS = (("dom", 46), ("domain", 165), ("reported  A", 145),
                ("reported  B", 145), ("Δ  B-A", 135),
                ("flags", 90), ("srcid", 80))

    # A name we earned is written plainly; a name that is only elimination gets
    # amber and a '?', so nobody goes debugging the wrong domain on our say-so.
    # 'unpopulated' is a domain reading zero on a card that is demonstrably
    # running: it gets no name at all, because the alternative - what this panel
    # actually did on GP102 - is four dead rows labelled GPC / XBAR / SYSCLK /
    # VIDEO in CONFIRMED styling while the real GPU clock sat unnamed elsewhere.
    GRADE_COL = {PRIV_CONFIRMED: TEXT, PRIV_LIKELY: WARN, PRIV_UNNAMED: DIM,
                 PRIV_UNPOPULATED: DIM}

    # Divergence bands, in whole 15 MHz clock bins. Inside one bin is the
    # counter jittering; past one bin the card is genuinely not running at the
    # frequency the tiles report.
    # (the one- and three-bin thresholds now live in dom_band(), which asks the
    # card - as class constants they were fixed at Turing's 15/45 MHz)
    DOM_BAND_COL = {"ok": DIM, "warn": WARN, "bad": BAD}

    def build_domains(self):
        """Show both private clock arrays without assuming every GPU has counters.

        A/B roles were measured on TU102. GK104/GM107 return identical values in
        both arrays, so its B values do not establish physical clock delivery.
        Rows retain their domain numbers across performance states and cards.
        """
        # The rows below are built hidden, nameless and dim. Their caches must
        # start over with them: a rebuild (Refresh capabilities) that kept them
        # would never show, name or colour a row again until the set changed.
        self._dom_band, self._dom_name, self._dom_shown = {}, {}, set()
        with dpg.child_window(tag="pan_dom", width=-1, height=self.s(300)):
            dpg.add_text("ALL CLOCK DOMAINS  ·  private NvAPI "
                         "GetAllClocks (0x1BD69F49)", color=ACCENT,
                         tag="dom_title")
            with dpg.tooltip("dom_title"):
                dpg.add_text(
                    "Two arrays cover 32 private clock domains:\n"
                    "A: 2*d {frequency, flags}; B: 64+7*d {frequency, srcid, ...}.\n"
                    "On TU102, A tracks the programmed target and B behaves as\n"
                    "a measured counter. On GK104/GM107, A and B matched exactly in\n"
                    "idle, boost and held-P0 samples; B is not independent proof\n"
                    "of the physical clock. Other GPUs need their own validation.\n\n"
                    "GPC2CLK and other 2CLK labels retain the doubled units\n"
                    "returned by the driver. MEM retains the raw driver units;\n"
                    "the memory tile converts these for the memory technology.\n\n"
                    "Kepler/Maxwell names with '?' follow ROM/state correlation.\n"
                    "GTX 770 and GM107: 16 matches XBAR, 17 matches SYS.\n"
                    "GTX 770 also separates domain 25 as L2C.\n"
                    "Domain 31, where populated, is shown as link generation\n"
                    "with its unidentified B field displayed raw.")
            dpg.add_separator()
            # The legend is on the page, not in the tooltip: a hedged name is
            # only honest if the thing that hedges it is visible without
            # hovering.
            dpg.add_text(
                "A / B = driver-reported clock arrays. TU102: target / measured "
                "counter; GK104/GM107: identical in tested states. 2CLK = doubled "
                "clock units. Delta colors: per reading, not gated by load or settling "
                "(dim = within one graphics bin, amber = one bin, red = three; 0.5 MHz "
                "tolerance in core MHz, 2CLK rows halved first; MEM rows use the graphics "
                "bin too).\n"
                "Names: plain = confirmed; '?' = inferred; '--' = unidentified.",
                tag="dom_legend", color=DIM, wrap=self.s(1100))
            dpg.add_text("", tag="dom_err", color=BAD, show=False)
            with dpg.table(tag="dom_table", header_row=True,
                           no_host_extendX=True,
                           policy=dpg.mvTable_SizingFixedFit,
                           borders_innerH=True, borders_innerV=True):
                for label, w in self.DOM_COLS:
                    dpg.add_table_column(label=label, width_fixed=True,
                                         init_width_or_weight=self.s(w))
                for dom in range(PRIV_N_DOMAINS):
                    with dpg.table_row(tag=f"dom_row_{dom}", show=False):
                        dpg.add_text(f"{dom:>2}", tag=f"dom_{dom}_ix",
                                     color=DIM)
                        # Written per TICK, not once here. It used to come from
                        # the static PRIV_DOMAIN_ID table, which is a map from
                        # DOMAIN NUMBER to name - exactly the thing that moves
                        # between architectures. The backend now earns each name
                        # against the driver's own core/memory figures, and a
                        # name decided per card has to be drawn per card.
                        dpg.add_text("--", tag=f"dom_{dom}_name", color=DIM)
                        for col in ("prog", "meas", "delta", "flags", "srcid"):
                            dpg.add_text("--", tag=f"dom_{dom}_{col}",
                                         color=DIM if col == "delta" else TEXT)
                        # monospace: these columns are read by comparing one
                        # row against another, which proportional digits fight
                        for col in ("ix", "prog", "meas", "delta", "flags",
                                    "srcid"):
                            self.bind(f"dom_{dom}_{col}", "mono")

    @staticmethod
    def flag_fmt(v):
        """The capability field. One byte on every domain this card populates,
        but printed full width if anything ever sets more - a flag word
        silently truncated to its low byte would be a lie in hex."""
        return f"0x{v:02X}" if v <= 0xFF else f"0x{v:08X}"

    def dom_band(self, delta_mhz, scale=1):
        """Severity of a programmed-vs-measured gap, in CLOCK BINS.

        `scale` is how many times the base clock this domain publishes at. It
        matters because a 2x domain moves in 2x bins: GP102 publishes its whole
        core-rail family doubled (GPC2CLK, XBAR2CLK), so its natural bin is
        25.3 MHz, not the 12.657 the card reports. Judging those rows against
        the undoubled bin put every one of them a full severity band too hot -
        a 0.7-bin gap drawn amber and a 2-bin gap drawn red - which reads as a
        card in trouble when it is a card behaving normally in units the panel
        was measuring wrong."""
        if delta_mhz is None:
            return "ok"
        # bands are ONE and THREE clock bins, so they follow the card's grid
        # rather than a Turing-sized 15/45 MHz, with the tiles' tolerance: a
        # counter one bin off reads a hair short of it (+14.9 on 15 MHz)
        return realclock.gap_band(abs(delta_mhz) / max(1, scale),
                                  self.step_khz() / 1000.0) or "ok"

    def refresh_domains(self, d):
        rows = d.get("clk_domains")
        err = d.get("clk_domains_err")
        if dpg.does_item_exist("dom_err"):
            dpg.configure_item("dom_err", show=bool(err))
            if err:
                dpg.set_value("dom_err", err)
        present = set()
        for r in (rows or []):
            dom = r["domain"]
            present.add(dom)
            if r["kind"] == PRIV_PCIE_GEN:
                # 1/2/3, NOT kHz. Divided by 1000 like every other row it
                # would print as a wholly believable 0.0 MHz domain.
                # Zero is not a generation, and dword 62 does read 0 here (4 of
                # 4 samples in one run) - printing "gen 0" invents a link that
                # negotiated down to nothing. Unknown is '--', like every other
                # value this panel will not vouch for.
                prog = f"gen {r['prog_khz']}" if r["prog_khz"] else "--"
                meas = f"raw {r['meas_khz']}"
                delta = "--"
            elif r.get("grade") == PRIV_UNPOPULATED:
                # The name column already drops to '--' for these; the numbers
                # have to as well. A slot reading zero on a card that is
                # demonstrably running is EMPTY, and "0.0 MHz" states the
                # opposite - that a clock is running at zero. That is the exact
                # confusion the unpopulated grade exists to prevent, and the
                # same rule the PCIe-gen branch above follows: this panel does
                # not print a figure it will not vouch for.
                prog = meas = delta = "--"
            else:
                prog = f"{r['prog_mhz']:.1f} MHz"
                meas = f"{r['meas_mhz']:.1f} MHz"
                dv = r["delta_mhz"]
                # +0.0, never "-0.0": the counter's 1-3 Hz jitter puts a static
                # domain a hair under its target, and a minus sign on a
                # zero-to-one-decimal delta reads as a real deficit.
                # (-0.0 + 0.0 is +0.0 in IEEE 754.)
                delta = "--" if dv is None else f"{round(dv, 1) + 0.0:+.1f} MHz"
            dpg.set_value(f"dom_{dom}_prog", prog)
            dpg.set_value(f"dom_{dom}_meas", meas)
            dpg.set_value(f"dom_{dom}_delta", delta)
            dpg.set_value(f"dom_{dom}_flags", self.flag_fmt(r["flags"]))
            dpg.set_value(f"dom_{dom}_srcid", str(r["srcid"]))
            # the name is now per-card, so it is drawn per tick - but only
            # re-themed when it actually changes, same as the delta band
            grade = r.get("grade", PRIV_UNNAMED)
            label = ((r["name"] + "?") if grade == PRIV_LIKELY
                     else (r["name"] or "--"))
            if self._dom_name.get(dom) != (label, grade):
                self._dom_name[dom] = (label, grade)
                dpg.set_value(f"dom_{dom}_name", label)
                dpg.configure_item(f"dom_{dom}_name",
                                   color=self.GRADE_COL.get(grade, DIM))
            # re-theme only on a band change, same reason as the bars
            band = self.dom_band(r["delta_mhz"], r.get("scale", 1))
            if self._dom_band.get(dom) != band:
                self._dom_band[dom] = band
                dpg.configure_item(f"dom_{dom}_delta",
                                   color=self.DOM_BAND_COL[band])
        # row visibility is 32 configure_item calls, so it is only touched when
        # the populated set actually changes - which on this card is never
        if present != self._dom_shown:
            for dom in range(PRIV_N_DOMAINS):
                if dpg.does_item_exist(f"dom_row_{dom}"):
                    dpg.configure_item(f"dom_row_{dom}", show=dom in present)
            self._dom_shown = present

    # ---- the measured clock under each clock tile -------------------------- #
    # The tiles' big numbers are the PROGRAMMED clock, which is what GPU-Z,
    # NVML and every other readout show. A card can run below it: a V/F hold on
    # the voltage ceiling does (issue #29), and GPU Boost can too. The line
    # under each clock tile is array B of the same private row - on TU102 a
    # measured counter - with its distance from A. realclock decides, from this
    # card's own readings, whether B may be called measured at all, and when a
    # distance is comparable (load, settling, a steady target).

    @staticmethod
    def core_clock_row(rows, allow_2clk=False):
        """The row CONFIRMED as the core clock, with both arrays present.
        GPC2CLK (a doubled row) only when asked for: the log's clock check does
        not use it."""
        names = ("GPC", "GPC2CLK") if allow_2clk else ("GPC",)
        return next((r for r in rows or () if r.get("name") in names
                     and r.get("grade") in (None, PRIV_CONFIRMED)
                     and r.get("prog_mhz") and r.get("meas_mhz")), None)

    @classmethod
    def real_clock_row(cls, rows, key):
        """The private row a clock tile's measured line reads, or None."""
        if key == "core":
            return cls.core_clock_row(rows, allow_2clk=True)
        if key == "xbar":
            # by slot, not by name: the tile's number is this slot's array A
            return next((r for r in rows or () if r.get("domain") == cls.XBAR_TILE_DOMAIN
                         and r.get("kind") == PRIV_FREQ
                         and r.get("grade") != PRIV_UNPOPULATED
                         and r.get("prog_khz") and r.get("meas_khz")), None)
        if key == "mem":
            return next((r for r in rows or () if r.get("name") == "MEM"
                         and r.get("grade") == PRIV_CONFIRMED and r.get("kind") == PRIV_FREQ
                         and r.get("prog_khz") and r.get("meas_khz")), None)
        return None

    def real_tracker(self):
        tracker = getattr(self, "_real", None)
        if tracker is None:
            tracker = self._real = realclock.ClockEvidence()
        return tracker

    def refresh_real_clocks(self, d, now=None, *, paint=True):
        """Feed each DISTINCT snapshot once (the UI redraws one reading about
        four times a second) and draw the measured line of every clock tile.
        With paint=False, retain the evidence while the Monitor is hidden;
        the next paint still updates its colour from the last painted state.
        Calls only dpg.set_value / configure_item when painting: it runs on
        apps with no widget tree in the tests, and inside refresh_monitor."""
        now = time.monotonic() if now is None else now
        fresh = d is not getattr(self, "_real_last_d", None)
        self._real_last_d = d
        rows = d.get("clk_domains")
        stale = getattr(self, "_stale", False)
        tracker = self.real_tracker()
        colours = getattr(self, "_real_col", None)
        if paint and colours is None:
            colours = self._real_col = {}
        if rows is not None and fresh:
            self._real_fed_t = now
        # a private read that failed after good ones is not a card without the
        # getter: the last reading stays, dimmed and marked "last", for up to
        # READ_GAP_S after the last snapshot that was fed
        fed_t = getattr(self, "_real_fed_t", None)
        failed = rows is None and fed_t is not None and now - fed_t <= realclock.READ_GAP_S
        bin_mhz = None
        token = ""
        for key in self.REAL_TILES:
            row = self.real_clock_row(rows, key) if rows else None
            tile = d.get(key)
            if fresh and not stale and not failed:
                if row is None or tile is None:
                    tracker.miss(key)
                else:
                    if bin_mhz is None:
                        bin_mhz = self.real_clock_bin()
                    scale = row.get("scale", 1) or 1
                    tracker.feed(key, row["domain"], row.get("name"), row.get("prog_khz"),
                                 row.get("meas_khz"), scale, d.get("util_gpu"),
                                 abs(row["prog_khz"] / 1000.0 / scale - tile)
                                 < self.REAL_PAIR_TOL_MHZ,
                                 now, bin_mhz, graded=key == "core")
            if not paint:
                continue
            reading = tracker.last(key) if (row is not None or failed) else None
            line, colour, tok, tip = self.real_clock_view(key, reading, row, tile, d, stale,
                                                          failed)
            dpg.set_value(f"r_{key}", line)
            dpg.set_value(f"rt_{key}", tip)
            if colours.get(key) != colour:
                colours[key] = colour
                dpg.configure_item(f"r_{key}", color=self.REAL_COL[colour])
            if key == "core":
                token = tok
        if not paint:
            return
        base = f"P{d.get('pstate', '?')}"
        self._real_sub_base = base
        dpg.set_value("s_core", base + token)

    def real_clock_bin(self):
        """This card's clock bin in MHz, or None when the step is only the
        fallback constant: a colour is never claimed against a borrowed grid."""
        measured = getattr(getattr(self, "gpu", None), "step_is_measured", None)
        try:
            if callable(measured) and not measured():
                return None
        except Exception:                                         # noqa: BLE001
            return None
        return self.step_khz() / 1000.0

    @staticmethod
    def real_delta_text(dv):
        r = round(dv, 1)
        # +0.0, never "-0.0" (-0.0 + 0.0 is +0.0 in IEEE 754)
        return f"{r + 0.0:+.1f}" if abs(r) < 100 else f"{int(round(dv)):+d}"

    # the core subtitle's word for each state that leaves the line dim
    REAL_STATE_TOKEN = {
        realclock.CHECKING: " · checking", realclock.SAME: " · same as A",
        realclock.MIRROR: " · B = A", realclock.UNPROVEN: " · unproven",
        "settling": " · settling", "load start": " · settling",
        "moving": " · clock moving", "stuck": " · not refreshing",
        "load unread": " · load unread"}

    def real_clock_view(self, key, reading, row, tile, d, stale, failed=False):
        """(line, colour key, core subtitle token, tooltip) for one tile. Pure
        apart from reading this card's clock step and memory divisor."""
        rows = d.get("clk_domains")
        if rows is None and not (failed and reading is not None):
            err = d.get("clk_domains_err")
            return (("measured: n/a" if err else "measured: --"), "dim", "",
                    (f"{err}. The private clock getter is the only source these tiles use "
                     f"for a measured clock." if err else "No private clock reading yet."))
        if tile is None and not (failed and reading is not None):
            return ("measured: --", "dim", "",
                    "This tile has no figure on this card, so there is nothing to pair a "
                    "measurement with.")
        if reading is None:
            if row is not None:
                return ("measured: not read yet", "dim", " · stale" if stale else "",
                        "No reading of this row has been taken yet"
                        + (" (telemetry is stale)." if stale else "."))
            why = {"core": "No row on this card is CONFIRMED as the core clock (GPC or GPC2CLK) "
                           "with both arrays non-zero in this reading. Names are earned per card; "
                           "see ALL CLOCK DOMAINS.",
                   "xbar": f"Private domain {self.XBAR_TILE_DOMAIN} is empty or absent in this "
                           f"reading.",
                   "mem": "No row on this card is CONFIRMED as MEM with both arrays non-zero."}
            return "measured: --", "dim", "", why.get(key, "")
        static = getattr(getattr(self, "gpu", None), "static", None) or {}
        div = 1.0
        if key == "mem" and static.get("mem_div"):
            div = float(static["mem_div"])
        m, dv, a = reading.b_mhz / div, reading.delta_mhz / div, reading.a_mhz / div
        number = f"{m:.0f}  Δ {self.real_delta_text(dv)}"
        trust, state, verdict = reading.trust, reading.state, reading.verdict
        line = {realclock.CHECKING: "measured: checking B",
                realclock.MIRROR: "measured: none (B = A)",
                realclock.SAME: "measured: same as A",
                realclock.UNPROVEN: f"unproven {number}"}.get(trust, f"measured {number}")
        if failed and trust in (realclock.MEASURED, realclock.UNPROVEN):
            line = f"last {number}"             # on every tile, not only in one subtitle

        judged = trust == realclock.MEASURED and key == "core" and not stale and not failed
        colour = ({"ok": "text", "warn": "warn", "bad": "bad"}.get(verdict, "dim")
                  if judged else "dim")
        if stale:
            tok = " · stale"
        elif failed:
            tok = " · read failed"
        elif trust != realclock.MEASURED:
            tok = self.REAL_STATE_TOKEN.get(trust, "")
        elif state == "judged":
            tok = " · varying" if verdict == "varying" else (
                " · steady at load" if verdict else "")
        elif state == "light":
            tok = f" · load {reading.util:.0f} %"
        elif state == "unpaired":
            tok = f" · vs A {a:.0f}"
        else:
            tok = self.REAL_STATE_TOKEN.get(state, "")

        bin_mhz = self.real_clock_bin()
        two = reading.scale == 2
        a_raw, b_raw = reading.a_khz / 1000.0, reading.b_khz / 1000.0
        shown = f"{tile} MHz" if tile is not None else "none this time"
        if key == "core":
            head = (f"The number above is the driver's current clock, {shown} (public NVAPI, "
                    f"or private array A where that is missing). On one TITAN RTX, NVML and "
                    f"GPU-Z showed this same programmed figure.")
        elif key == "xbar":
            head = f"The number above is array A of private domain {reading.dom}, {shown}."
        else:
            head = (f"The number above is the driver's current memory clock "
                    f"({self.mem_fmt(tile)[0]}"
                    f"{' MHz' if static.get('mem_div') else ', raw driver units'}).")
        lines = [head,
                 f"Row: private domain {reading.dom} {reading.name or '--'}"
                 + (" (a 2CLK row, halved to core MHz here)" if two else ""),
                 f"A (programmed)  {a_raw:.1f} MHz" + (f" = 2 x {a_raw / 2:.1f}" if two else ""),
                 f"B (second array)  {b_raw:.1f} MHz" + (f" = 2 x {b_raw / 2:.1f}" if two else "")]
        if key == "mem":
            lines.append("Shown, never judged: Druta knows this card's graphics clock bin, not a "
                         "memory one, and on one TITAN RTX the two memory arrays differed by a "
                         "fixed -6.8 MHz (raw) in every state, loaded or idle - so a memory Δ "
                         "is not by itself a lower memory clock."
                         + (f" Shown divided by {div:g}, as the tile is." if div != 1.0 else ""))
        elif key == "xbar":
            lines.append(f"Δ B-A {reading.delta_mhz:+.1f} MHz. Shown, never judged: XBAR "
                         f"follows the core clock, and its own clock bin is not known here.")
        elif bin_mhz:
            lines.append(f"Δ B-A {reading.delta_mhz:+.1f} MHz = "
                         f"{reading.delta_mhz / bin_mhz:+.2f} bins of {bin_mhz:.3f} MHz "
                         f"(this card's clock step)")
        else:
            lines.append(f"Δ B-A {reading.delta_mhz:+.1f} MHz. Not judged: this card's "
                         f"clock step could not be measured, and a colour is not claimed "
                         f"against a borrowed one.")
        ev, n, run = reading.events, reading.samples, reading.mirror_run
        counted = (f"B turning back on its own - up after down, or down after up - while A "
                   f"holds still, to a value A never reported, after its first "
                   f"{realclock.FRESH_NEEDED} moves since A last changed (a copy of A a few "
                   f"reads late, offset or smoothed, only moves one way by then)")
        if trust == realclock.MEASURED:
            lines.append(f"B counts as measured on this card: while A held still it turned back "
                         f"on its own {ev} times, to values A never reported ({n} readings).")
        elif trust == realclock.CHECKING:
            lines.append(f"Checking whether B is a counter on this card. What counts is {counted} "
                         f"({ev} of {realclock.EVIDENCE_EVENTS} so far, {n} readings).")
        elif trust == realclock.SAME:
            lines.append(f"B has equalled A exactly in the last {run} readings while A held "
                         f"still, so it cannot yet be told apart from a copy of A. If A changes "
                         f"and B follows it exactly, that is what this says.")
        elif trust == realclock.MIRROR and ev >= realclock.EVIDENCE_EVENTS:
            lines.append(f"B equals A exactly right now, through a change of A ({run} readings), "
                         f"although it turned back on its own {ev} times earlier; no measured "
                         f"number is shown while it copies A.")
        elif trust == realclock.MIRROR:
            lines.append(f"B has equalled A exactly in the last {run} readings, through a change "
                         f"of A, so on this card it has not shown itself to be an independent "
                         f"measurement and no measured clock is shown (GK104/GM107 did this in "
                         f"every tested state).")
        else:
            lines.append((f"B equals A right now, and has not yet shown what counts - {counted} "
                          f"({ev} of {realclock.EVIDENCE_EVENTS} in {n} readings)"
                          if reading.b_khz == reading.a_khz else
                          f"B differs from A, but has not yet shown what counts - {counted} "
                          f"({ev} of {realclock.EVIDENCE_EVENTS} in {n} readings)")
                         + " - so it is shown as unproven, not as a measurement.")
        if failed:
            lines.append(f"The private clock read failed this time; the last good "
                         + ("values are shown as \"last\"" if line.startswith("last ")
                            else "state is kept")
                         + f", not judged, for up to {realclock.READ_GAP_S:g} s.")
        elif stale:
            lines.append("Not judged: the latest driver read failed; these are the last good "
                         "values.")
        elif trust == realclock.MEASURED and key == "core":
            gate = realclock.LOAD_GATE_PCT
            if state == "judged" and verdict == "varying":
                lines.append(f"Not coloured: within the last {len(reading.window)} readings "
                             f"Δ ran {min(reading.window):+.1f} to "
                             f"{max(reading.window):+.1f} MHz, more than one bin apart.")
            elif state == "judged" and verdict:
                lo, hi = reading.window_util or (reading.util, reading.util)
                lines.append(f"Judged over the last {len(reading.window)} readings at "
                             f"{lo:.0f}-{hi:.0f} % load with A unchanged: Δ "
                             f"{min(reading.window):+.1f} to {max(reading.window):+.1f} MHz, "
                             f"median {statistics.median(reading.window):+.1f}.")
                if reading.held and bin_mhz:
                    edge = (3 if verdict == "bad" else 1) * bin_mhz - realclock.GAP_TOL_MHZ
                    hold = reading.hold_mhz or realclock.median_hold(reading.window)
                    lines.append(f"{'Red' if verdict == 'bad' else 'Amber'} is HELD: the median "
                                 f"crossed the {edge:.1f} MHz edge earlier and has not fallen "
                                 f"{hold:.1f} MHz back past it (the tolerance plus three "
                                 f"standard errors of the median, the widest seen while held), "
                                 f"so the colour does not flicker on the edge.")
            elif state in ("settling", "load start"):
                lines.append(f"Not judged yet: needs {realclock.WINDOW_READS} readings at >= "
                             f"{gate} % load (a chosen threshold; once reached, the load counts "
                             f"until it drops below {realclock.LOAD_EXIT_PCT} %) with A "
                             f"unchanged, after B has refreshed {realclock.FRESH_NEEDED} times "
                             f"since A last changed (on one TU102, B trailed a clock change by "
                             f"1-2 s).")
            elif state == "moving":
                lines.append("Not judged: the programmed clock keeps changing (GPU Boost moving "
                             "between bins), so there is no steady target to compare B with.")
            elif state == "stuck":
                lines.append(f"Not judged: B has not changed in {realclock.STUCK_READS} or more "
                             f"readings while A held still, so it may not be refreshing.")
            elif state == "light":
                lines.append(f"Not judged below {gate} % load ({reading.util:.0f} % now; a load "
                             f"once reached counts until it drops below "
                             f"{realclock.LOAD_EXIT_PCT} %) - chosen thresholds. At idle the "
                             f"clock gates between bursts and B reads low (one TU102 read "
                             f"470-573 MHz at a 1350 MHz lock).")
            elif state == "load unread":
                lines.append("Not judged: GPU load is unavailable in this reading.")
            elif state == "unpaired":
                lines.append(f"Not judged: this row's A ({reading.a_mhz:.1f}) differs from the "
                             f"number above ({tile}) by {self.REAL_PAIR_TOL_MHZ:g} MHz or more, "
                             f"so Δ is against A.")
        if key == "core":
            lines.append(f"Colour, from the median of up to {realclock.MEDIAN_READS} readings "
                         f"at load under one A: plain = within one clock bin, amber = one bin "
                         f"or more, red = three or more, either sign (above the programmed "
                         f"clock counts too), {realclock.GAP_TOL_MHZ:g} MHz short of an edge "
                         f"counting as reaching it; a colour once reached is held until the "
                         f"median falls clearly back past its edge, and says so; dim = not "
                         f"judged. B behaved as a physical counter on one TITAN RTX (TU102); "
                         f"elsewhere 'measured' means B passed the check above, not a "
                         f"calibrated instrument.")
        return line, colour, tok, "\n".join(lines)

    def text_h(self, txt, font_name, wrap=-1.0):
        """Rendered height of `txt`, or None if the font is not ready yet."""
        f = self._fonts.get(font_name)
        try:
            sz = dpg.get_text_size(txt, wrap_width=wrap, font=f) if f \
                else dpg.get_text_size(txt, wrap_width=wrap)
        except Exception:
            return None
        return sz[1] if sz else None

    def tile_height(self, tw):
        """Measured, not guessed. A tile stacks label / value / unit / subtitle,
        and the subtitle wraps - so at some widths and DPI settings the content
        is taller than a fixed height and DPG grows an inner scrollbar."""
        lh = self.text_h("Ag", "ui") or self.s(19)
        bh = self.text_h("0123", "big") or self.s(31)
        wrap = self.sub_wrap(tw)
        subs = lh
        units = lh
        real = 0
        base = getattr(self, "_real_sub_base", "P?")
        static = getattr(getattr(self, "gpu", None), "static", None) or {}
        templates = self.REAL_TEMPLATES + (() if static.get("mem_div")
                                           else self.REAL_TEMPLATES_RAW)
        for key, _label, unit, _col in self.TILES:
            txt = (dpg.get_value(f"s_{key}") if dpg.does_item_exist(f"s_{key}")
                   else "") or "Ag"
            subs = max(subs, self.text_h(txt, "ui", wrap) or lh)
            units = max(units, self.text_h(unit, "ui", wrap) or lh)
            if dpg.does_item_exist(f"r_{key}"):
                for line in templates + (dpg.get_value(f"r_{key}") or "",):
                    real = max(real, self.text_h(line or "Ag", "ui", wrap) or lh)
        if real:
            # every state of the core subtitle, so the tile does not jump when
            # the measured line changes state
            for tok in self.REAL_SUB_TOKENS:
                subs = max(subs, self.text_h(base + tok, "ui", wrap) or lh)
        # label + value + unit + measured line + subtitle, the gaps between them
        # and the padding above and below - both set by the tile theme - and
        # the border
        items = 5 if real else 4
        return int(lh + units + bh + real + subs
                   + (items - 1) * self.s(self.TILE_GAP) + 2 * self.s(self.TILE_PAD)
                   + self.s(2))

    def sub_wrap(self, tw):
        return max(self.s(80), tw - self.s(26))

    def menu_h(self):
        """Height the viewport menu bar takes out of the client area. DPG draws
        it OVER the top of the primary window instead of insetting it, so the
        tabs really have this much less room than get_viewport_client_height()
        reports - sizing from the raw figure pushes the bottom row under the
        window edge. Measured once DPG will say, guessed from the font before
        the first frame."""
        if not dpg.does_item_exist("menubar"):
            return 0
        try:
            h = dpg.get_item_rect_size("menubar")[1]
        except Exception:
            h = 0
        return int(h) if h else (self.text_h("Ag", "ui") or self.s(19)) + self.s(8)

    def relayout(self, *_a):
        """Size the panels from the CURRENT viewport instead of fixed pixels.
        At 150% DPI the old fixed sizes overflowed and every panel grew its own
        scrollbar while the window had empty space to spare."""
        try:
            W = dpg.get_viewport_client_width()
            H = dpg.get_viewport_client_height()
        except Exception:
            return
        if W < 100 or H < 100:
            return
        self.layout_shared_header(W)
        mh = self.menu_h()
        if dpg.does_item_exist("menu_pad"):
            dpg.configure_item("menu_pad", height=mh)
        H -= mh
        # Header, unlock strip, and the tab selector sit above the page.
        # Panel heights are shares of the page, not of the whole viewport.
        H -= self.pinned_chrome_h()
        pad = self.s(10)
        # six tiles across the full width
        tw = max(self.s(120), (W - pad * (len(self.TILES) + 2)) // len(self.TILES))
        tile_h = self.tile_height(tw)
        wrap = self.sub_wrap(tw)
        for key, *_ in self.TILES:
            if dpg.does_item_exist(f"tile_{key}"):
                dpg.configure_item(f"tile_{key}", width=tw, height=tile_h)
            for part in ("s", "u", "r"):
                if dpg.does_item_exist(f"{part}_{key}"):
                    dpg.configure_item(f"{part}_{key}", wrap=wrap)
        # two columns; give the mid row whatever is left after tiles + bottom
        colw = max(self.s(300), (W - pad * 3) // 2)
        # 0.16 was over-generous now that a fourth row competes for the height:
        # PCIE LINK is two lines and STATE four, so 0.12 still clears both and
        # hands the difference to the two panels that are genuinely long.
        bot_h = max(self.s(110), int(H * 0.12))
        # The all-domains table is a full-width row of its own (width=-1, so
        # only its height is managed here). 11 populated rows plus the legend
        # do not fit beside anything, and it is a child_window - past its
        # share it scrolls internally rather than pushing the page.
        # The domains panel scrolls internally, so on a short window it gives
        # way before the middle panels do (the measured line made the tiles
        # taller): nothing changes where there is room.
        dom_h = max(self.s(240), min(int(H * 0.34),
                                     H - tile_h - bot_h - self.s(102) - self.s(220)))
        mid_h = max(self.s(220), H - tile_h - dom_h - bot_h - self.s(102))
        if dpg.does_item_exist("pan_dom"):
            dpg.configure_item("pan_dom", height=dom_h)
        if dpg.does_item_exist("dom_legend"):
            dpg.configure_item("dom_legend", wrap=W - self.s(40))
        for tag, h in (("pan_thr", mid_h), ("pan_pwr", mid_h),
                       ("pan_pcie", bot_h), ("pan_state", bot_h)):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, width=colw, height=h)
        # control tab: plot and log share the lower half
        if dpg.does_item_exist("vf_plot"):
            # The plot and the plan banner share ONE budget, and the banner is
            # served first. It is measured, not fixed, and it grows with what it
            # has to warn about - a hard de-flatten's note runs three lines longer than
            # "nothing staged" - so left alone it pushes 'Apply to GPU' down the
            # page until the button the banner describes is off screen. A
            # warning that scrolls its own button out of view has defeated
            # itself, and the plot is the one thing here that degrades
            # gracefully: it has a s(240) floor and a fixed 0-3000 MHz pan range,
            # so it loses rows, never reach. PLAN_H_IDLE is what the box measures
            # with nothing staged, i.e. the height this split was tuned around.
            budget = int(H * 0.34) + self.s(self.PLAN_H_IDLE)
            dpg.configure_item("vf_plot",
                               height=max(self.s(240),
                                          budget - self.plan_h()
                                          - self.hard_block_h()))
        if dpg.does_item_exist("log"):
            dpg.configure_item("log", height=max(self.s(90), int(H * 0.13)))
        for tag in ("vf_info", "vf_status", "vf_sel_info", "hold_info"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, wrap=W - self.s(40))
        # timings tab: the header is sized to its CONTENT like the monitor
        # tiles are - it carries the memory clock the whole tab is counted
        # against plus a warning that wraps - and the panels below split what
        # is left. The divergence panel is usually hidden and takes no share.
        wrapw = W - self.s(40)
        for tag in ("tim_ro", "tim_reason", "tim_warn", "tim_sub", "cmp_hint",
                    "cmp_legend", "div_sub", "tim_state", "tim_induce_note",
                    "tw_warn", "tw_hint", "tw_plan", "tw_result", "tw_backup"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, wrap=wrapw)
        if dpg.does_item_exist("pan_tim_hdr"):
            hdr_h = self.tim_hdr_h(wrapw)
            dpg.configure_item("pan_tim_hdr", height=hdr_h)
            # The write block is always on screen now, and it is not a fixed
            # height - the hazard text wraps and the plan grows when it has
            # warnings. Unaccounted, the panels below share a budget that no
            # longer exists and the comparison table slides off the bottom.
            rest = max(self.s(320),
                       H - hdr_h - self.tw_block_h(wrapw) - self.s(104))
            div_h = (max(self.s(120), int(rest * 0.20))
                     if dpg.is_item_shown("pan_div") else 0)
            tim_h = max(self.s(180), int((rest - div_h) * 0.56))
            cmp_h = max(self.s(150), rest - div_h - tim_h - self.s(30))
            for tag, h in (("pan_tim", tim_h), ("pan_cmp", cmp_h),
                           ("pan_div", div_h)):
                if h and dpg.does_item_exist(tag):
                    dpg.configure_item(tag, height=h)
        self.layout_torn_pages()
        self.size_plan_banner()

    def pinned_chrome_h(self):
        """Height of the header and unlock strip already taken above the page."""
        extra = self.s(28)  # Control / Monitor / Timings selector
        for tag in ("hdr_row", "gate_bar"):
            if not dpg.does_item_exist(tag):
                continue
            size = dpg.get_item_state(tag).get("rect_size")
            if size:
                extra += int(size[1])
        return extra

    def _parent_is(self, item, tag):
        parent = dpg.get_item_info(item).get("parent")
        if parent == tag:
            return True
        try:
            return dpg.get_item_alias(parent) == tag
        except Exception:
            return False

    def layout_torn_pages(self):
        """Keep each page filling the space under the pinned selector, or its float."""
        try:
            client_h = dpg.get_viewport_client_height()
        except Exception:
            return
        for tab, page, _title in self.TEAR_PAGES:
            if not (dpg.does_item_exist(page) and dpg.does_item_exist(tab)):
                continue
            if self._parent_is(page, tab):
                if not dpg.is_item_shown(tab):
                    continue
                y = dpg.get_item_pos(page)[1]
                # Right after a dock, the page can still report the float's
                # position. A y above the tab label is that stale value, and
                # sizing from it makes the root window scroll.
                label = dpg.get_item_state(tab).get("rect_max")
                if label and y < label[1]:
                    y = int(label[1]) + self.s(6)
                # A couple of pixels short of the client edge. Filling it
                # exactly makes the root window scroll and the pinned strip
                # moves with that scroll.
                height = max(self.s(160), client_h - y - self.s(14))
                self._set_page_box(page, height)
                continue
            win = dpg.get_item_info(page).get("parent")
            if not dpg.does_item_exist(win):
                continue
            state = dpg.get_item_state(win)
            avail = state.get("content_region_avail") or state.get("rect_size")
            if not avail:
                continue
            chrome = self.s(8)
            for tag in ("dock_" + page, "tear_note_" + page):
                if dpg.does_item_exist(tag):
                    size = dpg.get_item_state(tag).get("rect_size")
                    if size:
                        chrome += int(size[1]) + self.s(4)
            self._set_page_box(page, max(self.s(120), int(avail[1]) - chrome))

    def _set_page_box(self, page, height):
        """Resize a page only when the height actually changes.

        configure_item every frame resets the page's own scroll position.
        """
        height = int(height)
        try:
            current = dpg.get_item_configuration(page).get("height")
        except Exception:
            current = None
        if current is None or abs(int(current) - height) > 2:
            dpg.configure_item(page, height=height, width=-1)

    def _page_triple(self, tab):
        for triple in self.TEAR_PAGES:
            if triple[0] == tab:
                return triple
        return None

    def tear_page(self, tab):
        """Float one tab's page. The selector and unlock strip stay put."""
        triple = self._page_triple(tab)
        if triple is None or not dpg.does_item_exist(tab):
            return False
        _tab, page, title = triple
        if not dpg.does_item_exist(page):
            return False
        if not self._parent_is(page, tab):
            return False
        win = "win_" + page
        if dpg.does_item_exist(win):
            dpg.delete_item(win)
        try:
            pos = dpg.get_mouse_pos(local=False)
        except Exception:
            pos = (80, 80)
        with dpg.window(tag=win, label=title, width=self.s(760), height=self.s(640),
                        pos=[int(pos[0]), int(pos[1])], user_data=tab,
                        no_scrollbar=True, no_scroll_with_mouse=True,
                        no_saved_settings=True,
                        on_close=self._float_closed):
            dpg.add_button(label="Dock back", tag="dock_" + page, user_data=tab,
                           callback=self._dock_clicked)
            dpg.add_text("Floating inside this Druta window. Dock back returns "
                         "the page to the selector.",
                         tag="tear_note_" + page, color=DIM, wrap=self.s(720))
        dpg.set_item_user_data(win, tab)
        dpg.move_item(page, parent=win)
        dpg.configure_item(tab, show=False)
        self._select_remaining_tab(tab)
        self.layout_torn_pages()
        return True

    def _float_closed(self, sender, app_data, user_data):
        tab = user_data or dpg.get_item_user_data(sender)
        self.dock_page(tab, from_close=True)

    def _dock_clicked(self, sender, app_data, user_data):
        self.dock_page(user_data)

    def dock_page(self, tab, from_close=False):
        """Put a floating page back on the pinned selector."""
        if getattr(self, "_docking", False):
            return False
        triple = self._page_triple(tab)
        if triple is None:
            return False
        _tab, page, _title = triple
        win = "win_" + page
        self._docking = True
        try:
            if dpg.does_item_exist(page) and dpg.does_item_exist(tab):
                dpg.move_item(page, parent=tab)
                dpg.configure_item(tab, show=True)
                if dpg.does_item_exist("tabs"):
                    dpg.set_value("tabs", tab)
            if dpg.does_item_exist(win) and not from_close:
                dpg.delete_item(win)
        finally:
            self._docking = False
        self.layout_torn_pages()
        return True

    def _select_remaining_tab(self, leaving):
        if not dpg.does_item_exist("tabs"):
            return
        for tab, page, _title in self.TEAR_PAGES:
            if tab == leaving or not dpg.does_item_exist(tab):
                continue
            if not dpg.is_item_shown(tab):
                continue
            if dpg.does_item_exist(page) and self._parent_is(page, tab):
                dpg.set_value("tabs", tab)
                return

    def poll_tab_tear(self):
        """A drag that starts on a tab label and leaves it floats that page.

        The label's rectangle is only the selector, not the page, so scrolling
        the page cannot tear it. A click without a drag still changes tabs.
        """
        if not dpg.does_item_exist("tabs"):
            return
        down = dpg.is_mouse_button_down(dpg.mvMouseButton_Left)
        was = getattr(self, "_tab_mouse_down", False)
        self._tab_mouse_down = down
        if not down:
            self._tab_press = None
            return
        if not was:
            self._tab_press = None
            for tab, _page, _title in self.TEAR_PAGES:
                if not dpg.does_item_exist(tab) or not dpg.is_item_shown(tab):
                    continue
                if dpg.get_item_state(tab).get("hovered"):
                    self._tab_press = (tab, tuple(dpg.get_mouse_pos(local=False)))
                    break
            return
        press = getattr(self, "_tab_press", None)
        if not press:
            return
        tab, origin = press
        pos = tuple(dpg.get_mouse_pos(local=False))
        if abs(pos[0] - origin[0]) + abs(pos[1] - origin[1]) < 16:
            return
        self._tab_press = None
        self.tear_page(tab)

    _GATE_FLASH_S = 0.9

    def gate_is_off(self, tag):
        """True only when that checkbox is on screen and clear."""
        return bool(dpg.does_item_exist(tag) and not dpg.get_value(tag))

    def flash_gate(self, checkbox, boxes=()):
        """Pulse the checkbox and the text boxes the user just tried."""
        until = time.perf_counter() + self._GATE_FLASH_S
        flashes = getattr(self, "_gate_flashes", None)
        if flashes is None:
            flashes = {}
            self._gate_flashes = flashes
        for tag in (checkbox, *boxes):
            if tag and dpg.does_item_exist(tag):
                flashes[tag] = until

    def _gate_flash_theme(self):
        theme = getattr(self, "_gate_flash_theme_id", None)
        if theme is not None:
            return theme
        with dpg.theme() as theme:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvThemeCol_FrameBg, BAD)
                dpg.add_theme_color(dpg.mvThemeCol_FrameBgHovered, (255, 130, 130))
                dpg.add_theme_color(dpg.mvThemeCol_FrameBgActive, (220, 60, 60))
                dpg.add_theme_color(dpg.mvThemeCol_Border, BAD)
                dpg.add_theme_color(dpg.mvThemeCol_CheckMark, (255, 255, 255))
                dpg.add_theme_style(dpg.mvStyleVar_FrameBorderSize, 1)
        self._gate_flash_theme_id = theme
        return theme

    def tick_gate_flashes(self):
        flashes = getattr(self, "_gate_flashes", None)
        if not flashes:
            return
        now = time.perf_counter()
        lit = int(now * 8) % 2 == 0
        theme = self._gate_flash_theme() if lit else 0
        done = []
        for tag, until in flashes.items():
            if now >= until or not dpg.does_item_exist(tag):
                done.append(tag)
                if dpg.does_item_exist(tag):
                    dpg.bind_item_theme(tag, 0)
                continue
            dpg.bind_item_theme(tag, theme)
        for tag in done:
            flashes.pop(tag, None)

    def note_nct_typed(self, channel):
        """Flicker the current-DAC box. Typing does not write."""
        if self.gate_is_off("i2c_mode"):
            self.flash_gate("i2c_mode", (f"nct_current_{channel}",))

    def note_gated_knob(self, key):
        """Flicker when an I2C or rail-limit knob is used with its box clear.

        Does not write, and does not apply to Stock.
        """
        if key in ("i2crail", "icxnv", "icxfb"):
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", (f"in_{key}",))
                return True
        elif str(key).startswith("vlim") and self.gate_is_off("vlim_mode"):
            self.flash_gate("vlim_mode", (f"in_{key}",))
            return True
        return False

    def _vlim_input_tags(self, rail, limits):
        suffix = {"reliability": "rel", "alt_reliability": "alt",
                  "overvoltage": "ov", "vmin": "lo"}
        prefix = "vlim1_" if rail == 1 else "vlim_"
        return tuple("in_" + prefix + suffix[field]
                     for field in limits if field in suffix)

    def layout_shared_header(self, viewport_width):
        """Reserve the right column for recovery; wrap card details on the left."""
        if not dpg.does_item_exist("hdr_identity"):
            return
        label = dpg.get_item_configuration("panic_pnp_reset")["label"]
        button_text = dpg.get_text_size(label, font=self._fonts.get("ui", 0))
        title = dpg.get_text_size(dpg.get_value("hdr"), font=self._fonts.get("big", 0))
        card_label = dpg.get_text_size("card", font=self._fonts.get("sel", 0))
        if not button_text or not title or not card_label:
            return  # Font measurements become available after the first frame.
        button_width = int(button_text[0] + self.s(28))
        left_width = max(self.s(80), viewport_width - button_width - self.s(32))
        inline = left_width >= title[0] + card_label[0] + self.s(460)
        dpg.configure_item("hdr_panic_column", width_fixed=True, init_width_or_weight=button_width)
        dpg.configure_item("hdr_identity", horizontal=inline)
        dpg.configure_item("hdr", wrap=left_width)
        combo_space = left_width - card_label[0] - self.s(12)
        if inline:
            combo_space -= title[0] + self.s(12)
        dpg.configure_item("hdr_card", width=min(self.s(420), max(self.s(80), int(combo_space))))
        dpg.configure_item("hdr_details", wrap=left_width)
        dpg.configure_item("stale", wrap=left_width)

    def tw_block_h(self, wrap):
        """Vertical cost of the always-visible timing-write block.

        Measured for the same reason tim_hdr_h is: three of its lines wrap and
        two of them are empty until something happens, so a fixed number would
        be wrong at every width and wrong again after the first write."""
        lh = self.text_h("Ag", "ui") or self.s(19)
        h = lh                                    # the heading line
        for tag in ("tw_warn", "tw_hint", "tw_plan", "tw_result", "tw_backup"):
            if dpg.does_item_exist(tag):
                txt = dpg.get_value(tag) or ""
                if txt:
                    h += self.text_h(txt, "ui", wrap) or lh
        h += 2 * (lh + self.s(12))                # the two button rows
        h += self.s(20) + lh                      # spacers and the separator
        return h

    def tim_hdr_h(self, wrap):
        """Measured, not guessed - same reason as tile_height(): the warning
        line wraps, and at some widths a fixed height would either clip the
        clock this tab's whole ns column depends on or leave a scrollbar on a
        box with nothing to scroll."""
        lh = self.text_h("Ag", "ui") or self.s(19)
        h = lh * 3 + self.s(28)
        if dpg.does_item_exist("tim_warn") and dpg.is_item_shown("tim_warn"):
            h += self.text_h(dpg.get_value("tim_warn") or "Ag", "ui",
                             wrap) or lh
        return int(h)

    def mem_fmt(self, reported):
        """True memory clock when the type is known, else raw NVAPI figure."""
        if not isinstance(reported, (int, float)):
            return "--", ""
        div = self.gpu.static.get("mem_div")
        gbps = reported * 2 / 1000.0
        mtype = self.gpu.static.get("mem_type", "unknown")
        if div:
            v = reported / div
            return (f"{v:.1f}".rstrip("0").rstrip("."),
                    f"{mtype} \u00b7 {gbps:.2f} Gbps")
        return f"{reported:.0f}", f"{mtype} \u00b7 {gbps:.2f} Gbps (raw)"

    def refresh_monitor(self, d):
        # first: it qualifies the CORE CLOCK tile written just below it, and
        # it rides the same snapshot - no extra driver call (see GPU.read)
        self.refresh_domains(d)
        dpg.set_value("t_core", str(d.get("core", "--")))
        dpg.set_value("s_core", f"P{d.get('pstate','?')}")
        # XBAR: measured to follow core frequency, NOT the voltage rail
        # (at 1800 MHz locked, vcore spanning 912-1069 mV left it at 1725).
        xb, core = d.get("xbar"), d.get("core")
        dpg.set_value("t_xbar", str(xb if xb is not None else "--"))
        dpg.set_value("s_xbar",
                      f"{xb - core:+d} vs core" if (xb and core) else "--")
        mtxt, msub = self.mem_fmt(d.get("mem"))
        dpg.set_value("t_mem", mtxt)
        dpg.set_value("s_mem", msub)
        dpg.set_value("t_edge", str(d.get("temp_edge", "--")))
        hot = d.get("temp_hotspot")
        if hot is not None:
            col = BAD if hot >= 90 else WARN if hot >= 80 else GOOD
            dpg.set_value("t_hot", f"{hot:.0f}")
            dpg.configure_item("t_hot", color=col)
            dpg.set_value("s_hot",
                          f"\u0394 {d.get('temp_delta',0):.0f} \u00b0C over edge")
        # POWER, corrected for a shunt mod when one is configured. The card
        # measures rail current as a voltage across a sense resistor and
        # divides by the resistance it was BUILT to expect, so a modified
        # shunt makes it under-report by exactly R_orig/R_effective - and the
        # limit is enforced on the number it believes, which is why the real
        # ceiling is shown too. See shuntmod.
        pw = d.get("power_w")
        limit_mw = d.get("pl_now_mw")
        lim = limit_mw / 1000 if limit_mw is not None and limit_mw > 0 else None
        limit_text = f"limit {lim:.0f} W" if lim is not None else "limit unavailable"
        sh = self.shunt
        if sh.active and pw is not None:
            dpg.set_value("t_pwr", f"{sh.apply(pw):.0f}")
            dpg.configure_item("t_pwr", color=WARN if sh.exact else BAD)
            dpg.set_value(
                "s_pwr",
                f"raw {pw:.0f} W x{sh.factor:.4g}"
                + ("" if sh.exact else " est")
                + "\n" + limit_text
                + (f" = {lim * sh.factor:.0f} W real" if lim is not None else ""))
        else:
            dpg.set_value("t_pwr", f"{pw:.0f}" if pw is not None else "--")
            dpg.configure_item("t_pwr", color=ACCENT)
            dpg.set_value("s_pwr", limit_text)
        vc = d.get("vcore_mv")
        dpg.set_value("t_vcore", f"{vc:.0f}" if vc is not None else "--")
        # its own guard: a fault in the measured line must not stop the rest
        # of the page from drawing
        try:
            self.refresh_real_clocks(d)
        except Exception as exc:                                  # noqa: BLE001
            try:
                self.log_once("real_clock", f"measured clock: {exc}")
                # a fault must read as "not judged", not leave an old verdict
                # under a tile that has moved on
                for key in self.REAL_TILES:
                    dpg.set_value(f"r_{key}", "measured: --")
                    dpg.set_value(f"rt_{key}", f"The measured line could not be drawn this "
                                               f"time ({exc}); nothing is judged.")
                    dpg.configure_item(f"r_{key}", color=DIM)
                self._real_col = {key: "dim" for key in self.REAL_TILES}
                # nor may the log count a reading the blanked line does not show
                tracker = getattr(self, "_real", None)
                self._gap_seen = tracker.last("core") if tracker is not None else None
                self._gap_hist = []
            except Exception:                                     # noqa: BLE001
                pass
        else:
            getattr(self, "_once", {}).pop("real_clock", None)

        em = d.get("event_mask", 0)
        for bit, name in EVENT_REASONS:
            on = bool(em & bit)
            dpg.configure_item(f"lamp_{name}",
                               color=(GOOD if name == "Idle" else BAD) if on
                               else IDLE_COL)
        pdv = d.get("perf_decrease", 0)
        for bit, name in PERF_DECREASE_BITS:
            dpg.configure_item(f"pd_{name}",
                               color=BAD if (pdv & bit) else IDLE_COL)

        # TDP used = actual draw / the limit currently enforced. The old
        # "PL tgt" bar showed the limit SETTING (a constant 123%), which told
        # you nothing about how hard the card is working.
        lim_w, draw_w = lim, pw
        power_known = lim_w is not None and draw_w is not None
        tdp_pct = draw_w / lim_w * 100.0 if power_known else 0.0
        vals = {"gpu": d.get("pwr_gpu_pct", 0), "board": d.get("pwr_board_pct", 0),
                "tdp": tdp_pct, "ugpu": d.get("util_gpu", 0),
                "ufb": d.get("util_fb", 0), "uvid": d.get("util_vid", 0),
                "ubus": d.get("util_bus", 0)}
        for key, v in vals.items():
            dpg.set_value(f"bar_{key}", max(0.0, min(1.0, float(v) / 100.0)))
            # re-theme only on a band change - rebinding every frame is churn
            band = "bad" if v >= 95 else ("warn" if v >= 80 else "ok")
            if self._bar_band.get(key) != band and key in self._bar_themes:
                self._bar_band[key] = band
                dpg.bind_item_theme(f"bar_{key}", self._bar_themes[key][band])
            if key == "tdp":
                dpg.configure_item(
                    f"bar_{key}",
                    overlay=(f"{tdp_pct:.0f}%   {draw_w:.0f} / {lim_w:.0f} W"
                             if power_known else "power / limit unavailable"))
            else:
                dpg.configure_item(f"bar_{key}", overlay=f"{v:.0f}%")

        errt = d.get("pcie_err_total", 0)
        txt = (f"Gen {d.get('pcie_gen','?')}  x{d.get('pcie_width','?')}\n"
               f"errors: {errt}  (since launch {d.get('pcie_err_since',0)})")
        if errt:
            nz = {k: v for k, v in d.get("pcie_err", {}).items() if v}
            txt += "\n" + "  ".join(f"{k}:{v}" for k, v in nz.items())
        dpg.set_value("pcie", txt)
        dpg.configure_item("pcie", color=GOOD if errt == 0 else BAD)

        fans = d.get("fans", [])
        fantxt = "  ".join(f"fan{i}: {duty if duty is not None else '--'}% "
                           f"{rpm if rpm is not None else '--'}rpm"
                           for i, (duty, rpm) in enumerate(fans)) or "--"
        mscale, munit = self.gpu.mem_offset_scale()
        moff = d.get("mem_off", 0)
        mdisp = moff / mscale if isinstance(moff, (int, float)) else 0
        # BOTH lock mechanisms, read back from the driver rather than from this
        # app's own record - so a lock set by another tuner, or left behind by
        # an earlier run, shows up here even though nothing in this session
        # took it. The V/F voltage is the one REQUESTED, not the point held
        # (the driver echoes it back - see nvbackend's VF_LOCK_* block), so it
        # is labelled as a request.
        vfmv = d.get("vf_lock_mv")
        ck = d.get("clk_lock_mhz")
        dpg.set_value("state",
                      f"energy {d.get('energy_j',0):.0f} J\n{fantxt}\n"
                      f"offsets: core {d.get('core_off',0):+d} MHz   "
                      f"mem {mdisp:+g} {munit}\n"
                      f"volt-boost {d.get('vboost_pct','--')}%   "
                      f"VF-locked {d.get('vf_locked_domains') or 'none'}"
                      + (f" (asked {vfmv:.2f} mV)" if vfmv else "")
                      + (f"   clk-locked [{ck[0]}..{ck[1]}] MHz" if ck
                         else "   clk-locked none"))

    # ====================================================================== #
    #  CONTROL                                                               #
    # ====================================================================== #
    # label / slider / typed value / live readout / Apply / extra, in UNSCALED
    # px. Every knob group builds its table from this one tuple, so Apply is a
    # straight column down the tab instead of landing wherever each row's label
    # happened to end.
    #
    # The typed-value box sits beside the slider rather than after the live
    # readout because the two are one control: the number being ASKED for. The
    # live column keeps its place between them and Apply for the reason given
    # in slider_row - rows differ in whether they carry an extra button.
    # label, slider, typed value, live, Apply, extra.
    # Slider and value box were sized for numbers far longer
    # than the 3-4 digits any knob here carries; the width they
    # were wasting is what made the tab need scrolling.
    KNOB_COLS = (210, 200, 66, 92, 78, 74)

    # One Control-tab column, unscaled: the knob table plus the padding either
    # side of it. The viewport sizes itself from this same number, so a column
    # and the window it has to fit in can never drift apart.
    KNOB_COL_PAD = 34

    def knob_col_width(self):
        """Width of ONE knob column, scaled for this display."""
        return self.s(sum(self.KNOB_COLS) + self.KNOB_COL_PAD)

    # Per-domain clock offsets, in the order they are shown. Only rows whose
    # domain the driver actually accepts are built (see build_control), so a
    # card with a shorter domain list shows a shorter list of knobs.
    #
    # The indices are the CONTROL BLOCK's own, established by writing to each
    # and recording which clock moved - they are NOT the private clock getter's
    # numbering, and assuming they were is what briefly put a "SYS" label on
    # the index that actually drives memory.
    #
    # Deliberately absent: control 0 (GPC) and control 2 (MEM). Both work, and
    # both already have a knob above driven through NVML. Two sliders writing
    # one clock by different mechanisms is a way to make a card disagree with
    # its own UI. GPC is additionally the ratio MASTER - moving it drags XBAR,
    # SYS, LTC and VIDEO with it, which is not what someone reaching for a
    # single-domain offset expects.
    # (key, CONTROL index, fallback label, note)
    #
    # NEITHER A NAME NOR A PRIVATE DOMAIN IS STORED HERE, and both omissions
    # are the same lesson twice. The control index is the only stable thing:
    # which PRIVATE domain it moves differs by architecture (TU102 answers on
    # 1/2/21/5, GP102 on 16/17), and the NAME of that domain differs too. Both
    # are resolved at render time from the card in front of us - the pairing
    # from GPU.clkdom_pairing(), the name and its confidence grade from the
    # same rows the Monitor's domain table draws.
    #
    # An earlier build hardcoded the Turing pairing here. On a GP102 that put
    # the amber TU102 name "SYSCLK?" on a knob and read its live value from a
    # domain that is unpopulated on Pascal - a wrong name beside a dead number,
    # which is exactly the failure the domain table is gated to prevent. The
    # fallback label is used only when the pairing is unknown, and it is
    # deliberately a bare description rather than a borrowed name.
    # A named tuple, not a bare one, and for a reason worth keeping: this table
    # is read from two places, and while it was a plain tuple, dropping the
    # label field updated one unpack site and silently broke the other. Nothing
    # caught it - a bad unpack is a RUNTIME error, so it compiles clean and
    # then throws once a tick inside the refresh, which reads as "the display
    # stopped working" rather than as a traceback. Attribute access cannot fail
    # that way.
    DOMAIN_KNOBS = (
        # Floors to this card's grid, like the core offset. A ratio slave of
        # GPC: past roughly 1:1 the governor clamps it or pulls the core up
        # with it.
        DomainKnob("xbar", 1, "crossbar", None),
        DomainKnob("sys", 3, "control domain 3", None),
        # VIDEO sits at a DIFFERENT control index per architecture, so it needs
        # two entries rather than one. Both are listed and
        # clkdom_controls_for_ui() decides which is offered: Turing only shows
        # controls it has a measured pairing for (4 is not one of them - it
        # accepts writes on TU102 and moves nothing), and Blackwell only shows
        # CLKDOM_BLACKWELL_CONTROLS. So exactly one of these appears on any
        # given card, never both.
        DomainKnob("video", 5, "control domain 5", None),
        # Measured on RTX 5080 / 580.97: control 4 moves the NVML video clock
        # +195 MHz for a +200 request while leaving GPC and XBAR untouched.
        DomainKnob("video_bw", 4, "control domain 4", None),
        # Can move LESS than requested depending on where the clock already
        # sits: +45 has been measured landing as +30 in one state and +45 in
        # another. Watch the live value.
        DomainKnob("ltc", 9, "control domain 9", None),
        # The ordinary memory slider follows the declared range on either
        # API. NVML memory deltas are doubled relative to NVAPI Pstates20:
        # RTX -2000..+6000 NVML units equals -1000..+3000 NVAPI MHz, or
        # -250..+750 true MHz. nvbackend normalizes these for the UI.
        # This additional control-domain request is a separate mechanism.
        # It stayed within the measured envelope on Turing, while Pascal
        # could extend the clock beyond the ordinary slider's ceiling.
        #
        # This route does not consult that range at all -
        # set_clk_domain_offset writes a raw signed kHz field with no check of
        # any kind - which is exactly why it is XOC-only and why its upper
        # bound below is Druta's own invention rather than a measured fact.
        # The fallback name matters more here than for the others: this
        # is the one knob that appears on cards with no measured
        # pairing, where the fallback IS the label. "control domain 2"
        # would tell a user nothing about what they are moving.
        DomainKnob("memdom", 2, "Additional Memory Clock", None, True),
    )

    def domain_knob_label(self, kn, rows=None):
        """(label, colour, private domain) for a per-domain offset knob.

        The name and its confidence come from the SAME rows the Monitor's
        domain table draws, so a knob cannot make a claim the table contradicts
        - including on a card whose domain numbering the app has never seen,
        where the honest answer is a bare index and a dim colour."""
        memory_label = ("Additional Memory Clock Offset (MHz)"
                        if kn.ctrl == 2 else None)
        if self.gpu.clkdom_is_blackwell():
            # Blackwell's control block is independently identified by the
            # version/layout probe.  Do not force its control index through
            # the TU102 private-getter pairing: that would display a valid
            # offset beside the wrong live clock.  The return value is the
            # control index only so callers can retain their existing shape.
            name = self.gpu.clkdom_control_label(kn.ctrl)
            return (memory_label or f"{name} requested offset (MHz)",
                    GOOD, kn.ctrl)
        priv = self.gpu.clkdom_pairing(rows).get(kn.ctrl)
        if priv is None:
            return (memory_label or f"{kn.fallback} offset (MHz)", DIM, None)
        row = next((r for r in (rows or []) if r.get("domain") == priv), None)
        name = (row or {}).get("name") or ""
        grade = (row or {}).get("grade", PRIV_UNNAMED)
        shown = (name + "?") if grade == PRIV_LIKELY else (
            name or f"domain {priv}")
        return (memory_label or f"{shown} clock offset (MHz)",
                self.GRADE_COL.get(grade, DIM), priv)

    def knob_cols(self, widths=None):
        for w in widths or self.KNOB_COLS:
            dpg.add_table_column(width_fixed=True,
                                 init_width_or_weight=self.s(w))

    # The two fields Link ties together. vmin is not one of them: it is a
    # floor and shares nothing with either ceiling.
    VLIM_LINKED = ("reliability", "alt_reliability")

    def rail_limit_diagnostics(self):
        """Return the backend's current rail verdict, failing closed on errors."""
        getter = getattr(self.gpu, "volt_rail_diagnostics", None)
        if not callable(getter):
            return {"available": False,
                    "reason": "This GPU backend does not provide rail diagnostics.",
                    "rails": {}}
        try:
            result = getter()
        except Exception as exc:                               # noqa: BLE001
            return {"available": False,
                    "reason": f"Rail detection could not be completed ({exc}). Retry detection.",
                    "rails": {}}
        if not isinstance(result, dict) or not isinstance(result.get("rails"), dict):
            return {"available": False,
                    "reason": "Rail detection did not return a usable result. Retry detection.",
                    "rails": {}}
        return result

    def rail_limit_support(self, limits, diagnostic):
        """Find writable rails from the current control block and diagnosis."""
        reported = diagnostic.get("rails", {}) if isinstance(diagnostic, dict) else {}
        verdicts = {}
        for rail in (0, 1):
            row = reported.get(rail, reported.get(str(rail), {}))
            verdicts[rail] = isinstance(row, dict) and bool(row.get("available"))

        # A successful diagnosis cannot authorize a widget whose fresh control
        # data is absent.  The slider would otherwise carry an old request into
        # a later write after a transient getter failure.
        for rail in verdicts:
            control = (limits or {}).get(rail)
            verdicts[rail] = bool(verdicts[rail] and isinstance(control, dict)
                                  and control.get("_base_mv"))
        return verdicts

    @staticmethod
    def rail_limit_status(diagnostic, support):
        """Turn backend details into a brief, nontechnical UI explanation."""
        write_error = (diagnostic or {}).get("last_write_error")
        ready = ["NVVDD" if rail == 0 else "MSVDD"
                 for rail, available in support.items() if available]
        if ready:
            missing = []
            reported = (diagnostic or {}).get("rails", {})
            for rail, available in support.items():
                if available:
                    continue
                row = reported.get(rail, reported.get(str(rail), {}))
                reason = row.get("reason") if isinstance(row, dict) else None
                missing.append(("NVVDD" if rail == 0 else "MSVDD")
                               + (f": {reason}" if reason else " unavailable"))
            message = (f"Rail limits ready for {', '.join(ready)}."
                       + (" " + " ".join(missing) if missing else ""))
            if write_error:
                message += f" The last rail-limit write was not confirmed: {write_error}"
            return message, True
        reason = (diagnostic or {}).get("reason") or (
            "The driver did not provide current rail controls.")
        return f"Rail limits are unavailable: {reason}", False

    def update_rail_limit_diagnostic_ui(self, diagnostic, support):
        """Synchronize the header gate after an explicit diagnostic read."""
        self._rail_writable = {rail for rail, available in support.items() if available}
        message, available = self.rail_limit_status(diagnostic, support)
        self._rail_limits_available = available
        if dpg.does_item_exist("vlim_mode"):
            dpg.configure_item("vlim_mode", enabled=available)
        if dpg.does_item_exist("vlim_status"):
            dpg.set_value("vlim_status", message)
            dpg.configure_item("vlim_status", color=GOOD if available else WARN)
        if dpg.does_item_exist("vlim_badge"):
            dpg.set_value("vlim_badge", "Rail limits: " + ("ready" if available else "unavailable"))
            dpg.configure_item("vlim_badge", color=GOOD if available else WARN)

    def rail_limits_available(self):
        """Whether this built UI currently has a fresh writable rail."""
        return bool(getattr(self, "_rail_writable", set()))

    def copy_rail_limit_diagnostics(self):
        """Copy raw detection details for support without changing the GPU."""
        diagnostic = self.rail_limit_diagnostics()
        try:
            dpg.set_clipboard_text(json.dumps(diagnostic, indent=2, default=str))
            self.log("rail detection details copied to clipboard", True)
        except Exception as exc:                               # noqa: BLE001
            self.log(f"clipboard unavailable: {exc}", False)

    def apply_vlim(self, rail=0, **limits):
        """Write one rail's limits and report what the card actually took.

        One knob per FIELD, passed straight through. Druta does not synthesise
        a ceiling out of the two that interact - that would mean picking a
        mapping and hiding it - but Link is the opt-in version of the same
        convenience: tick it and moving either reliability field writes both to
        that voltage, which is the common case, while the two knobs stay on
        screen saying what they hold. Untick it and they are independent again.

        Linking makes the voltage-boost slider inert, because both ends of the
        range it interpolates across land on the same volt. That is a real
        consequence of asking for one number, so the log line reports what was
        written and what it reaches, and the readout keeps showing both fields.
        """
        if rail not in getattr(self, "_rail_writable", set()):
            self.log("rail controls are unavailable; use Retry detection before writing", False)
            return
        if self.gate_is_off("vlim_mode"):
            self.flash_gate("vlim_mode", self._vlim_input_tags(rail, limits))
            self.log("tick 'Rail limits' first. Nothing was written.", False)
            return
        if not self.guard():
            return
        try:
            limits = {field: self.knob_input_value("vlim", value)
                      for field, value in limits.items()}
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"voltage limit input: {exc}", False)
            return
        if (dpg.does_item_exist("vlim_link") and dpg.get_value("vlim_link")):
            named = [k for k in self.VLIM_LINKED if k in limits]
            # Only when exactly one of the pair was moved: a call that already
            # names both is explicit and must not be second-guessed.
            if len(named) == 1:
                limits = dict(limits, **{k: limits[named[0]]
                                         for k in self.VLIM_LINKED})
        ok, msg = self.write_rail_limit_action(
            {rail: tuple(limits)}, lambda: self.gpu.set_volt_rail_limits(rail, **limits),
            limits={rail: limits})
        self.log(msg, ok)
        if ok and rail == 1:
            live = self.gpu.read_rail_live_mv(1)
            self.log((f"MSVDD driver reading after request: {live:g} mV. "
                      "Stored controls and driver telemetry do not prove physical VOUT."
                      if live is not None else
                      "MSVDD request stored; driver rail telemetry unavailable."), live is not None)
        self.refresh_volt_limits()

    def sync_vcap_to_ceiling(self, raw):
        """Raise the V/F voltage cap to follow a raised NVVDD ceiling.

        The two are coupled and nothing said so before: the cap is where
        De-flatten and Max it STOP planning, so raising the rail ceiling
        without it means the extra voltage is permitted and never planned
        against - the card is allowed somewhere no tool on this tab will take
        it, which reads as the ceiling having done nothing.

        RAISES ONLY. Following the ceiling downward would silently shrink a
        band the user built on purpose, and a cap above what the rail delivers
        is harmless: below_cap() resolves it to the highest point at or below,
        so it lands on a real curve point either way.

        Snapped DOWN to the point grid for the same reason vcap_changed snaps
        down - the number in the box has to be a cap something can actually be
        planned against.
        """
        if not ((raw or {}).get(0) and dpg.does_item_exist("vcap")):
            return
        reach = GPU.rail_ceiling_mv(raw[0])
        cur = float(dpg.get_value("vcap"))
        if not math.isfinite(reach):
            return
        snapped = math.floor(reach / self.VCAP_STEP + 1e-9) * self.VCAP_STEP
        if snapped <= cur + 1e-6:
            return
        dpg.set_value("vcap", snapped)
        self.vf_redraw()
        self.log(f"V/F voltage cap raised {cur:.2f} -> {snapped:.2f} mV, "
                 f"following the NVVDD ceiling at {reach:.0f} mV. De-flatten "
                 f"and Max it plan up to that line, so it has to move or the "
                 f"headroom you just allowed goes unused.", True)

    def stock_knob(self, key):
        """Put ONE knob back to stock and apply it.

        Goes through the row's own apply callback rather than writing the card
        directly: a second path to the same register is how the button and the
        slider end up disagreeing about what was written.
        """
        if getattr(self, "_profile_pending", None) or getattr(self, "_i2c_busy", False):
            return
        if key in ("icxnv", "icxfb"):
            self.log("Use NVVDD Auto to release its manual request. FBVDD has a separate request.", False)
            return
        if key == "i2crail" and getattr(self.rail, "requires_verification", False):
            if self.guard():
                self.report(self.reset_i2c_rail())
                self.sync_profile_rail_sliders()
            return
        if key == "i2crail" and getattr(self.rail, "absolute_voltage", False):
            if self.guard() and self.i2c_gate()[0]:
                self.autosave_before("i2c-voltage-auto")
                self.report(self.rail.reset())
                self.sync_profile_rail_sliders()
            return
        if key.startswith("current"):
            policy = int(key.removeprefix("current"))
            # Stock is the driver's value: under a raised board limit that is
            # the value it derives, not the rated default (stock_power_policy)
            stock = getattr(type(self.gpu), "stock_power_policy", None)
            if callable(stock):
                if self.guard():
                    self.report(self.write_tuning_action("power", "stock", lambda: self.gpu.stock_power_policy(policy)))
                    self.refresh_current_limits(sync=True)
                    # its own row in the list is a read-only mirror; the
                    # re-derived sliders follow, staged ones stay
                    self.refresh_power_policies(force=True)
                return
            rows = self.read_current_limit_rows()
            row = next((r for r in rows if r["policy"] == policy), None)
            if row is None:
                self.log("current limit could not be read; Stock was not applied", False)
                return
            if self.guard():
                self.report(self.write_tuning_action("power", "stock",
                                                    lambda: self.gpu.set_current_limit_ma(policy, row["default_ma"])))
                self.refresh_current_limits(sync=True)
            return
        if key.startswith("vlim"):
            # ONE field on ONE rail. These share a block, and resetting the
            # block put the other rail back to stock along with it - pressing
            # Stock beside an MSVDD knob silently discarded the NVVDD ceiling.
            rail = 1 if key.startswith("vlim1") else 0
            field = {"rel": "reliability", "alt": "alt_reliability",
                     "ov": "overvoltage", "lo": "vmin"}[key.rsplit("_", 1)[1]]
            ok, msg = self.write_rail_limit_action(
                {rail: (field,)}, lambda: self.gpu.reset_volt_rail_limits(rail=rail, fields=(field,)),
                reset=True)
            self.log(msg, ok)
            self.refresh_volt_limits()
            # a Stock reset can drop a hold's headroom record outright; a hold
            # still in force gets its headroom planned again from the new values
            return self.sync_hold_headroom(replan=True)
        if key == "pl":
            val = self.gpu.static.get("pl_def_mw", 260000) / 1000
        else:
            val = 0
        for pre in ("sl_", "in_"):
            if dpg.does_item_exist(pre + key):
                dpg.set_value(pre + key, val)
        cb = self._knob_cb.get(key)
        if cb:
            cb(val)

    def apply_vlim_reset(self):
        if getattr(self, "_profile_pending", None) or getattr(self, "_i2c_busy", False):
            return
        ok, msg = self.write_rail_limit_action(None, self.gpu.reset_volt_rail_limits, reset=True)
        self.log(msg, ok)
        self.refresh_volt_limits()
        self.sync_hold_headroom(replan=True)

    def write_rail_limit_action(self, selection, writer, *, limits=None, reset=False):
        """Save only the user requests this rail action can replace."""
        with self.gpu._lock:
            try:
                if reset and selection is None:
                    self.gpu.read_volt_rail_limits()
                    initial = (self.gpu._volt_rail_profile() or {}).get("poweron", {})
                    selection = {rail: self.gpu.VOLT_LIMIT_FIELDS for rail in initial}
                    if not selection:
                        raise ValueError("initial rail fields are unavailable")
                state = profiles.capture_rail_limits(self.gpu, selection)
                if limits is not None:
                    current = self.gpu.read_volt_rail_limits() or {}
                    wanted = {str(rail): {field: round((value - current[rail]["_base_mv"][field]) * 1000)
                                          for field, value in fields.items()}
                              for rail, fields in limits.items()}
                    if state["rail_limits"] == wanted:
                        return True, "Rail limit requests already match; nothing written"
                name, _, missing = profiles.autosave_state("rail-limits-reset" if reset else "rail-limits", state)
                if missing:
                    raise ValueError("; ".join(missing))
                self.log(f"Undo point saved as '{name}'", None)
            except Exception as exc:
                if not reset:
                    return False, f"Could not save rail-limit Undo: {exc}; nothing written"
                self.log(f"Could not save rail-limit Undo: {exc}; continuing the explicit first-read reset", False)
            try:
                return writer()
            except Exception as exc:
                return False, f"Rail-limit write failed: {exc}; Undo snapshot retained if captured"

    def refresh_volt_limits(self):
        """Put the knobs and the readout back onto what the card reports.

        Called after every write rather than trusting the requested number:
        this block stores a request verbatim, so the only honest thing to show
        is what a fresh read gives back.
        """
        raw = self.gpu.read_volt_rail_limits()
        # Every rail write lands here, including a Stock button, Reset all, a
        # profile load or Undo that overwrote a headroom raise. If the recorded
        # raise is no longer fully on the card, take off what is left of it and
        # plan again from the user's new values (not re-entrant with the sync).
        gpu = self.headroom_backend()
        if (gpu and not getattr(self, "_headroom_syncing", False)
                and not getattr(self, "_headroom_reconciling", False)
                and gpu.hold_headroom_overwritten(raw)):
            self._headroom_reconciling = True
            try:
                self.log("headroom: the voltage limits were changed during the hold; "
                         "re-planning the headroom from the new values", None)
                self.restore_headroom()
                self.sync_hold_headroom(replan=True)
            finally:
                self._headroom_reconciling = False
            raw = self.gpu.read_volt_rail_limits()
        self.mirror_headroom_marker()
        # The card's own absolute view, read fresh alongside the deltas. It is
        # allowed to be None - it is a newer call than the limit block and a
        # card that lacks it must still show its limits - so every use of it
        # below falls back rather than assuming.
        state = self.gpu.read_volt_rail_state()
        diagnostic = self.rail_limit_diagnostics()
        support = self.rail_limit_support(raw, diagnostic)
        self.update_rail_limit_diagnostic_ui(diagnostic, support)
        # Before the readout, so the cap and the ceiling can never be shown
        # disagreeing for a frame.
        if support.get(0):
            self.ov_carryover(raw)
            # The USER's ceiling, not one lifted by hold headroom (this
            # window's or another window's on the same card): following the
            # raised one would move the cap up by the margin, and the next Max
            # it would hold (and raise) higher again, on every press.
            user_of = getattr(self.gpu, "user_rail_limits", None)
            raw_user = user_of(raw) if raw and callable(user_of) else raw
            if not isinstance(raw_user, dict):
                raw_user = raw
            self.sync_vcap_to_ceiling(raw_user)
        for r in (0, 1):
            cells = self.volt_limits_cells(raw, r, state, support.get(r, False))
            if not cells:
                continue
            if dpg.does_item_exist(f"vlim_txt{r}"):
                dpg.set_value(f"vlim_txt{r}", cells[1])
            if dpg.does_item_exist(f"vlim_reach{r}"):
                dpg.set_value(f"vlim_reach{r}", cells[2])
            if dpg.does_item_exist(f"vlim_live{r}"):
                dpg.set_value(f"vlim_live{r}", cells[3])
            if dpg.does_item_exist(f"vlim_eff{r}"):
                dpg.set_value(f"vlim_eff{r}", cells[4])
        # One knob per field, each showing its own value. The number they add
        # up to is in the readout line above, not folded into a slider.
        for key, field in (("vlim_rel", "reliability"),
                           ("vlim_alt", "alt_reliability"),
                           ("vlim_ov", "overvoltage"),
                           ("vlim_lo", "vmin"),
                           ("vlim1_rel", "reliability"),
                           ("vlim1_alt", "alt_reliability"),
                           ("vlim1_ov", "overvoltage"),
                           ("vlim1_lo", "vmin")):
            fields = (raw or {}).get(1 if key.startswith("vlim1") else 0)
            rail = 1 if key.startswith("vlim1") else 0
            if not (support.get(rail) and fields):
                continue
            val = GPU.abs_limit_mv(fields, field)
            for pre in ("sl_", "in_"):
                if dpg.does_item_exist(pre + key):
                    dpg.set_value(pre + key, val)

    @staticmethod
    def volt_limits_cells(raw, rail, state=None, supported=True):
        """One present rail as (label, fields, cap, live, effective).

        Only a confirmed profile can translate the delta block. Other cards
        can still show the driver's absolute limits and live reading without
        inheriting another card's voltage bases or boost headroom.
        """
        f = (raw or {}).get(rail)
        s = (state or {}).get(rail) or {}
        if supported and f and f.get("_base_mv"):
            limits = {key: GPU.abs_limit_mv(f, key)
                      for key in GPU.VOLT_LIMIT_FIELDS}
            cap = f"estimated cap {GPU.rail_ceiling_mv(f):.9g}"
            suffix = " estimated limits"
        elif s:
            limits = s
            cap = ""
            suffix = " (read-only)"
        else:
            return None
        fields = (f"rel {limits['reliability']:.9g} / "
                  f"alt {limits['alt_reliability']:.9g}\n"
                  f"ov {limits['overvoltage']:.9g} / "
                  f"vmin {limits['vmin']:.9g} mV")
        # Cap includes the confirmed boost headroom; effective is the card's
        # own limit readback. Keep both quantities separately labelled.
        live = f"live {s['live']:.9g} mV" if s.get("live") else "live --"
        eff = f"eff {s['effective']:.9g}" if s.get("effective") else ""
        return (("NVVDD" if rail == 0 else "MSVDD") + suffix,
                fields, cap, live, eff)

    def read_current_limit_rows(self):
        """An unavailable capability must not prevent the Control tab opening."""
        getter = getattr(self.gpu, "get_current_limits", None)
        if getter is None:
            return []
        try:
            rows = []
            for row in getter() or []:
                if (type(row.get("policy")) is int
                        and isinstance(row.get("label"), str)
                        and type(row.get("normal_maximum_ma")) is int):
                    rows.append(row)
            return rows
        except Exception:                                       # noqa: BLE001
            return []

    def build_current_limits_rows(self):
        """Show supported controls, or a visible diagnostic for missing policies."""
        self._current_limits = {}
        for row in self.read_current_limit_rows():
            policy = row["policy"]
            key = f"current{policy}"
            label = f"{row['label']} limit (A)"
            normal_ma = row["normal_maximum_ma"]
            lo, api_hi = row["minimum_ma"] / 1000.0, row["maximum_ma"] / 1000.0
            hi = min(normal_ma / 1000.0, api_hi)
            if lo > hi:
                continue
            init = row["limit_ma"] / 1000.0
            self._current_limits[policy] = dict(row)
            if init > hi:
                self._carryover_hi[key] = init

            def apply_for(p):
                return lambda value: self.apply_current_limit(p, value)

            def stock_for(k):
                return lambda: self.stock_knob(k)

            self.slider_row(key, label, lo, hi, init, apply_for(policy),
                            extra=("Stock", stock_for(key)),
                            xoc_lo=lo, xoc_hi=api_hi, decimals=3)
            with dpg.tooltip(f"live_{key}"):
                dpg.add_text("First line: reported rail current.\n"
                             "Second line: effective current ceiling.")
        diagnose = getattr(self.gpu, "current_limit_diagnostics", None)
        if diagnose is not None:
            diagnostic = diagnose()
            for policy, spec in diagnostic.get("expected_policies", {}).items():
                if policy in self._current_limits:
                    continue
                # These placeholders never enter the apply/profile/range registries.
                # Unknown limits are not represented as an editable zero-amp request.
                with dpg.table_row():
                    dpg.add_text(f"{spec['label']} limit (A)",
                                 wrap=self.s(self.KNOB_COLS[0] - 10), color=DIM)
                    dpg.add_slider_float(tag=f"unavailable_current{policy}",
                                         min_value=0, max_value=1, default_value=0,
                                         format="Unavailable", width=-1, enabled=False)
                    dpg.add_text("--")
                    detail = dpg.add_text("API unavailable", color=DIM,
                                          wrap=self.s(self.KNOB_COLS[3] - 4))
                    with dpg.tooltip(detail):
                        dpg.add_text(next((r["error"] for r in diagnostic.get("unavailable_policies", [])
                                               if r["policy"] == policy), None)
                                     or diagnostic.get("error") or "Policy not returned",
                                     wrap=self.s(550))
                    dpg.add_button(label="Copy info", width=-1,
                                   callback=lambda: dpg.set_clipboard_text(json.dumps(
                                       self.gpu.current_limit_diagnostics(), indent=2)))
                    dpg.add_text("Read only", color=DIM)
        self.refresh_current_limits()

    def refresh_current_limits(self, sync=False):
        """Refresh reported current and limits without discarding staged inputs."""
        if not getattr(self, "_current_limits", None):
            return
        rows = {r["policy"]: r for r in self.read_current_limit_rows()}
        changed = False
        for policy in self._current_limits:
            key, row = f"current{policy}", rows.get(policy)
            live = f"live_{key}"
            if dpg.does_item_exist(live):
                if row:
                    limit = f"{row['limit_ma'] / 1000.0:.3f}".rstrip("0").rstrip(".")
                    txt = f"{row['value_ma'] / 1000.0:.1f} A\n≤{limit} A"
                else:
                    txt = "unavailable"
                dpg.set_value(live, txt)
                dpg.configure_item(live, color=TEXT if row else DIM)
            if row is None:
                continue
            self._current_limits[policy] = dict(row)
            current = row["limit_ma"] / 1000.0
            r = self._slider_ranges[key]
            previous = self._carryover_hi.get(key)
            if current > r.hi:
                self._carryover_hi[key] = current
            else:
                self._carryover_hi.pop(key, None)
            changed |= previous != self._carryover_hi.get(key)
            if sync:
                for pre in ("sl_", "in_"):
                    if dpg.does_item_exist(pre + key):
                        dpg.set_value(pre + key, current)
        if changed or sync:
            self.sync_slider_ranges(self._xoc_bounds)

    def apply_current_limit(self, policy, amps):
        if not self.guard():
            return
        try:
            milliamps = int(round(float(amps) * 1000.0))
        except (TypeError, ValueError, OverflowError):
            self.log("current limit must be a finite number of amperes", False)
            return
        self.report(self.write_tuning_action("power", "current",
                                            lambda: self.gpu.set_current_limit_ma(policy, milliamps)))
        self.refresh_current_limits(sync=True)

    # ---- every policy in the driver's power-policy table ----------------- #
    # One slider per policy, bounded by the policy's own minimum and maximum as
    # the card reports them, with a typeable value like every other knob. The
    # board limit and the named current limits keep their sliders above and
    # appear here read-only. Each row's label is the channel's NOTE: a choice
    # of connector types or "others" with free text (policynames). The table
    # carries channel numbers, not rail names, so the note is the user's. A
    # connector note also says how many 12 V wires share the current, and a
    # current row on such a channel shows and colours its per-wire figure.
    POLICY_REFRESH_S = 1.0
    # wider label (note) and live (per-wire) columns than the main knob tables;
    # the section is full width
    POLICY_COLS = (320, 200, 66, 180, 78, 74)
    NOTE_W = 150

    @staticmethod
    def power_policy_hint(row):
        unit = {"mW": "W", "mA": "A"}.get(row["unit"], "?")
        # short enough to sit beside the note list in the label column
        return f"policy {row['policy']}, ch {row['channel']}, 0x{row['type']:02X}, {unit}"

    def channel_note(self, row):
        """The note the user gave this row's channel, or ''."""
        for entry in (getattr(self, "_policy_names", None) or {}).values():
            if entry["channel"] == row["channel"]:
                return entry["name"]
        return ""

    def row_scale(self, row):
        """(divisor, bands, suffix) for a CURRENT row whose channel note is a
        connector, or None: a cable's current per 12 V wire (WIRE_BANDS), the
        slot's current as a whole (SLOT_BANDS)."""
        if row.get("unit") != "mA":
            return None
        note = self.channel_note(row)
        if note == "PCIE":
            return 1, SLOT_BANDS, ""
        wires = policynames.wires(note)
        return (wires, WIRE_BANDS, "/wire") if wires else None

    def current_theme(self, colour):
        """Text colour for a value box; built once per colour per UI build
        (build_ui deletes unparented themes on a rebuild)."""
        themes = getattr(self, "_current_themes", None) or {}
        if colour not in themes or not dpg.does_item_exist(themes[colour]):
            with dpg.theme() as th:
                with dpg.theme_component(dpg.mvAll):
                    dpg.add_theme_color(dpg.mvThemeCol_Text, colour)
            themes[colour] = th
            self._current_themes = themes
        return themes[colour]

    def note_cell(self, row):
        """The label cell: the channel note's choice list, then the policy's
        description - or, for "others", the text box for the note."""
        key, policy = f"pp{row['policy']}", row["policy"]
        note = self.channel_note(row)
        choice = (note if note in policynames.CONNECTORS else
                  policynames.OTHER if note else "-")

        # factories, not default arguments: DearPyGui fills a callback's
        # parameters positionally (see slider_row's _fire)
        def chose(p):
            return lambda sender, value: self.set_power_policy_note(p, choice=value)

        def typed(p):
            return lambda sender, value: self.set_power_policy_note(p, text=value)

        rest = self.s(self.POLICY_COLS[0] - self.NOTE_W - 18)
        with dpg.group(horizontal=True):
            dpg.add_combo(("-", *policynames.CONNECTORS, policynames.OTHER), tag=f"note_{key}",
                          default_value=choice, width=self.s(self.NOTE_W), callback=chose(policy))
            dpg.add_text(self.power_policy_hint(row), tag=f"desc_{key}", color=DIM,
                         show=choice != policynames.OTHER)
            dpg.add_input_text(tag=f"name_{key}", hint=self.power_policy_hint(row), width=rest,
                               default_value=note if choice == policynames.OTHER else "",
                               show=choice == policynames.OTHER, callback=typed(policy))

    def policy_card_key(self, gpu=None):
        """Whose session power-policy state this is: the card's UUID, or its
        PCI slot when it reports none. A slot is good for this session only,
        so nothing keyed by it is written to disk."""
        gpu = gpu or self.gpu
        uuid = (getattr(gpu, "static", None) or {}).get("uuid")
        if uuid:
            return uuid
        try:
            slot = gpu.slot()
        except Exception:                                               # noqa: BLE001
            slot = ""
        return f"slot:{slot}" if slot else None

    def build_power_policy_section(self):
        self.save_power_policy_names(force=True)        # a rebuild must not drop a note
        prior_card = getattr(self, "_policy_names_card", None)
        prior_names = dict(getattr(self, "_policy_names", None) or {})
        self._power_policies = {}
        self._policy_synced = {}
        self._policy_names_dirty = None
        uuid = self.gpu.static.get("uuid")
        self._policy_names_uuid = uuid
        self._policy_names_card = self.policy_card_key()
        try:
            rows, error = self.gpu.read_power_policies()
        except Exception as exc:                                        # noqa: BLE001
            rows, error = [], str(exc)
        # a card with no UUID has nothing on disk: the same card rebuilt keeps
        # the notes typed this session
        stored = (policynames.load(uuid) if uuid else
                  prior_names if prior_card and prior_card == self._policy_names_card else {})
        self._policy_names = policynames.matching(stored, rows) if rows else {}
        self.gpu.power_policy_names = dict(self._policy_names)
        if error:
            dpg.add_text(f"Power policies unavailable: {error}", color=DIM, wrap=self.s(900))
            self.build_power_integral_panel()
            return
        with dpg.group(horizontal=True):
            dpg.add_text("Beware of your PSU's rating as you change power limit.", color=WARN)
            dpg.add_button(label="Max all", tag="pp_max_all", width=self.s(110),
                           callback=lambda: self.max_all_power_policies())
        self._ctl_widgets.append("pp_max_all")
        dpg.add_text("Changing the board power limit can recalculate other requests. Values you "
                     "set here are marked * and re-applied if recalculated. This preserves the "
                     "request; the effective limit can still be lower because of other votes. "
                     "Stock hands a policy back to the driver. Note a "
                     "channel by its connector, or 'others' for your own words; a current row on a "
                     "connector shows its current per 12 V wire, coloured: to 5 A white, 10 A "
                     "yellow, 13 A red, above that crimson. The slot (PCIE) is judged as a whole: "
                     "to 5.5 A white, 6.25 A yellow, 7 A red, above that crimson.",
                     color=DIM, wrap=self.s(900))
        with dpg.table(header_row=False, no_host_extendX=True,
                       policy=dpg.mvTable_SizingFixedFit):
            self.knob_cols(self.POLICY_COLS)
            for row in rows:
                self.power_policy_row(row)
        self.refresh_power_policies(sync=True)
        self.build_power_integral_panel()

    def build_power_integral_panel(self):
        from .power_integral_panel import PowerIntegralPanel
        self._power_integral_panel = PowerIntegralPanel(self)
        self._power_integral_panel.build()

    def power_policy_row(self, row):
        policy = row["policy"]
        key = f"pp{policy}"
        self._power_policies[policy] = dict(row)

        def apply_for(p):
            return lambda value: self.apply_power_policy(p, value)

        def stock_for(p):
            return lambda: self.stock_power_policy(p)

        def label_for(r):
            return lambda: self.note_cell(r)

        if row["writable"]:
            self.slider_row(key, "", row["minimum"] / 1000, row["maximum"] / 1000,
                            row["requested"] / 1000, apply_for(policy),
                            extra=("Stock", stock_for(policy)), decimals=3,
                            label_cell=label_for(row))
            self._policy_synced[policy] = row["requested"]
            return
        amount = lambda v: GPU._policy_amount(v, row["unit"])            # noqa: E731
        why = ("set with Power limit (W) on the Control tab" if row["board"] else
               "set with its current-limit slider on the Control tab" if row["named_current"] else
               f"no range to write ({amount(row['minimum'])} .. {amount(row['maximum'])})"
               if row["minimum"] >= row["maximum"] else
               f"read-only: {GPU.power_policy_unwritable_reason(row)}")
        with dpg.table_row():
            self.note_cell(row)
            dpg.add_text(why, color=DIM)
            dpg.add_text(amount(row["requested"]), tag=f"req_{key}", color=DIM)
            dpg.add_text("--", tag=f"live_{key}", color=DIM)
            self.bind(f"live_{key}", "mono")

    def apply_power_policy(self, policy, value):
        if not self.guard():
            return
        try:
            value = self.knob_input_value(f"pp{policy}", value)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"power policy {policy} input: {exc}", False)
            return
        self.report(self.write_tuning_action("power", "policy",
                                            lambda: self.gpu.set_power_policy(policy, int(round(value * 1000)))))
        self.refresh_power_policies(force=True, follow={policy})

    def stock_power_policy(self, policy):
        if not self.guard():
            return
        self.report(self.write_tuning_action("power", "stock", lambda: self.gpu.stock_power_policy(policy)))
        self.refresh_power_policies(force=True, follow={policy})
        self.refresh_current_limits(sync=True)

    def max_all_power_policies(self):
        if not self.guard():
            return
        steps = self.write_tuning_action("power", "maximum", self.gpu.max_all_power_policies)
        if isinstance(steps, tuple):
            self.report(steps)
            return
        for _step, ok, message in steps:
            self.log(f"max all: {message}", ok)
        top = self.gpu.static.get("pl_max_mw")
        if (not self.sync_power_slider_from_card() and top
                and any(step == "power limit" and ok for step, ok, _ in steps)):
            for tag in ("sl_pl", "in_pl"):
                if dpg.does_item_exist(tag):
                    dpg.set_value(tag, top / 1000)
        self.refresh_power_policies(sync=True)
        self.refresh_current_limits(sync=True)

    def show_channel_note(self, channel, note, choice=None):
        """Put a channel's note on every row of that channel."""
        if choice is None:
            choice = (note if note in policynames.CONNECTORS else
                      policynames.OTHER if note else "-")
        for policy, row in getattr(self, "_power_policies", {}).items():
            if row["channel"] != channel:
                continue
            key = f"pp{policy}"
            if dpg.does_item_exist(f"note_{key}"):
                dpg.set_value(f"note_{key}", choice)
            if dpg.does_item_exist(f"desc_{key}"):
                dpg.configure_item(f"desc_{key}", show=choice != policynames.OTHER)
            if dpg.does_item_exist(f"name_{key}"):
                dpg.configure_item(f"name_{key}", show=choice == policynames.OTHER)
                if choice == policynames.OTHER and dpg.get_value(f"name_{key}") != note:
                    dpg.set_value(f"name_{key}", note)

    def set_power_policy_note(self, policy, choice=None, text=None):
        """A note belongs to the CHANNEL - its power and its current rows share
        the physical input - so every row on it follows. choice is from the
        list ('-' clears, 'others' opens the text box); text is typed there."""
        row = getattr(self, "_power_policies", {}).get(policy)
        if row is None:
            return
        if text is not None:
            note, choice = (text or "").strip()[:policynames.NAME_MAX], policynames.OTHER
        elif choice in policynames.CONNECTORS:
            note = choice
        elif choice == policynames.OTHER:
            box = f"name_pp{policy}"
            note = ((dpg.get_value(box) or "").strip()[:policynames.NAME_MAX]
                    if dpg.does_item_exist(box) else "")
        else:
            note, choice = "", "-"
        names = dict(getattr(self, "_policy_names", {}) or {})
        for other, r in self._power_policies.items():
            if r["channel"] != row["channel"]:
                continue
            if note:
                names[other] = {"name": note, "channel": r["channel"], "type": r["type"]}
            else:
                names.pop(other, None)
        self._policy_names = names
        self.gpu.power_policy_names = dict(names)
        self._policy_names_dirty = time.monotonic()  # saved once typing pauses
        self.show_channel_note(row["channel"], note, choice)
        self.refresh_power_policies(force=True)

    def hand_over_power_policies(self, fresh):
        """Before switching to another card: the values the user set are
        session state on the GPU object, so keep the leaving card's for when
        it comes back and give the arriving card its own; save the leaving
        card's notes while they are still attributed to it."""
        self.save_power_policy_names(force=True)
        pins_by_card = getattr(self, "_pins_by_card", None) or {}
        leaving = self.policy_card_key()
        if leaving:
            pins_by_card[leaving] = dict(getattr(self.gpu, "_power_policy_pins", None) or {})
        self._pins_by_card = pins_by_card
        arriving = self.policy_card_key(fresh)
        if arriving and pins_by_card.get(arriving):
            fresh._power_policy_pins = dict(pins_by_card[arriving])

    def save_power_policy_names(self, force=False):
        dirty = getattr(self, "_policy_names_dirty", None)
        if dirty is None or (not force and time.monotonic() - dirty < 0.8):
            return
        self._policy_names_dirty = None
        uuid = getattr(self, "_policy_names_uuid", None) or self.gpu.static.get("uuid")
        ok, message = policynames.save(uuid, self._policy_names,
                                       rows=list(getattr(self, "_power_policies", {}).values()))
        if not ok:
            if not uuid:
                # said once per card, not on every pause in typing
                card = self.policy_card_key()
                if getattr(self, "_policy_no_uuid_said", None) == card:
                    return
                self._policy_no_uuid_said = card
                message += "; the notes are kept for this session only"
            self.log(message, False)

    def apply_profile_policy_names(self, state):
        """A loaded profile's notes become this card's notes, where they still
        match the live table (policynames.matching)."""
        names = policynames.clean((state or {}).get("power_policy_names"))
        rows = list(getattr(self, "_power_policies", {}).values())
        matched = policynames.matching(names, rows) if names and rows else {}
        if not matched:
            return
        self._policy_names = {**(getattr(self, "_policy_names", {}) or {}), **matched}
        self.gpu.power_policy_names = dict(self._policy_names)
        for entry in matched.values():
            self.show_channel_note(entry["channel"], entry["name"])
        self._policy_names_dirty = 0.0
        self.refresh_power_policies(force=True)

    def refresh_power_policies(self, sync=False, force=False, follow=()):
        """Live readings about once a second while the section is open.

        A slider follows the card's request when it moved without the user -
        the driver recalculating it from the board limit, a profile, Reset,
        another tool - unless the user has a different value staged in it.
        sync always follows on every row (a profile load, Max all), follow on the
        rows just applied; force skips the throttle only."""
        self.save_power_policy_names()
        if not getattr(self, "_power_policies", None):
            return
        now = time.monotonic()
        if not (sync or force):
            if (not dpg.does_item_exist("power_policy_header")
                    or not dpg.get_value("power_policy_header")
                    or now - getattr(self, "_policy_refresh_t", 0.0) < self.POLICY_REFRESH_S):
                return
        self._policy_refresh_t = now
        try:
            rows, _error = self.gpu.read_power_policies()
        except Exception:                                               # noqa: BLE001
            rows = []
        live = {row["policy"]: row for row in rows}
        for policy, previous in list(self._power_policies.items()):
            key, row = f"pp{policy}", live.get(policy)
            scale = self.row_scale(row or previous)
            if dpg.does_item_exist(f"live_{key}"):
                if row:
                    amount = lambda v: GPU._policy_amount(v, row["unit"])   # noqa: E731
                    # only while the card still holds it: another tool's
                    # board-limit write recomputes it, and only Druta's own
                    # writes put it back
                    held = row["pinned"] is not None and row.get("requested") == row["pinned"]
                    mark = " *" if held else ""
                    if scale:
                        divisor, bands, per = scale
                        now_a, limit_a = row["value"] / 1000 / divisor, row["limit"] / 1000 / divisor
                        text = (f"{amount(row['value'])} ({now_a:.2f}{per})\n"
                                f"≤{amount(row['limit'])} ({limit_a:.2f}{per}){mark}" if per else
                                f"{amount(row['value'])}\n≤{amount(row['limit'])}{mark}")
                        colour = band_colour(now_a, bands)
                    else:
                        text = f"{amount(row['value'])}\n≤{amount(row['limit'])}{mark}"
                        colour = GOOD if held else TEXT
                else:
                    text, colour = "unavailable", DIM
                dpg.set_value(f"live_{key}", text)
                dpg.configure_item(f"live_{key}", color=colour)
            if row is None:
                continue
            self._power_policies[policy] = dict(row)
            if dpg.does_item_exist(f"req_{key}"):
                dpg.set_value(f"req_{key}", GPU._policy_amount(row["requested"], row["unit"]))
            if not previous.get("writable") or not dpg.does_item_exist(f"sl_{key}"):
                continue
            synced = self._policy_synced.get(policy)
            staged = dpg.get_value(f"sl_{key}")
            untouched = synced is not None and abs(staged * 1000 - synced) < 0.5
            # after an apply the slider shows what the card took, refused or
            # not; otherwise only a moved request replaces an untouched slider
            if sync or policy in follow or (row["requested"] != synced and untouched):
                for pre in ("sl_", "in_"):
                    if dpg.does_item_exist(pre + key):
                        dpg.set_value(pre + key, row["requested"] / 1000)
                self._policy_synced[policy] = row["requested"]
                staged = row["requested"] / 1000
            # the limit's band for the value on the slider, staged or set:
            # raising it shows where it lands before Apply
            if dpg.does_item_exist(f"in_{key}"):
                dpg.bind_item_theme(f"in_{key}", self.current_theme(
                    band_colour(staged / scale[0], scale[1])) if scale else 0)

    def build_volt_limits_rows(self):
        """Build readouts and confirmed controls for the rails on this card."""
        lim = self.gpu.read_volt_rail_limits()
        state = self.gpu.read_volt_rail_state()
        diagnostic = self.rail_limit_diagnostics()
        support = self.rail_limit_support(lim, diagnostic)
        self.update_rail_limit_diagnostic_ui(diagnostic, support)
        self._rail_readonly = set()
        for rail in (0, 1):
            rail_supported = support.get(rail, False)
            cells = self.volt_limits_cells(lim, rail, state, rail_supported)
            if not cells:
                continue
            if not rail_supported:
                self._rail_readonly.add(rail)
            with dpg.table_row():
                dpg.add_text(cells[0], color=DIM)
                dpg.add_text(cells[1], tag=f"vlim_txt{rail}", color=DIM,
                             wrap=self.s(self.KNOB_COLS[1]))
                dpg.add_text(cells[2], tag=f"vlim_reach{rail}", color=DIM)
                dpg.add_text(cells[3], tag=f"vlim_live{rail}", color=GOOD)
                dpg.add_text(cells[4], tag=f"vlim_eff{rail}", color=DIM)
        if not self._rail_writable:
            return

        lo_mv = int(self.gpu.VOLT_LIMIT_MIN_MV)
        hi_mv = int(self.gpu.VOLT_LIMIT_MAX_MV)
        xoc_hi_mv = int(self.gpu.VOLT_LIMIT_XOC_MAX_MV)
        with dpg.table_row():
            dpg.add_text("Ceilings", color=DIM)
            dpg.add_checkbox(
                label="Link reliability + alt-reliability", tag="vlim_link",
                default_value=True,
                callback=lambda s, a, u: self.log(
                    "rail ceilings linked: both fields move together, which "
                    "leaves the voltage boost slider with no range to work in"
                    if a else
                    "rail ceilings unlinked: each field moves independently; "
                    "watch the cap and effective limit", True))
        with dpg.table_row():
            dpg.add_text("Reference", color=DIM)
            dpg.add_text("Absolute values are estimates from this card's first "
                         "stable driver reading, which may be quantized. Initial "
                         "restores exact first-read controls, not factory defaults.",
                         color=DIM, wrap=self.s(self.KNOB_COLS[1]))
        if 0 in lim and 1 not in lim:
            with dpg.table_row():
                dpg.add_text("NVVDD", color=DIM)
                dpg.add_text("Driver reports NVVDD only. Absolute requests "
                             "use this card's first-read reference.", color=DIM,
                             wrap=self.s(self.KNOB_COLS[1]))

        # Each slider retains its own field; Link is the explicit convenience
        # for moving the reliability pair together. Build no absent rail.
        for rail in (0, 1):
            if rail not in lim or rail in self._rail_readonly:
                continue
            name = "NVVDD" if rail == 0 else "MSVDD"
            prefix = "vlim" if rail == 0 else "vlim1"
            color = None if rail == 0 else WARN
            if rail == 1:
                with dpg.table_row():
                    dpg.add_text("MSVDD", color=WARN)
                    dpg.add_text("Driver-reported rail; physical effect of a "
                                 "request must be checked on this board.", color=WARN,
                                 wrap=self.s(self.KNOB_COLS[1]))
            for short, field, label in (
                    ("rel", "reliability", "reliability"),
                    ("alt", "alt_reliability", "alt-reliability"),
                    ("ov", "overvoltage", "overvoltage"),
                    ("lo", "vmin", "vmin")):
                if field not in self.gpu.volt_rail_limit_fields(rail):
                    continue
                key = f"{prefix}_{short}"
                initial = GPU.abs_limit_mv(lim[rail], field)
                lower = getattr(self, "_carryover_lo", {})
                if initial < lo_mv:
                    lower[key] = initial
                self._carryover_lo = lower
                self.slider_row(
                    key, f"{name} {label} (~mV)", lo_mv, hi_mv,
                    GPU.abs_limit_mv(lim[rail], field),
                    lambda v, r=rail, f=field: self.apply_vlim(r, **{f: v}),
                    color=color, extra=("Initial", lambda k=key: self.stock_knob(k)),
                    xoc_lo=lo_mv, xoc_hi=xoc_hi_mv)
                if field == "vmin" and self.gpu.arch() == GPU.ARCH_PASCAL:
                    with dpg.tooltip(f"sl_{key}"):
                        dpg.add_text(
                            "Confirmed at idle on TITAN Xp. A locked V/F "
                            "point or P2 operation can remain below the "
                            "requested minimum; watch the live rail reading.",
                            wrap=self.s(340))

    def risk_features(self):
        """Which guardrail-removing features are actually live right now.

        Keyed on what a write would DO, not on which boxes are ticked: the I2C
        state only counts when a writable controller has been identified and
        selected. Do not probe the bus to choose a colour: a transient failed
        read must not make an enabled direct-controller path look safer. The
        write gates still check the live target and identity before dispatch.

        The same rule applies to "volt_limits": it counts only where the block
        is actually writable, so on a card whose limits cannot be read the box
        cannot arm and cannot colour the tab.
        """
        live = set()
        if dpg.does_item_exist("xoc_mode") and dpg.get_value("xoc_mode"):
            live.add("xoc")
        if (self.rail is not None and not self.rail.p.read_only
                and dpg.does_item_exist("i2c_mode")
                and dpg.get_value("i2c_mode")):
            live.add("i2c")
        if (dpg.does_item_exist("vlim_mode") and dpg.get_value("vlim_mode")
                and self.rail_limits_available()):
            live.add("volt_limits")
        return live

    def risk_score(self):
        """Total risk points for everything currently live."""
        return sum(RISK_WEIGHT[f] for f in self.risk_features())

    def _bind_risk_theme(self, theme):
        """Tint the pinned strip and both write pages together."""
        for tag in ("gate_bar", "tab_control", "tab_advanced"):
            if dpg.does_item_exist(tag):
                dpg.bind_item_theme(tag, theme)

    def sync_risk_ui(self):
        """Tint the Control tab and raise the banner for the current score."""
        if getattr(self, "_i2c_busy", False) or getattr(self, "_profile_pending", None):
            # Disabled widgets can still have an already queued callback. Put
            # the displayed modes back without touching the controller policy.
            self.sync_verification_ui()
            return
        live = self.risk_features()
        score = sum(RISK_WEIGHT[f] for f in live)
        band = risk_band(score)

        # XOC is per-Rail state, not a module global: two cards in one rig must
        # not share an unlocked envelope.
        if self.rail is not None and not self.rail.p.read_only:
            if "xoc" in live:
                self.rail.enable_xoc(railctl.XOC_CONFIRM)
            else:
                self.rail.disable_xoc()

        # The backend's rail-1 gate follows the XOC box, so it is impossible
        # to leave it armed after unticking. Keep it on this card's instance so
        # unlocking one GPU cannot arm another one.
        self.gpu.msvdd_write_enabled = "xoc" in live
        self.gpu.voltage_xoc_enabled = "xoc" in live
        # Same shape as the rail-1 gate: the backend flag follows the box, so
        # it cannot outlive the state that justified it. Nothing but Druta
        # bounds this value, so it must never be on by default.
        self.gpu.volt_limits_write_enabled = "volt_limits" in live
        # The text box, slider, and Apply stay clickable while Rail limits is
        # unticked, so the attempt can flicker and refuse. The checkbox still
        # owns the write: apply_vlim will not call the driver without it.
        # Stock stays out of this list on purpose.
        for k in ("vlim_rel", "vlim_alt", "vlim_ov", "vlim_lo",
                  "vlim1_rel", "vlim1_alt", "vlim1_ov", "vlim1_lo"):
            rail = 1 if k.startswith("vlim1") else 0
            writable = rail in getattr(self, "_rail_writable", set())
            for pre in ("sl_", "in_", "go_"):
                if dpg.does_item_exist(pre + k):
                    dpg.configure_item(pre + k, enabled=self.unlocked() and writable)
        # The eight per-row Stock buttons are deliberately NOT in that list.
        # reset_volt_rail_limits is documented as ungated on purpose - putting
        # a rail back to its power-on value is the one write that is safe
        # whatever the risk state - so disabling the button that performs it
        # would remove the recovery action exactly when it is wanted. Only one
        # of the eight was being greyed anyway, which was the inconsistency
        # that surfaced this.
        for tag in ("vlim_link",):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, enabled="volt_limits" in live)

        # XOC-GATED, not merely XOC-widened. Every other per-domain knob stays
        # usable without XOC because its range is the one the driver admits
        # anywhere on this card. The memory one is different in kind: the whole
        # reason it exists is that its write is checked against nothing, so
        # leaving it live with the box unticked would hand out the escape while
        # the banner still described the guardrails as being in place.
        #
        # Its Stock button stays enabled for the same reason the rail ones do -
        # putting a clock back is the action you want available exactly when
        # you have just taken the permission away.
        for k in [kn.key for kn in self.DOMAIN_KNOBS if kn.xoc_only] + ["msvdd"]:
            for pre in ("sl_", "in_", "go_"):
                if dpg.does_item_exist(pre + k):
                    dpg.configure_item(pre + k, enabled="xoc" in live)

        # AHEAD of the RISK_STOCK return below, not after the banner work: this
        # is the call that puts the knobs BACK when XOC is unticked, and behind
        # the return it would run on every state except the one that needs it.
        self.ov_carryover(self.gpu.read_volt_rail_limits())
        self.refresh_power_request_range()
        self.refresh_current_limits()
        self.sync_slider_ranges("xoc" in live)

        if band == RISK_STOCK:
            dpg.configure_item("risk_banner", show=False)
            self._bind_risk_theme(0)
            return

        bg, border, text = RISK_TINT[band]
        th = self._risk_themes.get(band)
        if th is None:
            with dpg.theme() as th:
                with dpg.theme_component(dpg.mvAll):
                    dpg.add_theme_color(dpg.mvThemeCol_ChildBg, bg)
                    dpg.add_theme_color(dpg.mvThemeCol_FrameBg, bg)
                    dpg.add_theme_color(dpg.mvThemeCol_Border, border)
                    dpg.add_theme_color(dpg.mvThemeCol_TitleBgActive, bg)
            self._risk_themes[band] = th
        self._bind_risk_theme(th)
        # Headline the band and the score, then say what each live feature is
        # doing, heaviest first. A user who has ticked two things needs to read
        # both reasons, not just the one that happened to name the colour.
        parts = [f"{RISK_BAND_NAME[band]} (risk {score}) - "
                 f"{RISK_BAND_TEXT[band]}"]
        parts += [RISK_FEATURE_TEXT[f] for f in
                  sorted(live, key=lambda f: -RISK_WEIGHT[f])]
        dpg.configure_item("risk_banner", show=True, color=text,
                           default_value="  ".join(parts))

    def build_gate_bar(self):
        """Unlock, XOC, I2C, rail limits, and reset, pinned above the tabs.

        This strip is a child of the root window, not of a scrolling page.
        Scrolling Control, Monitor, or Timings must not carry it away.
        """
        widgets = getattr(self, "_ctl_widgets", None)

        def track(tag):
            if widgets is not None:
                widgets.append(tag)

        with dpg.group(tag="gate_bar", parent="root"):
            # Banner first, above every knob, so the state is read before a
            # slider is touched rather than after.
            dpg.add_text("", tag="risk_banner", show=False,
                         wrap=self.s(sum(self.KNOB_COLS)))
            with dpg.group(horizontal=True):
                # Default ON: the only people running this are vetted internal
                # users, and the extra click bought nothing. Untick to make the
                # app read-only.
                dpg.add_checkbox(label="Unlock controls", tag="unlock",
                                 default_value=True,
                                 callback=lambda s, a, u: self.sync_lock_ui())
                with dpg.tooltip("unlock"):
                    dpg.add_text("Writes are enabled while this is ticked; untick for "
                                 "read-only.\nI2C changes can persist through a reboot: "
                                 "use Reset or power off.")
                dpg.add_spacer(width=self.s(24))
                # Default OFF. Only an explicitly loaded profile (or the
                # user's opt-in startup copy) can restore these modes.
                dpg.add_checkbox(label="XOC", tag="xoc_mode",
                                 default_value=False,
                                 callback=lambda s, a, u: self.sync_risk_ui())
                dpg.add_checkbox(label="I2C rail", tag="i2c_mode",
                                 default_value=False,
                                 show=(railctl is not None and
                                       (getattr(self, "rail", None) is None
                                        or not self.rail.p.read_only)),
                                 callback=self.on_i2c_mode)
                # A readable block alone does not establish working writes or
                # the bases needed to translate its deltas into millivolts.
                dpg.add_checkbox(label="Rail limits", tag="vlim_mode",
                                 default_value=False,
                                 enabled=False,
                                 callback=lambda s, a, u: self.sync_risk_ui())
                dpg.add_spacer(width=self.s(16))
                # sits with the gate, not inside a knob group: it undoes every
                # group at once (and the curve), so it stays on the pinned strip
                dpg.add_button(label="Reset controls", callback=self.reset_all,
                               width=self.s(150), height=self.s(28))
                dpg.add_spacer(width=self.s(12))
                if self.vf_applicable() and not self.legacy_p0_supported():
                    # Beside 'Reset all to stock' deliberately: they are the two
                    # ends of the same axis, and the way back should never be
                    # further from the hand than the way out.
                    dpg.add_button(label="Max it  (fan + power + volts + curve)",
                                   tag="go_ocmax", callback=self.oc_max,
                                   width=self.s(290), height=self.s(28))
                    # ORANGE. Not red - red in this app means "this writes the
                    # memory controller and can hang the machine" (tw_apply) and
                    # that meaning should not be diluted. Not green either: green
                    # is the ordinary V/F apply. Orange is its own band, for the
                    # one button that moves four knobs at once.
                    with dpg.theme() as ocmax_th:
                        with dpg.theme_component(dpg.mvAll):
                            dpg.add_theme_color(dpg.mvThemeCol_Button, (168, 88, 16))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                                (206, 112, 24))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                                (238, 138, 34))
                            dpg.add_theme_color(dpg.mvThemeCol_Text, (24, 16, 6))
                    dpg.bind_item_theme("go_ocmax", ocmax_th)
                    track("go_ocmax")
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text(
                            "The four things done by hand at the start of every\n"
                            "session, in one click and in a safe order:\n\n"
                            "  1. fan            -> 100%\n"
                            "  2. power limit    -> this card's maximum\n"
                            "  3. voltage boost  -> 100%\n"
                            "  4. V/F curve      -> de-flatten, apply, then hold\n"
                            "                       the cap point (same as Ctrl+H)\n\n"
                            "Headroom first, clocks last: cooling before the power\n"
                            "budget rises, budget before the extra voltage spends\n"
                            "it, and the curve last because it is the only step\n"
                            "that asks for more clock.\n\n"
                            "ONE undo point covers the four WRITES - Profiles >\n"
                            "Undo last write puts them back.\n\n"
                            "IT DOES NOT RELEASE THE HOLD. A lock is driver state,\n"
                            "not a profile value, so Undo leaves the card pinned.\n"
                            "Press Ctrl+H, the Release button, or 'Reset all to\n"
                            "stock' - which returns everything to factory AND\n"
                            "drops the hold.\n\n"
                            "Steps are independent: a card that refuses one still\n"
                            "gets the rest, and each outcome is logged.\n\n"
                            "The fans stay at 100% MANUAL until you press Auto or\n"
                            "Reset all to stock - they do not ramp back down.\n\n"
                            "De-flatten works BELOW the voltage cap in the V/F\n"
                            "editor's cap box, so that box bounds what 'max'\n"
                            "means. Refused if V/F edits are already staged - it\n"
                            "will not write a plan it did not make.\n\n"
                            "De-flatten usually LOWERS the curve's nominal top:\n"
                            "the cap point becomes the unique peak so the arbiter\n"
                            "parks THERE instead of at the bottom of a flat run.\n"
                            "The log says so each time.\n\n"
                            "This raises voltage, power and clocks together. It is\n"
                            "an overclock, and it can destabilise the driver.")
                elif self.legacy_p0_supported():
                    dpg.add_button(label="Lock P0 and max fan", tag="go_p0fan",
                                   callback=self.lock_p0_and_max_fan,
                                   width=self.s(250), height=self.s(28))
                    with dpg.theme() as p0_th:
                        with dpg.theme_component(dpg.mvAll):
                            dpg.add_theme_color(dpg.mvThemeCol_Button, (230, 200, 35))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered, (250, 222, 60))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonActive, (205, 174, 20))
                            dpg.add_theme_color(dpg.mvThemeCol_Text, (24, 16, 6))
                    dpg.bind_item_theme("go_p0fan", p0_th)
                    track("go_p0fan")
                    with dpg.tooltip("go_p0fan"):
                        dpg.add_text(
                            "Holds P0, verifies the hold, then sets fan duty to 100%.\n"
                            "Clock offsets, power and voltage settings stay as set.\n\n"
                            + self.legacy_p0_measurement() + ".\n"
                            "This is a performance-state hold, not maximum\n"
                            "boost. It keeps memory in its top band for timing work.\n\n"
                            "Undo last write restores the fan but leaves P0 held.\n"
                            "Release P0, Clocks > Release, Reset all, or exit drops\n"
                            "the hold. Fan duty stays manual until Auto or Reset all.\n"
                            "If setting the fan fails, a newly acquired hold is released.",
                            wrap=self.s(540))
                    dpg.add_button(label="Release P0", tag="go_p0release",
                                   callback=self.release_p0,
                                   width=self.s(110), height=self.s(28))
                    track("go_p0release")
                # Rail-limit detection on the same row: a short badge, the full
                # driver message in its tooltip (vlim_status keeps that text).
                dpg.add_spacer(width=self.s(12))
                dpg.add_text("Rail limits: checking…", tag="vlim_badge", color=DIM)
                with dpg.tooltip("vlim_badge"):
                    dpg.add_text("Checking whether this GPU can safely use rail limits…",
                                 tag="vlim_status", wrap=self.s(420))
                dpg.add_button(label="Retry", tag="vlim_retry",
                               callback=self.refresh_capabilities)
                dpg.add_button(label="Copy info", tag="vlim_copy",
                               callback=self.copy_rail_limit_diagnostics)
                # Was a permanent line above the tabs. Not a tooltip on the tab
                # labels: a tab's tooltip fires over its whole page.
                dpg.add_spacer(width=self.s(12))
                dpg.add_text("(?)", tag="tear_hint_marker", color=DIM)
                with dpg.tooltip("tear_hint_marker"):
                    dpg.add_text("Drag a Control, Advanced, Monitor or Timings tab off the "
                                 "selector to float that page in this window.\n"
                                 "Dock back returns it.", tag="tear_hint")
            # Shown only while read-only: that is the state worth a line.
            dpg.add_text("", tag="unlock_note", color=WARN, show=False)

    def build_control(self):
        st = self.gpu.static
        with dpg.tab(label="  Control  ", tag="tab_control"):
            # The page scrolls. The tab selector and the unlock strip do not.
            dpg.add_child_window(tag="page_control", width=-1, height=-1,
                                 border=False)
            dpg.push_container_stack("page_control")
            try:
                # OUTSIDE the collapsing groups on purpose: this line is the only
                # in-app confirmation that an applied offset or clock lock actually
                # took effect, so it has to stay on screen whatever is collapsed.
                dpg.add_text("", tag="ctl_clocks", color=TEXT)
                self.bind("ctl_clocks", "mono")
                # Outside the collapsing groups for the same reason as ctl_clocks,
                # and one more: Ctrl+H is a window-wide key, so a hold can be taken
                # and released with the V/F header that owns the feature collapsed.
                # This is then the only thing on screen saying the clock is pinned.
                dpg.add_text("", tag="hold_info", color=GOOD)
                dpg.add_separator()

                # TWO COLUMNS. Everything below stacked vertically and the tab
                # had to be scrolled to reach knobs that are used together. Rails
                # sits BESIDE the clock and budget knobs rather than under them,
                # because tuning a rail is something you do while watching a clock,
                # not after finishing with it.
                #
                # PLAIN GROUPS, not child windows. A child window with
                # autosize_y does NOT shrink to its contents - in ImGui that means
                # "fill the remaining parent height" - so both columns claimed the
                # whole tab and left roughly 800 px of dead space above the V/F
                # editor. A group sizes to what is inside it, which is the actual
                # requirement, and it also avoids giving each column its own
                # scroll region. Widths come from the knob table itself, so a
                # column can never be narrower than the rows it holds.
                # A TABLE, not a horizontal group of two groups. DearPyGui's
                # collapsing_header ignores the width of a group it sits in and
                # spans the whole window, so the left column's "Clock offsets" and
                # "Limits" bars were drawn straight across the right column: they
                # covered the Rails header, which is why it could not be clicked,
                # and toggling one of them appeared to take the rail knobs with it.
                # Setting a width on the groups did not help, because the header was
                # never obeying the group in the first place.
                #
                # A table CELL clips what is inside it. That is the property being
                # bought here - each header now spans its own column and nothing
                # else - and it is why this is a table rather than a tidier group.
                with dpg.table(header_row=False, no_host_extendX=True,
                               policy=dpg.mvTable_SizingFixedFit):
                    for _col in range(2):
                        dpg.add_table_column(
                            width_fixed=True,
                            init_width_or_weight=self.knob_col_width())
                    with dpg.table_row():
                        # EXPLICIT WIDTH, and it is load-bearing rather than tidy. A
                        # DearPyGui collapsing_header inside a group with no width
                        # expands to the whole window, not to its column: the left
                        # column's "Limits" and "Clock offsets" bars were being drawn
                        # clean across the right column and landing on top of the
                        # NVVDD rail rows, so a header on one side highlighted a
                        # voltage knob on the other. Constraining the group is what
                        # stops it - the header has no width argument of its own.
                        with dpg.group(width=self.knob_col_width()):
                            with self.section("Clock offsets", default_open=True):
                                with dpg.table(header_row=False, no_host_extendX=True,
                                               policy=dpg.mvTable_SizingFixedFit,
                                               tag="clock_offset_table"):
                                    self.knob_cols()
                                    core_lo, core_hi = -200, 300
                                    if st.get("core_off_range"):
                                        core_lo = st["core_off_range"][0]
                                        core_hi = st["core_off_range"][1]
                                    # ---- XOC bounds for the two NVML offsets ---------------
                                    # These two are the ONLY knobs on the tab with a hard
                                    # software ceiling underneath them, and it is not Druta's:
                                    # set_clock_offset checks every request against this exact
                                    # envelope - the driver's own range from
                                    # nvmlDeviceGetClockOffsets, or its documented
                                    # (-1000, 1000) / (-2000, 6000) fallback - and REFUSES
                                    # outside it. So the XOC bound is that envelope and not one
                                    # unit further: a slider reaching past it could only ever
                                    # produce a refused Apply, which is the "knob keeps showing
                                    # a value the card never took" failure clamped=True exists
                                    # to prevent (see slider_row).
                                    #
                                    # On a card whose driver answers, the normal bounds ALREADY
                                    # are the envelope and XOC widens nothing here. That is the
                                    # honest result, and it is why the envelope is stated as a
                                    # range rather than as a multiplier of the normal one. The
                                    # widening is real only where the driver stays silent and
                                    # the normal bounds above are the conservative guesses
                                    # -200..300 and -500..1500.
                                    core_xlo, core_xhi = -1000, 1000
                                    if st.get("core_off_range"):
                                        core_xlo = st["core_off_range"][0]
                                        core_xhi = st["core_off_range"][1]
                                    # Apply snaps DOWN to this card's
                                    # {self.step_khz()/1000:.4g} MHz grid, then shows what
                                    # was written
                                    self.slider_row("core", "Core clock offset (MHz)",
                                                    core_lo, core_hi, 0, self.apply_core,
                                                    xoc_lo=core_xlo, xoc_hi=core_xhi,
                                                    extra=("Stock", lambda _k="core": self.stock_knob(_k)))

                                    mscale, munit = self.gpu.mem_offset_scale()
                                    mlo, mhi = -500, 1500
                                    if st.get("mem_off_range"):
                                        mlo = st["mem_off_range"][0] / mscale
                                        mhi = st["mem_off_range"][1] / mscale
                                    # Same envelope, through the same scale conversion the
                                    # normal bounds use - the backend compares NVML units, so
                                    # the bound has to be divided down into the units this
                                    # slider is labelled in or it would mean 8x what it says on
                                    # a GDDR6 card.
                                    mem_xlo, mem_xhi = -2000, 6000
                                    if st.get("mem_off_range"):
                                        mem_xlo = st["mem_off_range"][0]
                                        mem_xhi = st["mem_off_range"][1]
                                    self.slider_row("mem", f"Memory offset ({munit})",
                                                    mlo, mhi, 0, self.apply_mem,
                                                    xoc_lo=mem_xlo / mscale,
                                                    xoc_hi=mem_xhi / mscale,
                                                    extra=("Stock",
                                                           lambda: self.stock_knob("mem")))

                                    # XBAR reaches a domain NVIDIA does not expose publicly at
                                    # all: NV_GPU_PUBLIC_CLOCK_ID has no crossbar member, and
                                    # both NVML and Pstates20 enumerate only GRAPHICS and
                                    # MEMORY on this card. The row appears only where the
                                    # private control block answers, so a card without it shows
                                    # no dead knob.
                                    self.build_domain_offset_rows(st, mscale, core_xlo, core_xhi)
                            # Voltage boost is grouped with the limits, not the offsets: it moves
                            # no clock at all, it raises a ceiling the arbiter is allowed to
                            # reach - the same shape of knob as the power limit.
                            with self.section("Limits", default_open=True):
                                with dpg.table(header_row=False, no_host_extendX=True,
                                               policy=dpg.mvTable_SizingFixedFit):
                                    self.knob_cols()
                                    self.build_power_limit_row(st)

                                    self.build_current_limits_rows()

                                    vb = self.gpu.read_voltage_boost()
                                    # raises the reliability-voltage ceiling
                                    if vb is not None:
                                        self.slider_row("volt", "Core voltage boost (%)", 0, 100,
                                                        max(0, min(100, int(vb))), self.apply_volt,
                                                        extra=("Stock", lambda: self.stock_knob("volt")))

                                    # The ceiling the boost slider above is actually
                                    # working against. Worth showing rather than
                                    # leaving implicit: the power-on value is NOT zero
                                    # on every rail, so it cannot be inferred, and
                                    # anything outside Druta that has moved these would
                                    # otherwise be invisible from in here.
                                    fan_floor = st.get("fan_min", 30)
                                    self.slider_row("fan", "Fan duty (%)", fan_floor, 100,
                                                    fan_floor, self.apply_fan,
                                                    extra=("Auto", self.fan_auto))
                                if dpg.does_item_exist("sl_pl"):
                                    dpg.add_text("", tag="power_request_status", color=DIM,
                                                 wrap=self.knob_col_width() - self.s(20))

                        with dpg.group(width=self.knob_col_width()):
                            # RAILS GET THEIR OWN SECTION. The tab had grown past a screen and
                            # needed scrolling to reach knobs that matter, and these belong
                            # together on their own terms anyway: everything here acts on a
                            # VOLTAGE RAIL rather than on a clock or a budget, and two of them
                            # reach hardware by routes the driver never sees.
                            with self.section("Rails", default_open=True):
                                with dpg.table(header_row=False, no_host_extendX=True,
                                               policy=dpg.mvTable_SizingFixedFit):
                                    self.knob_cols()
                                    self.build_volt_limits_rows()

                                    # A SECOND mechanism on the same rail as the boost above,
                                    # and the note says so: they are different calls, neither
                                    # reads or clears the other, and their combination has not
                                    # been measured. Measured 1:1 on its own with the core
                                    # clock pinned by FREQUENCY - pinning by voltage instead
                                    # gives a smaller, wrong answer (see set_rail_offset_mv).
                                    rv = self.gpu.read_rail_offset_mv(0)
                                    if rv is not None:
                                        # Adds to NVVDD on the card's 6.25 mV grid. Measured
                                        # 1:1 on TU102 with the clock pinned; the response can
                                        # be far smaller elsewhere - on GP102 at idle, 100 mV
                                        # requested moved vcore 31.25 mV. Watch the live value
                                        # rather than trusting the number you set. SEPARATE
                                        # from the boost above - both act on this rail and
                                        # their interaction is unmeasured. A V/F HOLD MASKS IT:
                                        # a held point pins the voltage, so the offset applies
                                        # and nothing moves.
                                        self.slider_row(
                                            "rail", "NVVDD offset (mV)", -100,
                                            int(self.gpu.RAIL_OFFSET_MAX_MV),
                                            rv, self.apply_rail,
                                            # The backend enforces the same positive
                                            # request maxima: +200 normal, +500 XOC.
                                            # These offsets need not translate 1:1
                                            # into the live voltage on every card.
                                            xoc_lo=-500,
                                            xoc_hi=int(self.gpu.RAIL_OFFSET_XOC_MAX_MV),
                                            extra=("Stock",
                                                   lambda: self.stock_knob("rail")))

                                    capability = self.gpu.rail_offset_capability(rail=1)
                                    self._msvdd_domain = capability.get("domain") if capability["available"] else None
                                    if self._msvdd_domain is not None:
                                        self.slider_row(
                                            "msvdd", "MSVDD requested offset (mV)", -500, 500,
                                            capability["value_mv"], self.apply_msvdd,
                                            color=WARN, xoc_lo=-500, xoc_hi=500,
                                            extra=("Zero", self.zero_msvdd))
                                        with dpg.tooltip("sl_msvdd"):
                                            dpg.add_text(
                                                "Experimental; enable XOC to write. This is a stored "
                                                "request, not a measured voltage. An inert result on one "
                                                "5080/580.97 does not establish behavior on your board.",
                                                wrap=self.s(400))
                # Power policies and the registry/live/diagnostic panels are on
                # the Advanced tab: this page keeps what is tuned every session.
                if railctl is not None:
                    with self.section("I2C regulator", tag="i2c_regulator_header",
                                      default_open=bool(getattr(self, "_rail_candidates", []))):
                        with dpg.group(tag="i2c_candidates"):
                            self.build_i2c_candidates()

                if self.vf_applicable():
                    with self.section("V/F curve editor", default_open=True):
                        self.build_vf()

                dpg.add_separator()
                dpg.add_text("log  (newest line first)", color=DIM)
                dpg.add_input_text(tag="log", multiline=True, readonly=True,
                                   width=-1, height=self.s(150))
                self.bind("log", "mono")
            finally:
                dpg.pop_container_stack()

    def build_advanced(self):
        """Everything beyond daily tuning, in sections that say their scope.

        Power policies first (live, like the Limits it extends), then the
        registry/BIOS editor (persistent, restarts the GPU), the session-only
        voltage and power-saving controls, and read-only diagnostics.
        """
        with dpg.tab(label="  Advanced  ", tag="tab_advanced"):
            dpg.add_child_window(tag="page_advanced", width=-1, height=-1,
                                 border=False)
            dpg.push_container_stack("page_advanced")
            try:
                dpg.add_text("Every section states whether its changes last for this "
                             "driver session or persist across GPU restarts.",
                             color=DIM, wrap=self.s(900))
                # The log is on the Control tab; mirror its newest line here so
                # a refused or failed write on this page is never silent.
                dpg.add_text("", tag="adv_status", color=DIM, wrap=self.s(900))
                dpg.add_spacer(height=self.s(4))
                # Every limit in the driver's power-policy table, not only the
                # Limits on Control. Closed: most derive from the board limit.
                if callable(getattr(self.gpu, "read_power_policies", None)):
                    with self.section("Power policies", tag="power_policy_header",
                                      default_open=False,
                                      note="This driver session only. A GPU restart "
                                           "returns these to the driver's values."):
                        self.build_power_policy_section()
                from .registry_panel import RegistryPanel
                self._registry_panel = RegistryPanel(self)
                self._registry_panel.build()
            finally:
                dpg.pop_container_stack()

    def build_domain_offset_rows(self, st, mscale, core_xlo, core_xhi,
                                 only_missing=False):
        """Add validated private clock rows to the current clock-offset table.

        This is used while creating the tab and, after a bounded retry, to add
        only rows that did not exist when the initial probe was transiently
        incomplete.  The reads are deliberately fresh: a recovered row must
        show the request currently held by the driver, never an old default.
        """
        if self.gpu.clkdom_layout() is None:
            return 0
        cur, _ = self.gpu.read_clk_domain_offsets()
        if not isinstance(cur, dict):
            if only_missing:
                self.log_once("clock-capability-current",
                              "recovered clock controls could not read current requests; use Refresh capabilities")
            return 0
        try:
            live = self.gpu.read() or {}
        except Exception:
            # The request read above is the authority for the new slider's
            # value.  Telemetry only improves its label and typo ceiling.
            live = {}
        drows = live.get("clk_domains")
        controls = set(self.gpu.clkdom_controls_for_ui(drows))
        mem_lo, mem_hi = -1000, 3000
        if st.get("mem_off_range"):
            mem_lo = int(st["mem_off_range"][0] / mscale)
            mem_hi = int(st["mem_off_range"][1] / mscale)
        mem_typo = max(abs(mem_hi), int((live.get("mem_p0max")
                                         or live.get("mem") or 0) * 0.25), 1000)
        made = 0
        missing_current = False
        for kn in self.DOMAIN_KNOBS:
            if kn.ctrl not in self.gpu.clkdom_domains():
                continue
            if only_missing and dpg.does_item_exist("sl_" + kn.key):
                continue
            # Including the additional-memory knob. It is shown only when this
            # generation's measured control set includes its control index.
            if kn.ctrl not in controls:
                continue
            # Pascal stores XBAR/SYS/VIDEO requests and the measured clock
            # does not follow. Additional memory is the one that does.
            if not self.gpu.clkdom_offset_slider_offered(kn.ctrl):
                continue
            request = cur.get(kn.ctrl)
            if not isinstance(request, dict) or "freq_khz" not in request:
                missing_current = True
                continue
            init = int(request["freq_khz"] / 1000)
            lbl, col, _paired = self.domain_knob_label(kn, drows)
            if kn.xoc_only:
                lo_d, hi_d = mem_lo, mem_hi
                xlo, xhi = -mem_typo, mem_typo
            else:
                lo_d, hi_d = -300, 300
                xlo, xhi = core_xlo, core_xhi
            self.slider_row(
                kn.key, lbl, lo_d, hi_d, init,
                lambda value, _d=kn.ctrl, _k=kn.key:
                    self.apply_domain_offset(_d, _k, value),
                note=kn.note, color=col, xoc_lo=xlo, xoc_hi=xhi,
                extra=("Stock", lambda _k=kn.key: self.stock_knob(_k)))
            made += 1
        if missing_current and only_missing:
            self.log_once("clock-capability-current",
                          "recovered clock controls could not read current requests; use Refresh capabilities")
        return made

    def insert_recovered_clock_controls(self):
        """Insert just newly understood domain controls into the live table."""
        if not dpg.does_item_exist("clock_offset_table"):
            return 0
        st = self.gpu.static
        mscale, _unit = self.gpu.mem_offset_scale()
        core_xlo, core_xhi = (-1000, 1000)
        if st.get("core_off_range"):
            core_xlo, core_xhi = st["core_off_range"][:2]
        dpg.push_container_stack("clock_offset_table")
        try:
            return self.build_domain_offset_rows(st, mscale, core_xlo, core_xhi,
                                                 only_missing=True)
        finally:
            dpg.pop_container_stack()

    def slider_row(self, key, label, lo, hi, init, cb, note=None, extra=None,
                   color=None, xoc_lo=None, xoc_hi=None, decimals=0,
                   label_cell=None):
        """One knob = one row of the enclosing knob table (see knob_cols), so
        every Apply lands in the same column even though the labels, the notes
        and the presence of an extra button all differ per row.

        xoc_lo/xoc_hi are the bounds this knob is allowed to reach with XOC
        ticked, and they are OPT-IN: a knob that passes none keeps its normal
        range in every state. That is deliberate for the ones where the normal
        bound is the unit itself - the voltage boost is a percentage of the
        VBIOS headroom and 101% is not a bigger overclock, it is nonsense."""
        self._slider_ranges[key] = KnobRange(label, lo, hi, xoc_lo, xoc_hi)
        if not hasattr(self, "_knob_decimals"):
            self._knob_decimals = {}
        self._knob_decimals[key] = decimals
        lo, hi = self.knob_bounds(key)
        # Remembered so a Stock button can drive the SAME apply path the row's
        # own button does, rather than a second one that could drift from it.
        self._knob_cb[key] = cb
        with dpg.table_row():
            # colour is normally TEXT; the per-domain offsets pass the Monitor's
            # grade colour so a hedged name looks hedged on both tabs
            if label_cell is not None:
                # a row whose label cell is its own widget (the power-policy
                # note: a choice list and, for "others", a text box)
                label_cell()
            else:
                dpg.add_text(label, color=color or TEXT,
                             wrap=self.s(self.KNOB_COLS[0] - 10)
                             if key == "memdom" or key.startswith("current") else -1)
            with dpg.group():
                # clamped: in DPG min_value/max_value only bound the DRAG.
                # Ctrl+click turns a slider into a text field that accepts
                # anything, so without this the UI happily shows 150% voltage
                # boost or a +5000 MHz offset, the backend refuses the write, and
                # the only sign is one log line while the knob keeps displaying a
                # value the card never took.
                # closes over `key`, which is a parameter of THIS call, so the
                # cell is per-row - the same reason Apply below can do it
                # format=" ": DPG centres the slider's own "%d" on the bar by
                # default, which is now a redundant second copy of the number
                # sitting in the input box one cell over - that box is the
                # only place the value needs to read, so the bar goes back to
                # being just a bar. A single space rather than "" because some
                # DPG builds treat "" as "use the default" and would silently
                # bring the numeral back; verified with a throwaway harness
                # against this pinned 2.3.1 that both blank the numeral
                # identically, and that neither disturbs the bar itself,
                # min/max_value, clamped, or set_value/get_value, so " " was
                # kept as the one that also works on builds where "" does not.
                slider = dpg.add_slider_float if self.float_knob(key) else dpg.add_slider_int
                slider(tag=f"sl_{key}", label="", default_value=init,
                       min_value=lo, max_value=hi, clamped=True,
                       width=-1, format=" ", callback=lambda: self.knob_dragged(key))
                # Per-slider subtext deliberately suppressed - the tab was one
                # paragraph of grey text under every knob. `note` stays a
                # parameter so no call site breaks; the wording itself now
                # lives as plain comments at each call site and in
                # DOMAIN_KNOBS, not as a rendered widget.
                # if note:
                #     dpg.add_text(note, color=DIM,
                #                  wrap=self.s(self.KNOB_COLS[1] - 10))
            # A drag cannot land on an exact number, so the same value is also
            # typeable. It is a MIRROR, not a second source of truth: it writes
            # into the slider and Apply still reads the slider, so there is no
            # state in which the button sends a number that is not the one on
            # the bar. min/max_clamped for the same reason the slider is
            # clamped - a typed 5000 must not survive as a displayed 5000.
            # step=0 drops DPG's +/- buttons, which would eat most of a cell
            # this narrow.
            input_box = dpg.add_input_float if self.float_knob(key) else dpg.add_input_int
            input_box(tag=f"in_{key}", label="", default_value=init,
                      min_value=lo, max_value=hi, min_clamped=True,
                      max_clamped=True, step=0, width=-1,
                      **({"format": f"%.{decimals}f" if decimals else "%.9g"}
                         if self.float_knob(key) else {}),
                      callback=lambda: self.knob_typed(key))
            # what the card is MEASURED to be doing for this knob, kept beside
            # the value being asked for (refresh_control fills it). Its cell
            # sits before Apply because rows differ in whether they have an
            # extra button - a trailing cell would drift columns per row.
            dpg.add_text("--", tag=f"live_{key}", color=DIM)
            self.bind(f"live_{key}", "mono")
            # width=-1 fills the cell, which is what makes the buttons one width
            dpg.add_button(label="Apply", tag=f"go_{key}", width=-1,
                           callback=lambda: cb(dpg.get_value(f"sl_{key}")))
            self._ctl_widgets += [f"sl_{key}", f"in_{key}", f"go_{key}"]
            # extra is one (label, cb) pair or a list of them: the I2C row
            # wants Verify AND Stock, and one slot cannot hold both.
            extras = ([] if not extra else
                      [extra] if isinstance(extra[0], str) else list(extra))
            # ZERO-ARG closure, and that is not a style choice. DearPyGui
            # inspects a callback's signature and passes (sender, app_data,
            # user_data) up to its arity, so `lambda _c=xcb: _c()` gets the
            # SENDER bound to _c - the default never applies - and then calls
            # an integer. The exception is swallowed inside DPG, so the button
            # simply does nothing. A factory keeps the late-binding right
            # without giving the lambda a parameter for DPG to fill.
            def _fire(f):
                return lambda: f()

            if extras:
                # All extras share the sixth table cell. A seventh sibling
                # was clipped, hiding the I2C Stock/Auto recovery button.
                with dpg.group():
                    for n, (lbl, xcb) in enumerate(extras):
                        tag = f"go_{key}_x" if n == 0 else f"go_{key}_x{n}"
                        dpg.add_button(label=lbl, tag=tag, width=-1,
                                       callback=_fire(xcb))
                        self._ctl_widgets.append(tag)

    # ---- slider <-> text box, and what either is allowed to reach ---------- #
    @staticmethod
    def float_knob(key):
        return (key in ("mem", "pl", "rail", "msvdd", "i2crail")
                or key.startswith(("vlim", "current", "pp")))

    def knob_value(self, key, value):
        return self.knob_input_value(key, value)

    def knob_input_value(self, key, value):
        """Encode fractional inputs on the same wire grid as their setter."""
        if key == "mem":
            return self.memory_offset_value(value)
        if not self.float_knob(key):
            return int(value)
        if isinstance(value, bool):
            raise ValueError("value must be a number, not a boolean")
        value = float(value)
        if not math.isfinite(value):
            raise ValueError("value must be finite")
        if key == "i2crail":
            if getattr(self.rail, "absolute_voltage", False):
                normalize = getattr(self.rail, "normalize_voltage_mv", None)
                if callable(normalize):
                    return normalize(value)
                # NCP4206 floors the requested voltage onto its VID grid.
                from .controllers.ncp4206 import decode_vid, encode_vid
                return decode_vid(encode_vid(value))
            step = self.rail.p.lsb_mv
            if (isinstance(step, bool) or not isinstance(step, (int, float))
                    or not math.isfinite(step) or step <= 0):
                raise ValueError("controller offset step is unavailable")
            return round(value / step) * step
        # Voltage requests use integer uV; power uses integer mW. Normalize
        # float-widget roundoff without losing the requested driver unit.
        return round(value * 1000) / 1000

    def knob_bounds(self, key):
        """The bounds one knob is under RIGHT NOW.

        Use the flag sync_slider_ranges last acted on so the typed value is
        bounded by exactly what the slider beside it was configured with,
        rather than by a second opinion computed a different way."""
        r = self._slider_ranges.get(key)
        if r is None:
            return None
        if r.xoc_lo is not None and self._xoc_bounds:
            return min(r.lo, r.xoc_lo), max(r.hi, r.xoc_hi)
        # Without XOC the bound is the normal one, EXCEPT where the card is
        # already carrying a value outside it. Preserve that endpoint so the
        # value can stay or move back toward the normal envelope.
        return (min(r.lo, getattr(self, "_carryover_lo", {}).get(key, r.lo)),
                max(r.hi, self._carryover_hi.get(key, r.hi)))

    def knob_dragged(self, key):
        if self._knob_sync or not dpg.does_item_exist(f"in_{key}"):
            return
        self.note_gated_knob(key)
        self._knob_sync = True
        try:
            value = dpg.get_value(f"sl_{key}")
            if key == "mem":
                # Whole displayed MHz make dragging useful without claiming a
                # hardware grid. Typed input keeps the transport's precision.
                value = self.memory_offset_value(value, whole_mhz=True)
                bounds = self.knob_bounds(key)
                if bounds is not None:
                    value = max(bounds[0], min(bounds[1], value))
            else:
                value = self.knob_input_value(key, value)
            if key in ("icxnv", "icxfb"):
                value = self._snap_icx_mv(value)
                dpg.set_value(f"sl_{key}", value)
                self._icx_armed.add(key)
            elif self.float_knob(key):
                dpg.set_value(f"sl_{key}", value)
            dpg.set_value(f"in_{key}", value)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"{key} input: {exc}", False)
        finally:
            self._knob_sync = False
        if key == "pl":
            self.refresh_power_slider_style()

    def knob_typed(self, key):
        """Typed value -> slider. Clamped here as well as by the widget: DPG
        applies min_clamped when the field is committed, and Apply must not be
        able to catch a half-typed 5000 in between."""
        if self._knob_sync or not dpg.does_item_exist(f"sl_{key}"):
            return
        self.note_gated_knob(key)
        b = self.knob_bounds(key)
        if b is None:
            return
        value = dpg.get_value(f"in_{key}")
        try:
            value = self.knob_input_value(key, value)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"{key} input: {exc}", False)
            return
        v = max(b[0], min(b[1], value))
        if key in ("icxnv", "icxfb"):
            v = max(b[0], min(b[1], self._snap_icx_mv(v)))
        self._knob_sync = True
        try:
            dpg.set_value(f"sl_{key}", v)
            if self.float_knob(key) or key in ("icxnv", "icxfb"):
                dpg.set_value(f"in_{key}", v)
            if key in ("icxnv", "icxfb"):
                self._icx_armed.add(key)
        finally:
            self._knob_sync = False
        if key == "pl":
            self.refresh_power_slider_style()

    def build_power_limit_row(self, state):
        required = ("pl_min_mw", "pl_max_mw", "pl_def_mw")
        if not all(state.get(key) is not None for key in required):
            reader = getattr(self.gpu, "read_live_power_request", None)
            if callable(reader):
                reader()
        if not all(state.get(key) is not None for key in required):
            return False
        self.slider_row("pl", "Power limit (W)", state["pl_min_mw"] / 1000,
                        state["pl_max_mw"] / 1000, state["pl_def_mw"] / 1000,
                        self.apply_pl, extra=("Stock", lambda: self.stock_knob("pl")))
        self.refresh_power_request_range()
        self.sync_power_slider_from_card()
        self.setup_power_slider_style()
        return True

    def power_request_carryover(self, mw):
        """Retain only an observed extended request when XOC is switched off."""
        ranges = getattr(self, "_slider_ranges", {})
        r = ranges.get("pl")
        if r is None or type(mw) is not int or mw <= 0:
            return False
        lower = getattr(self, "_carryover_lo", {})
        upper = self._carryover_hi
        previous = (lower.get("pl"), upper.get("pl"))
        value = mw / 1000
        if value < r.lo:
            lower["pl"] = value
        else:
            lower.pop("pl", None)
        if value > r.hi:
            upper["pl"] = value
        else:
            upper.pop("pl", None)
        self._carryover_lo = lower
        return previous != (lower.get("pl"), upper.get("pl"))

    def refresh_power_request_range(self):
        """Probe live extensions independently of the normal power control."""
        r = getattr(self, "_slider_ranges", {}).get("pl")
        bounds = getattr(self.gpu, "power_limit_bounds_mw", None)
        if r is None or not callable(bounds):
            return
        try:
            low, high = bounds(xoc=True)
            self._slider_ranges["pl"] = r._replace(xoc_lo=low / 1000, xoc_hi=high / 1000)
            self.power_request_carryover(self.gpu.read_power_limit_mw())
        except Exception as exc:
            self.log("Live power request range unavailable: " + str(exc), False)

    def setup_power_slider_style(self):
        """Keep the original BIOS range visible inside an expanded power knob."""
        from . import power_range_baseline
        from .power_slider_style import PowerSliderStyle

        try:
            baseline = power_range_baseline.read(self.gpu)
        except Exception as exc:
            baseline = {"minimum_mw": None, "maximum_mw": None, "source": "unavailable", "reason": str(exc)}
        self._power_slider_baseline = baseline
        minimum, maximum = baseline.get("minimum_mw"), baseline.get("maximum_mw")
        bounds = ((minimum / 1000, maximum / 1000)
                  if type(minimum) is int and type(maximum) is int and minimum <= maximum else None)
        old = getattr(self, "_power_slider_style", None)
        if old is not None:
            old.close()
        self._power_slider_style = PowerSliderStyle(
            slider="sl_pl", input_item="in_pl", original_bounds=bounds,
            amber=WARN, normal_text=TEXT)
        with dpg.tooltip("sl_pl"):
            if bounds is None:
                message = "Original BIOS power range unavailable; extension coloring could not be determined."
                if baseline.get("reason"):
                    message += " " + str(baseline["reason"])
            else:
                message = (f"Original BIOS range: {bounds[0]:g}..{bounds[1]:g} W. "
                           "Amber marks the added range and numbers outside the original range. "
                           "XOC enables live extended requests on supported GPUs. "
                           "Other power and current limits can still apply.")
            dpg.add_text(message, wrap=self.s(420))

    def refresh_power_slider_style(self):
        style = getattr(self, "_power_slider_style", None)
        if style is not None:
            style.refresh()

    def sync_knob_boxes(self):
        """Put every text box back in step with its slider.

        Needed because the slider is moved PROGRAMMATICALLY from a dozen places
        that cannot fire its callback - reset_all, 'Max it', a profile restore,
        and the Apply-time snap to the clock grid - so the box has to be
        re-read rather than written at each of them. Called from the 4 Hz panel
        tick and directly from the jumps big enough that a 250 ms stale box
        would be read as the app ignoring the click.

        Skipped for a box the user is inside: overwriting a half-typed number
        with the value being typed towards makes the field impossible to use."""
        self._knob_sync = True
        try:
            for key in self._slider_ranges:
                box, sl = f"in_{key}", f"sl_{key}"
                if not (dpg.does_item_exist(box) and dpg.does_item_exist(sl)):
                    continue
                if dpg.is_item_focused(box) or dpg.is_item_active(box):
                    continue
                number = float if self.float_knob(key) else int
                v = number(dpg.get_value(sl))
                if number(dpg.get_value(box)) != v:
                    dpg.set_value(box, v)
        finally:
            self._knob_sync = False
        self.refresh_power_slider_style()

    def sync_slider_ranges(self, xoc=None):
        """Move every knob's bounds to match the risk state, both ways.

        Ticking XOC used to remove the software voltage envelope in the backend
        while every slider still stopped at its normal maximum, so the range it
        unlocked was not reachable from the UI at all.

        Coming BACK is the half that needs care. A knob left sitting at an
        XOC-only value would silently jump when the bounds narrow, and a
        silently moved knob is worse than an out-of-range one: the next Apply
        writes the new number and the log is the only place that ever said so.
        So the clamp is logged by name, with both values."""
        if xoc is None:
            xoc = "xoc" in self.risk_features()
        was_xoc = self._xoc_bounds
        self._xoc_bounds = bool(xoc)
        # UNTICKING XOC DOES NOT TOUCH THE CARD, by decision: a value already
        # outside the normal envelope may STAY. Retain the observed endpoint
        # while narrowing the other bounds, so subsequent changes can move
        # back toward normal without silently replacing the live request.
        #
        # The earlier version of this forced the field back to stock on the
        # untick edge. That was safe and it was also not what was asked for.
        _ = was_xoc
        for key, r in self._slider_ranges.items():
            if not dpg.does_item_exist(f"sl_{key}"):
                continue
            lo = min(r.lo, getattr(self, "_carryover_lo", {}).get(key, r.lo))
            hi = max(r.hi, self._carryover_hi.get(key, r.hi))
            if xoc and r.xoc_lo is not None:
                # XOC may only ever WIDEN. Taken as min/max against the normal
                # pair rather than trusted from the XOC pair alone, because
                # some of those come from the driver: a card reporting a narrow
                # core range would otherwise have its per-domain knobs SHRUNK
                # by ticking a box whose banner promises the opposite.
                lo, hi = min(lo, r.xoc_lo), max(hi, r.xoc_hi)
            # Value first, bounds second. Narrowing the other way round leaves
            # a frame in which the widget holds a value outside its own range.
            number = float if self.float_knob(key) else int
            was = number(dpg.get_value(f"sl_{key}"))
            now = max(lo, min(hi, was))
            if now != was:
                dpg.set_value(f"sl_{key}", now)
                self.log(f"{r.label}: {was} is outside [{lo}..{hi}] without "
                         f"XOC - the knob was moved to {now}", False)
            for tag in (f"sl_{key}", f"in_{key}"):
                if dpg.does_item_exist(tag):
                    dpg.configure_item(tag, min_value=lo, max_value=hi)
        self.sync_knob_boxes()

    def sync_lock_ui(self):
        """Grey out every write widget while the gate is clear. Tk kept the same
        list in _ctl_widgets and disabled it from _toggle_lock; DPG disables
        nothing on its own, so without this a locked build looks fully live and
        a refused write shows up only as one line in the log. 'Reset all to
        stock' stays live on purpose - it only ever moves toward stock; 'Reset
        curve to stock' is a whole-table write that also discards staged
        edits, so it is gated with the rest."""
        self.sync_verification_ui()
        on = (self.unlocked() and not getattr(self, "_profile_pending", None)
              and not getattr(self, "_i2c_busy", False))
        fan_caps = self.gpu.fan_capabilities()
        fan_manual = fan_caps["manual"]
        fan_auto = fan_caps["auto"]
        frequency_lock = self.gpu.arch() not in (GPU.ARCH_KEPLER, GPU.ARCH_MAXWELL,
                                                 GPU.ARCH_PASCAL)
        for tag in self._ctl_widgets:
            if dpg.does_item_exist(tag):
                available = (fan_manual if tag in ("sl_fan", "in_fan", "go_fan")
                             else fan_auto if tag == "go_fan_x"
                             else fan_manual and self.legacy_p0_supported()
                             if tag == "go_p0fan"
                             else frequency_lock if tag in (
                                 "lock_min", "lock_max", "go_lock", "go_lockmax")
                             else bool(getattr(self, "_icx_pending_preset", None))
                             if tag == "icx_apply_preset"
                             else True)
                dpg.configure_item(tag, enabled=on and available)
        if dpg.does_item_exist("unlock_note"):
            dpg.set_value("unlock_note",
                          "writes ENABLED - untick for read-only. I2C changes "
                          "can persist through reboot; use Reset or power off" if on else
                          "READ-ONLY - every write control below is disabled"
                          + (" (curve edits are still staged, not written)"
                             if self.vf_applicable() else ""))
            # Enabled is the normal state and lives in the checkbox tooltip.
            dpg.configure_item("unlock_note", color=DIM if on else WARN, show=not on)

    # ---- write handlers (identical backend calls to the Tk build) ---------- #
    def apply_core(self, v):
        if not self.guard():
            return
        # Snap here, not in the backend: set_clock_offset rounds to the NEAREST
        # bin, so +8 would come back as +15 - clock nobody asked for. Same rule
        # as rephase_deltas and Set-MHz: a request may lose a bin, never gain
        # one. Tk's tk.Scale(resolution=15) made off-grid values unreachable;
        # add_slider_int has no resolution, so the value is snapped on Apply and
        # written back to the slider - the number on screen is the number in the
        # card.
        # This writes the graphics offset, including on Blackwell. Its private
        # per-domain controls have a separate 1 MHz request granularity, which
        # does not describe the V/F grid used by set_clock_offset.
        step_khz = self.step_khz()
        bins = int(v) * 1000 // step_khz
        # ...but never past the driver's own floor. That bound is not a multiple
        # of 15 (-200 snaps DOWN to -210), so at the very bottom of the slider
        # the snap would leave the legal range and set_clock_offset would refuse
        # the write - a dead Apply. The lowest legal bin is the only way out.
        rng = self.gpu.static.get("core_off_range")
        lo = rng[0] if rng else -200
        bins = max(bins, math.ceil(lo * 1000 / step_khz))
        # Pascal's 12.657 MHz bin is not the rounded 13 MHz UI increment.
        # Encode the chosen physical bin in whole driver MHz exactly as the
        # backend does, so a displayed/read-back value is stable on re-Apply.
        mhz = math.ceil(bins * step_khz / 1000)
        if mhz != int(v):
            dpg.set_value("sl_core", mhz)
        if dpg.does_item_exist("in_core"):
            dpg.set_value("in_core", mhz)
        # An undo point, unlike the other sliders. The core offset lives in
        # the same delta table as the curve. The driver flattens that table,
        # and set_clock_offset puts the previous shape back, shifted by the
        # change in this offset. A changed core offset still rewrites every
        # point, so the undo point stays.
        self.autosave_before("core-offset")
        self.report(self.gpu.set_clock_offset(0, mhz))

    def memory_offset_value(self, value, *, whole_mhz=False):
        """Snap user input to one representable driver unit, in the UI's scale."""
        scale = self.gpu.mem_offset_scale()[0]
        if isinstance(value, bool):
            raise ValueError("memory offset must be a number, not a boolean")
        value = float(value)
        if not math.isfinite(value) or not math.isfinite(scale) or scale <= 0:
            raise ValueError("memory offset and its scale must be finite")
        if whole_mhz:
            value = round(value)
        step = getattr(self.gpu, "memory_offset_step_units", lambda: 1)()
        if type(step) is not int or step <= 0:
            raise ValueError("memory offset step is unavailable")
        if step > 1:
            # The measured RTX 5080 driver truncates odd API units toward zero.
            # Stage a request it can echo exactly before calling the setter.
            return math.trunc(value * scale / step) * step / scale
        return round(value * scale) / scale

    def apply_mem(self, v):
        if not self.guard():
            return
        try:
            value = self.memory_offset_value(v)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"memory offset: {exc}", False)
            return
        for tag in ("sl_mem", "in_mem"):
            if dpg.does_item_exist(tag):
                dpg.set_value(tag, value)
        result = self.write_tuning_action("memory", value, lambda: self.gpu.set_clock_offset(2, value))
        if not result[0]:
            try:
                bounds = self.gpu.clock_offset_range(2)
                scale = self.gpu.mem_offset_scale()[0]
                if (not isinstance(bounds, (tuple, list)) or len(bounds) < 3
                        or type(bounds[2]) is not int
                        or type(scale) not in (int, float)
                        or not math.isfinite(scale) or scale <= 0):
                    raise ValueError("invalid configured memory offset")
                actual = bounds[2] / scale
                if not math.isfinite(actual):
                    raise ValueError("invalid configured memory offset")
                for tag in ("sl_mem", "in_mem"):
                    if dpg.does_item_exist(tag):
                        dpg.set_value(tag, actual)
            except Exception as exc:
                result = (False, f"{result[1]}; memory offset readback unavailable: {exc}; staged value retained")
        self.report(result)

    def build_i2c_rail_row(self):
        """Expose identified telemetry separately from a verified offset path."""
        if self.rail is None:
            return
        if getattr(self.rail, "current_dac", False):
            return
        try:
            if not self.rail_present():
                return
        except Exception as exc:
            self.log(f"i2c telemetry unavailable: {exc}", False)
            return
        if self.rail.p.read_only:
            rp = self.rail.p
            with dpg.table_row():
                dpg.add_text(f"{rp.rail} at the VRM", color=TEXT,
                             wrap=self.s(self.KNOB_COLS[0] - 10))
                with dpg.group():
                    dpg.add_text(f"{rp.regulator} - telemetry only", color=DIM,
                                 wrap=self.s(self.KNOB_COLS[1] - 10))
                    dpg.add_text(f"Port {rp.port} / 0x{self.rail.addr7:02X}",
                                 color=DIM, tag="i2c_profile_status")
                    with dpg.tooltip("i2c_profile_status"):
                        dpg.add_text(rp.name, wrap=self.s(340))
                dpg.add_text("--", color=DIM)
                dpg.add_text("--", tag="live_i2crail", color=DIM)
                self.bind("live_i2crail", "mono")
                dpg.set_value("live_i2crail", self.i2c_rail_text(None) or "--")
            return
        rp = self.rail.p
        tel = self.rail.telemetry()
        absolute = getattr(self.rail, "absolute_voltage", False)
        multi = getattr(self.rail, "multi_state_offset", False)
        self.slider_row(
            "i2crail", ("Offset (all load states) (mV)" if multi else
                        f"{rp.rail} nominal PMBus request (mV)"
                        if getattr(self.rail, "requires_voltage_clamp", False) else
                        f"{rp.rail} voltage target (mV)" if absolute
                        else f"{rp.rail} offset at VRM (mV)"),
            rp.env_min, rp.env_max,
            ((tel.get("target_mv") or tel.get("vout_mv") or rp.env_min)
             if absolute else (tel.get("offset_mv") or 0)),
            self.apply_i2c_rail,
            extra=[("Verify", self.verify_i2c_rail),
                   ("Reset" if multi else "Auto" if absolute else "Stock",
                    lambda: self.stock_knob("i2crail"))],
            color=BAD, xoc_lo=rp.hw_min_mv, xoc_hi=rp.hw_max_mv)
        if not absolute or getattr(self.rail, "requires_voltage_clamp", False):
            with dpg.tooltip("sl_i2crail"):
                dpg.add_text(self.i2c_verify_description(), wrap=self.s(340))
        with dpg.table_row():
            dpg.add_text("")
            dpg.add_text("Write path unverified - Verify first",
                         tag="i2c_write_status", color=DIM,
                         wrap=self.s(self.KNOB_COLS[1] - 10))
            dpg.add_text("")
            dpg.add_text("")
        self._i2c_status_built = True
        if multi:
            with dpg.table_row():
                dpg.add_text("")
                dpg.add_text("", tag="i2c_offset_state", color=DIM,
                             wrap=self.s(self.KNOB_COLS[1] - 10))
                dpg.add_text("")
                dpg.add_text("")
            self.sync_i2c_offset_state(tel)
        self.sync_i2c_write_status()

    def i2c_verify_description(self):
        if getattr(self.rail, "requires_voltage_clamp", False):
            return ("Manual PMBus control bypasses the GPU's VID request. Apply and Verify "
                    "first clamp graphics to the driver's minimum lockable clock and "
                    "wait for observed clocks to settle. Auto returns control to GPU VID; "
                    "Release and exit restore the captured controller entry before "
                    "releasing this window's clamp. The nominal request and controller "
                    "report are not calibrated physical voltage. Profiles do not save "
                    "this session-only manual setting.")
        if getattr(self.rail, "multi_state_offset", False):
            return ("Stages one common positive offset for LCS0-LCS4 in 10 mV steps. "
                    "Verify checks feedback at the sampled operating point, then restores "
                    "all five offset fields and the enable state. Apply requires "
                    "verification on this controller in this session. Reset clears "
                    "the offsets. A locked controller stays read-only; Druta does "
                    "not unlock it. IMON is an input voltage, not calibrated amps.")
        rungs = ", ".join(f"{v:+g}" for v in self.rail.p.rungs)
        return (f"Verify tests {rungs} mV relative to the entry offset under "
                "load, stopping once a rail response is measured. The exact "
                "entry register word is restored and checked. Apply requires "
                "a successful verification on this card in this session.")

    def sync_i2c_write_status(self):
        if not getattr(self, "_i2c_status_built", False):
            return
        if dpg.does_item_exist("i2c_write_status"):
            verified = self.i2c_verified()
            status = ("Write path verified this session" if verified
                      else "Write path unverified - Verify first")
            method = getattr(self.rail, "control_method", None)
            if method in self.I2C_VOLTAGE_METHODS:
                name = "GPU VID offset" if method == "offset" else "Manual PMBus"
                status = (f"{name} method verified this session" if verified
                          else f"{name} method unverified - Verify first")
            failed = False
            if (getattr(self.rail, "requires_voltage_clamp", False)
                    and getattr(self, "_i2c_manual_restore_error", None)):
                verified = False
                failed = True
                status = self._i2c_manual_restore_error
            if getattr(self.rail, "multi_state_offset", False):
                owner, tel = getattr(self, "_i2c_offset_telemetry", (None, {}))
                locked = tel.get("write_locked") if owner is self.rail else None
                if locked is not False:
                    verified = False
                    status = ("Controller locked - read-only; no unlock is issued"
                              if locked is True else
                              "Controller lock status unavailable - writes blocked")
                failed_rail, detail = getattr(self, "_i2c_offset_restore_failure", (None, ""))
                if failed_rail is self.rail:
                    verified = False
                    failed = True
                    status = "Offset restore failed; state is uncertain: " + detail
            dpg.set_value("i2c_write_status", status)
            dpg.configure_item("i2c_write_status", color=BAD if failed else TEXT if verified else DIM)

    @staticmethod
    def i2c_offset_state_text(tel):
        """Keep a staged common request separate from mixed programmed fields."""
        offsets = tel.get("offsets_mv")
        if (not isinstance(offsets, (list, tuple)) or len(offsets) != 5
                or not all(type(v) in (int, float) and math.isfinite(v)
                           for v in offsets)):
            return "Load-state offset readback unavailable; staged value is not readback."
        enabled = tel.get("offset_enabled")
        state = ("enabled" if enabled is True else "disabled" if enabled is False
                 else "enable state unknown")
        if len(set(offsets)) == 1:
            programmed = f"all load states {offsets[0]:+g} mV"
        else:
            programmed = "mixed: " + ", ".join(
                f"LCS{i} {v:+g} mV" for i, v in enumerate(offsets))
        return f"Programmed offsets ({state}): {programmed}. Staged common request uses 10 mV steps."

    def sync_i2c_offset_state(self, tel):
        self._i2c_offset_telemetry = (self.rail, tel)
        if tel.get("write_locked") is not False:
            self.invalidate_i2c_verification()
        if dpg.does_item_exist("i2c_offset_state"):
            dpg.set_value("i2c_offset_state", self.i2c_offset_state_text(tel))
        self.sync_i2c_write_status()

    def i2c_rail_text(self, vc):
        """Controller voltage report, with an optional driver comparison."""
        if self.rail is None or not dpg.does_item_exist("live_i2crail"):
            return None
        # The NCT3933U is a current DAC.  It has no regulator VOUT telemetry,
        # so never turn its output registers into an invented rail voltage.
        if getattr(self.rail, "current_dac", False):
            return None
        if getattr(self.rail, "icx_mcu", False):
            return None
        # The verifier owns the bus while it runs. Interleaving a refresh read
        # into its staircase would cost the measurement, and the measurement is
        # the only thing standing between this knob and an unproven write path.
        if self._i2c_busy and not self.rail.p.read_only:
            return "verifying"
        try:
            if getattr(self.rail, "multi_state_offset", False):
                tel = self.rail.telemetry()
                self.sync_i2c_offset_state(tel)
                values = []
                for key, label in (("vout_mv", "FB"), ("imon_mv", "IMON")):
                    value = tel.get(key)
                    if type(value) in (int, float) and math.isfinite(value):
                        values.append(f"{label} {value:.9g} mV")
                return "; ".join(values) or None
            if getattr(self.rail, "absolute_voltage", False):
                tel = self.rail.telemetry()
                measured = tel.get("vout_mv")
                if measured is None:
                    self.invalidate_i2c_verification()
                    return None
                if getattr(self.rail, "controller_reported_vout", False):
                    mode = "Auto; " if tel.get("target_mv") is None else ""
                    return f"{mode}controller reported {measured:.9g} mV"
                return (f"Auto {measured:.9g}" if tel.get("target_mv") is None
                        else f"{measured:.9g} mV")
            v = self.rail.read_vout()
        except Exception:                                       # noqa: BLE001
            if getattr(self.rail, "multi_state_offset", False):
                self.sync_i2c_offset_state({})
            self.invalidate_i2c_verification()
            return None
        if v is None:
            self.invalidate_i2c_verification()
            return None
        if getattr(self.rail, "controller_reported_vout", False):
            return f"controller reported {v:.9g} mV"
        if not vc or self.rail.p.read_only or not self.i2c_verified():
            return f"{v:.9g} mV"
        return f"{v:.9g} mV  ({v - vc:+.9g} vs GPU)"

    # ---- NCT3933U current-DAC controls ---------------------------------- #
    def _current_dac(self):
        """The selected current DAC, if the discovered controller is one."""
        rail = getattr(self, "rail", None)
        return rail if rail is not None and getattr(rail, "current_dac", False) else None

    @staticmethod
    def _current_dac_telemetry(telemetry):
        """Validate the small native register report before putting it on screen."""
        if not isinstance(telemetry, dict):
            raise ValueError("controller did not return register telemetry")
        currents = telemetry.get("currents_ua")
        outputs = telemetry.get("outputs")
        config = telemetry.get("configuration")
        if (not isinstance(currents, list) or len(currents) != 3
                or not all(type(value) is int for value in currents)):
            raise ValueError("controller current readback is incomplete")
        if (not isinstance(outputs, list) or len(outputs) != 3
                or not all(type(value) is int and 0 <= value <= 0xFF for value in outputs)
                or type(config) is not int or not 0 <= config <= 0xFF):
            raise ValueError("controller register readback is invalid")
        return currents, outputs, config

    def _current_dac_display_mode(self):
        """Load a user's board mapping independently of the raw controller recipe."""
        gpu, rail = getattr(self, "gpu", None), self._current_dac()
        context = (id(gpu), id(rail))
        if getattr(self, "_nct_display_context", None) != context:
            self._nct_display_context = context
            self._nct_display_mode = nct3933_board.RAW_MODE
            try:
                self._nct_display_mode = nct3933_board.load_mode(gpu, rail)
            except (OSError, ValueError) as exc:
                self.log(f"Cannot load DAC output mapping; using raw current: {exc}", False)
        return self._nct_display_mode

    def select_current_dac_mapping(self, sender=None, app_data=None, user_data=None):
        old_mode = self._current_dac_display_mode()
        try:
            if (getattr(self, "_i2c_busy", False)
                    or getattr(self, "_profile_pending", None)
                    or getattr(self, "_profile_applying", False)):
                raise ValueError("wait for I2C/profile work before changing output units")
            if app_data not in nct3933_board.MODES:
                raise ValueError("unknown DAC output mapping")
            rail = self._current_dac()
            if rail is None:
                raise ValueError("no current DAC selected")
            # Read first: never relabel stale input numbers with different units.
            currents, outputs, config = self._current_dac_telemetry(rail.telemetry())
            persisted = nct3933_board.save_mode(getattr(self, "gpu", None), rail, app_data)
        except Exception as exc:                                # noqa: BLE001
            dpg.set_value("nct_mapping", old_mode)
            self.log(f"DAC output mapping unchanged: {exc}", False)
            return
        self._nct_display_mode = app_data
        # Discard Apply jobs queued while the same fields still used old units.
        self._ui_gen = getattr(self, "_ui_gen", 0) + 1
        self._show_current_dac_settings(currents, outputs, config, force_inputs=True)
        self.log("DAC output mapping saved for this card and controller."
                 if persisted else "DAC output mapping set for this session; GPU UUID unavailable.", True)

    def build_current_dac_controls(self):
        """Show raw current or the user's explicit board voltage-offset mapping."""
        rail = self._current_dac()
        if rail is None:
            return
        profile = rail.p
        addr7 = getattr(profile, "addr7", getattr(rail, "addr7", None))
        bus = (f"port {profile.port}, 0x{addr7:02X}"
               if type(addr7) is int else f"port {profile.port}")
        mode = self._current_dac_display_mode()
        mapped = mode == nct3933_board.VOLTAGE_MODE
        dpg.add_text(f"{profile.regulator} — three output offsets", color=ACCENT)
        dpg.add_text(
            f"{bus}. Output mapping is saved for this card and controller.",
            color=DIM, wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_combo(nct3933_board.MODES, label="Output mapping", tag="nct_mapping",
                      default_value=mode, width=self.s(360), callback=self.select_current_dac_mapping)
        with dpg.tooltip("nct_mapping"):
            dpg.add_text("Use the mV mapping only for verified board wiring:\n"
                         "OUT3 GPU, OUT1 memory, OUT2 PEX/PLL.\n"
                         "-10 µA gives +10 mV GPU/memory or +66 mV PEX/PLL.")
        dpg.add_text(
            self._current_dac_units_note(mode),
            tag="nct_current_note", color=WARN, wrap=self.s(sum(self.KNOB_COLS)))
        with dpg.table(header_row=False, policy=dpg.mvTable_SizingFixedFit):
            dpg.add_table_column(width_fixed=True, init_width_or_weight=self.s(165))
            for _ in range(6):
                dpg.add_table_column(width_fixed=True)
            for channel in nct3933_board.OUTPUT_ORDER:
                with dpg.table_row():
                    dpg.add_text(nct3933_board.output_label(channel, mode),
                                 tag=f"nct_label_{channel}")
                    def _typed(ch):
                        return lambda: self.note_nct_typed(ch)

                    dpg.add_input_int(tag=f"nct_current_{channel}", default_value=0,
                                      width=self.s(115), step=0, callback=_typed(channel))
                    dpg.add_text("mV" if mapped else "µA", tag=f"nct_unit_{channel}", color=DIM)
                    dpg.add_text("register settings unread", tag=f"nct_range_{channel}", color=DIM)

                    def _apply(ch):
                        return lambda: self.apply_current_dac(ch)

                    def _zero(ch):
                        return lambda: self.apply_current_dac(ch, 0)

                    dpg.add_button(label="Apply", tag=f"nct_apply_{channel}",
                                   callback=_apply(channel), width=self.s(78))
                    dpg.add_button(label="Zero", tag=f"nct_zero_{channel}",
                                   callback=_zero(channel), width=self.s(65))
                    dpg.add_text("--", tag=f"nct_live_{channel}", color=DIM)
        with dpg.group(horizontal=True):
            # DPG's manual dispatcher counts every signature parameter,
            # including keyword-only options, as a positional callback arg.
            # Keep the UI entry point separate from the refresh helper.
            dpg.add_button(label="Read settings", tag="nct_read_settings",
                           callback=lambda: self.refresh_current_dac_settings(), width=self.s(130))
            dpg.add_button(label="Zero all outputs", tag="nct_zero_all",
                           callback=self.zero_current_dac_outputs, width=self.s(150))
            dpg.add_text("--", tag="nct_config", color=DIM)
        dpg.add_text("", tag="nct_status", color=DIM, wrap=self.s(sum(self.KNOB_COLS)))
        self._ctl_widgets = getattr(self, "_ctl_widgets", [])
        self._ctl_widgets += [tag for channel in range(1, 4)
                              for tag in (f"nct_current_{channel}", f"nct_apply_{channel}",
                                          f"nct_zero_{channel}")]
        self._ctl_widgets.append("nct_zero_all")
        self.refresh_current_dac_settings(log_failure=False)

    @staticmethod
    def _current_dac_units_note(mode):
        if mode == nct3933_board.VOLTAGE_MODE:
            return ("Positive mV raises voltage; negative mV lowers it. "
                    "GPU/memory: 10 mV per 10 µA; PEX/PLL: 66 mV per 10 µA, with reversed sign. "
                    "Configured offsets, not live rail voltages.")
        return ("Positive is SOURCE current and negative is SINK current, in nominal µA. "
                "Register readback; physical voltage requires meter.")

    def refresh_current_dac_settings(self, *, log_failure=True, preserve_status=False):
        """Refresh NCT3933U register state on demand; this never reads a voltage."""
        rail = self._current_dac()
        if rail is None:
            return False
        if getattr(self, "_i2c_busy", False):
            if log_failure:
                self.log("wait for I2C verification and restoration before reading DAC settings", False)
            return False
        try:
            currents, outputs, config = self._current_dac_telemetry(rail.telemetry())
        except Exception as exc:                                # noqa: BLE001
            message = f"NCT3933U register readback failed: {exc}"
            if dpg.does_item_exist("nct_status"):
                dpg.set_value("nct_status", message)
                dpg.configure_item("nct_status", color=BAD)
            if log_failure:
                self.log(message, False)
            return False
        self._show_current_dac_settings(currents, outputs, config, preserve_status=preserve_status)
        return True

    def _show_current_dac_settings(self, currents, outputs, config, *, preserve_status=False,
                                   force_inputs=False):
        mode = self._current_dac_display_mode()
        mapped = mode == nct3933_board.VOLTAGE_MODE
        unit = "mV" if mapped else "µA"
        if dpg.does_item_exist("nct_current_note"):
            dpg.set_value("nct_current_note", self._current_dac_units_note(mode))
        for channel, (current, raw) in enumerate(zip(currents, outputs), start=1):
            step = nct3933_board.display_step(config, channel, mode)
            limit = 127 * step
            value = nct3933_board.display_value(current, channel, mode)
            if dpg.does_item_exist(f"nct_label_{channel}"):
                dpg.set_value(f"nct_label_{channel}", nct3933_board.output_label(channel, mode))
            if dpg.does_item_exist(f"nct_unit_{channel}"):
                dpg.set_value(f"nct_unit_{channel}", unit)
            if dpg.does_item_exist(f"nct_current_{channel}"):
                # Bounds guide input but deliberately do not clamp.  A value
                # being typed remains visible until Apply lets the controller
                # reject an off-grid or out-of-range request explicitly.
                dpg.configure_item(f"nct_current_{channel}", step=step, step_fast=10 * step,
                                   min_value=-limit, max_value=limit,
                                   min_clamped=False, max_clamped=False)
                if force_inputs or not dpg.is_item_active(f"nct_current_{channel}"):
                    dpg.set_value(f"nct_current_{channel}", value)
            if dpg.does_item_exist(f"nct_live_{channel}"):
                detail = f"{current:+d} µA  raw 0x{raw:02X}"
                dpg.set_value(f"nct_live_{channel}", f"{value:+d} mV  ({detail})" if mapped else detail)
            if dpg.does_item_exist(f"nct_range_{channel}"):
                dpg.set_value(f"nct_range_{channel}",
                              f"{step} {unit} step, ±{limit} {unit} (127 counts)")
        if dpg.does_item_exist("nct_config"):
            dpg.set_value("nct_config", "configuration 0x"
                          f"{config:02X}"
                          + (" — outputs disabled by power saving" if config & 0x40 else ""))
        message = ("Outputs disabled by power saving. Register readback; physical voltage requires meter."
                   if config & 0x40 else "Register readback; physical voltage requires meter.")
        if dpg.does_item_exist("nct_status") and not preserve_status:
            dpg.set_value("nct_status", message)
            dpg.configure_item("nct_status", color=BAD if config & 0x40 else WARN)

    def _capture_current_dac_control(self):
        """Capture the exact bytes that profile autosave must be able to restore."""
        rail = self._current_dac()
        if rail is None:
            raise ValueError("the selected controller is not a current DAC")
        control = rail.capture_control()
        rail.validate_control(control, xoc=None)
        self._current_dac_control_before = control
        return control

    def _current_dac_failure(self, rail, result):
        """Keep a failed post-write rollback visible and block clean shutdown claims."""
        if result[0] or getattr(rail, "_verification_restore_ok", True):
            return
        detail = getattr(rail, "_verification_restore_error", "") or result[1]
        self._i2c_restore_failed = True
        self._i2c_restore_error = detail
        message = "NCT3933U restore failed; output state is uncertain: " + detail
        if dpg.does_item_exist("nct_status"):
            dpg.set_value("nct_status", message)
            dpg.configure_item("nct_status", color=BAD)

    def apply_current_dac(self, channel, value=None):
        """Set one NCT3933U output after the normal opt-in and write guards."""
        if not self.guard():
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", (f"nct_current_{channel}",))
            self.log("current DAC: " + why, False)
            return
        rail = self._current_dac()
        if rail is None:
            self.log("current DAC: selected controller does not provide native current outputs", False)
            return
        try:
            requested = dpg.get_value(f"nct_current_{channel}") if value is None else value
            if isinstance(requested, bool) or not isinstance(requested, int):
                raise ValueError("offset must be an integer number of the displayed units")
            expected = self._capture_current_dac_control()
            requested = nct3933_board.native_current(
                requested, channel, self._current_dac_display_mode(), expected["configuration"])
        except Exception as exc:                                # noqa: BLE001
            self.log(f"NCT3933U OUT{channel}: {exc}", False)
            return
        # profiles.autosave captures the same controller format.  The explicit
        # capture above makes a failed capture a refusal before any write.
        self.autosave_before(f"i2c-current-dac-out{channel}")
        result = rail.set_current_ua(channel, requested, acknowledged=True, expected=expected)
        self.report(result)
        self._current_dac_failure(rail, result)
        self.refresh_current_dac_settings(log_failure=False, preserve_status=not result[0])

    def zero_current_dac_outputs(self, sender=None, app_data=None, user_data=None):
        """Set all three native outputs to zero; no voltage or rail is implied."""
        if not self.guard():
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", tuple(
                    f"nct_current_{channel}" for channel in nct3933_board.OUTPUT_ORDER))
            self.log("current DAC: " + why, False)
            return
        rail = self._current_dac()
        if rail is None:
            self.log("current DAC: selected controller does not provide native current outputs", False)
            return
        try:
            expected = self._capture_current_dac_control()
        except Exception as exc:                                # noqa: BLE001
            self.log(f"NCT3933U: {exc}", False)
            return
        self.autosave_before("i2c-current-dac-zero-all")
        result = rail.zero_outputs(acknowledged=True, expected=expected)
        self.report(result)
        self._current_dac_failure(rail, result)
        self.refresh_current_dac_settings(log_failure=False, preserve_status=not result[0])

    # ---- the I2C rail: verify before you are allowed to drive it ----------- #
    def invalidate_i2c_verification(self):
        self._i2c_verified = False
        self._i2c_verified_for = None

    def rail_present(self):
        """Post-identification presence; a controller may retry failed reads."""
        return getattr(self.rail, "still_present", self.rail.present)()

    def i2c_connection(self):
        if self.rail is None:
            return None
        identity = profiles.rail_identity(self.rail)
        return (id(self.gpu), id(self.rail), getattr(self, "_gpu_gen", 0),
                tuple(sorted(identity.items())))

    def i2c_verified(self):
        return (bool(self._i2c_verified)
                and getattr(self, "_i2c_verified_for", None) is not None
                and self._i2c_verified_for == self.i2c_connection())

    def find_rail(self):
        """Compatibility synchronous scan for callers outside the interactive UI."""
        if self.clear_i2c_discovery() is False:
            return
        if railctl is None:
            return
        try:
            self._rail_candidates = railctl.discover(
                self.gpu.nvapi, log=self.log, architecture=self.gpu.arch())
            self.rail = self._rail_candidates[0] if len(self._rail_candidates) == 1 else None
            self._i2c_discovery_complete = True
        except Exception as exc:                                # noqa: BLE001
            self.log(f"i2c scan failed: {type(exc).__name__}: {exc}", False)

    def clear_i2c_discovery(self):
        """Discard a scan result; it never belongs to a different GPU or mode."""
        if getattr(self, "_i2c_busy", False):
            self.log("wait for I2C verification and restoration before disconnecting", False)
            return False
        if (getattr(self, "_i2c_manual_voltage", None)
                or getattr(self, "_i2c_manual_clock_for", None)):
            ok, message = self._finish_manual_voltage("disconnecting I2C")
            self.log(message, ok)
            if not ok:
                return False
        self.rail = None
        self._i2c_recovery_for = None
        self._rail_candidates = []
        self._i2c_scan_status = ""
        self._i2c_scan_work = (0, 0, "")
        self._i2c_discovery_complete = False
        self.invalidate_i2c_verification()
        return True

    def cancel_i2c_discovery(self, *, clear=False):
        """Cancel publication of a read-only scan without waiting for its bus reads."""
        cancel = getattr(self, "_i2c_scan_cancel", None)
        active = bool(getattr(self, "_i2c_scan_busy", False))
        if active and cancel is not None:
            cancel.set()
        elif not active:
            self._i2c_scan_token = getattr(self, "_i2c_scan_token", 0) + 1
            self._i2c_scan_result = None
            self._i2c_scan_thread = None
        if clear:
            self.clear_i2c_discovery()
        if active and cancel is not None:
            self._i2c_scan_status = "Cancelling I2C detection after the current probe…"

    def update_i2c_scan_ui(self, status=None):
        """Render scan state on the UI thread; the scan worker never touches DPG."""
        busy = bool(getattr(self, "_i2c_scan_busy", False))
        if status is not None:
            self._i2c_scan_status = status
        elif busy:
            prior = getattr(self, "_i2c_scan_status", "")
            if prior.startswith("Cancelling I2C detection"):
                status = prior
            else:
                complete, total, label = getattr(self, "_i2c_scan_work", (0, 0, ""))
                status = (f"Scanning I2C: {label} ({complete}/{total} probe units). Untick I2C rail to cancel."
                          if total else "Preparing I2C controller probes…")
        else:
            status = (getattr(self, "_i2c_scan_status", "")
                      or "Enable I2C rail, choose an IC, then press Connect / Scan.")
        if dpg.does_item_exist("i2c_scan_status"):
            dpg.set_value("i2c_scan_status", status)
            dpg.configure_item("i2c_scan_status", color=DIM if busy else WARN)
        if dpg.does_item_exist("i2c_scan_progress"):
            complete, total, label = getattr(self, "_i2c_scan_work", (0, 0, ""))
            value = complete / total if total else 0.0
            dpg.set_value("i2c_scan_progress", value)
            dpg.configure_item("i2c_scan_progress", show=busy,
                               overlay=(f"{complete}/{total} {label}" if total else
                                        "Preparing probes…") if busy else "")
        if dpg.does_item_exist("i2c_scan_spinner"):
            dpg.configure_item("i2c_scan_spinner", show=busy)
        other_work = (getattr(self, "_i2c_busy", False)
                      or getattr(self, "_profile_pending", None)
                      or getattr(self, "_profile_applying", False))
        # Leave Connect / Scan clickable while I2C rail is unticked. The click
        # flickers the checkbox and does not touch the bus.
        for tag in ("i2c_rescan", "i2c_full_scan", "i2c_controller", "i2c_control_method"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, enabled=bool(not busy and not other_work))
        if dpg.does_item_exist("i2c_candidate"):
            dpg.configure_item("i2c_candidate", enabled=bool(not busy and not other_work))

    def start_i2c_discovery(self, *, controller=None, prefer_saved=True):
        """Start opt-in controller detection against the currently selected GPU."""
        if railctl is None:
            self.update_i2c_scan_ui("I2C regulator support is not installed in this build.")
            return False
        worker = getattr(self, "_i2c_scan_thread", None)
        if getattr(self, "_i2c_scan_busy", False) or (worker is not None and worker.is_alive()):
            self.log("I2C detection is already running or cancelling; wait for it to finish", False)
            return False
        if (getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.log("wait for I2C/profile work to finish before scanning", False)
            return False
        if not (dpg.does_item_exist("i2c_mode") and dpg.get_value("i2c_mode")):
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", ("in_i2crail", "in_icxnv", "in_icxfb"))
            self.log("tick 'I2C rail' before scanning this GPU's regulator buses", False)
            return False
        if self.clear_i2c_discovery() is False:
            return False
        self._i2c_scan_scope = controller
        self._i2c_scan_busy = True
        self._i2c_scan_started = time.monotonic()
        self._i2c_scan_cancel = threading.Event()
        self._i2c_scan_token = getattr(self, "_i2c_scan_token", 0) + 1
        self._i2c_scan_work = (0, 0, "")
        token, generation, gpu = self._i2c_scan_token, self._gpu_gen, self.gpu
        try:
            worker = threading.Thread(
                target=self._i2c_discovery_worker, daemon=True, name="i2c-discovery",
                args=(token, generation, gpu, gpu.nvapi, gpu.arch(), self._i2c_scan_cancel,
                      controller, prefer_saved))
            self._i2c_scan_thread = worker
            self.update_i2c_scan_ui()
            worker.start()
        except Exception as exc:
            self._i2c_scan_busy = False
            self._i2c_scan_thread = None
            self.update_i2c_scan_ui(f"I2C detection could not start: {exc}")
            self.log(f"I2C detection could not start: {exc}", False)
            return False
        return True

    def _i2c_discovery_worker(self, token, generation, gpu, nvapi, architecture, cancel,
                              controller=None, prefer_saved=True):
        """Run slow, read-only bus detection and publish only its bound result."""
        candidates, error = [], None
        origin, notes = "scan", []
        def progress(complete, total, label):
            with self._lock:
                if token == getattr(self, "_i2c_scan_token", None) and not cancel.is_set():
                    self._i2c_scan_work = (complete, total, label)
        try:
            if prefer_saved and not cancel.is_set():
                try:
                    route = i2c_cache.load_route(gpu)
                    if route is not None and (controller is None or route["controller"] == controller):
                        progress(0, 1, "Checking saved controller identity and settings")
                        candidates = i2c_cache.reconnect(
                            gpu, route, controller=controller, progress=progress, cancelled=cancel.is_set)
                        if candidates:
                            origin = "saved"
                        elif not cancel.is_set():
                            notes.append("Saved I2C route could not be verified; scanned the selected scope.")
                except Exception as exc:                        # noqa: BLE001
                    notes.append(f"Saved I2C route unavailable ({exc}); scanned the selected scope.")
            if not candidates and not cancel.is_set():
                candidates = railctl.discover(nvapi, architecture=architecture,
                                              controller=controller, progress=progress, cancelled=cancel.is_set)
        except Exception as exc:                                # noqa: BLE001
            error = f"{type(exc).__name__}: {exc}"
        with self._lock:
            if token == getattr(self, "_i2c_scan_token", None):
                self._i2c_scan_result = (token, generation, gpu, cancel.is_set(),
                                         candidates, error, origin, notes)

    def poll_i2c_discovery(self):
        """Publish a completed scan only while its opt-in and GPU are current."""
        # Some headless test harnesses exercise the render loop without the
        # interactive constructor. They have no I2C discovery state or DPG
        # context to update.
        if not hasattr(self, "_i2c_scan_token"):
            return
        self.update_i2c_scan_ui()
        with self._lock:
            result, self._i2c_scan_result = self._i2c_scan_result, None
        if result is None:
            return
        token, generation, gpu, cancelled, candidates, error, origin, notes = result
        if token != getattr(self, "_i2c_scan_token", None):
            return
        self._i2c_scan_busy = False
        self._i2c_scan_thread = None
        checked = dpg.does_item_exist("i2c_mode") and dpg.get_value("i2c_mode")
        if (cancelled or generation != self._gpu_gen or gpu is not self.gpu
                or self._closing or not checked):
            self.clear_i2c_discovery()
            self.update_i2c_scan_ui("I2C detection cancelled.")
            return
        for note in notes:
            self.log(note, False)
        if error:
            self.clear_i2c_discovery()
            self.update_i2c_scan_ui(f"I2C detection failed: {error}")
            self.log(f"I2C detection failed: {error}", False)
            self.refresh_i2c_candidates()
            return
        self._rail_candidates = list(candidates)
        self.rail = candidates[0] if len(candidates) == 1 else None
        self._i2c_discovery_complete = True
        elapsed = max(0.0, time.monotonic() - getattr(self, "_i2c_scan_started", time.monotonic()))
        scope = getattr(self, "_i2c_scan_scope", None) or "Full scan"
        summary = (f"Saved {self.rail.p.regulator} reconnected and checked in {elapsed:.2f}s. "
                   "Other controllers were not scanned. "
                   if origin == "saved" and self.rail is not None
                   else f"{scope} complete in {elapsed:.2f}s: {len(candidates)} candidate(s). ")
        if not candidates:
            follow = "No compatible controller responded."
        elif self.rail is not None and getattr(self.rail, "icx_mcu", False):
            follow = ("Check iCX identity before applying a voltage. "
                      "Controller request readback is separate from measured voltage.")
        elif self.rail is not None and getattr(self.rail, "current_dac", False):
            follow = "Read the current DAC settings before applying an adjustment."
        else:
            follow = "Select a controller and Verify before applying an adjustment."
        self.update_i2c_scan_ui(summary + follow)
        self.log(summary, bool(candidates))
        if self.rail is not None:
            self.remember_i2c_route()
        self.refresh_i2c_candidates()

    def remember_i2c_route(self):
        """Save only a selected, published route; never settings or verification."""
        try:
            if self.rail is not None:
                i2c_cache.remember(self.gpu, self.i2c_discovery_candidate(self.rail))
        except Exception as exc:                                # noqa: BLE001
            self.log(f"I2C route could not be saved: {exc}", False)

    def select_i2c_controller(self, sender=None, app_data=None, user_data=None):
        old_choice = getattr(self, "_i2c_controller_choice", "Unknown -- Full Scan")
        if (getattr(self, "_i2c_scan_busy", False) or getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_pending", None) or getattr(self, "_profile_applying", False)):
            dpg.set_value("i2c_controller", old_choice)
            self.log("wait for I2C/profile work before changing scan scope", False)
            return
        choices = ["Unknown -- Full Scan"] + (railctl.controller_names() if railctl else [])
        if app_data not in choices:
            dpg.set_value("i2c_controller", old_choice)
            return
        self._i2c_controller_choice = app_data

    @staticmethod
    def i2c_discovery_candidate(rail):
        """Different control recipes remain one physical discovery result."""
        return getattr(rail, "discovery_candidate", rail)

    I2C_VOLTAGE_METHODS = {"offset": "MP2888A (ASUS Turing)",
                          "pmbus": "MP2888A (ASUS Ampere)"}

    def i2c_candidate_label(self, rail):
        rail = self.i2c_discovery_candidate(rail)
        candidates = getattr(self, "_rail_candidates", [])
        index = next((i + 1 for i, r in enumerate(candidates) if r is rail), 0)
        return f"{index}: {rail.p.regulator} - port {rail.p.port}, 0x{rail.addr7:02X}"

    @staticmethod
    def _snap_icx_mv(value):
        """Nearest 5 mV. Halves round away from the lower step."""
        if isinstance(value, bool) or not isinstance(value, (int, float)) or (
                isinstance(value, float) and not math.isfinite(value)):
            raise ValueError("iCX voltage must be a finite number of millivolts")
        return int((int(round(value)) + 2) // 5 * 5)

    def _icx_status(self, text, ok):
        self.log(text, ok)
        if dpg.does_item_exist("icx_status"):
            dpg.set_value("icx_status", text)
            dpg.configure_item("icx_status", color=WARN if ok else BAD)

    # Label, telemetry field/group, displayed choices, setter, optional rail.
    ICX_SETTINGS = {
        "icx_nv_frequency": ("NVVDD switching frequency", "nvvdd_frequency_khz",
                             "frequency_state_available", tuple((f"{n} kHz", n) for n in range(300, 1001, 100)),
                             "set_switching_frequency_khz", "NVVDD"),
        "icx_fb_frequency": ("FBVDD switching frequency", "fbvdd_frequency_khz",
                             "frequency_state_available", tuple((f"{n} kHz", n) for n in range(300, 1001, 100)),
                             "set_switching_frequency_khz", "FBVDD"),
        "icx_nv_ocp": ("NVVDD overcurrent protection", "nvvdd_ocp_enabled", "ocp_state_available",
                       (("Enable", True), ("Disable", False)), "set_ocp_enabled", "NVVDD"),
        "icx_fb_ocp": ("FBVDD overcurrent protection", "fbvdd_ocp_enabled", "ocp_state_available",
                       (("Enable", True), ("Disable", False)), "set_ocp_enabled", "FBVDD"),
        "icx_loadline": ("NVVDD loadline", "loadline_level", "loadline_state_available",
                         tuple((f"Level{n}", n) for n in range(16)), "set_loadline", None),
    }

    def _icx_setting_row(self, key, staged):
        label, _field, _group, choices, _setter, _rail = self.ICX_SETTINGS[key]

        def stage(sender=None, app_data=None, user_data=None):
            self.stage_icx_setting(key, app_data)

        def apply():
            self.apply_icx_setting(key)

        with dpg.table_row():
            dpg.add_text(label, color=BAD, wrap=self.s(self.KNOB_COLS[0] - 10))
            dpg.add_combo([text for text, _ in choices], tag="in_" + key,
                          default_value=staged.get(key, "Select"), width=-1, callback=stage)
            dpg.add_text("")
            dpg.add_text("unavailable", tag="live_" + key, color=DIM,
                         wrap=self.s(self.KNOB_COLS[3] - 10))
            dpg.add_button(label="Apply", tag="go_" + key, width=-1, callback=apply)
        self._ctl_widgets += ["in_" + key, "go_" + key]

    def stage_icx_setting(self, key, choice):
        """A choice stages only this field; it never applies a controller setting."""
        if getattr(self, "_knob_sync", False):
            return
        spec = self.ICX_SETTINGS.get(key)
        if spec is None or not isinstance(choice, str) or choice not in dict(spec[3]):
            self._icx_status("Select a supported iCX setting before Apply.", False)
            return
        self._icx_armed.add(key)
        if self.gate_is_off("i2c_mode"):
            self.flash_gate("i2c_mode", ("in_" + key,))

    def build_icx_controls(self):
        """Stage requests separately from controller readback and physical voltage."""
        rail = self.rail
        if rail is None or not getattr(rail, "icx_mcu", False):
            return
        same_rail = getattr(self, "_icx_ui_rail", None) is rail
        staged = getattr(self, "_icx_staged", {}) if same_rail else {}
        if not same_rail:
            self._icx_armed = set()
            self._icx_last_requests = {}
            self._icx_last_settings = {}
        self._icx_ui_rail = rail
        dpg.add_text(
            "iCX readback shows the controller's voltage request, not a voltage "
            "measurement. Move a slider before Apply. NVVDD Auto releases only "
            "the NVVDD manual request; FBVDD is independent. When NVVDD is Auto, "
            "its slider is a staged manual value (initially 950 mV). An unread "
            "FBVDD slider initially stages 1300 mV.",
            color=WARN, wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_text(
            "Close Classified before applying. Requests use 5 mV steps: "
            "NVVDD 750-1150 mV (up to 1600 mV with XOC), FBVDD 1250-1450 mV. "
            "Apply and Auto first hold the graphics clock at the driver's "
            "minimum. Release or quitting clears that clock lock; use NVVDD "
            "Auto explicitly to release its manual voltage request. Verify "
            "physical voltage with a meter; driver voltage readings may differ.",
            color=BAD, wrap=self.s(sum(self.KNOB_COLS)))
        with dpg.table(header_row=False, no_host_extendX=True,
                       policy=dpg.mvTable_SizingFixedFit):
            self.knob_cols()
            self.slider_row("icxnv", "NVVDD voltage request (mV)",
                            750, 1150, staged.get("icxnv", 950), self.apply_icx_nv, color=BAD,
                            xoc_lo=750, xoc_hi=1600,
                            extra=("Auto", self.apply_icx_stock))
            self.slider_row("icxfb", "FBVDD voltage request (mV)",
                            1250, 1450, staged.get("icxfb", 1300), self.apply_icx_fb, color=BAD)
        dpg.add_text("", tag="icx_requests", color=DIM,
                     wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_text("Select a setting, then Apply that row. Frequency, overcurrent "
                     "protection and loadline changes are independent of the voltage requests.",
                     color=WARN, wrap=self.s(sum(self.KNOB_COLS)))
        with dpg.table(header_row=False, no_host_extendX=True,
                       policy=dpg.mvTable_SizingFixedFit):
            self.knob_cols()
            for key in self.ICX_SETTINGS:
                self._icx_setting_row(key, staged)
        dpg.add_text("", tag="icx_setting_requests", color=DIM,
                     wrap=self.s(sum(self.KNOB_COLS)))
        with dpg.group(horizontal=True):
            dpg.add_button(label="Save current iCX preset", tag="icx_save_preset",
                           callback=lambda: self.open_icx_preset(save=True))
            dpg.add_button(label="Load iCX preset", tag="icx_load_preset",
                           callback=lambda: self.open_icx_preset(save=False))
            dpg.add_button(label="Restore captured iCX settings", tag="icx_restore_captured",
                           callback=lambda: self.stage_captured_icx_preset())
        dpg.add_text("Restore stages the first complete settings captured in this connection; "
                     "these are not factory defaults. Loading or restoring only prepares a preview.",
                     tag="icx_capture_note", color=DIM, wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_text("No iCX preset staged.", tag="icx_preset_preview", color=WARN,
                     wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_button(label="Apply iCX preset", tag="icx_apply_preset", enabled=False,
                       callback=lambda: self.apply_icx_preset())
        self._ctl_widgets.append("icx_apply_preset")
        dpg.add_button(label="Check iCX identity", tag="icx_check",
                       callback=lambda: self.check_icx_identity(),
                       width=self.s(180))
        dpg.add_text("", tag="icx_status", color=BAD,
                     wrap=self.s(sum(self.KNOB_COLS)))
        self.refresh_icx_requests()

    def refresh_icx_requests(self):
        """Keep staged edits and last confirmed requests through unreadable refreshes."""
        rail = self.rail
        if rail is None or not getattr(rail, "icx_mcu", False):
            return
        if getattr(self, "_icx_ui_rail", None) is not rail:
            self._icx_ui_rail = rail
            self._icx_last_requests = {}
            self._icx_last_settings = {}
        previous = getattr(self, "_icx_last_requests", {})
        try:
            tel = rail.telemetry()
        except Exception:
            tel = {}
        if not isinstance(tel, dict):
            tel = {}
        available = tel.get("state_available") is True
        mode = tel.get("nvvdd_mode")
        nv = tel.get("nvvdd_request_mv")
        fb = tel.get("fbvdd_request_mv")
        def finite(value):
            return type(value) in (int, float) and math.isfinite(value)

        valid = {
            "icxnv": available and (mode == "auto" or (mode == "manual" and finite(nv))),
            "icxfb": available and finite(fb),
        }
        readings = {"icxnv": None if mode == "auto" else nv, "icxfb": fb}
        self._knob_sync = True
        try:
            for key, value in readings.items():
                if not valid[key]:
                    continue
                previous[key] = value
                if value is not None and key not in getattr(self, "_icx_armed", set()):
                    for prefix in ("sl_", "in_"):
                        if dpg.does_item_exist(prefix + key):
                            dpg.set_value(prefix + key, int(value))
        finally:
            self._knob_sync = False
        self._icx_last_requests = previous
        labels = []
        for key, name in (("icxnv", "NVVDD"), ("icxfb", "FBVDD")):
            if key in previous:
                value = previous[key]
                text = "Auto" if value is None else f"{value:g} mV"
                label = f"{name} {text}"
                if not valid[key]:
                    label += " (last confirmed; readback unavailable)"
                live = ("Auto req" if value is None else f"{value:g} req")
                if not valid[key]:
                    live += " *"
            else:
                label, live = f"{name} request unavailable", "unavailable"
            labels.append(label)
            if dpg.does_item_exist("live_" + key):
                dpg.set_value("live_" + key, live)
        if dpg.does_item_exist("icx_requests"):
            dpg.set_value("icx_requests", "Controller requests: " + "; ".join(labels) +
                          ". These are not physical voltage measurements.")
            dpg.configure_item("icx_requests", color=DIM if all(valid.values()) else WARN)
        self._refresh_icx_settings(tel)
        self._capture_icx_connection_preset(tel)

    def _icx_preset_connection(self):
        if self.rail is None or not getattr(self.rail, "icx_mcu", False):
            return None
        return (id(self.gpu), id(self.rail), getattr(self, "_gpu_gen", 0))

    def _icx_preset_context(self):
        connection = self._icx_preset_connection()
        if connection != getattr(self, "_icx_preset_for", None):
            self._icx_preset_for = connection
            self._icx_captured_preset = None
            self._icx_captured_time = None
            self._icx_pending_preset = None
            self._icx_preset_revision = getattr(self, "_icx_preset_revision", 0) + 1
        return connection

    def _capture_icx_connection_preset(self, telemetry):
        """Keep the first complete read for this connection, never assumed defaults."""
        from . import icx_presets
        if self._icx_preset_context() is None:
            return
        if getattr(self, "_icx_captured_preset", None) is None:
            try:
                self._icx_captured_preset = icx_presets.make_preset(
                    telemetry, origin="First complete controller settings read in this Druta connection")
                self._icx_captured_time = time.strftime("%H:%M:%S")
            except ValueError:
                pass  # A later complete read may establish the connection baseline.
        self._sync_icx_preset_ui()

    def _sync_icx_preset_ui(self):
        from . import icx_presets
        captured = getattr(self, "_icx_captured_preset", None)
        pending = getattr(self, "_icx_pending_preset", None)
        if dpg.does_item_exist("icx_restore_captured"):
            dpg.configure_item("icx_restore_captured", enabled=captured is not None)
        if dpg.does_item_exist("icx_capture_note"):
            text = (f"First complete connection settings captured at {self._icx_captured_time}"
                    ". Restore stages those captured settings, not factory defaults."
                    if captured is not None else
                    "A complete read is needed to capture this connection's initial settings. "
                    "No factory defaults are assumed.")
            dpg.set_value("icx_capture_note", text)
        if dpg.does_item_exist("icx_preset_preview"):
            text = (f"Preset preview ({pending['label']}): " +
                    icx_presets.describe_settings(pending["document"]) +
                    " Apply iCX preset applies the settings in this preview. Row edits are separate."
                    if pending else "No iCX preset staged. Load or Restore prepares a preview without applying it.")
            dpg.set_value("icx_preset_preview", text)
        if dpg.does_item_exist("icx_apply_preset"):
            enabled = (bool(pending) and self.unlocked()
                       and not getattr(self, "_i2c_busy", False)
                       and not getattr(self, "_profile_pending", None))
            dpg.configure_item("icx_apply_preset", enabled=enabled)

    def stage_icx_preset(self, document, label="Loaded preset"):
        """Validate and preview a separate preset; never write or replace row edits."""
        from . import icx_presets
        if self._icx_preset_context() is None:
            self._icx_status("Select an iCX controller before staging a preset.", False)
            return False
        try:
            settings = icx_presets.validate_preset(document, xoc=True)
            canonical = {"schema": document["schema"], "origin": document["origin"],
                         "settings": dict(settings)}
        except (ValueError, KeyError, TypeError) as exc:
            self._icx_status(f"iCX preset: {exc}", False)
            return False
        self._icx_pending_preset = {"connection": self._icx_preset_for,
                                    "document": canonical, "label": str(label)}
        self._icx_preset_revision = getattr(self, "_icx_preset_revision", 0) + 1
        self._sync_icx_preset_ui()
        self._icx_status("iCX preset staged. Review every setting, then use Apply iCX preset.", True)
        return True

    def stage_captured_icx_preset(self):
        self._icx_preset_context()
        captured = getattr(self, "_icx_captured_preset", None)
        if captured is None:
            self._icx_status("No complete settings were captured for this iCX connection.", False)
            return False
        return self.stage_icx_preset(captured, "Captured connection settings")

    def open_icx_preset(self, *, save):
        """Freeze readback for Save; file selection and Load issue no GPU writes."""
        from . import icx_presets
        if getattr(self, "_icx_preset_dialog", False):
            return
        if (getattr(self, "_i2c_busy", False) or getattr(self, "_i2c_scan_busy", False)
                or getattr(self, "_profile_pending", None) or getattr(self, "_profile_applying", False)
                or getattr(self, "_closing", False)):
            self._icx_status("Wait for I2C and profile work before choosing a preset file.", False)
            return
        connection = self._icx_preset_context()
        rail = self.rail
        if connection is None or rail is None:
            self._icx_status("Select an iCX controller before saving or loading a preset.", False)
            return
        try:
            document = icx_presets.make_preset(rail.telemetry()) if save else None
            folder = paths.profile_dir() / "icx"
            folder.mkdir(parents=True, exist_ok=True)
        except (ValueError, OSError) as exc:
            self._icx_status(f"iCX preset: {exc}", False)
            return
        revision = getattr(self, "_icx_preset_revision", 0)
        self._icx_preset_dialog = True
        self._icx_status("Choose an iCX preset file...", True)

        def worker():
            try:
                path, error = self.pick_file_native(
                    "Save current iCX preset" if save else "Load iCX preset", str(folder),
                    "icx-preset.json" if save else "", (("iCX presets (*.json)", "*.json"),), save=save)
                loaded = icx_presets.read_preset(path) if path and not error and not save else document
                self._icx_preset_result = (connection, revision, save, path, error, loaded)
            except Exception as exc:
                self._icx_preset_result = (connection, revision, save, "", str(exc), None)

        threading.Thread(target=worker, daemon=True, name="Druta-iCX-preset").start()

    def poll_icx_preset(self):
        result = getattr(self, "_icx_preset_result", None)
        if result is None:
            return
        from . import icx_presets
        self._icx_preset_result = None
        self._icx_preset_dialog = False
        connection, revision, save, path, error, document = result
        if connection != self._icx_preset_connection() or getattr(self, "_closing", False):
            self.log("iCX preset dialog belonged to a previous connection; no preset saved or loaded.", False)
            return
        if error:
            self._icx_status(f"iCX preset: {error}", False)
        elif not path:
            self._icx_status("iCX preset file selection cancelled.", True)
        elif save:
            try:
                icx_presets.write_preset(path, document)
                self._icx_status(f"Saved current iCX request readback: {path}", True)
            except (ValueError, OSError) as exc:
                self._icx_status(f"iCX preset could not be saved: {exc}", False)
        elif revision != getattr(self, "_icx_preset_revision", 0):
            self._icx_status("The preset preview changed while the picker was open; load again to replace it.", False)
        else:
            self.stage_icx_preset(document, str(path))

    def apply_icx_preset(self):
        """Explicitly apply the complete preview using fresh operation checks."""
        from . import icx_presets
        if not self.guard():
            return
        connection = self._icx_preset_context()
        pending = getattr(self, "_icx_pending_preset", None)
        if connection is None or pending is None or pending["connection"] != connection:
            self._icx_status("Load or Restore an iCX preset for this connection before Apply.", False)
            self._sync_icx_preset_ui()
            return
        xoc = bool(getattr(self, "_xoc_bounds", False))
        try:
            icx_presets.validate_preset(pending["document"], xoc=xoc)
        except ValueError as exc:
            self._icx_status(f"iCX preset: {exc}", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            self._icx_status("iCX preset: " + why, False)
            return
        if not self.i2c_verified():
            self._icx_status("Check iCX identity before applying a preset.", False)
            return
        clamped, message = self.clamp_usage_for_voltage(request="preset")
        if not clamped:
            self._icx_status(message, False)
            return
        result = icx_presets.apply_preset(self.rail, pending["document"], acknowledged=True, xoc=xoc)
        self._icx_status(self._icx_after_clamp(message, result), result[0])
        self.refresh_icx_requests()

    def _refresh_icx_settings(self, tel):
        """Refresh independent groups without replacing intentional staged choices."""
        previous = getattr(self, "_icx_last_settings", {})
        unavailable = []
        self._knob_sync = True
        try:
            for key, (label, field, group, choices, _setter, _rail) in self.ICX_SETTINGS.items():
                value = tel.get(field)
                choice = next((text for text, encoded in choices
                               if type(value) is type(encoded) and value == encoded), None)
                available = tel.get(group) is True and choice is not None
                if available:
                    previous[key] = choice
                    if key not in getattr(self, "_icx_armed", set()) and dpg.does_item_exist("in_" + key):
                        dpg.set_value("in_" + key, choice)
                else:
                    unavailable.append(label)
                live = previous.get(key, "unavailable")
                if not available and key in previous:
                    live += " *"
                if dpg.does_item_exist("live_" + key):
                    dpg.set_value("live_" + key, live)
        finally:
            self._knob_sync = False
        self._icx_last_settings = previous
        if dpg.does_item_exist("icx_setting_requests"):
            text = ("Controller setting readback confirmed. Staged choices are applied only by their own Apply button."
                    if not unavailable else
                    "Readback unavailable: " + ", ".join(unavailable) +
                    ". Values marked * are the last confirmed settings.")
            dpg.set_value("icx_setting_requests", text)
            dpg.configure_item("icx_setting_requests", color=WARN if unavailable else DIM)

    def apply_icx_setting(self, key):
        """Apply exactly one supported choice through the normal iCX write gates."""
        spec = self.ICX_SETTINGS.get(key)
        if spec is None:
            self._icx_status("Unknown iCX setting; nothing was written.", False)
            return
        if not self.guard():
            return
        rail = self.rail
        if rail is None or not getattr(rail, "icx_mcu", False):
            self._icx_status("The selected controller is not an iCX MCU.", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", ("in_" + key,))
            self._icx_status("iCX: " + why, False)
            return
        if not self.i2c_verified():
            self._icx_status("Check iCX identity before applying a setting.", False)
            return
        if key not in getattr(self, "_icx_armed", set()):
            self._icx_status("Select the intended iCX setting before Apply.", False)
            return
        label, _field, _group, choices, setter, target = spec
        choice = dpg.get_value("in_" + key)
        options = dict(choices)
        if not isinstance(choice, str) or choice not in options:
            self._icx_status(f"{label}: select a supported value; nothing was written.", False)
            return
        value = options[choice]
        clamped, clamp_msg = self.clamp_usage_for_voltage(request="setting")
        if not clamped:
            self._icx_status(clamp_msg, False)
            return
        arguments = (target, value) if target is not None else (value,)
        result = getattr(rail, setter)(*arguments, acknowledged=True)
        self._icx_status(self._icx_after_clamp(clamp_msg, result), result[0])
        self.refresh_icx_requests()

    def check_icx_identity(self):
        """Check controller identity and refresh requests without changing a rail."""
        if (getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_applying", False)):
            self._icx_status("iCX: wait for I2C work to finish", False)
            return
        if self.rail is None or not getattr(self.rail, "icx_mcu", False):
            self._icx_status("iCX: the selected controller is not an iCX MCU", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", ("in_icxnv", "in_icxfb"))
            self._icx_status("iCX: " + why, False)
            self.refresh_icx_requests()
            return
        self._i2c_verified = True
        self._i2c_verified_for = self.i2c_connection()
        self._icx_status(
            "iCX controller identity checked. Apply sends the staged request; "
            "request readback does not measure physical voltage.", True)
        self.refresh_icx_requests()

    def apply_icx_nv(self, value):
        self._apply_icx("icxnv", value, "set_nvvdd_mv", "NVVDD")

    def apply_icx_stock(self):
        """Release the NVVDD manual request; leave FBVDD independent."""
        if not self.guard():
            return
        if self.rail is None or not getattr(self.rail, "icx_mcu", False):
            self._icx_status("iCX NVVDD: the selected controller is not an iCX MCU", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            self._icx_status("iCX NVVDD: " + why, False)
            return
        if not self.i2c_verified():
            self._icx_status("iCX NVVDD: check iCX identity before Auto", False)
            return
        clamped, clamp_msg = self.clamp_usage_for_voltage()
        if not clamped:
            self._icx_status(clamp_msg, False)
            return
        result = self.rail.set_nvvdd_auto(acknowledged=True)
        self._icx_status(self._icx_after_clamp(clamp_msg, result), result[0])
        self.refresh_icx_requests()

    def apply_icx_fb(self, value):
        self._apply_icx("icxfb", value, "set_fbvdd_mv", "FBVDD")

    def _apply_icx(self, key, value, setter_name, rail_name):
        if not self.guard():
            return
        if self.rail is None or not getattr(self.rail, "icx_mcu", False):
            self._icx_status(f"iCX {rail_name}: the selected controller is not an iCX MCU", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", (f"in_{key}",))
            self._icx_status(f"iCX {rail_name}: {why}", False)
            return
        if not self.i2c_verified():
            self._icx_status(f"iCX {rail_name}: check iCX identity before Apply", False)
            return
        if key not in self._icx_armed:
            self._icx_status(
                f"iCX {rail_name}: move the slider first; the number is not "
                "the card's current voltage", False)
            return
        try:
            snapped = self._snap_icx_mv(value)
            # Validate before taking the clock lock: refusal must not drop an
            # existing lock or silently substitute an in-range request.
            from .controllers.icx import fbvdd_payload, nvvdd_payload
            xoc = bool(getattr(self, "_xoc_bounds", False))
            if setter_name == "set_nvvdd_mv":
                nvvdd_payload(value, xoc=xoc)
            else:
                fbvdd_payload(value)
        except (TypeError, ValueError, OverflowError) as exc:
            self._icx_status(f"iCX {rail_name}: {exc}", False)
            return
        self._knob_sync = True
        try:
            for prefix in ("sl_", "in_"):
                if dpg.does_item_exist(prefix + key):
                    dpg.set_value(prefix + key, snapped)
        finally:
            self._knob_sync = False
        kwargs = {"acknowledged": True}
        if setter_name == "set_nvvdd_mv":
            kwargs["xoc"] = xoc
        clamped, clamp_msg = self.clamp_usage_for_voltage()
        if not clamped:
            self._icx_status(clamp_msg, False)
            return
        result = getattr(self.rail, setter_name)(snapped, **kwargs)
        self._icx_status(self._icx_after_clamp(clamp_msg, result), result[0])
        self.refresh_icx_requests()

    def clamp_usage_for_voltage(self, *, request="voltage", controller="iCX",
                                settle=False, cancelled=None):
        """Hold graphics at the driver's lowest lockable clock.

        A negative offset still lets the boost curve run. This pins both
        ends of the NVML lock to that floor, which at idle leaves memory in
        its low state. The iCX write is refused when the lock cannot be
        taken. Release and quitting Druta clear the lock. They do not clear
        an iCX setpoint.
        """
        floor = (getattr(self.gpu, "static", None) or {}).get("gfx_min")
        if not floor:
            return False, (f"{controller} {request} was not sent: the driver reported "
                           "no minimum lockable clock")
        if not self.handover(self.LOCK_NVML):
            return False, (f"{controller} {request} was not sent: the current lock "
                           "could not be released")
        ok, message = self.gpu.lock_gpu_clocks(floor, floor)
        if not ok:
            return False, f"{controller} {request} was not sent: " + message
        self.record_clock_lock()
        if settle:
            self._i2c_manual_clock_for = {"gpu": self.gpu,
                                          "requested": (self._clk_lock.get("lo"),
                                                        self._clk_lock.get("hi"))}
            try:
                self._manual_voltage_point(self.gpu, cancelled=cancelled, settle=True)
            except Exception as exc:                            # noqa: BLE001
                return False, f"{controller} {request} was not sent: {exc}; the clock clamp is kept"
        return True, message

    def _manual_voltage_point(self, gpu, *, cancelled=None, settle=False):
        """Observe the owned floor lock and physical clocks before a manual write."""
        lock = getattr(self, "_clk_lock", None) or {}
        floor = lock.get("hi")
        if (gpu is not self.gpu or lock.get("kind") != self.LOCK_NVML
                or not lock.get("verified") or lock.get("lo") != floor
                or type(floor) is not int or floor <= 0):
            raise RuntimeError("the owned minimum-clock clamp is unavailable")
        deadline, stable, last = time.monotonic() + 3.0, 0, None
        while True:
            if cancelled is not None and cancelled():
                raise RuntimeError("manual voltage operation cancelled")
            requested, error = gpu.read_clk_lock_status()
            if error or requested != (floor, floor):
                raise RuntimeError(error or "the owned clock clamp changed")
            sample = gpu.read()
            point = tuple(sample.get(k) for k in ("pstate", "core", "mem"))
            core = point[1]
            valid = type(core) in (int, float) and math.isfinite(core) and 0 < core <= floor
            if valid and (not settle or core == last):
                stable += 1
                if not settle or stable >= 3:
                    return point
            else:
                stable = 0
            last = core
            if not settle or time.monotonic() >= deadline:
                raise RuntimeError("observed GPU clocks did not settle at the minimum clock")
            time.sleep(0.1)

    def _prepare_manual_voltage(self, *, recovery=False):
        """Capture controller ownership, then acquire an observed low-clock clamp."""
        rail, gpu = self.rail, self.gpu
        owned = getattr(self, "_i2c_manual_voltage", None)
        try:
            control = rail.capture_control()
            if not recovery:
                rail.validate_control(control, xoc=True)
            if owned and (owned["gpu"] is not gpu or owned["rail"] is not rail
                          or owned["connection"] != self.i2c_connection()
                          or control != owned["expected"]):
                raise RuntimeError("the owned controller state changed; no new request issued")
            held, error = gpu.read_vf_lock_status()
            if error:
                raise RuntimeError(error)
            lock = getattr(self, "_clk_lock", None) or {}
            if held is not None and not (
                    lock.get("kind") == self.LOCK_VF and lock.get("verified", True)
                    and held.get("volt_uV") == int(round(lock.get("req_mv", 0) * 1000))):
                raise RuntimeError("another client's V/F hold is active; release it in that client first")
            requested, error = gpu.read_clk_lock_status()
            if error:
                raise RuntimeError(error)
            if requested is not None and not (
                    lock.get("kind") == self.LOCK_NVML and lock.get("verified")
                    and requested == (lock.get("lo"), lock.get("hi"))):
                raise RuntimeError("another client's frequency lock is active; release it in that client first")
        except Exception as exc:                                # noqa: BLE001
            return False, f"manual PMBus request blocked: {exc}"
        ok, message = self.clamp_usage_for_voltage(controller=rail.p.regulator, settle=True)
        if not ok:
            return ok, message
        # Handover may have restored an earlier manual request before moving
        # from a V/F hold. Retain the actual entry at this newly owned clamp.
        try:
            current = rail.capture_control()
            if not recovery:
                rail.validate_control(current, xoc=True)
            if current != control:
                raise RuntimeError("controller state changed while acquiring the clock clamp")
        except Exception as exc:                                # noqa: BLE001
            return False, f"manual PMBus request blocked: {exc}; the clock clamp is kept"
        if owned is None:
            self._i2c_manual_voltage = {"gpu": gpu, "rail": rail,
                                        "connection": self.i2c_connection(),
                                        "entry": dict(control), "expected": dict(control)}
        return True, message

    def _manual_voltage_failure(self, message):
        self.invalidate_i2c_verification()
        self._i2c_restore_failed = True
        self._i2c_restore_error = message
        self._i2c_manual_restore_error = message

    def _restore_manual_voltage(self, reason, *, auto=False):
        """Restore the captured controller before any owned clock is released.

        Controller recovery deliberately needs no GPU temperature or current
        clock sample. Its backend compares the owned controller command and
        all captured context, so another client's replacement is not undone.
        """
        owned = getattr(self, "_i2c_manual_voltage", None)
        if owned is None:
            return True, "no session manual PMBus request to restore"
        try:
            rail = owned["rail"]
            result = (rail.reset(expected=owned["expected"]) if auto else
                      rail.restore_control(owned["entry"], expected=owned["expected"], recovery=True))
            recover = getattr(rail, "recover_control", None)
            if (not result[0] and callable(recover)
                    and getattr(rail, "pending_recovery_states", ())):
                # The backend retains only this transaction's exact captured
                # and attempted states. It refuses any foreign replacement;
                # the UI never adopts an arbitrary fresh controller read.
                recovered = recover(owned["entry"])
                if recovered[0]:
                    owned["expected"] = dict(owned["entry"])
                    result = rail.reset(expected=owned["expected"]) if auto else recovered
                else:
                    result = False, result[1] + "; owned recovery: " + recovered[1]
        except Exception as exc:                                # noqa: BLE001
            result = False, f"{type(exc).__name__}: {exc}"
        if not result[0]:
            message = f"{reason}: PMBus controller restoration failed: {result[1]}; the clock clamp is kept"
            self._manual_voltage_failure(message)
            return False, message
        self._i2c_manual_voltage = None
        previous = getattr(self, "_i2c_manual_restore_error", None)
        if previous and getattr(self, "_i2c_restore_error", None) == previous:
            self._i2c_restore_failed = False
            self._i2c_restore_error = ""
        self._i2c_manual_restore_error = None
        return True, f"{reason}: {result[1]}"

    def _release_manual_voltage_clock(self, *, explicit=False):
        """Release only the unchanged frequency request recorded by this window."""
        owned = getattr(self, "_i2c_manual_clock_for", None)
        if owned is None:
            return None
        gpu = owned["gpu"]
        lock = getattr(self, "_clk_lock", None) or {}
        if gpu is not self.gpu or lock.get("kind") != self.LOCK_NVML or not lock.get("verified"):
            return False, "the manual-voltage clock ownership is unconfirmed; nothing released", False
        try:
            requested, error = gpu.read_clk_lock_status()
        except Exception as exc:                                # noqa: BLE001
            requested, error = None, str(exc)
        if error:
            return False, f"clock clamp release blocked: {error}", False
        if requested is not None and requested != (lock.get("lo"), lock.get("hi")):
            self._i2c_manual_clock_for = None
            return True, "the owned clock request was replaced; the other client's lock is untouched", True
        if (not explicit and requested is not None
                and requested != owned["requested"]):
            return True, "the newer clock request taken by this window is kept", False
        previous = owned.get("restore")
        if previous is not None and not explicit and requested is not None:
            result = gpu.lock_gpu_clocks(previous["lo"], previous["hi"])
            if not result[0]:
                return False, "previous clock request could not be restored: " + result[1], False
            self._clk_lock = dict(previous, verified=False)
            self._i2c_manual_clock_ui_pending = True
            try:
                current, error = gpu.read_clk_lock_status()
            except Exception as exc:                            # noqa: BLE001
                current, error = None, str(exc)
            if error or current != (previous["lo"], previous["hi"]):
                return False, "previous clock request readback failed: " + (error or "request changed"), False
            self._clk_lock = dict(previous)
            self._i2c_manual_clock_for = None
            self._i2c_manual_clock_ui_pending = True
            return True, "previous owned frequency lock restored", False
        result = ((True, "the owned clock clamp is already released") if requested is None
                  else gpu.reset_gpu_clocks())
        if result[0]:
            self._i2c_manual_clock_for = None
        return result[0], result[1], bool(result[0])

    def _finish_manual_voltage(self, reason, *, auto=False, sync=True):
        ok, message = self._restore_manual_voltage(reason, auto=auto)
        if not ok:
            return ok, message
        released = self._release_manual_voltage_clock()
        if released is not None:
            if released[0] and released[2]:
                if sync:
                    self.set_lock_state(None)
                else:
                    self._clk_lock = None  # worker publishes UI refresh after restoration
                    self._i2c_manual_clock_ui_pending = True
            return released[0], message + "; " + released[1]
        return ok, message

    @staticmethod
    def _icx_after_clamp(clamp_msg, result):
        if result[0]:
            return clamp_msg + ". " + result[1]
        return result[1]

    def build_i2c_candidates(self):
        """Only rebuild the regulator controls, preserving other staged edits."""
        dpg.add_text("", tag="i2c_scan_status", color=DIM,
                     wrap=self.s(sum(self.KNOB_COLS)))
        dpg.add_progress_bar(tag="i2c_scan_progress", default_value=0.0,
                             overlay="Scanning I2C buses…", show=False, width=-1)
        dpg.add_loading_indicator(tag="i2c_scan_spinner", show=False)
        choices = ["Unknown -- Full Scan"] + (railctl.controller_names() if railctl else [])
        choice = getattr(self, "_i2c_controller_choice", "Unknown -- Full Scan")
        if choice not in choices:
            choice = self._i2c_controller_choice = "Unknown -- Full Scan"
        with dpg.group(horizontal=True):
            dpg.add_combo(choices, label="IC to scan", default_value=choice,
                          tag="i2c_controller", width=self.s(260), callback=self.select_i2c_controller)
            dpg.add_button(label="Connect / Scan", tag="i2c_rescan", callback=self.rescan_i2c)
            dpg.add_button(label="Full scan", tag="i2c_full_scan", callback=self.full_scan_i2c)
        with dpg.tooltip("i2c_rescan"):
            dpg.add_text("Check the saved controller first, if it matches the selected IC.\n"
                         "If it cannot be verified, scan the selected IC's supported routes.\n"
                         "Unknown scans all supported controllers when reconnect is unavailable.")
        with dpg.tooltip("i2c_full_scan"):
            dpg.add_text("Scan all supported controllers and routes, bypassing the saved route and IC filter.")
        candidates = getattr(self, "_rail_candidates", [])
        labels = [self.i2c_candidate_label(r) for r in candidates]
        selected = self.i2c_candidate_label(self.rail) if self.rail else "Select controller"
        dpg.add_combo(labels, default_value=selected, width=-1,
                      tag="i2c_candidate", callback=self.select_i2c_candidate)
        self.update_i2c_scan_ui()
        for r in candidates:
            tel = getattr(r, "discovery_telemetry", {})
            details = []
            fields = ((("vout_mv", "mV FB"), ("imon_mv", "mV IMON"))
                      if getattr(r, "multi_state_offset", False) else
                      (("vout_mv", "mV"), ("iout_a", "A"), ("vrm_temp_c", "C")))
            for key, unit in fields:
                value = tel.get(key)
                if value is not None:
                    details.append(f"{value:.1f} {unit}")
            if getattr(r, "multi_state_offset", False):
                details.append("locked / read-only" if tel.get("write_locked") is True
                               else "Verify required" if tel.get("write_locked") is False
                               else "lock status unavailable")
            if details:
                dpg.add_text(self.i2c_candidate_label(r) + " - " + ", ".join(details), color=DIM)
        if not getattr(self, "_i2c_discovery_complete", False):
            return
        if self.rail is None:
            current_only = candidates and all(getattr(r, "current_dac", False) for r in candidates)
            icx_only = candidates and all(getattr(r, "icx_mcu", False) for r in candidates)
            if not candidates:
                prompt = "No compatible controller responded to the scan."
            elif icx_only:
                prompt = ("Select the iCX controller, then check its identity. "
                          "Readback confirms requests, not physical voltage.")
            elif current_only:
                prompt = "Select a current DAC, then Read settings."
            else:
                prompt = "Select a controller, then Verify its voltage response."
            dpg.add_text(prompt, color=WARN)
            return
        dpg.add_text(self.rail.p.name, color=DIM)
        self.build_i2c_control_method()
        if getattr(self.rail, "icx_mcu", False):
            # An identified controller keeps its controls through a transient
            # read failure. Refresh marks unavailable fields; Apply rechecks.
            self.build_icx_controls()
            return
        if not self.rail_present():
            self.invalidate_i2c_verification()
            dpg.add_text("Controller no longer responds; rescan I2C.", color=WARN)
            return
        if getattr(self.rail, "current_dac", False):
            self.build_current_dac_controls()
            return
        with dpg.table(header_row=False, no_host_extendX=True,
                       policy=dpg.mvTable_SizingFixedFit):
            self.knob_cols()
            self.build_i2c_rail_row()

    def refresh_i2c_candidates(self):
        if not dpg.does_item_exist("i2c_candidates"):
            return
        same_icx = (self.rail is not None and getattr(self.rail, "icx_mcu", False)
                    and getattr(self, "_icx_ui_rail", None) is self.rail)
        self._icx_staged = ({key: dpg.get_value("sl_" + key)
                             for key in ("icxnv", "icxfb")
                             if dpg.does_item_exist("sl_" + key)} if same_icx else {})
        if same_icx:
            self._icx_staged.update({key: dpg.get_value("in_" + key)
                                     for key in self.ICX_SETTINGS
                                     if dpg.does_item_exist("in_" + key)})
        self._ctl_widgets = [t for t in self._ctl_widgets
                             if "i2crail" not in str(t) and not str(t).startswith("nct_")
                             and "icx" not in str(t)]
        self._slider_ranges.pop("i2crail", None)
        self._knob_cb.pop("i2crail", None)
        for key in ("icxnv", "icxfb"):
            self._slider_ranges.pop(key, None)
            self._knob_cb.pop(key, None)
        if not same_icx:
            getattr(self, "_icx_armed", set()).clear()
        getattr(self, "_carryover_hi", {}).pop("i2crail", None)
        dpg.delete_item("i2c_candidates", children_only=True)
        with dpg.group(parent="i2c_candidates"):
            self.build_i2c_candidates()
        self.sync_lock_ui()
        self.sync_risk_ui()
        self.relayout()

    def build_i2c_control_method(self):
        """Expose control recipes separately from the selected physical route."""
        method = getattr(self.rail, "control_method", None)
        candidate = self.i2c_discovery_candidate(self.rail)
        if method not in self.I2C_VOLTAGE_METHODS or not callable(
                getattr(candidate, "for_control_method", None)):
            return
        dpg.add_combo(list(self.I2C_VOLTAGE_METHODS.values()), label="Control recipe",
                      default_value=self.I2C_VOLTAGE_METHODS[method],
                      tag="i2c_control_method", width=self.s(260),
                      callback=self.select_i2c_control_method)
        description = ("GPU VID offset in mV. Uses the existing offset register; "
                       "Verify checks this method separately." if method == "offset" else
                       "Manual nominal PMBus voltage in mV. Verify/Apply first clamp graphics "
                       "clocks; Auto restores GPU VID.")
        dpg.add_text(description, color=DIM, wrap=self.s(sum(self.KNOB_COLS)))
        with dpg.tooltip("i2c_control_method"):
            dpg.add_text("These are selectable control recipes for the same controller. "
                         "Selecting a recipe does not activate it or change the bus route. "
                         "Each recipe needs its own Verify. Leaving a manual request first "
                         "restores this session's captured entry before releasing its clamp.",
                         wrap=self.s(340))

    def select_i2c_control_method(self, sender=None, app_data=None, user_data=None):
        candidate = self.i2c_discovery_candidate(self.rail)
        factory = getattr(candidate, "for_control_method", None)
        current = getattr(self.rail, "control_method", None)
        method = next((key for key, label in self.I2C_VOLTAGE_METHODS.items()
                       if label == app_data), None)
        if not callable(factory) or method is None or current == method:
            return False

        def revert():
            if dpg.does_item_exist("i2c_control_method") and current in self.I2C_VOLTAGE_METHODS:
                dpg.set_value("i2c_control_method", self.I2C_VOLTAGE_METHODS[current])

        if (getattr(self, "_i2c_busy", False) or getattr(self, "_i2c_scan_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.log("wait for I2C/profile work before changing the control recipe", False)
            revert()
            return False
        try:
            chosen = factory(method)
        except Exception as exc:                                # noqa: BLE001
            self.log(f"control recipe unavailable: {exc}", False)
            revert()
            return False
        ok, message = self._finish_manual_voltage("changing the control recipe")
        if not ok:
            self.log(message, False)
            revert()
            return False
        self.invalidate_i2c_verification()
        self._i2c_recovery_for = None
        self.rail = chosen
        self.refresh_i2c_candidates()
        self.log(self.I2C_VOLTAGE_METHODS[method] + " selected; press Verify for this method "
                 "before applying a request", True)
        return True

    def select_i2c_candidate(self, sender=None, app_data=None, user_data=None):
        if (getattr(self, "_i2c_busy", False) or getattr(self, "_i2c_scan_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.log("wait for I2C/profile work to finish before selecting a controller", False)
            if dpg.does_item_exist("i2c_candidate"):
                dpg.set_value("i2c_candidate", self.i2c_candidate_label(self.rail)
                              if self.rail else "Select controller")
            return False
        chosen = next((r for r in self._rail_candidates
                       if self.i2c_candidate_label(r) == app_data), None)
        if chosen is None or chosen is self.i2c_discovery_candidate(self.rail):
            return False
        ok, message = self._finish_manual_voltage("selecting another controller")
        if not ok:
            self.log(message, False)
            return False
        self.invalidate_i2c_verification()
        self._i2c_recovery_for = None
        self.rail = chosen
        self.remember_i2c_route()
        self.refresh_i2c_candidates()
        self.log(("I2C current DAC selected; use Read settings before applying an adjustment"
                  if getattr(chosen, "current_dac", False)
                  else "iCX identity must be checked before a voltage request"
                  if getattr(chosen, "icx_mcu", False)
                  else "I2C controller selected; press Verify before applying an adjustment"), True)
        return True

    def rescan_i2c(self):
        if (getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.log("wait for I2C/profile work to finish before rescanning", False)
            return False
        if not (dpg.does_item_exist("i2c_mode") and dpg.get_value("i2c_mode")):
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", ("in_i2crail", "in_icxnv", "in_icxfb"))
            self.log("tick 'I2C rail' before scanning this GPU's regulator buses", False)
            return False
        choice = getattr(self, "_i2c_controller_choice", "Unknown -- Full Scan")
        return self.start_i2c_discovery(
            controller=None if choice == "Unknown -- Full Scan" else choice, prefer_saved=True)

    def full_scan_i2c(self):
        return self.start_i2c_discovery(controller=None, prefer_saved=False)

    def on_i2c_mode(self, sender=None, app_data=None, user_data=None):
        """Reveal manual scan controls; checking this never accesses the bus."""
        if (getattr(self, "_i2c_busy", False) or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.sync_verification_ui()
            return
        enabled = bool(app_data) if app_data is not None else bool(dpg.get_value("i2c_mode"))
        if not enabled:
            ok, message = self._finish_manual_voltage("disabling I2C")
            if not ok:
                self.log(message, False)
                dpg.set_value("i2c_mode", True)
                return
        self.sync_risk_ui()
        if enabled:
            if dpg.does_item_exist("i2c_regulator_header"):
                dpg.configure_item("i2c_regulator_header", default_open=True)
            self.update_i2c_scan_ui()
        else:
            self.cancel_i2c_discovery(clear=True)
            self.refresh_i2c_candidates()

    def reset_i2c_rail(self, *, autosave=True):
        """Allow recovery of a tried connection, never probe an untouched one.

        A controller whose reset can only lower the request (positive-only
        offsets zeroed and disabled) may reset without a prior Verify, so a
        session that starts at the envelope edge is not stuck there.
        """
        if getattr(self, "_i2c_busy", False):
            return False, "wait for verification and restoration to finish"
        if (hasattr(self, "_i2c_discovery_complete")
                and not self._i2c_discovery_complete):
            return False, "I2C detection has not completed; no reset write issued"
        if self.rail is None:
            return False, "no I2C controller has been detected; no reset write issued"
        if getattr(self.rail, "icx_mcu", False):
            return False, "Use NVVDD Auto explicitly; FBVDD has a separate request. Nothing was written."
        if getattr(self.rail, "requires_voltage_clamp", False):
            if getattr(self, "_i2c_manual_voltage", None) is None:
                # Explicit Auto can recover a known manual-mode controller
                # without first authorizing a new voltage request.
                if autosave:
                    self.autosave_before("i2c-voltage-auto")
                ok, message = self._prepare_manual_voltage(recovery=True)
                if not ok:
                    return ok, message
            return self._finish_manual_voltage("Auto", auto=True)
        if getattr(self.rail, "current_dac", False):
            ok, why = self.i2c_gate()
            if not ok:
                return False, why
            try:
                self._capture_current_dac_control()
            except Exception as exc:                            # noqa: BLE001
                return False, f"current DAC register capture failed: {exc}"
            result = self.rail.reset()
            self._current_dac_failure(self.rail, result)
            return result
        if getattr(self.rail, "requires_verification", False):
            if not (self.i2c_verified()
                    or (getattr(self.rail, "reset_only_lowers", False)
                        and getattr(self.rail, "multi_state_offset", False))
                    or (getattr(self, "_i2c_recovery_for", None) is not None
                        and self._i2c_recovery_for == self.i2c_connection())):
                return False, f"{self.rail.p.regulator} has not been verified; no reset write issued"
        if getattr(self.rail, "multi_state_offset", False):
            ok, why = self.i2c_gate()
            if not ok:
                return False, why
            try:
                expected = self._capture_multi_state_offset_control()
            except Exception as exc:                            # noqa: BLE001
                return False, f"load-state offset capture failed: {exc}"
            if autosave:
                self.autosave_before("i2c-load-state-offset-reset")
            result = self.rail.reset(expected=expected)
            self._multi_state_offset_failure(result)
            return result
        return self.rail.reset()

    def i2c_gate(self):
        """(ok, why) for touching the regulator at all."""
        if railctl is None:
            return False, "the railctl module is not present in this build"
        if getattr(self, "_i2c_scan_busy", False):
            return False, "I2C detection is still running; wait for it to finish"
        if (hasattr(self, "_i2c_discovery_complete")
                and not self._i2c_discovery_complete):
            return False, "I2C detection has not completed; enable I2C rail and use Connect / Scan"
        if self.rail is None:
            return False, ("no i2c profile identifies a regulator on this "
                           "card - see i2c/PROFILES.md to write one")
        if getattr(self.rail.p, "read_only", False):
            return False, "this regulator profile supports telemetry only"
        if not (dpg.does_item_exist("i2c_mode") and dpg.get_value("i2c_mode")):
            return False, ("tick 'I2C rail' first. That box is what turns the "
                           "tab red, and the red is the only warning this path "
                           "gets - it must not be possible to write here "
                           "without having seen it")
        if not self.rail_present():
            self.invalidate_i2c_verification()
            return False, (f"the {self.rail.p.regulator} that identified at "
                           f"0x{self.rail.addr7:02X} is no longer answering - "
                           f"something moved on the bus, or a link came off")
        if getattr(self.rail, "multi_state_offset", False):
            try:
                tel = self.rail.telemetry()
                self.sync_i2c_offset_state(tel)
            except Exception:
                tel = {}
                self.sync_i2c_offset_state(tel)
            if tel.get("write_locked") is not False:
                self.invalidate_i2c_verification()
                return False, ("controller is locked; Druta does not issue an unlock"
                               if tel.get("write_locked") is True else
                               "controller lock status is unavailable; no write issued")
        return True, ""

    def _capture_multi_state_offset_control(self):
        """A common slider must retain every entry field for exact recovery."""
        control = self.rail.capture_control()
        # This is the entry state, not a new request: retain a hardware-valid
        # offset even after XOC is unticked so Reset/lowering remains possible.
        self.rail.validate_control(control, xoc=True)
        self._i2c_offset_control_before = control
        return control

    def _clear_offset_restore_failure(self, rail):
        """Exact readback has re-established the state; the session flag stays."""
        failed_rail, _ = getattr(self, "_i2c_offset_restore_failure", (None, ""))
        if failed_rail is rail:
            self._i2c_offset_restore_failure = (None, "")

    def _multi_state_offset_failure(self, result):
        if result[0]:
            self._clear_offset_restore_failure(self.rail)
            return
        if getattr(self.rail, "_verification_restore_ok", True):
            return
        self.invalidate_i2c_verification()
        self._i2c_restore_failed = True
        detail = getattr(self.rail, "_verification_restore_error", "") or result[1]
        self._i2c_restore_error = detail
        self._i2c_offset_restore_failure = (self.rail, detail)
        if dpg.does_item_exist("i2c_write_status"):
            dpg.set_value("i2c_write_status", "Offset restore failed: " + detail)
            dpg.configure_item("i2c_write_status", color=BAD)

    def sync_verification_ui(self):
        """Keep captured modes and snapshot controls fixed while Verify owns them."""
        busy = bool(getattr(self, "_i2c_busy", False)
                    or getattr(self, "_profile_pending", None))
        if busy:
            for tag, value in getattr(self, "_i2c_modes", {}).items():
                if dpg.does_item_exist(tag):
                    dpg.set_value(tag, value)
        for tag in ("unlock", "xoc_mode", "i2c_mode", "vlim_mode",
                    "mi_save_profile", "go_save_profile", "go_open_save_profile",
                    "prof_name", "tw_apply", "tw_restore", "tim_read"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, enabled=not busy)
        # Reading DAC registers is harmless while locked, but it still must
        # not interleave with a verification/restore transaction that owns
        # this I2C controller.
        if dpg.does_item_exist("nct_read_settings"):
            dpg.configure_item("nct_read_settings", enabled=not busy)
        if dpg.does_item_exist("i2c_control_method"):
            dpg.configure_item("i2c_control_method", enabled=not busy
                               and not getattr(self, "_i2c_scan_busy", False)
                               and not getattr(self, "_profile_applying", False))

    def shutdown_is_clean(self):
        worker = getattr(self, "_i2c_thread", None)
        return not (getattr(self, "_i2c_busy", False)
                    or (worker is not None and worker.is_alive())
                    or getattr(self, "_i2c_restore_failed", False)
                    or getattr(self, "_profile_pending", None)
                    or getattr(self, "_profile_applying", False)
                    or getattr(self, "_i2c_manual_voltage", None)
                    or getattr(self, "_i2c_manual_clock_for", None)
                    or getattr(self, "_clk_lock", None)
                    or getattr(self.gpu, "legacy_p0_owned", lambda: False)()
                    or self.vf_recovery_pending())

    def stop_i2c_verification(self):
        """Cancel, then wait for restoration while UI and logging still exist."""
        self._closing = True
        self.cancel_i2c_discovery()
        worker = getattr(self, "_i2c_thread", None)
        if worker is not None and worker.is_alive():
            self._i2c_cancel.set()
            self.invalidate_i2c_verification()
            try:
                self.log("closing: waiting for I2C verification to restore the controller", None)
            finally:
                # No timeout/daemon escape: returning with a provisional VRM
                # write would abandon the only owner of its original state.
                worker.join()
                # Cancellation may have raced the last result assignment.
                self.invalidate_i2c_verification()
        if getattr(self, "_i2c_restore_failed", False):
            _tell("I2C verification restoration failed: "
                  + getattr(self, "_i2c_restore_error", "entry setting unconfirmed")
                  + "\n\nThe controller may still hold a temporary setting. "
                  "Check its state before applying another profile. "
                  "This session will not authorize automatic startup loading.")
        pending = getattr(self, "_profile_pending", None)
        if pending:
            self._profile_pending = None
            self.invalidate_i2c_verification()
            self.profile_failure("window closed; pending profile was not applied", pending[2])

    def verify_i2c_rail(self):
        """Prove the write path reaches the rail before trusting the knob.

        Hold confirmed P0 for direct-controller voltage measurements. Modern
        offset controllers use a CUDA warmup to select a V/F point; Kepler's
        absolute-voltage controller uses the legacy P0 request. Restore the
        controller before releasing the temporary hold.
        """
        if self._i2c_busy:
            self.log("rail verification already running", False)
            return
        if getattr(self, "_tim_busy", False):
            self.log("wait for the timing capture or GPU load before verifying the rail", False)
            return
        if self.rail is not None and getattr(self.rail, "icx_mcu", False):
            self.check_icx_identity()
            return
        if not self.guard():
            return
        ok, why = self.i2c_gate()
        if not ok:
            self.log("verify: " + why, False)
            return
        if getattr(self.rail, "current_dac", False):
            # Its three registers describe current-source/sink requests, not
            # VOUT.  A physical-voltage staircase would be a false test and
            # could assign a made-up rail meaning to an output.
            if self.refresh_current_dac_settings():
                self._i2c_verified = True
                self._i2c_verified_for = self.i2c_connection()
                self.log("NCT3933U register readback complete; physical voltage requires meter", True)
            else:
                self.invalidate_i2c_verification()
            return
        avail, msg = ((True, "") if (getattr(self.rail, "absolute_voltage", False)
                                     or self._voltage_only_verification(self.rail))
                      else gpuload.available())
        if not avail:
            self.log("verify: " + msg, False)
            return
        manual = bool(getattr(self.rail, "requires_voltage_clamp", False))
        if manual:
            current = getattr(self, "_clk_lock", None) or {}
            if current and current.get("kind") != self.LOCK_NVML:
                self.log("verify: release this window's V/F or P0 hold before manual PMBus verification", False)
                return
            ok, message = self._finish_manual_voltage("preparing Verify")
            if ok:
                previous = getattr(self, "_clk_lock", None)
                previous = dict(previous) if previous else None
                ok, message = self._prepare_manual_voltage()
                if previous and getattr(self, "_i2c_manual_clock_for", None):
                    self._i2c_manual_clock_for["restore"] = previous
            if not ok:
                self.log("verify: " + message, False)
                restored, cleanup = self._finish_manual_voltage("Verify preparation failed")
                self.log(cleanup, restored)
                return
        self._i2c_busy = True
        self._i2c_ui_pending = True
        self.invalidate_i2c_verification()
        try:
            self._i2c_cancel = threading.Event()
            self._i2c_modes = {tag: bool(dpg.get_value(tag))
                               for tag in ("unlock", "xoc_mode", "i2c_mode", "vlim_mode")
                               if dpg.does_item_exist(tag)}
            # A checkbox's value can change before its queued callback runs.
            # Capture the applied backend modes so a later callback cannot
            # make the UI claim an envelope that the verifier did not use.
            if "xoc_mode" in self._i2c_modes:
                self._i2c_modes["xoc_mode"] = bool(self.rail.xoc)
            if "vlim_mode" in self._i2c_modes:
                self._i2c_modes["vlim_mode"] = bool(
                    getattr(self.gpu, "volt_limits_write_enabled", False))
            # Capture ownership before dispatch, not after the new thread
            # happens to run. Shutdown retains this thread until finally ends.
            worker = threading.Thread(target=self._i2c_verify_worker, daemon=False,
                                      name="i2c-verify",
                                      args=(self.gpu, self.rail, self.i2c_connection(),
                                            self._i2c_cancel))
            self._i2c_thread = worker
            self.sync_lock_ui()
            self.log("preparing rail verification - the card will be "
                     "busy for a few seconds and the entry setting is restored after", None)
            worker.start()
        except Exception as exc:
            self._i2c_busy = False
            self._i2c_thread = None
            if manual:
                restored, message = self._finish_manual_voltage("Verify could not start")
                self.log(message, restored)
            self.sync_lock_ui()
            self.log(f"verify could not start: {exc}", False)

    @staticmethod
    def _voltage_only_verification(rail):
        """The uP9512R verifier reads its own FB ADC at a held P0 point; no CUDA load."""
        from .controllers.up9512r import UP9512R
        return isinstance(rail, UP9512R)

    def _i2c_verify_worker(self, gpu=None, rail=None, connection=None, cancel=None):
        # Bound to the Rail captured at start, so a card swap mid-run cannot
        # redirect the restore write at a different board's bus.
        gpu = self.gpu if gpu is None else gpu
        rail = self.rail if rail is None else rail
        connection = self.i2c_connection() if connection is None else connection
        cancel = cancel if cancel is not None else threading.Event()
        res = {}
        self.invalidate_i2c_verification()
        rail._verification_write_attempted = False
        rail._verification_restore_ok = True
        rail._verification_restore_error = ""
        manual = bool(getattr(rail, "requires_voltage_clamp", False))
        try:
            voltage_only = self._voltage_only_verification(rail)
            voltage = None
            if not voltage_only and not getattr(rail, "absolute_voltage", False):
                out = gpuload.induce(gpu, max_seconds=180.0,
                                    on_settled=gpu.read_vcore_mv, cancelled=cancel.is_set)
                if out.get("error"):
                    raise RuntimeError(out["error"])
                voltage = out.get("result")
                if voltage is None:
                    raise RuntimeError("loaded operating voltage is unavailable; nothing written")
            if manual:
                self.log("verify: using the observed minimum-clock clamp; nominal PMBus requests "
                         "and controller reports do not establish physical calibration", None)
                res["v"] = rail.verify(
                    acknowledged=True, log=lambda m: self.log("  " + m, None),
                    cancelled=cancel.is_set, operating_point=lambda:
                    self._manual_voltage_point(gpu, cancelled=cancel.is_set))
            else:
                self.log("verify: acquiring a temporary hold and waiting for confirmed P0", None)
                res["v"] = gpuload.verify_in_p0(
                    gpu, lambda point: rail.verify(
                        acknowledged=True, log=lambda m: self.log("  " + m, None),
                        cancelled=cancel.is_set, operating_point=point),
                    cancelled=cancel.is_set, voltage_mv=voltage,
                    require_stable_clocks=not voltage_only)
        except Exception as e:                                  # noqa: BLE001
            res["err"] = f"{type(e).__name__}: {e}"
        try:
            if manual:
                if not getattr(rail, "_verification_restore_ok", False):
                    detail = getattr(rail, "_verification_restore_error", "entry setting unconfirmed")
                    self._manual_voltage_failure(detail)
                else:
                    restored, message = self._finish_manual_voltage("Verify cleanup", sync=False)
                    if not restored:
                        res["err"] = (res.get("err", "") + "; " + message).lstrip("; ")
            if getattr(rail, "_verification_write_attempted", False):
                if connection == self.i2c_connection():
                    self._i2c_recovery_for = connection
                if not getattr(rail, "_verification_restore_ok", False):
                    # Sticky even after busy clears: ENDSESSION and main must
                    # not mark a session with an uncertain controller clean.
                    self._i2c_restore_failed = True
                    detail = getattr(rail, "_verification_restore_error", "")
                    self._i2c_restore_error = detail or "entry setting unconfirmed"
                    if getattr(rail, "multi_state_offset", False):
                        self._i2c_offset_restore_failure = (rail, self._i2c_restore_error)
                    res["err"] = (res.get("err", "") + "; RESTORE FAILED: "
                                  + (detail or "entry setting unconfirmed"))
            v = res.get("v")
            if v is None:
                ok, msg = False, "verification did not complete"
            else:
                ok, msg, _ladder = v
            if connection != self.i2c_connection():
                msg += "; controller connection changed; Verify again"
            if cancel.is_set():
                msg += "; verification cancelled"
            ok = (bool(ok) and not res.get("err") and not cancel.is_set()
                  and connection == self.i2c_connection())
            self._i2c_verified = ok
            self._i2c_verified_for = connection if ok else None
            if ok and getattr(rail, "multi_state_offset", False):
                self._clear_offset_restore_failure(rail)
            if res.get("err"):
                msg += f"; {res['err']}"
            self.log("verify: " + msg, ok)
        finally:
            # Even a logging/UI exception cannot strand the busy state. No DPG
            # mutation to re-enable controls runs on this background thread.
            self._i2c_busy = False
            self._i2c_ui_pending = True

    def apply_i2c_rail(self, v):
        # Ordered so the cheap refusals happen before any bus traffic, and so
        # the dry run is ALWAYS executed rather than assumed - a refusal has to
        # be observed. That rule is not decoration here: the last unintended
        # write on this path happened because a ceiling was reasoned about
        # instead of being asked for.
        if not self.guard():
            return
        if getattr(self.rail, "icx_mcu", False):
            self.log("iCX voltage uses the NVVDD and FBVDD rows", False)
            return
        if getattr(self.rail, "current_dac", False):
            self.log("current DAC uses OUT1/OUT2/OUT3 native current controls, not a voltage offset", False)
            return
        ok, why = self.i2c_gate()
        if not ok:
            if self.gate_is_off("i2c_mode"):
                self.flash_gate("i2c_mode", ("in_i2crail",))
            self.log("rail: " + why, False)
            return
        if not self.i2c_verified():
            self.log("rail: press Verify first. Until the staircase has been "
                     "watched moving this card's rail, a write here is a write "
                     "into a path nobody has confirmed reaches anything - and "
                     "this is the one knob whose mistakes are not undone by a "
                     "reboot.", False)
            return
        try:
            v = self.knob_input_value("i2crail", v)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"I2C voltage input: {exc}", False)
            return
        okp, plan = self.rail.plan(v)
        self.log("dry run: " + plan, okp)
        if not okp:
            return
        multi = getattr(self.rail, "multi_state_offset", False)
        if multi:
            try:
                expected = self._capture_multi_state_offset_control()
            except Exception as exc:                            # noqa: BLE001
                self.log(f"load-state offset capture failed: {exc}; nothing written", False)
                return
        self.autosave_before("i2c-rail-offset")
        manual = bool(getattr(self.rail, "requires_voltage_clamp", False))
        if manual:
            ok, message = self._prepare_manual_voltage()
            self.log(message, ok)
            if not ok:
                return
            expected = self._i2c_manual_voltage["expected"]
        setter = (self.rail.set_voltage_mv if getattr(self.rail, "absolute_voltage", False)
                  else self.rail.set_offset_mv)
        try:
            if manual:
                self._manual_voltage_point(self.gpu)
            result = setter(v, acknowledged=True,
                            **({"expected": expected} if multi or manual else {}))
            if manual and result[0]:
                written = getattr(self.rail, "last_written_control", None)
                if not isinstance(written, dict):
                    raise RuntimeError("the confirmed manual request is unavailable; clock clamp kept")
                self._i2c_manual_voltage["expected"] = dict(written)
        except Exception as exc:                                # noqa: BLE001
            if not manual:
                raise
            result = False, f"manual voltage request failed: {exc}"
            if manual:
                self._manual_voltage_failure(result[1])
        if manual and not result[0] and not getattr(self.rail, "_verification_restore_ok", True):
            self._manual_voltage_failure(result[1])
        self.report(result)
        if multi:
            self._multi_state_offset_failure(result)
        self.sync_profile_rail_sliders()

    def apply_msvdd(self, value):
        if not self.guard():
            return
        domain = getattr(self, "_msvdd_domain", None)
        if domain is None:
            self.log("no readable MSVDD request field selected", False)
            return
        try:
            value = self.knob_input_value("msvdd", value)
        except (TypeError, ValueError, OverflowError) as exc:
            self.log(f"MSVDD request input: {exc}", False)
            return
        self.autosave_before("msvdd-request-offset")
        self.report(self.gpu.set_rail_offset_mv(value, domain, rail=1))
        self.sync_profile_rail_sliders()

    def zero_msvdd(self, sender=None, app_data=None, user_data=None):
        if self.guard() and getattr(self, "_msvdd_domain", None) is not None:
            self.autosave_before("msvdd-request-zero")
            self.report(self.gpu.reset_msvdd_offset_mv(self._msvdd_domain))
            self.sync_profile_rail_sliders()

    def apply_rail(self, v):
        # An undo point, like the core offset and unlike the other single
        # knobs: this is the only slider on the tab that raises VOLTAGE
        # directly, and the value it replaces is not recorded anywhere else -
        # the boost % beside it reads a different mechanism entirely.
        if self.guard():
            try:
                v = self.knob_input_value("rail", v)
            except (TypeError, ValueError, OverflowError) as exc:
                self.log(f"NVVDD offset input: {exc}", False)
                return
            for pre in ("sl_", "in_"):
                if dpg.does_item_exist(pre + "rail"):
                    dpg.set_value(pre + "rail", v)
            ok, msg = self.write_tuning_action(
                "rail_offset", v, lambda: self.gpu.set_rail_offset_mv(v, 0))
            # A held V/F point PINS the voltage, so the write lands in the
            # control block and the rail does not move at all. Reporting a bare
            # success for that reads as "applied" and is how a working knob got
            # mistaken for a dead one: +100 mV under a hold moved nothing, and
            # the same knob measured exactly 1:1 the moment the FREQUENCY was
            # pinned instead. Name the mask rather than leaving it to the note.
            if ok:
                try:
                    held = self.gpu.read_vf_lock()
                except Exception:                            # noqa: BLE001
                    held = None
                if held and held.get("volt_mv"):
                    msg = (f"{msg} - but a V/F hold at {held['volt_mv']:.2f} mV "
                           f"is pinning this rail, so vcore will NOT move. "
                           f"Release the hold, or pin the FREQUENCY instead, to "
                           f"make this measurable.")
            self.report((ok, msg))

    def apply_domain_offset(self, dom, key, v):
        if not self.guard():
            return
        # FLOOR, both signs, because that is what the driver measurably does to
        # this field: a +100 request runs as +90 and a -50 request runs as -60.
        # Snapping here means the number on the slider is the number the card
        # will run, instead of a request that silently becomes something else.
        # Capture this domain alone; its setter preserves the V/F curve.
        step = (self.gpu.clkdom_step_mhz()
                if self.gpu.clkdom_is_blackwell()
                else self.step_mhz()) or self.step_mhz()
        mhz = int(math.floor(int(v) / step)) * step
        if mhz != int(v):
            dpg.set_value(f"sl_{key}", mhz)
        self.report(self.write_tuning_action("domain", mhz,
                                            lambda: self.gpu.set_clk_domain_offset(dom, mhz), index=dom))

    def apply_pl(self, v):
        if self.guard():
            try:
                value = self.knob_input_value("pl", v)
            except (TypeError, ValueError, OverflowError) as exc:
                self.log(f"power limit input: {exc}", False)
                return
            requested = int(round(value * 1000))
            # Capture a verified fallback before dispatch. A typed/dragged
            # value is a proposal, not evidence that the driver accepted it.
            self.sync_power_slider_from_card()
            self._power_request_feedback = None
            dispatched = False

            def write():
                nonlocal dispatched
                dispatched = True
                return self.gpu.set_power_limit_mw(requested)

            try:
                # Route the write through the tuning-action recorder so a board
                # request saves an Undo point like the other ordinary controls.
                ok, message = self.write_tuning_action("power", "board", write)
            except Exception as exc:                                   # noqa: BLE001
                ok, message = False, f"power request failed: {exc}"
            # A failed Undo snapshot stops the request before it reaches the
            # driver. Verifying a readback then would only describe the card we
            # never wrote to, so the checks below apply to a real dispatch only.
            if dispatched:
                got = self.sync_power_slider_from_card()
                if got is None:
                    previous = getattr(self, "_verified_power_request", None)
                    warning = "Current configured power request is unverified: readback unavailable."
                    if previous is not None and previous[0] is self.gpu:
                        self.show_power_request_mw(previous[1])
                        warning += (f" Slider shows last verified {previous[1] / 1000:g} W, "
                                    "not a confirmed current setting.")
                    else:
                        warning += " Slider value is an unverified proposal."
                    self._power_request_feedback = (self.gpu, "unverified", warning)
                    ok, message = False, f"{message}; {warning}"
                elif got != requested:
                    warning = (f"Requested {requested / 1000:g} W did not match configured "
                               f"readback {got / 1000:g} W; slider returned to readback.")
                    self._power_request_feedback = (self.gpu, "mismatch", warning)
                    ok, message = False, f"{message}; {warning}"
                # Advisory: a failed read only leaves the note out. A backend
                # without the reader is said so, not taken for "no difference".
                enforced = None
                reader = getattr(self.gpu, "read_enforced_power_limit_mw", None)
                if not callable(reader):
                    message += "; enforced power limit not checked: this backend does not report it"
                else:
                    try:
                        enforced = reader()
                    except Exception:                                  # noqa: BLE001
                        enforced = None
                if (type(got) is int and type(enforced) is int and 0 < enforced < (1 << 32)
                        and got != enforced):
                    message += (f"; configured request {got / 1000:g} W, NVML-reported "
                                f"enforced limit {enforced / 1000:g} W. "
                                "These differ; actual power draw is not verified.")
                native = self.native_power_limit_for_ui()
                if (type(got) is int and native is not None and native < got):
                    message += (f"; native effective limit {native / 1000:g} W is below "
                                f"configured request {got / 1000:g} W; downstream limits may apply.")
                self.refresh_power_request_status(got, enforced, native)
            self.report((ok, message))
            # the driver recalculates the limits it derives from this one
            self.refresh_current_limits(sync=True)
            self.refresh_power_policies(force=True)
            panel = getattr(self, "_registry_panel", None)
            if panel is not None:
                panel.refresh_arbitration()

    def sync_power_slider_from_card(self):
        """Show the board limit the card is configured with, whatever a write's
        verdict: the NVML write can take while re-applying the values set by
        hand after it fails, and the slider must not keep the old value then.
        Returns the configured mW, or None when it cannot be read."""
        try:
            got = self.gpu.read_power_limit_mw()
        except Exception:                                               # noqa: BLE001
            got = None
        if type(got) is not int or not 0 < got < (1 << 32):
            return None
        self._verified_power_request = (self.gpu, got)
        self.show_power_request_mw(got)
        return got

    def show_power_request_mw(self, got):
        """Display an observed request; its verification status is separate."""
        self.power_request_carryover(got)
        if "pl" in getattr(self, "_slider_ranges", {}):
            self.sync_slider_ranges(self._xoc_bounds)
        for tag in ("sl_pl", "in_pl"):
            if dpg.does_item_exist(tag):
                dpg.set_value(tag, got / 1000)
        self.refresh_power_slider_style()

    def native_power_limit_for_ui(self):
        """An unavailable native diagnostic must not disable the ordinary knob."""
        reader = getattr(self.gpu, "read_native_power_limit_mw", None)
        if callable(reader):
            try:
                value, _error = reader()
                if type(value) is int and 0 <= value < 0xFFFFFFFF:
                    return value
            except Exception:                                          # noqa: BLE001
                pass
        return None

    def refresh_power_request_status(self, requested, enforced=None, native=None, *, paint=True):
        """Keep configured readback, NVML and native effective status distinct."""
        valid = type(requested) is int and 0 < requested < (1 << 32)
        feedback = getattr(self, "_power_request_feedback", None)
        if feedback is not None and feedback[0] is not self.gpu:
            self._power_request_feedback = feedback = None
        if valid:
            self._verified_power_request = (self.gpu, requested)
            if feedback is not None and feedback[1] == "unverified":
                self.show_power_request_mw(requested)
                self._power_request_feedback = feedback = None
        if not paint or not dpg.does_item_exist("power_request_status"):
            return
        text = (f"Configured request: {requested / 1000:g} W."
                if valid else "Configured power request unverified: readback unavailable.")
        valid_enforced = type(enforced) is int and 0 < enforced < (1 << 32)
        different = valid_enforced and valid and enforced != requested
        if valid_enforced:
            text += f" NVML-reported enforced limit: {enforced / 1000:g} W."
            if different:
                text += (" Below configured request; downstream limits may apply."
                         if enforced < requested else " Differs from configured request.")
        else:
            text += " NVML enforced limit unavailable."
        valid_native = type(native) is int and 0 <= native < 0xFFFFFFFF
        native_below = valid_native and valid and native < requested
        if valid_native:
            text += f" Native effective limit: {native / 1000:g} W."
            if native_below:
                text += " Native limit is below configured request; downstream limits may apply."
        else:
            text += " Native effective limit unavailable; NVML readback does not verify it."
        if feedback is not None:
            text += " " + feedback[2]
        dpg.set_value("power_request_status", text)
        dpg.configure_item("power_request_status",
                           color=WARN if not valid or different or native_below or feedback else DIM)

    def apply_volt(self, v):
        if self.guard():
            ok, msg = self.write_tuning_action("boost", int(v), lambda: self.gpu.set_voltage_boost(int(v)))
            self.report((ok, msg))
            if ok:
                # The boost contribution is part of the ceiling a hold's
                # headroom was planned against; plan again for the new one.
                self.sync_hold_headroom(replan=True)

    def apply_fan(self, v):
        if self.guard():
            self.report(self.write_tuning_action("fan", int(v), lambda: self.gpu.set_fan(int(v))))

    def fan_auto(self):
        if self.guard():
            self.report(self.write_tuning_action("fan", None, self.gpu.reset_fan))

    # ---- the opening ritual, in one click --------------------------------- #
    def oc_max(self, sender=None, app_data=None, user_data=None):
        """Fan 100%, power limit to its ceiling, voltage boost 100%,
        de-flatten and apply the curve, then hold the cap point the way Ctrl+H
        does. The session-opening ritual, in the order that keeps it safe.

        THE HOLD IS WHAT MAKES THE REST STICK. A de-flattened curve is a SHAPE;
        without a hold the arbiter still chooses where to sit on it, and it
        picks the lowest voltage of any peak-frequency flat run - the very
        behaviour de-flatten exists to work around.

        THE ORDER IS THE POINT. Headroom first, clocks last: fan before power
        so the cooling is already up when the budget rises, power before
        voltage so the extra voltage has a budget to spend, and the curve last
        because it is the only step that asks for more clock. Reversed, each
        step spends headroom the next one is still about to provide.

        ONE undo point covers the four WRITES - vf_apply is called with
        autosave=False so it does not take a second. It does NOT cover the
        hold: a lock is driver state and profiles.capture deliberately does
        not record one, so 'Undo last write' leaves the card pinned. Ctrl+H,
        Release, or 'Reset all to stock' drop it. Verified on hardware - the
        lock reads back as still in force after an undo. That matters: 'Undo last
        write' loads the NEWEST autosave, so a second point taken after the
        three knobs had already moved would undo only the curve and leave fan,
        power and voltage maxed, which is precisely what this promises not to
        do.

        VALIDATION HAPPENS BEFORE ANY WRITE. The button refuses outright if
        V/F edits are already staged (it will not write a plan it did not
        make - a hard de-flatten left staged for a look is the dangerous case)
        . That refusal leaves the card untouched.

        A de-flatten that LOWERS the nominal peak is DISCLOSED and written
        anyway. Refusing it was the first cut and it was wrong: on the Titan
        RTX at the default cap the top moves 1995 -> 1965 MHz, so the button
        would have refused every press on the card it was written for. Lowering
        the nominal top is what de-flatten does - the cap point becomes the
        unique peak so the arbiter parks there instead of at the bottom of a
        flat run - and the manual path has always allowed it behind a banner.

        Steps are independent: a card that refuses one still gets the rest,
        and every outcome is logged. A refusal here is ordinary - not every
        card exposes a voltage boost, and fan control needs admin."""
        if not self.vf_applicable():
            return
        if not self.guard():
            return
        st = self.gpu.static

        # ---- VALIDATE FIRST, WRITE SECOND --------------------------------- #
        # Every refusal below happens before a single register moves, so a
        # refused press costs nothing. Written the other way round - knobs
        # first, curve checks after - a refusal would leave the card sitting
        # at max fan, max power and max volts with the curve untouched, which
        # is a state the user never asked for and did not get told about.
        if not self.vf_points:
            self.vf_read()
        curve = bool(self.vf_points)
        if not curve:
            self.log("max: V/F curve unavailable on this card; nothing was changed", False)
            return

        if curve:
            # REFUSE ON A DIRTY WORKING COPY. vf_deflatten stages ON TOP of
            # whatever is already staged and vf_apply writes everything that
            # differs from hardware, so without this the button silently
            # commits edits nobody pressed Apply for. The case that makes it a
            # bug rather than a surprise is a HARD de-flatten staged for a
            # look and left there: its acknowledgement is checked when it is
            # STAGED and never at the write, and the app's own banner says
            # that plan crashes a card without the external voltage mod.
            dirty = sum(1 for i in self.vf_work
                        if self.vf_work[i] != self.vf_orig.get(i))
            if dirty:
                self.log(f"max: {dirty} staged V/F edit(s) pending - Apply or "
                         f"Revert them first. This button will not write a "
                         f"plan it did not make. Nothing was changed.", False)
                return
            # vf_RAMP, not vf_deflatten. The two are named the opposite way
            # round from the buttons: the control labelled "De-flatten" is
            # go_ramp -> vf_ramp, which rebuilds every point from the floor up
            # to the cap; vf_deflatten is the DEMOTED narrow one, sitting in
            # the Clocks menu as "Limited de-flatten". Picking by method name
            # got the wrong planner - "Max it" reported "idx 103 is already
            # the unique top - nothing to do" and left all 14 flat runs below
            # the cap exactly where they were. The curve was not de-flattened,
            # which is precisely what the button promised to do.
            self.vf_ramp()
            # The ramp works BETWEEN the floor and the voltage cap in the two
            # boxes, so "max" is bounded by them. Name the numbers rather than
            # let the button quietly mean something different session to
            # session.
            cap = dpg.get_value("vcap")
            plan = self.apply_plan()
            # A peak-lowering plan is DISCLOSED, not refused. Refusing was the
            # first cut and it was wrong: measured on the Titan RTX, de-flatten
            # at the default 1093.75 mV cap moves the top from 1995 to 1965 MHz,
            # so the button would have refused every press on that card and
            # been useless for the ritual it exists to replace. Lowering the
            # nominal top is what de-flatten DOES - it makes the cap point the
            # unique peak so the arbiter parks THERE instead of at the bottom
            # of a flat run - and the manual De-flatten + Apply path has always
            # allowed it behind a red banner. Being stricter than the manual
            # path for the same write helps nobody.
            if plan and plan.get("lowers_peak"):
                self.log(f"max: heads up - de-flatten below {cap:.1f} mV LOWERS "
                         f"the curve's nominal top. That is what it does: the "
                         f"cap point becomes the unique peak so the arbiter "
                         f"parks there rather than at the bottom of a flat "
                         f"run. Undo last write reverses it.", False)

        # ---- from here on, everything writes ------------------------------ #
        # ONE undo point, and it has to be here: taken before the first write
        # and after every refusal, so the ring never collects a snapshot for a
        # press that changed nothing.
        self.autosave_before("one-click max")
        # No header line: the log renders NEWEST FIRST, so a heading would sit
        # underneath the block it introduces. Each line names itself instead,
        # which reads correctly in either direction.

        def step(label, fn, slider=None, value=None):
            try:
                ok, msg = fn()
            except Exception as e:                              # noqa: BLE001
                ok, msg = False, f"{label}: {e}"
            self.log(f"max: {label} - {msg}", ok)
            # keep the slider honest about what the card actually took, so the
            # knob never shows a value the write did not achieve
            if ok and slider and dpg.does_item_exist(slider):
                dpg.set_value(slider, value)
                self.sync_knob_boxes()
            return ok

        step("fan 100%", lambda: self.gpu.set_fan(100), "sl_fan", 100)
        pl_max = st.get("pl_max_mw")
        if pl_max:
            step(f"power limit {pl_max / 1000:g} W",
                 lambda: self.gpu.set_power_limit_mw(pl_max),
                 "sl_pl", pl_max / 1000)
            if self.sync_power_slider_from_card():  # took, even if a re-apply after it failed
                self.sync_knob_boxes()
            self.refresh_current_limits(sync=True)
            self.refresh_power_policies(force=True)
        else:
            self.log("max: power limit - this card reports no maximum", False)
        step("voltage boost 100%",
             lambda: self.gpu.set_voltage_boost(100), "sl_volt", 100)

        if curve:
            self.log(f"max: de-flatten up to {cap:.1f} mV", None)
            # autosave=False: the point above already covers all four. A second
            # one here would be the NEWEST, and 'Undo last write' reads the
            # newest - so one press would put the curve back while leaving fan,
            # power and voltage maxed.
            self.vf_apply(autosave=False)
            self.hold_cap_point(cap)
        else:
            self.log("max: curve not readable on this card - the other three "
                     "still applied", False)

    def legacy_p0_supported(self):
        """Expose the legacy P0 action when the backend can attempt a verified hold."""
        return bool(getattr(self.gpu, "legacy_p0_supported", lambda: False)())

    def legacy_p0_measurement(self):
        """Card-specific evidence shared by the button tooltip and hold banner."""
        profile = getattr(self.gpu, "legacy_p0_profile", lambda: None)()
        if not profile:
            return "Maximum core boost is not guaranteed by a performance-state hold"
        return (f"{profile['name']} / {profile['driver']}: measured core "
                f"{profile['held_core_mhz']} MHz under load "
                f"(normal boost {profile['boost_core_mhz']} MHz)")

    def sync_legacy_p0_lock(self, verified=None):
        """Keep even a failed request visible when its cleanup did not release."""
        if self.gpu.legacy_p0_owned():
            prior = self._clk_lock or {}
            if verified is None:
                verified = prior.get("verified", False)
            self.set_lock_state({"kind": self.LOCK_P0, "verified": bool(verified)})
        elif (self._clk_lock or {}).get("kind") == self.LOCK_P0:
            self.set_lock_state(None)

    def release_p0(self, sender=None, app_data=None, user_data=None):
        if not self.guard():
            return
        self.report(self.gpu.release_legacy_p0())
        self.sync_legacy_p0_lock()

    def lock_p0_and_max_fan(self, sender=None, app_data=None, user_data=None):
        """Request and verify legacy P0, then set fan duty to 100%."""
        if not self.legacy_p0_supported() or not self.guard():
            return
        if not self.gpu.fan_capabilities()["manual"]:
            self.log("P0 + fan: manual fan control is unavailable; nothing changed", False)
            return
        already_owned = self.gpu.legacy_p0_owned()
        # Capture the original fan before either write. Profiles intentionally
        # exclude lock ownership; Release is still needed after Undo.
        if not self.autosave_before("lock P0 and max fan", scope="fan"):
            self.log("P0 + fan: could not capture a complete undo point; nothing changed", False)
            return
        if not self.handover(self.LOCK_P0):
            return
        ok, msg = self.gpu.hold_legacy_p0()
        self.report((ok, msg))
        self.sync_legacy_p0_lock(verified=ok)
        if not ok or not self.gpu.legacy_p0_owned():
            self.log("P0 + fan: hold failed; fan duty was left unchanged", False)
            return
        try:
            fan_ok, msg = self.gpu.set_fan(100)
        except Exception as exc:
            fan_ok, msg = False, str(exc)
        self.log("P0 + fan: fan 100% - " + msg, fan_ok)
        if fan_ok:
            if dpg.does_item_exist("sl_fan"):
                dpg.set_value("sl_fan", 100)
                self.sync_knob_boxes()
        elif not already_owned:
            released, msg = self.gpu.release_legacy_p0()
            self.log("P0 + fan: releasing the newly acquired hold - " + msg, released)
            self.sync_legacy_p0_lock()

    def hold_cap_point(self, cap):
        """Final step: pin the card on the cap point, the way Ctrl+H does.

        Without this the ritual sets a shape and then leaves the arbiter to
        choose where on it to sit - and the arbiter runs the LOWEST voltage of
        any peak-frequency flat run, which is the behaviour the de-flatten
        exists to work around rather than something to trust afterwards. The
        point lock is what makes the card actually hold the top: measured, it
        keeps true P0 on an idle card where the NVML clock lock leaves memory
        at 810.

        Selects the highest point AT OR BELOW the cap - the same below_cap()
        rule the planner and the readouts use, so the point held is the point
        the plan was built around. Goes through hold_point() rather than
        calling the driver directly, so the on-screen hold record, the handover
        from any existing lock and the read-back all stay in one place."""
        pts = self.work_pts() or []
        under = [p for p in pts if below_cap(p["volt_mv"], cap)]
        if not under:
            self.log(f"max: no V/F point at or below {cap:.1f} mV to hold",
                     False)
            return
        top = max(under, key=lambda p: p["volt_mv"])
        self.vf_select(top["idx"])
        self.hold_point()

    # ---- the two lock mechanisms ------------------------------------------ #
    # The card can be pinned two completely different ways, and neither driver
    # call reads or clears the other:
    #   LOCK_NVML  nvmlDeviceSetGpuLockedClocks - pins a FREQUENCY range. At
    #              idle it leaves memory in the low state (mem 810 here).
    #   LOCK_VF    the NvAPI per-domain V/F point lock - pins a VOLTAGE, and
    #              holds true P0 (mem 7000) with the card near idle.
    # _clk_lock carries which one is in force, because "release the lock" has
    # to become the right call and a wrong one succeeds silently.
    LOCK_NVML = "nvml"
    LOCK_VF = "vf"
    LOCK_P0 = "p0"
    LOCK_NAME = {LOCK_NVML: "NVML locked clocks (Clocks menu)",
                 LOCK_VF: "V/F point lock (Ctrl+H)",
                 LOCK_P0: "legacy P0 hold"}

    def vf_recovery_pending(self):
        return bool(getattr(getattr(self, "gpu", None),
                            "vf_lock_recovery_pending", lambda: False)())

    def release_current(self):
        """Drive the release that matches the record, and return its (ok, msg).
        With no record it falls back to the NVML reset: that is the mechanism
        the Clocks-menu Release button names, and it is the one a lock left by
        an earlier run of THIS app would be in. It deliberately does not clear
        an unrecorded V/F lock - that one is almost certainly another tuner's
        (this card was found holding Afterburner's), and taking someone else's
        lock away because a button was nearby is not this app's business."""
        if getattr(self, "_i2c_busy", False):
            return False, "wait for I2C verification and restoration before releasing the clock"
        ok, message = self._restore_manual_voltage("releasing the clock")
        if not ok:
            return ok, message
        released = self._release_manual_voltage_clock(explicit=True)
        if released is not None:
            return released[:2]
        if self.vf_recovery_pending():
            pending = getattr(self.gpu, "_vf_lock_recovery", {}) or {}
            previous = (self._clk_lock if pending.get("verification") else
                        (self._clk_lock or {}).get("previous_lock"))
            ok, message = self.gpu.recover_vf_lock()
            if not ok:
                return ok, message
            # Recovery may reinstate an earlier lock this window owned. An
            # explicit Release/exit must release that too. An unowned prior
            # target is left restored, with no new claim of ownership.
            # sync=False: it is being released straight away, and a headroom
            # raise planned for it now would be applied only to be unpinned.
            self.set_lock_state(previous, sync=False)
            if previous:
                ok, released = self.release_current()
                return ok, message + "; " + released
            return True, message
        if self._clk_lock and self._clk_lock.get("kind") == self.LOCK_VF:
            domain, requested = (self._clk_lock.get("domain"),
                                 self._clk_lock.get("req_mv"))
            if domain is None or requested is None:
                return False, "owned V/F lock target is unknown; refusing an unscoped release"
            return self.gpu.clear_vf_lock(domain=domain,
                                          expected_uv=int(round(requested * 1000)))
        if ((self._clk_lock or {}).get("kind") == self.LOCK_P0
                or getattr(self.gpu, "legacy_p0_owned", lambda: False)()):
            result = self.gpu.release_legacy_p0()
            self.sync_legacy_p0_lock()
            return result
        return self.gpu.reset_gpu_clocks()

    def handover(self, kind):
        """Release a lock of the OTHER mechanism before taking this one.

        There is exactly one lock record, so a second mechanism taken on top of
        the first would overwrite the record and leave the first one held in
        the driver with nothing on screen naming it - invisible until a reboot.
        Returns False when the old lock could NOT be released, in which case
        the new one must not be taken either: the record has to keep describing
        what the card is really doing."""
        if kind != self.LOCK_NVML:
            ok, message = self._restore_manual_voltage("changing clock mechanism")
            if not ok:
                self.log(message, False)
                return False
        if self.vf_recovery_pending():
            self.log("V/F lock recovery is pending; use Release before taking another lock", False)
            return False
        cur = self._clk_lock
        if not cur or cur.get("kind") == kind:
            return True
        # the raise comes off while the old V/F lock still holds the point
        if not self.restore_headroom_before_unpin("taking the new lock"):
            return False
        ok, m = self.release_current()
        self.log(f"releasing the {self.LOCK_NAME[cur['kind']]} first - {m}", ok)
        if not ok:
            self.log("the new lock was NOT taken: the old one is still held and "
                     "two locks cannot both be tracked", False)
            self.reconfirm_hold_after_failed_release()   # its raise came off above
            return False
        self.set_lock_state(None)
        return True

    def apply_lock(self):
        if not self.guard():
            return
        mn, mx = int(dpg.get_value("lock_min")), int(dpg.get_value("lock_max"))
        if not self.handover(self.LOCK_NVML):
            return
        ok, m = self.gpu.lock_gpu_clocks(mn, mx)
        if ok:
            self.record_clock_lock()
        self.report((ok, m))

    def record_clock_lock(self):
        """Own the accepted lock and show the exact range sent to the driver."""
        state = {"kind": self.LOCK_NVML, "verified": False}
        # Metadata failure after an accepted SET is not a release. Keep the
        # cleanup record before attempting another getter or updating widgets.
        self._clk_lock = state
        try:
            requested = self.gpu.last_clock_lock_request()
        except Exception:
            requested = None
        if (isinstance(requested, (tuple, list)) and len(requested) == 2
                and all(type(value) is int and value > 0 for value in requested)
                and requested[0] <= requested[1]):
            state.update(lo=requested[0], hi=requested[1], verified=True)
            for tag, value in zip(("lock_min", "lock_max"), requested):
                if dpg.does_item_exist(tag):
                    dpg.set_value(tag, value)
        self.set_lock_state(state)

    def release_lock(self):
        """The ONE release path - Ctrl+H routes here too. Sharing the code is
        what makes it impossible for the hold banner to survive a Release (or
        to be dropped while the driver still holds the card, if the release
        fails). It now also picks WHICH driver call to make, from the record."""
        if not self.guard():
            return
        # Headroom first, while the lock still holds the point: released first,
        # the card would run unpinned under the raised ceiling until the restore.
        if not self.restore_headroom_before_unpin("Release"):
            return
        ok, m = self.release_current()
        self.report((ok, m))
        if ok:
            self.set_lock_state(None)
        else:
            # the lock may still be in force, and its raise came off
            self.reconfirm_hold_after_failed_release()

    def reconfirm_hold_after_failed_release(self):
        """After a release that did not succeed: the card may still be held -
        or unlocked already, when the release was sent but its verification
        read failed. A raise is planned again only for a V/F lock read back as
        this window's own; a card read back unlocked drops the record, and an
        unreadable lock is marked unconfirmed, which gets no raise."""
        lock = self._clk_lock or {}
        if lock.get("kind") != self.LOCK_VF or lock.get("req_mv") is None:
            self.sync_hold_headroom(replan=True)
            return
        if lock.get("recovery") or self.vf_recovery_pending():
            # the record is what names the pending recovery on screen and routes
            # Release to it: kept, unconfirmed, with no raise
            self.set_lock_state(dict(lock, verified=False))
            return
        try:
            st, err = self.gpu.read_vf_lock_status(domain=lock.get("domain"))
        except Exception as exc:                                  # noqa: BLE001
            st, err = None, str(exc)
        if err:
            self.log("the V/F lock could not be read back after the failed release; it "
                     "is shown as unconfirmed and gets no headroom until Release "
                     "succeeds", False)
            self.set_lock_state(dict(lock, verified=False))
            return
        if st is None:
            self.log("the V/F lock reads back as released after all", True)
            self.set_lock_state(None)
            return
        if st.get("volt_uV") != int(round(float(lock["req_mv"]) * 1000)):
            self.log("the V/F lock this window took is no longer in force - another "
                     "request is (another tool may have replaced it)", False)
            self.set_lock_state(None)
            return
        self.sync_hold_headroom(replan=True)

    def _close_live_gating_requests(self, gpu=None):
        """Release this window's live gating requests; never replay a saved setting."""
        complete = True
        for name in ("_gr_gating_live_controllers", "_individual_power_gating_controllers", "_engine_clock_gating_controllers",
                     "_block_clock_gating_controllers", "_second_level_clock_gating_controllers"):
            controllers = getattr(self, name, {})
            for key, controller in list(controllers.items()):
                if gpu is not None and controller.gpu is not gpu:
                    continue
                try:
                    controller.close()
                except Exception as exc:                          # noqa: BLE001
                    complete = False
                    self.log(f"Live gating request cleanup failed: {exc}", False)
                else:
                    controllers.pop(key, None)
        return complete

    def release_on_exit(self):
        """Drop whichever lock THIS app is still holding, as the window closes.
        A lock is the one write here that outlives the process: it sits in the
        driver until something resets it or the machine reboots. The NVML one is
        not even readable back on this card (nvmlDeviceGetGpuLockedClocks is
        absent), so leaving it is invisible to the next run and to every other
        tool. Every other knob this app writes is undone by 'Reset all to stock'
        from a later session; this one could not be, so it is undone here.

        Both mechanisms are covered - release_current() picks the call that
        matches the record. A V/F point lock is if anything the more important
        of the two to drop: it is the one that holds the card in true P0, so
        leaving it behind costs idle power for as long as the machine is up.

        Deliberately NOT behind guard(): the unlock gate stops the app making
        writes the user did not ask for, and this only takes back a write the app
        itself made while the gate was open. Untick the gate mid-hold, then quit,
        and the gated version would pin the card with nothing left in the app
        able to see it. A Ctrl+H hold and a Clocks-menu Lock are released alike -
        both are this app's own doing.

        Printed as well as logged: no frame renders after the loop exits, so the
        log widget is written for consistency and never appears on screen."""
        self._close_live_gating_requests()
        # Headroom first, while any V/F lock still holds the point. If it cannot
        # be taken off, the V/F lock is KEPT: an idle card held in P0 costs
        # power, but an unpinned card under a raised ceiling can run above the
        # user's voltage limit. The crash marker stays, so the next start says so.
        ok, message = self._restore_manual_voltage("exit")
        if not ok:
            print(message)
            self.log(message, False)
            return
        vf_held = (self._clk_lock or {}).get("kind") == self.LOCK_VF
        if self.headroom_raise_pending():
            # guarded: nothing here may stop the lock release below from running
            try:
                ok, msg = self.restore_headroom(refresh=False)
            except Exception as exc:                              # noqa: BLE001
                ok, msg = False, f"restore raised {exc!r}"
            note = ("exit: voltage-limit headroom restored" if ok else
                    f"exit: voltage-limit headroom could NOT be restored ({msg}); "
                    + ("the V/F hold is kept so the voltage cannot rise, and "
                       if vf_held else "") + "the next Druta start will report it")
            print(note)
            self.log(note, ok)
            if not ok and vf_held:
                return
        if (self._clk_lock or self.vf_recovery_pending()
                or getattr(self.gpu, "legacy_p0_owned", lambda: False)()):
            what = (self.LOCK_NAME[self._clk_lock["kind"]] if self._clk_lock
                    else "pending P0/lock recovery")
            ok, m = self.release_current()
            note = f"exit: releasing the {what} this app took - {m}"
            print(note)
            self.log(note, ok)
            if ok:
                self.set_lock_state(None)

    def lock_max(self):
        """Pin to the top of the driver's lockable table. Warns when that is
        BELOW what the card is currently boosting to - the lockable list and
        the V/F curve are unrelated mechanisms, so 'max' here can be a
        step down."""
        if not self.guard():
            return
        gmax = self.gpu.static.get("gfx_max")
        if not gmax:
            self.log("no lockable clock range reported by the driver", ok=False)
            return
        with self._lock:          # the poll thread owns _snap
            live = (self._snap or {}).get("core")
        if live and live > gmax:
            self.log(f"note: card is at {live} MHz, above the {gmax} MHz "
                     f"lock ceiling - locking will step it DOWN", ok=False)
        dpg.set_value("lock_min", gmax)
        dpg.set_value("lock_max", gmax)
        if not self.handover(self.LOCK_NVML):
            return
        ok, m = self.gpu.lock_gpu_clocks(gmax, gmax)
        if ok:
            self.record_clock_lock()
        self.report((ok, m))

    def set_lock_state(self, state, sync=True):
        """Record what is holding the card now, and redraw both indicators.
        Every path that moves either driver-side lock - Lock, Lock max,
        Release, Ctrl+H, Reset all, exit - ends here, which is what stops a
        stale HOLD banner from claiming a point the card was already released
        from.

        The indicator names the MECHANISM, not just the numbers. Two different
        locks that both read 'locked' would leave the user guessing which
        Release applies, and the wrong one succeeds without doing anything."""
        self._clk_lock = state
        # The limits follow the hold even when no hold banner exists (exit,
        # headless paths); draw_hold_banner then shows both the lock and the
        # headroom outcome. The hold line is drawn at the voltage the card is
        # really ON (see hold_point). sync=False only for a record that is
        # about to be released (release_current's recovery branch).
        if sync:
            self.sync_hold_headroom()
        self.draw_hold_banner()

    # ---- V/F hold headroom ------------------------------------------------- #
    # GPU.apply_hold_headroom raises the voltage ceiling to hold + margin while a
    # V/F hold is in force, and only for a hold at or below the ceiling. The held
    # V/F point's voltage does not change; the rail may rise by at most the
    # margin (one TU102 ran its rail above the point once the ceiling stopped
    # clipping it; see the note at GPU.HOLD_HEADROOM_FIELDS). Everything below
    # keeps it bounded across the app: the raise is taken off BEFORE the lock is
    # released or moved (never the other way round), re-planned when its inputs
    # change, the live rail is checked against the RAISED ceiling and the lock
    # against its request, and the raise is tracked on disk across a crash.

    def headroom_backend(self):
        """The GPU if its CLASS implements hold headroom, else None: a test double
        or a backend without the feature must stay a no-op."""
        gpu = getattr(self, "gpu", None)
        return gpu if callable(getattr(type(gpu), "apply_hold_headroom", None)) else None

    def headroom_raise_pending(self):
        """A headroom raise this window wrote is still in the driver."""
        gpu = self.headroom_backend()
        return bool(gpu) and isinstance(gpu.hold_headroom_record(), dict)

    def restore_headroom(self, refresh=True):
        """Take the active raise off, with one bounded retry: a rail write aborts
        when another thread's driver call passes through the escape hook, and the
        poll thread makes such calls continuously. Returns (ok, message).
        `refresh=False` skips the on-screen limit readout (exit: no frame renders
        after the loop, and a widget error must not get in the way)."""
        gpu = self.headroom_backend()
        if not gpu or not isinstance(gpu.hold_headroom_record(), dict):
            return True, "no headroom to restore"
        # Never raises: it runs from DearPyGui callbacks, where an exception
        # ends the main loop. A failure keeps the record, so every caller's
        # "not restored" path (lock kept, retry, banner) still applies.
        try:
            ok, msg = gpu.restore_hold_headroom()
            if not ok:
                ok, msg = gpu.restore_hold_headroom()
        except Exception as exc:                                  # noqa: BLE001
            ok, msg = False, f"the restore raised: {exc}"
        if refresh and dpg.does_item_exist("vlim_txt0"):
            # The readout only. A restore that half-landed must not be taken
            # for a user's write and re-planned by the reconcile in there: the
            # caller may be about to release the lock. A failed restore keeps
            # its record, and whoever asked retries it.
            reconciling = getattr(self, "_headroom_reconciling", False)
            self._headroom_reconciling = True
            try:
                self.refresh_volt_limits()
            finally:
                self._headroom_reconciling = reconciling
        self.mirror_headroom_marker()
        return ok, msg

    def restore_headroom_before_unpin(self, action):
        """Restore the raise while the lock still holds the V/F point. Lowering
        the ceiling back to the user's values under that hold can only clip the
        rail's margin again - the voltage goes down, never up; releasing first
        would let the unlocked card climb the curve into the raise. Returns
        False (and says why) when the raise could not be taken off, in which
        case the caller must NOT unpin."""
        if not self.headroom_raise_pending():
            return True
        ok, msg = self.restore_headroom()
        self.log(f"headroom: {msg}", ok)
        if not ok:
            self.log(f"{action} NOT done: the voltage-limit raise could not be taken off, "
                     f"and releasing the lock under it would let the voltage rise. The "
                     f"hold stays in force; try again, or use 'Restore raised limits now' "
                     f"in the Clocks menu.", False)
        return ok

    def sync_hold_headroom(self, replan=False):
        """Keep the voltage-limit headroom matched to the V/F hold on record.

        Called from set_lock_state (which every lock change passes through) and
        after anything that can change the plan's inputs. The plan is made
        against the lock's REQUEST (req_mv), the highest point the lock can put
        the card on, so a later curve edit cannot move the hold above the plan.

          confirmed V/F hold, setting on  -> apply (or re-plan) the raise
          unconfirmed V/F state           -> keep the raise only if it belongs to
                                             that same request, else take it off
          anything else                   -> take any raise off

        `replan` plans an unchanged hold again. Never raises: a failure is
        logged and must not break lock bookkeeping. Not re-entrant: the limit
        refresh it triggers can call back here."""
        gpu = self.headroom_backend()
        if not gpu or getattr(self, "_headroom_syncing", False):
            return
        arch = gpu.hold_headroom_architecture()
        if arch is False:
            return
        self._headroom_syncing = True
        try:
            self._sync_hold_headroom(gpu, arch, replan)
        except Exception as exc:                                  # noqa: BLE001
            self._headroom_note = ("failed", f"headroom: not applied - {exc}")
            self.log(f"headroom: not applied - {exc}", False)
        finally:
            self._headroom_syncing = False
        self.draw_hold_banner()

    def _sync_hold_headroom(self, gpu, arch, replan):
        on = getattr(self, "headroom_on", False)
        margin = getattr(self, "headroom_mv", vfheadroom.DEFAULT_MARGIN_MV)
        record = gpu.hold_headroom_record()
        record = record if isinstance(record, dict) else None
        state = self._clk_lock or {}
        is_vf = state.get("kind") == self.LOCK_VF
        request = state.get("req_mv")
        confirmed = is_vf and state.get("verified", True) and request is not None
        if is_vf and not confirmed:
            # The lock may still be in force: keep a raise planned for THIS
            # request, but never let an older raise sit under a different one.
            if record and (request is None or abs(record["hold_mv"] - float(request)) > 1e-6):
                ok, msg = self.restore_headroom()
                self.log(f"headroom: {msg}", ok)
            return
        if not (confirmed and on):
            self._headroom_note = None
            self._headroom_blocked = False
            self.clear_once("headroom_blocked")
            if not is_vf:
                self._headroom_tripped = None                   # the hold ended
            if record:
                ok, msg = self.restore_headroom()
                self.log(f"headroom: {msg}", ok)
                if not ok:
                    self._headroom_note = ("raised", msg)       # the watch retries
            return
        hold = float(request)
        if arch is None:
            # architecture not read this time: unknown, not unsupported
            if record:
                self.drop_raise_for("the GPU architecture could not be read")
            if not self.headroom_still_raised():
                self._headroom_note = ("unread", "the GPU architecture could not be read this time")
            self.note_unread_for_retry()
            self.log_once("headroom_arch", "headroom: the GPU architecture could not be read this "
                          "time; headroom not applied (the next hold tries again)")
            return
        self.clear_once("headroom_arch")
        blocked = self.headroom_blocker()
        # the watch re-plans this hold once the blocker clears on its own (a
        # marker judged, another window's hold ended)
        self._headroom_blocked = bool(blocked)
        if blocked:
            if record:
                self.drop_raise_for(blocked)
            if not self.headroom_still_raised():
                self._headroom_note = ("withheld", blocked)
            if self._once.get("headroom_blocked") != blocked:
                self._once["headroom_blocked"] = blocked
                self.log(f"headroom: WARNING - {blocked}", None)
            return
        self.clear_once("headroom_blocked")
        key = self.headroom_hold_key(state)
        tripped = getattr(self, "_headroom_tripped", None)
        if tripped is not None and tripped != key:
            self._headroom_tripped = tripped = None             # a different hold now
        if tripped is not None:
            # the live check took this hold's raise off: it is not put back by a
            # re-plan (boost, profile, margin, Max it) until the hold changes
            if record:
                self.drop_raise_for("the live rail went above the raised ceiling")
            if not self.headroom_still_raised():
                self._headroom_note = ("withheld", "the live rail went above the raised ceiling "
                                                   "during this hold; headroom stays off until "
                                                   "the hold changes")
            return
        same_hold = bool(record) and abs(record["hold_mv"] - hold) < 1e-6
        if same_hold and not replan and abs(record["margin_mv"] - margin) < 1e-6 \
                and not self.headroom_boost_moved(gpu, record):
            return
        check = getattr(gpu, "hold_headroom_rail_unavailable", None)
        missing = check(0) if callable(check) and (same_hold or not record) else None
        if missing and same_hold:
            # A re-plan that cannot read the rails keeps the verified raise it
            # would otherwise strip first: it belongs to this very hold.
            _kind, why = missing
            self._headroom_note = ("unread", why)
            self.note_unread_for_retry()
            self.log(f"headroom: the raise was not re-planned - the voltage limits could not "
                     f"be read this time ({why}); the raise made for this hold stays", None)
            return
        if missing:
            kind, why = missing
            if kind == "unanswered":
                # nothing on this adapter has answered yet: not a failed write,
                # and not worth a warning on every hold. Said once; the next
                # hold still asks, so a later answer gets its headroom.
                self._headroom_note = None
                self._headroom_unanswered = why
                if self._once.get("headroom_rails") != why:
                    self._once["headroom_rails"] = why
                    self.log(f"headroom: not available on this card - {why}. Druta asks "
                             f"again at each hold.", None)
            else:
                self._headroom_note = ("unread", why)
                self.note_unread_for_retry()
                self.log(f"headroom: not applied - the voltage limits could not be read "
                         f"this time ({why}); Druta tries again", False)
            return
        self._headroom_unanswered = None
        self.clear_once("headroom_rails")
        ok, msg = gpu.apply_hold_headroom(hold, margin, before_write=self.write_ahead_marker)
        if ok is False and not isinstance(gpu.hold_headroom_record(), dict):
            # nothing landed; a write that was not seen is safe to repeat once
            ok, msg = gpu.apply_hold_headroom(hold, margin, before_write=self.write_ahead_marker)
        if getattr(gpu, "_hold_headroom_live_trip", False):
            gpu._hold_headroom_live_trip = False
            self._headroom_tripped = key
        unread = bool(getattr(gpu, "_hold_headroom_unread", False))
        if ok is not True and isinstance(gpu.hold_headroom_record(), dict):
            # a write whose rollback failed: the limits are still raised, and
            # the watch retries every second
            self._headroom_note = ("raised", msg)
            self.log_once("headroom_raised", f"headroom: {msg}")
        elif ok is None and unread:
            # something could not be read this time: retried, not a decision
            self._headroom_note = ("unread", msg)
            self.note_unread_for_retry()
            self.log(f"headroom: not applied - {msg}; Druta tries again", False)
        elif ok is None:
            self._headroom_note = ("withheld", msg)
            self.log(f"headroom: WARNING - {msg}", None)
        elif ok is False:
            self._headroom_note = ("failed", msg)
            self.log(f"headroom: {msg}", False)
        else:
            self._headroom_note = None
            self.clear_once("headroom_raised")
            # same clock as the poll thread's _snap_t: the watch judges only
            # snapshots taken after this raise
            self._headroom_applied_t = time.monotonic()
            self._headroom_retry_at = 0
            self.log(f"headroom: {msg}", True)
            if self.headroom_uuid() is None and self._once.get("headroom_uuid") is None:
                self._once["headroom_uuid"] = True
                self.log("headroom: this GPU reports no UUID, so the raise cannot be tracked "
                         "across a crash; it is still restored normally", None)
        if dpg.does_item_exist("vlim_txt0"):
            self.refresh_volt_limits()
        self.mirror_headroom_marker()

    def headroom_hold_key(self, state=None):
        """Which hold a latch belongs to: its domain and request."""
        state = self._clk_lock if state is None else state
        state = state or {}
        return (state.get("domain"), state.get("req_mv"))

    def headroom_still_raised(self):
        gpu = self.headroom_backend()
        return bool(gpu) and isinstance(gpu.hold_headroom_record(), dict)

    def drop_raise_for(self, why):
        """Take the raise off because the plan no longer wants it. A failure is
        NOT silent: the limits are still raised, the banner says so and the
        watch retries at its back-off cadence."""
        ok, msg = self.restore_headroom()
        if ok:
            self.clear_once("headroom_drop")
            return True
        self._headroom_note = ("raised", f"{why}, but the raise could not be taken off: {msg}")
        self.log_once("headroom_drop", f"headroom: {why}; the raise could not be taken off "
                                       f"({msg}) - retrying every second")
        return False

    # A transient read failure at hold time is retried this many times at the
    # lock-check cadence (once a second), then left for the next hold.
    HEADROOM_UNREAD_RETRIES = 3

    def note_unread_for_retry(self):
        if not getattr(self, "_headroom_retrying", False):
            self._headroom_unread_left = self.HEADROOM_UNREAD_RETRIES

    def headroom_boost_moved(self, gpu, record):
        """The reliability term includes the reported boost contribution: if it
        moved since the plan (a slider, a profile, Undo, Max it), plan again."""
        try:
            row = (gpu.read_volt_rail_limits() or {}).get(record["rail"]) or {}
            if row.get("_absolute_ok") is False:
                return False        # the boost was not read this time: unknown, not moved
            now = float(row.get("_boost_mv", record.get("boost_mv", 0.0)) or 0.0)
        except Exception:                                        # noqa: BLE001
            return False
        return abs(now - float(record.get("boost_mv", now))) > 1e-6

    def headroom_blocker(self):
        """A reason to WITHHOLD a new raise on this card, or None.

        - an earlier session's raise is still on the card and unanswered: a new
          raise would be planned on top of it and lose the only record of the
          original limits;
        - another running Druta window has a raise marker for this card: two
          windows' raises must never sit on one card with only one tracked."""
        if getattr(self, "_stale_headroom", None):
            return ("an earlier Druta session left this card's voltage limits raised; answer "
                    "that dialog first. Headroom was NOT applied to this hold")
        uuid = self.headroom_uuid()
        if uuid:
            state, marker = vfheadroom.marker_state(uuid)
            if state == "unreadable":
                return ("the headroom marker file for this card cannot be read; headroom was "
                        "NOT applied so the file's evidence is not overwritten")
            if state == "ok":
                owner = vfheadroom.owner_state(marker.get("owner"))
                if owner == "alive":
                    return ("another Druta window has raised this card's voltage limits for "
                            "its own hold; headroom was NOT applied in this window")
                if owner == "dead" and uuid in self._stale_judged():
                    return None                 # judged; only its delete is pending
                if owner == "dead":
                    # an earlier session's (or a window that has since closed)
                    # marker not yet judged: a raise now would be planned on top
                    # of it and lose the only record of the original limits. The
                    # watch judges it now, and opens the dialog if it is live.
                    self._stale_recheck = True
                    return ("a headroom marker left for this card by an earlier Druta "
                            "session or a closed window has not been judged yet; headroom "
                            "was NOT applied to this hold")
        return None

    def draw_hold_banner(self):
        """The hold indicator, from the lock record and the headroom outcome.
        Drawn by set_lock_state and again whenever a headroom sync changes what
        it should say (a boost or setting change moves a hold into or out of the
        withheld state without any lock change)."""
        state = self._clk_lock
        held = state if state and state["kind"] == self.LOCK_VF else None
        uncertain = bool(held and not held.get("verified", True))
        if dpg.does_item_exist("vf_holdline"):
            dpg.set_value("vf_holdline", [[held["got_mv"]] if held and not uncertain else []])
        if not dpg.does_item_exist("hold_info"):
            return
        if uncertain:
            txt = (("V/F HOLD RECOVERY REQUIRED" if held.get("recovery") else
                    "V/F HOLD readback unavailable")
                   + f"  •  requested {held['req_mv']:.2f} mV; current state is unconfirmed"
                   + "  •  Release retries cleanup")
        elif held:
            exact = held["got_idx"] == held["idx"]
            txt = (f"HOLD  V/F point lock on domain {held['domain']}  •  "
                   + (f"point {held['idx']} @ {held['got_mv']:.2f} mV, "
                      f"{held['got_mhz']:.0f} MHz"
                      if exact else
                      f"asked for point {held['idx']} @ {held['req_mv']:.2f} mV, "
                      f"the card holds the point at or below it: "
                      f"point {held['got_idx']} @ {held['got_mv']:.2f} mV, "
                      f"{held['got_mhz']:.0f} MHz")
                   + "   •   Ctrl+H releases")
        elif state and state["kind"] == self.LOCK_P0:
            txt = (("HOLD  legacy P0 hold" if state.get("verified") else
                    "HOLD  legacy P0 request remains after failed verification / release")
                   + "  •  " + self.legacy_p0_measurement()
                   + "  •  Release P0 drops the hold")
        elif state and not state.get("verified", True):
            txt = ("GPU clock lock accepted; its submitted range is unavailable"
                   "  •  Release retries cleanup")
        elif state:
            txt = (f"clock lock requested at [{state['lo']}..{state['hi']}] MHz from the "
                   f"Clocks menu (NVML locked clocks) - no V/F point is held")
        else:
            txt = ""
        note = getattr(self, "_headroom_note", None)
        # a raise that could not be taken off is shown whatever the lock says
        if not (note and note[0] == "raised") and not (held and not uncertain):
            note = None
        if note:
            kind, _msg = note
            txt = txt or "No V/F hold"
            txt += ("\nVOLTAGE LIMITS STILL RAISED - the headroom raise could not be taken "
                    "off; Druta retries (see log)" if kind == "raised" else
                    "\nHEADROOM WITHHELD - the card may run below the clock shown; the "
                    "voltage limits were not raised (see log)" if kind == "withheld" else
                    "\nHEADROOM NOT APPLIED - the card may run below the clock shown; "
                    "Druta could not read what it needs this time and tries again"
                    + ("" if self.unlocked() else " once controls are unlocked") + " (see log)"
                    if kind == "unread" else
                    "\nHEADROOM NOT APPLIED - the card may run below the clock shown; "
                    "the limit write did not succeed (see log)")
        dpg.set_value("hold_info", txt)
        dpg.configure_item("hold_info",
                           color=GOOD if (held and not uncertain and held["got_idx"] == held["idx"]
                                          and not note)
                           else WARN)

    # Lock-status re-read cadence while a raise is active, in 250 ms ticks.
    HEADROOM_LOCK_CHECK_TICKS = 4

    def watch_hold_headroom(self, d, snap_t=None):
        """On the panel tick: the independent checks while a raise is active,
        and the retries of anything headroom left unfinished.

        - the live core voltage (a number Druta did not supply) must stay at or
          below the ceiling the raise was planned against; if it rises, the
          raise comes off at once. Only a snapshot taken AFTER the raise, and
          only one that carries a live reading, is judged - no driver call is
          made from here to fill the gap;
        - the V/F lock must still be the one this window took; another tuner
          replacing or dropping it would otherwise leave the raise unguarded;
        - a failed restore is retried at the lock-check cadence, logged once,
          not four times a second;
        - a marker write or clear that failed earlier is retried, and a crash
          check that could not read the limits is run again."""
        gpu = self.headroom_backend()
        if not gpu:
            return
        self._headroom_tick = getattr(self, "_headroom_tick", 0) + 1
        slow = self._headroom_tick % self.HEADROOM_LOCK_CHECK_TICKS == 0
        uuid = self.headroom_uuid()
        if slow:
            self.refresh_foreign_headroom()
        record = gpu.hold_headroom_record()
        if not isinstance(record, dict):
            if slow:
                if uuid and uuid in self._headroom_marked_uuids():
                    self.mirror_headroom_marker()       # a marker clear failed earlier
                if getattr(self, "_stale_recheck", False):
                    self._stale_recheck = False
                    self.check_stale_headroom()
                if uuid and uuid in self._stale_judged():
                    self.clear_stale_marker(uuid)       # a judged marker's delete failed
                if not self.unlocked():
                    return      # read-only: a raise still owed waits for Unlock controls
                if getattr(self, "_headroom_blocked", False) and self.headroom_blocker() is None:
                    self._headroom_blocked = False      # the reason cleared on its own
                    self.sync_hold_headroom()
                    return
                self.retry_unread_headroom()
            return
        if slow and uuid and not self.headroom_marker_current(uuid, record):
            self.mirror_headroom_marker()               # a marker write failed earlier
        if getattr(self, "_headroom_retry_at", 0) > self._headroom_tick:
            return                                      # backing off after a failure
        # the rail block's live NVVDD (read on the poll thread while a raise is
        # active), NOT vcore_mv: vcore is the held V/F point's voltage
        live = d.get("nvvdd_live_mv")
        applied = getattr(self, "_headroom_applied_t", None)
        fresh = snap_t is None or applied is None or snap_t >= applied
        if live is not None and fresh:
            ok, why = gpu.hold_headroom_live_ok(record, live_mv=live)
            if not ok:
                self._headroom_tripped = self.headroom_hold_key()
                self.watch_restore(why)
                return
        if not slow:
            return
        lock = self._clk_lock or {}
        if lock.get("kind") != self.LOCK_VF or lock.get("req_mv") is None:
            self.watch_restore("no V/F hold of this window is in force")
            return
        if not getattr(self, "headroom_on", False):
            # turned off with a restore that failed: keep trying
            self.watch_restore("headroom is turned off", note=False)
            return
        try:
            st, err = gpu.read_vf_lock_status(domain=lock.get("domain"))
        except Exception as exc:                                  # noqa: BLE001
            st, err = None, str(exc)
        if err:
            return          # unreadable this time is not evidence the lock went
        want = int(round(float(lock["req_mv"]) * 1000))
        if st is None or st.get("volt_uV") != want:
            if self.watch_restore("the V/F lock this window took is no longer in force "
                                  "(another tool may have replaced it)"):
                self.set_lock_state(None)
            return
        # the lock is still ours: finish what the last sync could not - but not
        # while Druta is read-only, which stops every write except a restore. A
        # raise that was due to come off and did not is that restore: it is
        # taken off rather than planned again.
        note = getattr(self, "_headroom_note", None)
        if not self.unlocked():
            if note and note[0] == "raised":
                self.watch_restore("a raise that could not be taken off earlier is taken off "
                                   "now; Druta is read-only, so it is not planned again")
            return
        if note and note[0] == "raised":
            self._headroom_retry_at = self._headroom_tick + self.HEADROOM_LOCK_CHECK_TICKS
            self.sync_hold_headroom(replan=True)
        else:
            self.retry_unread_headroom(replan=True)

    def retry_unread_headroom(self, replan=False):
        """A read that failed at hold time: a bounded number of retries, once
        a second (the counter is armed by note_unread_for_retry)."""
        note = getattr(self, "_headroom_note", None)
        if not (note and note[0] == "unread" and getattr(self, "_headroom_unread_left", 0) > 0):
            return
        self._headroom_unread_left -= 1
        self._headroom_retrying = True
        try:
            self.sync_hold_headroom(replan=replan)
        finally:
            self._headroom_retrying = False

    def watch_restore(self, why, note=True):
        """Take the raise off for the watch; on failure, log once and back off
        to the lock-check cadence. Returns whether the raise is off. `note`
        False: a successful restore leaves no banner note (the setting is off)."""
        ok, msg = self.restore_headroom()
        if ok:
            self._headroom_note = ("withheld", why) if note else None
            self._headroom_retry_at = 0
            self.clear_once("headroom_watch_restore")
            self.log(f"headroom: {why}; raise undone ({msg})", None)
        else:
            self._headroom_note = ("raised", f"{why}; the restore failed: {msg}")
            self._headroom_retry_at = self._headroom_tick + self.HEADROOM_LOCK_CHECK_TICKS
            self.log_once("headroom_watch_restore",
                          f"headroom: {why}; RESTORE FAILED ({msg}) - retrying every second")
        self.draw_hold_banner()
        return ok

    # Judged readings of the core tile in a row, about a second each: short
    # enough to catch a benchmark run, and on top of the tile's own settle and
    # window, so a clock transition (where the counter lags the target) does
    # not count.
    CLOCK_GAP_READS = 5

    def check_clock_gap(self, d):
        """Warn when the GPU runs below the clock it shows.

        The one check here that does not depend on any card's measured margin,
        and it says what the core tile has judged: fires once when the tile
        has coloured B BELOW the programmed clock (a judged window: B trusted
        as a counter on this card, at load, paired with the tile's number,
        refreshing, A steady, this card's own clock bin) for CLOCK_GAP_READS
        judged readings in a row; reports recovery once, after as many judged
        plain ones. Each reading counts once however often the UI redraws it,
        and a stale snapshot is never a new reading. Only a CONFIRMED GPC row
        (Turing and newer) is reported here; the legacy GPC2CLK rows are not,
        because their arrays have not been shown to differ there."""
        tracker = getattr(self, "_real", None)
        seen = tracker.last("core") if tracker is not None else None
        if seen is getattr(self, "_gap_seen", None):
            return                                  # no new reading of the core tile
        self._gap_seen = seen
        hist = getattr(self, "_gap_hist", None)
        if hist is None:
            hist = self._gap_hist = []
        gpc = self.core_clock_row(d.get("clk_domains") or [])
        if (seen is None or gpc is None or seen.dom != gpc.get("domain")
                or seen.state != "judged" or seen.verdict not in ("ok", "warn", "bad")):
            hist.clear()
        else:
            hist.append((seen.a_mhz, seen.verdict, -statistics.median(seen.window)))
            del hist[:-self.CLOCK_GAP_READS]
        full = len(hist) >= self.CLOCK_GAP_READS
        low = full and all(v != "ok" and g > 0 for _a, v, g in hist)
        clear = full and all(v == "ok" for _a, v, _g in hist)
        if low and not getattr(self, "_gap_warned", False):
            self._gap_warned = True
            prog, _v, gap = hist[-1]
            arch_of = getattr(type(getattr(self, "gpu", None)), "hold_headroom_architecture", None)
            arch = arch_of(self.gpu) if callable(arch_of) else False
            if arch is None:
                hint = ("The GPU architecture could not be read this time, so headroom "
                        "may not be applied; it is tried again at the next hold.")
            elif not arch:
                hint = ("Druta cannot change this GPU generation's voltage limits, so "
                        "voltage-limit headroom is not available here.")
            elif getattr(self, "_headroom_unanswered", None):
                hint = ("This card has not returned its voltage limits, so headroom "
                        f"could not be applied ({self._headroom_unanswered}).")
            elif (self._clk_lock or {}).get("kind") == self.LOCK_VF:
                hint = ("Check that the held point is at or below the voltage "
                        "ceiling and that headroom is on (Clocks menu).")
            else:
                hint = ("If the card is at its voltage limit, holding a point with "
                        "headroom (Clocks menu) usually removes this.")
            self.log(f"clock check: the GPU runs about {gap:.0f} MHz below the "
                     f"{prog:.0f} MHz it shows (measured counter, "
                     f"{self.CLOCK_GAP_READS} readings at load). " + hint, False)
        elif getattr(self, "_gap_warned", False) and clear:
            self._gap_warned = False
            self.log("clock check: the GPU runs the clock it shows again", True)

    def headroom_uuid(self):
        static = getattr(getattr(self, "gpu", None), "static", None)
        uuid = static.get("uuid") if isinstance(static, dict) else None
        return uuid if isinstance(uuid, str) and uuid.strip() else None

    def write_ahead_marker(self, record):
        """apply_hold_headroom's before_write hook: the marker exists before the
        limits move, so a crash in between still leaves evidence. Returns False
        when it could not be written, which stops the raise; None for a card
        with no UUID (never trackable, said once, and not refused for it)."""
        uuid = self.headroom_uuid()
        if uuid is None:
            return None
        ok, msg = vfheadroom.mark_active(uuid, record)
        if ok:
            self._headroom_marked_uuids().add(uuid)
            self._headroom_marker_written()[uuid] = self.marker_view(record)
        else:
            self.log_once("headroom_marker", f"headroom: {msg}")
        return ok

    @staticmethod
    def marker_view(record):
        """The part of a raise record the marker carries, for comparing the
        marker on disk with the raise in the driver."""
        return (record.get("rail"), tuple(sorted((record.get("written_uv") or {}).items())),
                tuple(sorted((record.get("prior_uv") or {}).items())))

    def _headroom_marker_written(self):
        written = getattr(self, "_headroom_marker_last", None)
        if not isinstance(written, dict):
            written = self._headroom_marker_last = {}
        return written

    def headroom_marker_current(self, uuid, record):
        """Whether the marker this window last wrote for `uuid` describes
        `record` - a re-plan whose marker write failed leaves an older one."""
        return (uuid in self._headroom_marked_uuids()
                and self._headroom_marker_written().get(uuid) == self.marker_view(record))

    def _headroom_marked_uuids(self):
        marked = getattr(self, "_headroom_marked", None)
        if not isinstance(marked, set):
            marked = self._headroom_marked = set()
        return marked

    def mirror_headroom_marker(self):
        """Make the on-disk marker say whether a raise is in the driver now.

        Clears only a marker THIS process wrote. A marker left by a previous
        session is the evidence check_stale_headroom reports, and nothing may
        drop it before that check has run and the user has answered it."""
        gpu = self.headroom_backend()
        uuid = self.headroom_uuid()
        if not gpu or uuid is None:
            return
        marked = self._headroom_marked_uuids()
        record = gpu.hold_headroom_record()
        if isinstance(record, dict):
            ok, msg = vfheadroom.mark_active(uuid, record)
            if ok:
                marked.add(uuid)
                self._headroom_marker_written()[uuid] = self.marker_view(record)
                self.clear_once("headroom_marker")
            else:
                self.log_once("headroom_marker", f"headroom: {msg}")
        elif uuid in marked:
            ok, msg = vfheadroom.clear_active(uuid)
            if ok:
                marked.discard(uuid)
                self._headroom_marker_written().pop(uuid, None)
                self.clear_once("headroom_marker")
            else:
                self.log_once("headroom_marker", f"headroom: {msg}")

    def check_stale_headroom(self):
        """After a card's first rail read (startup, card switch): did a previous
        session leave a headroom raise behind on it?

        Only a marker whose written values are STILL on the card counts. A marker
        whose values are gone is dropped without a word; one that cannot be
        judged (limits unreadable, partial read) is KEPT and said so. A live one
        opens the dialog; Druta never writes the recorded values back itself,
        because this session's first-read reference was already taken from the
        raised limits."""
        uuid = self.headroom_uuid()
        if uuid is None:
            if self.headroom_backend() and self.gpu.hold_headroom_architecture():
                self.log("headroom: this GPU reports no UUID, so a raise left by an earlier "
                         "session cannot be checked for", None)
            return
        state, record = vfheadroom.marker_state(uuid)
        # A startup profile parked while a marker was unjudged runs as soon as
        # there is nothing left to judge: no marker, one that can never be
        # judged (unreadable: kept as evidence, and it withholds headroom
        # here, but it is no reason to skip the profile), or a live window's.
        if state == "missing":
            self.resume_startup_profile()
            return
        if state == "unreadable":
            self.log("headroom: a headroom marker for this card exists but cannot be read; "
                     "it was left in place", False)
            self.resume_startup_profile()
            return
        owner = vfheadroom.owner_state(record.get("owner"))
        if owner == "self":
            return                              # this window's own raise
        if owner == "alive":
            # Another Druta window on this card is holding with a live raise.
            # Not a crash: no dialog, no clearing. This session's first read
            # took that raise as the card's starting values; that is undone.
            self.note_foreign_headroom(record)
            self.resume_startup_profile()
            return
        try:
            limits = self.gpu.read_volt_rail_limits()
        except Exception:                                        # noqa: BLE001
            limits = None
        raised = vfheadroom.still_raised(record, limits) if limits is not None else None
        if raised is None:
            if not getattr(self, "_stale_recheck_logged", False):
                self._stale_recheck_logged = True
                self.log("headroom: a previous session may have left voltage limits raised, "
                         "but they cannot be read to check right now; the marker was kept "
                         "and the check is retried", False)
            self._stale_recheck = True       # watch_hold_headroom runs it again
            return
        self._stale_recheck = False
        if not raised:
            self.clear_stale_marker(uuid)
            self.resume_startup_profile()       # held while the marker was unjudged
            return
        self._stale_headroom = record
        self.log("headroom: a previous session ended while voltage limits were raised "
                 "for a V/F hold; they are still raised", False)
        if dpg.does_item_exist("win_headroom_stale"):
            # shown first, with the plain text: nothing below may leave the
            # "unanswered" flag set with no dialog on screen
            dpg.set_value("hrs_text", self.stale_headroom_text(record))
            self.show_win(user_data="win_headroom_stale")
            supported = self.pnp_restart_supported()
            if dpg.does_item_exist("hrs_restart"):
                dpg.configure_item("hrs_restart", enabled=supported)
            if dpg.does_item_exist("hrs_admin_hint"):
                dpg.configure_item("hrs_admin_hint", show=supported)
            self.refresh_stale_headroom_text()

    def refresh_stale_headroom_text(self):
        """Redraw the open dialog's text, with what would block a restart."""
        record = getattr(self, "_stale_headroom", None)
        if record and dpg.does_item_exist("hrs_text"):
            others = self.pnp_blocker() if self.pnp_restart_supported() else None
            dpg.set_value("hrs_text", self.stale_headroom_text(record, others))

    def note_foreign_headroom(self, record):
        """Another running window's raise on this card: this window's restore
        target and its profiles use the limits from before that raise."""
        gpu = self.headroom_backend()
        if not gpu:
            return
        first = getattr(gpu, "_foreign_hold_headroom", None) != record
        gpu._foreign_hold_headroom = record
        changed = gpu.adopt_foreign_hold_headroom(record)
        if first:
            self.log("headroom: another Druta window is holding this card with its voltage "
                     "limits raised; they go back when that hold ends. This window leaves "
                     "that raise out of its starting values and of the profiles it saves"
                     + (f" ({', '.join(k.replace('_', '-') for k in changed)} were read "
                        f"while raised)" if changed else ""), None)

    def refresh_foreign_headroom(self):
        """Follow another running window's raise on this card (once a second),
        so a raise it makes after this session started is left out too."""
        gpu, uuid = self.headroom_backend(), self.headroom_uuid()
        if not gpu or not uuid:
            return
        try:
            state, marker = vfheadroom.marker_state(uuid)
            alive = state == "ok" and vfheadroom.owner_state(marker.get("owner")) == "alive"
        except Exception:                                        # noqa: BLE001
            return
        if alive:
            self.note_foreign_headroom(marker)
        else:
            gpu._foreign_hold_headroom = None

    def pnp_blocker(self):
        """Why a PnP restart should not run now, or None. Checked on every click,
        never cached: a window closed since the dialog opened must not keep the
        restart disabled (the only other way out, 'Keep', discards the marker)."""
        try:
            others = vfheadroom.other_instances()
        except Exception:                                        # noqa: BLE001
            others = None
        if others:
            return (f"{others} other Druta window(s) are open (on this or another card). "
                    "Close them before restarting the GPU, so the device is not pulled "
                    "from under them.")
        if others is None:
            try:
                foreign = self.gpu.read_vf_lock() and (self._clk_lock or {}).get("kind") != self.LOCK_VF
            except Exception:                                    # noqa: BLE001
                foreign = False
            if foreign:
                return ("a V/F lock is in force on this card that this window did not take - "
                        "left by the earlier session, or held by another open window. Close "
                        "any other Druta window before restarting.")
        return None

    @staticmethod
    def pnp_restart_supported():
        """Whether this Windows can restart a single device (PnPUtil or SetupAPI)."""
        from . import devicereset
        return devicereset.device_restart_supported()

    def stale_headroom_text(self, record, others=None):
        fields = ", ".join(k.replace("_", "-") for k in sorted(record["written_uv"]))
        hold = record.get("hold_mv")
        where = f" while holding {hold:.2f} mV" if isinstance(hold, (int, float)) else ""
        text = ("The last Druta session ended without restoring the voltage limits it "
                f"raised{where} ({fields}). They are still raised on this card.\n\n"
                "Because this session started with them raised, 'Reset all to stock' "
                "would treat the raised values as this card's starting values.\n\n")
        supported = self.pnp_restart_supported()
        if supported:
            text += ("A GPU device restart (PnP) has returned the voltage limits to the "
                     "card's own values on the card it was tested on; it is not proven "
                     "on every GPU. After the restart Druta opens again and checks this "
                     "card again. Druta will close and the screen may go black for a "
                     "few seconds.")
        else:
            from . import devicereset
            text += ("Druta cannot restart the GPU device on this Windows version "
                     f"({devicereset.PNP_RESTART_REQUIREMENT}), so no restart is offered. "
                     "Druta does not write the limits from before the raise back itself.")
        held = getattr(self, "_held_startup_request", None)
        if held:
            text += (f"\n\nThe startup profile '{held.get('name', '')}' is waiting for this "
                     + ("answer. After a restart it does not run again this boot; load it "
                        "by hand." if supported else "answer and runs after it."))
        if others:
            text += "\n\n" + others
        return text

    def stale_headroom_restart(self, sender=None, app_data=None, user_data=None):
        """Start the PnP restart. The marker is KEPT: the helper relaunches
        Druta whether or not the restart worked, and that session's own
        check_stale_headroom drops the marker only if the raised values are
        really gone. The raise is re-checked first: if it went in the meantime,
        there is nothing to restart for."""
        record = getattr(self, "_stale_headroom", None)
        if record:
            try:
                raised = vfheadroom.still_raised(record, self.gpu.read_volt_rail_limits())
            except Exception:                                    # noqa: BLE001
                raised = None
            if raised is False:
                uuid = self.headroom_uuid()
                if uuid:
                    self.clear_stale_marker(uuid)
                self._stale_headroom = None
                if dpg.does_item_exist("win_headroom_stale"):
                    dpg.configure_item("win_headroom_stale", show=False)
                self.log("headroom: the raised limits are no longer on the card; no restart "
                         "needed", True)
                self.resume_startup_profile()
                return
        blocker = self.pnp_blocker()
        if blocker and "other Druta window(s) are open" in blocker:
            self.log(f"headroom: {blocker}", False)
            if dpg.does_item_exist("hrs_text"):
                dpg.set_value("hrs_text", self.stale_headroom_text(record or {}, blocker)
                              if record else blocker)
            return
        self.open_device_restart()
        if getattr(self, "_closing", False) and dpg.does_item_exist("win_headroom_stale"):
            dpg.configure_item("win_headroom_stale", show=False)

    def clear_stale_marker(self, uuid):
        """Drop an earlier session's marker once it has been judged. A failed
        delete is said, and the watch tries again: left in place, the file would
        withhold every hold here for the wrong reason and ask again next time."""
        try:
            ok, msg = vfheadroom.clear_active(uuid, force=True)
        except Exception as exc:                                  # noqa: BLE001
            ok, msg = False, str(exc)
        pending = self._stale_judged()
        if ok:
            pending.discard(uuid)
            self.clear_once("headroom_stale_clear")
        else:
            # judged already: it no longer withholds holds here, and the watch
            # retries the delete
            pending.add(uuid)
            self.log_once("headroom_stale_clear",
                          f"headroom: the earlier session's marker could not be removed "
                          f"({msg}); Druta tries again")
        return ok

    def _stale_judged(self):
        judged = getattr(self, "_stale_judged_uuids", None)
        if not isinstance(judged, set):
            judged = self._stale_judged_uuids = set()
        return judged

    def stale_headroom_dismiss(self, sender=None, app_data=None, user_data=None):
        uuid = self.headroom_uuid()
        if uuid:
            self.clear_stale_marker(uuid)
        self._stale_headroom = None
        if dpg.does_item_exist("win_headroom_stale"):
            dpg.configure_item("win_headroom_stale", show=False)
        if self.pnp_restart_supported():
            self.log("headroom: kept the raised limits as they are. 'Restart GPU device "
                     "(PnP)' in the Device menu may clear them later (tested on one card "
                     "so far).", None)
        else:
            from . import devicereset
            self.log("headroom: kept the raised limits as they are; Druta cannot restart "
                     "the GPU device on this Windows version to clear them "
                     f"({devicereset.PNP_RESTART_REQUIREMENT})", None)
        self.resume_startup_profile()

    def resume_startup_profile(self):
        """Run a startup profile that was held back while the stale-headroom
        dialog was unanswered (its undo point and rail replay would otherwise
        capture or overwrite the raised values before the user decided)."""
        request, self._held_startup_request = getattr(self, "_held_startup_request", None), None
        if request:
            self.begin_profile_load(request["name"], request["profile"], automatic=True)

    def restore_raised_limits_now(self, sender=None, app_data=None, user_data=None):
        """Clocks-menu retry for a raise that could not be taken off earlier -
        the way out when Release, Reset all or a new hold refused because the
        raise would not come off. Leaves the saved setting alone (turning the
        setting off to retry would silently disable a default-on protection for
        every later session). Works under a hold too: taking the raise off while
        the lock holds the point can only lower the rail, and afterwards
        Release goes through; if the hold is kept, the next sync plans the raise
        again."""
        if not self.headroom_raise_pending():
            self.log("headroom: no raised limits to restore", True)
            return
        ok, msg = self.restore_headroom()
        self.log(f"headroom: {msg}", ok)
        held = (self._clk_lock or {}).get("kind") == self.LOCK_VF
        if not ok:
            self._headroom_note = ("raised", msg)
        elif held:
            self._headroom_note = ("withheld", "the raised limits were restored by hand")
            self.log("headroom: raised limits restored with the hold still in force; "
                     "Release (Ctrl+H) now goes through. Anything that plans the headroom "
                     "again (a new hold, a boost, margin or limit change) raises them "
                     "again", None)
        else:
            self._headroom_note = None
        self.draw_hold_banner()

    def headroom_changed(self, sender=None, app_data=None, user_data=None):
        """The Clocks-menu setting moved. Saved immediately; applied to a hold
        in force only through guard() when it would WRITE a raise. Turning it
        off restores ungated - putting the user's limits back is always safe."""
        if dpg.does_item_exist("hr_on"):
            self.headroom_on = bool(dpg.get_value("hr_on"))
        if dpg.does_item_exist("hr_mv"):
            self.headroom_mv = vfheadroom.clamp_margin(dpg.get_value("hr_mv"))
            dpg.set_value("hr_mv", self.headroom_mv)
        ok, msg = vfheadroom.save(self.headroom_on, self.headroom_mv)
        if not ok:
            self.log(msg, False)
        held = (self._clk_lock or {}).get("kind") == self.LOCK_VF
        if self.headroom_on and held and not self.guard():
            self.log("headroom: setting saved; it applies at the next hold", None)
            return
        self.sync_hold_headroom()

    def reset_all(self):
        """The ONE write that keeps its press-again arm, at the user's explicit
        call: a stray click here discards the entire tune at once - both
        offsets, voltage boost, power limit, fan and every delta - and
        unlike Apply there is no single thing on screen whose consequence a
        banner could state, because it undoes every knob on the tab."""
        if getattr(self, "_profile_pending", None) or getattr(self, "_i2c_busy", False):
            self.log("wait for I2C/profile loading to finish before resetting", False)
            return
        if not self._reset_armed:
            self._reset_armed = True
            self.log("this zeroes offsets + voltage boost, restores the default "
                     "power limit, releases the clock lock, returns fans to auto "
                     "and resets the V/F curve - press again to confirm", False)
            return
        self._reset_armed = False
        manual_reset = bool(self.rail is not None
                            and getattr(self.rail, "requires_voltage_clamp", False))
        if manual_reset:
            ok, message = self.reset_i2c_rail()
            self.log(message, ok)
            if not ok:
                return
        # The backend reset clears the V/F lock even when its rail step fails;
        # take the headroom raise off first, while the lock still holds the point.
        if not self.restore_headroom_before_unpin("Reset all"):
            return
        captured = self.autosave_before("reset-all")
        failed = 0
        # One flag per MECHANISM. reset_all releases both, and the record may
        # only be dropped when the step matching what THIS app holds succeeded
        # - clearing it because the other one worked is how the banner would
        # come down over a card that is still pinned.
        released = {}
        for step in self.gpu.reset_all():
            ok, m = step
            self.log(m, ok)
            failed += (0 if ok else 1)
            # ResetStep names the knob each step moved; the tail steps are
            # conditional, so neither release can be found by position.
            name = getattr(step, "name", None)
            if name == GPU.LOCK_STEP:
                released[self.LOCK_NVML] = ok
            elif name == GPU.VF_LOCK_STEP:
                released[self.LOCK_VF] = ok
            elif name == GPU.P0_LOCK_STEP:
                released[self.LOCK_P0] = ok
        # A failed release that still dropped the banner would leave the driver
        # holding a card nothing on screen names, which is the exact
        # disagreement release_lock refuses to create (see its docstring). The
        # missing release verdict is not evidence that a recorded hold ended.
        kind = (self._clk_lock or {}).get("kind")
        if kind == self.LOCK_P0:
            released[self.LOCK_P0] = not self.gpu.legacy_p0_owned()
        if kind is None or released.get(kind, False):
            self.set_lock_state(None)
        else:
            if kind not in released:
                failed += 1
            self.log(f"the {self.LOCK_NAME[kind]} release was NOT confirmed - "
                     "the indicator stays up until release is confirmed", False)
            # the raise came off before the reset: a hold still in force is
            # planned again on the reset limits, an unreadable one is shown
            # unconfirmed, a released one drops its record
            self.reconfirm_hold_after_failed_release()
        # A refused reset or missing getter must not turn a live offset into a
        # displayed zero. Re-read each available request; preserve the last
        # displayed value wherever readback is unavailable.
        self.sync_sliders_from_gpu(state={"reset": True})
        # The regulator offset is NOT in gpu.reset_all(): that walks the
        # driver, and this one does not live in the driver. It is also the only
        # thing on this tab a reboot will not undo, so it gets its own line
        # rather than being folded into the general success count - somebody
        # reading the log needs to see that this specific undo happened.
        if (not manual_reset and self.rail is not None
                and (getattr(self.rail, "current_dac", False)
                     or dpg.does_item_exist("sl_i2crail"))):
            # One undo point, taken before the GPU reset. Only if it came out
            # incomplete does the controller reset take its own second chance.
            ok, m = self.reset_i2c_rail(autosave=not captured)
            self.log(("current DAC outputs: " if getattr(self.rail, "current_dac", False)
                      else "VRM rail offset: ") + m, ok)
            failed += (0 if ok else 1)
            if ok:
                if getattr(self.rail, "current_dac", False):
                    self.refresh_current_dac_settings(
                        preserve_status=bool(getattr(self, "_i2c_restore_failed", False)))
                elif getattr(self.rail, "absolute_voltage", False):
                    self.sync_profile_rail_sliders()
                else:
                    dpg.set_value("sl_i2crail", 0)
        self.sync_profile_rail_sliders()
        # None of the set_value calls above fires a slider callback, so the
        # typed-value boxes would keep showing the pre-reset numbers until the
        # next panel tick - on the one button whose whole point is that the
        # card is now at stock.
        self.sync_knob_boxes()
        self.log(f"reset incomplete: {failed} step(s) failed" if failed
                 else "reset to stock complete", failed == 0)
        # The rail limits are among the things reset above, and nothing else
        # puts their knobs and readout back: refresh_volt_limits runs only from
        # the three rail-write paths, so without this the eight vlim sliders
        # and the whole Rails readout kept showing pre-reset numbers - claiming
        # a ceiling the card no longer had.
        self.refresh_volt_limits()
        self.refresh_current_limits(sync=True)
        self.vf_read(force=True)

    def ov_carryover(self, raw):
        """Record rail settings already outside the normal request bounds.

        Unticking XOC does not rewrite the card. A value outside the normal
        envelope is allowed to stay, so the widget's bounds must leave room
        for that exact request when the gate narrows.

        Extend only as far as the observed value. The backend allows keeping
        that request or moving back toward its normal envelope; it refuses
        movement farther outside, including a more negative NVVDD offset.
        """
        for rail in (0, 1):
            fields = (raw or {}).get(rail)
            if not fields:
                continue
            prefix = "vlim" if rail == 0 else "vlim1"
            for short, field in (("rel", "reliability"),
                                 ("alt", "alt_reliability"),
                                 ("ov", "overvoltage"), ("lo", "vmin")):
                key = f"{prefix}_{short}"
                cur = GPU.abs_limit_mv(fields, field)
                lower = getattr(self, "_carryover_lo", {})
                initial = self.gpu.stock_limit_mv(rail, field)
                minimum = min(cur, initial if initial is not None else cur)
                if minimum < self.gpu.VOLT_LIMIT_MIN_MV:
                    lower[key] = minimum
                else:
                    lower.pop(key, None)
                self._carryover_lo = lower
                if cur > self.gpu.VOLT_LIMIT_MAX_MV:
                    self._carryover_hi[key] = cur
                else:
                    self._carryover_hi.pop(key, None)
        offset = self.gpu.read_rail_offset_mv(0)
        if offset is None:
            return  # A missing read does not erase the last observed endpoint.
        if offset > self.gpu.RAIL_OFFSET_MAX_MV:
            self._carryover_hi["rail"] = offset
        else:
            self._carryover_hi.pop("rail", None)
        lower = getattr(self, "_carryover_lo", {})
        if offset < -100.0:  # The normal NVVDD floor in set_rail_offset_mv.
            lower["rail"] = offset
        else:
            lower.pop("rail", None)
        self._carryover_lo = lower

    def refresh_rail_live(self):
        """Put the live rail voltages back on the panel, every tick.

        These cells were previously written only by refresh_volt_limits, which
        runs after a rail-limit WRITE and nowhere else. A cell labelled "live"
        that only moves when you touch a slider is worse than no cell at all:
        it reads as a rail sitting perfectly still while the card boosts and
        drops underneath it.

        Effective limits also move when voltage boost changes. Read-only rows
        show absolute fields from this same sample; their reliability field
        includes boost too. None of these updates needs another driver call.
        """
        state = self.gpu.read_volt_rail_state()
        for r in (0, 1):
            tag = f"vlim_live{r}"
            if not dpg.does_item_exist(tag):
                continue
            row = (state or {}).get(r, {})
            mv = row.get("live")
            dpg.set_value(tag, f"live {mv:.9g} mV" if mv else "live --")
            eff = row.get("effective")
            if dpg.does_item_exist(f"vlim_eff{r}"):
                dpg.set_value(f"vlim_eff{r}", f"eff {eff:.9g}" if eff else "")
            if r in getattr(self, "_rail_readonly", ()):
                cells = self.volt_limits_cells(None, r, state, False)
                if cells and dpg.does_item_exist(f"vlim_txt{r}"):
                    dpg.set_value(f"vlim_txt{r}", cells[1])

    def refresh_control(self, d, *, periodic=False):
        requested = d.get("pl_requested_mw")
        if requested is None and "pl" in getattr(self, "_slider_ranges", {}):
            try:
                requested = self.gpu.read_power_limit_mw()
            except Exception:                                          # noqa: BLE001
                requested = None
        if self.power_request_carryover(requested):
            self.sync_slider_ranges(self._xoc_bounds)
        self.refresh_power_request_status(requested, d.get("pl_now_mw"),
                                          self.native_power_limit_for_ui())
        c_t = d.get("core_p0max", "?")
        m_t = self.mem_fmt(d.get("mem_p0max"))[0]
        self.refresh_rail_live()
        self.refresh_current_limits()
        if not periodic:
            self.refresh_power_policies()
        # Vcore is formatted on its own, exactly as Tk did: it needs NVAPI AND a
        # non-zero rail reading, and the app runs fine with NVAPI down. Folding
        # it into the conditional made ONE missing field blank the whole
        # readout - and this line is the only in-app confirmation that an
        # applied offset or clock lock actually took effect.
        vc = d.get("vcore_mv")
        vctxt = f"{vc:.0f}" if vc is not None else "--"
        dpg.set_value("ctl_clocks",
                      f"core {d.get('core','?')} MHz (P0 max {c_t})   "
                      f"VRAM {self.mem_fmt(d.get('mem'))[0]} MHz (P0 max {m_t})\n"
                      f"Vcore {vctxt} mV   "
                      f"volt-boost {d.get('vboost_pct','--')}%"
                      f"   P{d.get('pstate','?')}")

        # the knob table's live column: the measured figure beside the knob
        # that requests it, from the SAME snapshot as ctl_clocks so a stale
        # read freezes the whole tab together instead of telling two stories
        core, m = d.get("core"), d.get("mem")
        pw, fans = d.get("power_w"), d.get("fans")
        # Every per-domain knob takes its live value from the SAME private
        # getter that feeds the Monitor's domain table, so a knob and the table
        # can never quote two different numbers for one domain. It also means
        # SYS and LTC show the truth for free: set an offset, watch the value
        # not move, and the note beside it is confirmed rather than trusted.
        live = [("core", f"{core} MHz" if core else None)]
        if self.gpu.clkdom_is_blackwell():
            # On Blackwell this is deliberately the requested control-block
            # offset.  The private getter's domain ids are not treated as the
            # same namespace.  The debug probe exposes physical XBAR/SYS
            # counters for validation instead.
            offsets = d.get("clkdom_offsets") or {}
            for kn in self.DOMAIN_KNOBS:
                row = offsets.get(kn.ctrl) or {}
                value = row.get("freq_khz")
                _v = value / 1000.0 if value is not None else None
                live.append((kn.key, f"{_v:+.0f} MHz" if _v is not None else None))
        else:
            doms = {r["domain"]: r.get("prog_mhz")
                    for r in (d.get("clk_domains") or [])}
            # hand it the rows we already have: they came through GPU.read(),
            # so the naming is not blind (see clkdom_pairing)
            pair = self.gpu.clkdom_pairing(d.get("clk_domains"))
            for kn in self.DOMAIN_KNOBS:
                _p = pair.get(kn.ctrl)
                _v = doms.get(_p) if _p is not None else None
                live.append((kn.key, f"{_v:.0f} MHz" if _v else None))
        live += [
                # the unit follows mem_fmt's own choice rather than being
                # hardcoded: it returns TRUE MHz only when the GDDR divisor is
                # known, and the raw NVAPI figure otherwise - which is not MHz
                # and must not wear that label on a card we could not identify
                ("mem", (self.mem_fmt(m)[0]
                         + (" MHz" if self.gpu.static.get("mem_div") else ""))
                 if m else None),
                # RAW draw even with a shunt mod configured: the limit this
                # knob sets is enforced against the number the card BELIEVES,
                # so the believed draw is the only figure it can honestly sit
                # beside. The Monitor tile shows the corrected one.
                ("pl", f"{pw:.0f} W" if pw else None),
                ("volt", f"{vc:.0f} mV" if vc else None),
                # the same rail as the row above, deliberately: both knobs act
                # on it, and showing one number twice is more honest than
                # implying they have separate readings
                ("rail", f"{vc:.2f} mV" if vc else None),
                # The one live figure on this tab that does NOT come from the
                # GPU. It is the regulator's own READ_VOUT plus how far that
                # has drifted from what the GPU believes, because the drift IS
                # the feature: everything else in Druta, and every other
                # monitoring tool, will keep reporting the stale number.
                ("i2crail", self.i2c_rail_text(vc)),
                # fan0 speaks for the knob. None is unavailable; zero is a
                # valid stopped-fan reading.
                ("fan", f"{fans[0][0]}%" if fans and fans[0][0] is not None
                 else None)]
        for key, txt in live:
            tag = f"live_{key}"
            # a per-domain row is only built where the driver actually accepts
            # that domain (see build_control and DOMAIN_KNOBS), so any of these
            # tags may honestly be absent on a card with a shorter domain list
            if not dpg.does_item_exist(tag):
                continue
            dpg.set_value(tag, txt if txt is not None else "--")
            dpg.configure_item(tag, color=TEXT if txt is not None else DIM)

        # The catch-all for every programmatic slider move: this panel is the
        # one thing guaranteed to run after any of them (see sync_knob_boxes).
        self.sync_knob_boxes()

    # ====================================================================== #
    #  V/F CURVE                                                             #
    # ====================================================================== #
    def build_vf(self):
        """Built INSIDE the Control tab (see build_control) - not its own tab."""
        with dpg.group(horizontal=True):
            dpg.add_text("voltage cap (mV)")
            dpg.add_input_float(tag="vcap", default_value=self.VCAP_DEFAULT,
                                width=self.s(130), step=6.25, format="%.2f",
                                min_value=600.0, max_value=1300.0,
                                min_clamped=True, max_clamped=True,
                                callback=self.vcap_changed)
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    "Voltage ceiling for the deflattener (clamped 600-1300 mV).\n"
                    "VF points are 6.25 mV apart, so the reachable top is\n"
                    "the highest point at or below this value - and editing\n"
                    "this box snaps it DOWN onto that same 6.25 mV grid, so\n"
                    "+/- always lands on a voltage a point really has.")
            dpg.add_button(label="Read curve", callback=lambda: self.vf_read(),
                           width=self.s(110))
            gs = self.step_khz() / 1000.0
            dpg.add_button(label=f"Re-phase to {gs:.4g} MHz increments",
                           tag="go_rephase",
                           callback=self.vf_rephase, width=self.s(350))
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    f"Puts every point back on ONE {gs:.4g} MHz phase - this\n"
                    f"card's own grid, read from the driver's lockable-clock\n"
                    f"table, not a fixed 15 MHz.\n\n"
                    f"The clock is floor((base+delta)/step)*step, so two points\n"
                    "only move together when their deltas share a remainder\n"
                    "mod the step. A stray point crosses bin boundaries at a\n"
                    "different offset and silently re-creates a flat.\n\n"
                    f"Off-phase deltas are rounded DOWN, never up, so a point\n"
                    f"can only drop, by at most {gs:.4g} MHz.\n\n"
                    "Rephase is NOT a reset function.\n"
                    "If every point already agrees, it does nothing.")
            dpg.add_button(label="Fit view", callback=self.fit_view,
                           width=self.s(90))
            dpg.add_button(label="Reset curve to stock", tag="go_vfreset",
                           callback=self.vf_reset, width=self.s(170))
        # SECOND row, and deliberately its own: the ramp planners answer a
        # different question from de-flatten (granularity while throttling, not
        # the steady-state park point) and they take a second bound of their
        # own. Sharing the row would have read as four variants of one button.
        with dpg.group(horizontal=True):
            dpg.add_text("ramp floor (mV)")
            # min/max are widened to the CURVE's own range by vf_read, exactly
            # like vf_idx: an input_float carries DPG's bounds and ignores them
            # on entry, so a floor no point has would plan against an empty
            # band. The owner asked to be able to go below 800, so nothing here
            # stops at 800 - only the table's own lowest point does.
            dpg.add_input_float(tag="rfloor",
                                default_value=self.RAMP_FLOOR_DEFAULT,
                                width=self.s(130), step=self.VCAP_STEP,
                                format="%.2f",
                                min_value=300.0, max_value=1300.0,
                                min_clamped=True, max_clamped=True,
                                callback=self.rfloor_changed)
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    "Bottom of the band the ramp rebuilds. Snapped DOWN onto\n"
                    "the same 6.25 mV grid as the voltage cap, and clamped to\n"
                    "the voltages this curve actually has.\n\n"
                    "Everything BELOW this is left alone: the low-voltage floor\n"
                    "is many points pinned at the minimum clock, and ramping\n"
                    "them means demanding high clocks at tiny voltages.\n\n"
                    "The wider the band, the more the top clips - and a clipped\n"
                    "ramp pays for it at the floor. The staged plan says by how\n"
                    "much, in MHz, before you press Apply.")
            dpg.add_button(label="De-flatten", tag="go_ramp",
                           width=self.s(150), callback=self.vf_ramp)
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    f"THE DE-FLATTEN TOOL. Stages a plan (nothing is written\n"
                    f"yet): rebuilds every point from the floor up to the cap\n"
                    f"as a STRICTLY INCREASING {gs:.4g} MHz ramp - one distinct\n"
                    f"frequency per voltage point, no ties.\n\n"
                    "A throttling card walks LEFT down the curve until it is\n"
                    "under budget, and the arbiter can only sit at the LOWEST\n"
                    "voltage carrying each frequency - so every flat run is a\n"
                    "voltage band it cannot use at all. Stock on TU102, between\n"
                    "1050 and 1175 mV, 21 points exist and 4 are usable.\n\n"
                    f"The cap point takes the highest allowed clock and each\n"
                    f"point below it drops one {gs:.4g} MHz bin. Where the cap\n"
                    f"point is ALREADY at the hardware maximum there is nothing\n"
                    f"to raise into, so the band shrinks to the rungs that fit\n"
                    f"rather than sliding down and being flattened - the plan\n"
                    f"says how many were dropped and why.\n\n"
                    "Where it does have headroom this is an OVERCLOCK as well\n"
                    "as a granularity fix - every rung asks for more clock at\n"
                    "its voltage than stock did, so every rung has to be\n"
                    "stable in its own right.\n\n"
                    "'Limited de-flatten' (Clocks menu) is the narrow version:\n"
                    "it only makes the cap point the unique top and leaves the\n"
                    "rest of the band alone.")
        # COLLAPSED, and in a header of its own. Not tidiness: this mode is
        # inert - worse, fatal - on a card without an external voltage mod, so it
        # should take a deliberate act to even see its controls. Keeping it out
        # of the button row also keeps the plan banner and 'Apply to GPU' on
        # screen together, which three more rows of always-visible widgets would
        # have cost (see relayout).
        with self.section("Hard de-flatten  (needs an external voltage mod - "
                          "read this before using)", level=1, tag="hdf_hdr",
                          default_open=False):
            # THE GATE, and it is a checkbox rather than a tooltip on purpose: a
            # tooltip is something you can decline to read, and this one is a
            # statement about the user's soldering, not about the software.
            dpg.add_checkbox(
                tag="hdf_ack", default_value=False, callback=self.hdf_ack_changed,
                label="I have a functional hardware voltage mod on this card, "
                      "and `refin_adj` (or this board's equivalent circuit) is "
                      "completely nonoperational")
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    "This tick is never remembered. It starts clear every\n"
                    "session - nothing in this app writes it to disk - and it\n"
                    "clears itself again as soon as the plan it authorised is\n"
                    "written or dropped, so one tick buys exactly one hard\n"
                    "de-flatten.\n\n"
                    "While it is set, the hard floor is drawn on the plot in\n"
                    "red, so 'this card is armed for a mode that assumes a\n"
                    "soldering iron' is visible without opening this header.")
            # the DANGER stays here in red, not in that tooltip: a tooltip is
            # something a user can decline to read, and this is the sentence the
            # whole gate exists for
            dpg.add_text(
                "Without it the card really IS at the floor voltage, cannot "
                "hold the flat top, is asked for high clocks hundreds of mV "
                "lower by the 45 MHz repair, and crashes the driver.",
                tag="hdf_warn", color=BAD, wrap=self.s(1100))
            with dpg.group(horizontal=True):
                dpg.add_text("floor (mV)")
                dpg.add_input_float(
                    tag="hdf_floor", default_value=GPU.HARD_FLOOR_MV,
                    width=self.s(130), step=self.VCAP_STEP, format="%.2f",
                    min_value=300.0, max_value=1300.0,
                    min_clamped=True, max_clamped=True,
                    callback=self.hdf_floor_changed)
                with dpg.tooltip(dpg.last_item()):
                    dpg.add_text(
                        "The voltage the GPU will BELIEVE it is running at, and\n"
                        "the voltage the card will park at. Everything at or\n"
                        "above it is flattened onto one frequency; the arbiter\n"
                        "runs the lowest voltage of a flat run, so that bottom\n"
                        "point is where it lands.\n\n"
                        "800.00 by default. Lower is allowed and lowers the\n"
                        "believed voltage further - it also deepens the cascade\n"
                        "the driver drags out from under the floor, which the\n"
                        "staged plan states in points and MHz.")
                dpg.add_text("   target (MHz)")
                # seeded from the curve's own peak on every read (see vf_read):
                # the target only has to be high enough to keep the card in P0,
                # and the curve's peak is the one number on screen that is
                # certainly high enough and certainly reachable.
                dpg.add_input_int(
                    tag="hdf_target", default_value=2010,
                    step=self.step_mhz(),
                    width=self.s(130),
                    min_value=self.gpu.static.get("gfx_min", 300),
                    max_value=self.gpu.static.get("gfx_max", 2160),
                    min_clamped=True, max_clamped=True,
                    callback=self.hdf_target_changed)
                with dpg.tooltip(dpg.last_item()):
                    dpg.add_text(
                        "The single frequency every point at or above the floor\n"
                        "is set to. Snapped DOWN to the 15 MHz grid - a mid-bin\n"
                        "target floors on evaluation and the ONE frequency the\n"
                        "whole mechanism depends on would quietly become two.\n\n"
                        "It has to be high enough to hold the card in P0, so it\n"
                        "is seeded from the curve's own peak on every read.")
                dpg.add_button(label="Hard de-flatten", tag="go_hardflat",
                               width=self.s(170),
                               callback=self.vf_hard_deflatten)
                with dpg.tooltip(dpg.last_item()):
                    dpg.add_text(
                        "Stages a plan (nothing is written yet): sets EVERY\n"
                        "point at or above the floor to the target frequency -\n"
                        "deliberately making the curve completely flat.\n\n"
                        "THE OPPOSITE OF THE RAMP, on purpose. The ramp removes\n"
                        "flats so a throttling card has fine steps to walk down.\n"
                        "This builds the biggest flat it can, because the arbiter\n"
                        "runs the LOWEST voltage of a peak-frequency flat run:\n"
                        "flatten 72 points onto one frequency and the card asks\n"
                        "for that frequency at the bottom of the run.\n\n"
                        "The point is not performance through granularity, it is\n"
                        "DECEIVING THE POWER ESTIMATOR: the GPU believes it is at\n"
                        "800 mV, computes low power from that belief and stops\n"
                        "throttling - while the real rail is driven externally by\n"
                        "the hard mod and is invisible to all GPU software,\n"
                        "including this app.\n\n"
                        "Needs the acknowledgement above ticked. Without the mod\n"
                        "the card really is at 800 mV and this will crash it.")
        dpg.add_text("--", tag="vf_info", color=DIM, wrap=self.s(1100))
        dpg.add_text("", tag="vf_status", color=WARN, wrap=self.s(1100))

        # THE EDITING CONTROLS SIT ABOVE THE PLOT, not below it. They and
        # the curve are looked at together - select a point, read what it
        # holds, nudge it, watch the dot move - and with the controls
        # underneath, the plot pushed them far enough down that the two
        # halves of one action were never on screen at once.
        with dpg.child_window(tag="vf_plan", width=-1, height=self.s(130),
                              border=True, no_scroll_with_mouse=True):
            dpg.add_text("", tag="vf_plan_head", wrap=self.s(1100))
            self.bind("vf_plan_head", "big")
            dpg.add_text("", tag="vf_plan_body", color=TEXT, wrap=self.s(1100))
            dpg.add_text("", tag="vf_plan_reset", color=DIM, wrap=self.s(1100))
        # Rebuild before the first banner update: a card switch deleted the
        # old unparented themes, and their numeric ids are no longer usable.
        self._plan_themes = {
            band: self.plan_theme(bg, border)
            for band, (_fg, bg, border) in self.PLAN_BANDS.items()}
        self._plan_band = None
        self.update_plan_banner()

        with dpg.group(horizontal=True):
            dpg.add_text("selected")
            # bounded HERE, not only in vf_read: an input_int otherwise
            # carries DPG's default 0..100 unclamped until the first
            # successful read, so a curve that never reads leaves the box
            # accepting indices no VF table has. vf_read narrows this to the
            # points the card actually returned.
            dpg.add_input_int(tag="vf_idx", default_value=0,
                              width=self.s(110),
                              min_value=0, max_value=VFP_POINTS - 1,
                              min_clamped=True, max_clamped=True,
                              callback=lambda: self.vf_select(
                                  dpg.get_value("vf_idx")))
            # Labels DERIVED from the card's bin, not hardcoded to Turing's 15.
            # The write was always correct (set_work_freq snaps to step_khz),
            # but on GP102 a button labelled "+15" moved +12.657 - and it sat
            # directly above the keyboard hint, which renders the real figure.
            # Two controls for the same action disagreeing on screen at once.
            _b, _b5 = self.step_mhz(), self.step_mhz() * 5
            for lbl, delta in ((f"-{_b5}", -_b5), (f"-{_b}", -_b),
                               (f"+{_b}", _b), (f"+{_b5}", _b5)):
                # user_data carries the step: DPG passes (sender, app_data,
                # user_data) POSITIONALLY, so a default arg would be
                # clobbered by user_data=None.
                dpg.add_button(label=lbl, width=self.s(58),
                               user_data=delta,
                               callback=lambda s, a, u: self.vf_nudge(u))
            # bounded to the supported clock range for the same reason as
            # lock_min/lock_max: an input_int otherwise carries DPG's
            # default 0..100 and ignores it on entry, so the box could name
            # a frequency no VF point can hold. sync_sel_inputs seeds it
            # with the selected point on every read/select/nudge - DPG
            # clamps user entry only, never set_value.
            dpg.add_input_int(tag="vf_set", default_value=0,
                              step=self.step_mhz(),
                              width=self.s(120),
                              min_value=self.gpu.static.get("gfx_min", 300),
                              max_value=self.gpu.static.get("gfx_max", 2160),
                              min_clamped=True, max_clamped=True)
            dpg.add_button(label="Set MHz", width=self.s(90),
                           callback=self.vf_set_freq)
            dpg.add_button(label="Revert edits", width=self.s(120),
                           callback=self.vf_revert)
            # GREEN, and the only coloured button on this row: it is the one
            # control here that reaches the hardware. Its name says both halves
            # of what it does - the re-phase is not a separate step the user has
            # to remember any more (see vf_apply).
            dpg.add_button(label="Re-phase and apply V/F curve to GPU",
                           tag="go_vfapply",
                           width=self.s(300), callback=self.vf_apply)
            with dpg.theme() as vfapply_th:
                with dpg.theme_component(dpg.mvAll):
                    dpg.add_theme_color(dpg.mvThemeCol_Button, (28, 92, 48))
                    dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                        (40, 124, 65))
                    dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                        (52, 152, 82))
                    dpg.add_theme_color(dpg.mvThemeCol_Text, (232, 248, 236))
            dpg.bind_item_theme("go_vfapply", vfapply_th)
        self._ctl_widgets += ["go_rephase", "go_vfapply", "go_vfreset"]
        dpg.add_text("--", tag="vf_sel_info", color=TEXT)
        self.bind("vf_sel_info", "mono")
        dpg.add_text(f"drag a dot to move it  \u2022  drag anywhere else to "
                     f"pan  \u2022  A/D select  \u2022  W/S move "
                     f"\u00b1{self.step_mhz()} MHz  \u2022  hold Shift for "
                     f"\u00b1{self.step_mhz() * self.SHIFT_MULT}  \u2022  "
                     f"Ctrl+H hold the selected point (again to release)  \u2022  "
                     f"Ctrl+Z / Ctrl+Y undo and redo staged edits",
                     color=DIM)

        # no anti_aliased= here: dpg.plot has no such parameter, and DPG's
        # argument parser DROPS unknown keywords instead of raising, so it
        # read as an applied setting while doing nothing. Line smoothing is
        # a per-series style, not a plot flag.
        # Pan on LEFT: it is the button a user reaches for when zoomed in, and
        # a middle-button-only pan made the plot feel frozen. on_plot_click
        # parks pan on an unused button for exactly as long as a dot is held,
        # so the two left-drag gestures never fight over the same press.
        # no_mouse_pos kills DPG's built-in cursor readout - a cursor
        # coordinate answers "where is my mouse", which is not the question
        # being asked while editing; vf_corner below answers "what am I
        # editing" in the same corner.
        # height=-1 fills whatever vertical space is left rather than taking a
        # fixed 380 px. A fixed height at the BOTTOM of a panel that grows is
        # always at the mercy of what is above it: as rows were added the plot
        # ran off the window and the x-axis - the labels that say which
        # voltage a dot sits at - stopped being drawn at all. Filling the
        # remainder keeps the axis on screen at any window size.
        with dpg.plot(tag="vf_plot", height=-1, width=-1,
                      no_mouse_pos=True,
                      pan_button=dpg.mvMouseButton_Left):
            dpg.add_plot_legend()
            dpg.add_plot_axis(dpg.mvXAxis, label="mV", tag="vf_x")
            with dpg.plot_axis(dpg.mvYAxis, label="MHz", tag="vf_y"):
                dpg.add_line_series([], [], label="current", tag="vf_cur")
                dpg.add_line_series([], [], label="edited", tag="vf_edit")
                dpg.add_scatter_series([], [], label="selected",
                                       tag="vf_selpt")
                # The cap drives every plan on this tab, so it has to be
                # ON the picture: a mistyped cap that sits down in the
                # low-voltage floor is obvious as a line, invisible as a
                # number in a box.
                dpg.add_inf_line_series([self.VCAP_DEFAULT], label="cap",
                                        tag="vf_capline")
                # Same argument as the cap line, and the ramp needs it more:
                # the floor decides how WIDE the band is, and width is what
                # decides whether the top clips and the floor pays for it. A
                # floor sitting down in the idle rungs is obvious as a line and
                # invisible as a number in a box.
                dpg.add_inf_line_series([self.RAMP_FLOOR_DEFAULT],
                                        label="ramp floor", tag="vf_floorline")
                # Shown ONLY while the hard-mod acknowledgement is ticked, which
                # makes "this card is armed for a mode that assumes a soldering
                # iron" a thing you can see on the picture rather than a
                # checkbox state inside a collapsed header. It is also why it is
                # red where the ramp floor is violet.
                dpg.add_inf_line_series([], label="hard floor",
                                        tag="vf_hardline")
                # A hold changes what the CARD does while leaving the curve
                # untouched, so nothing on this plot would move to show it.
                # Drawn at the held point's voltage, in a different colour from
                # the cap line so the two are never read as one thing.
                dpg.add_inf_line_series([], label="held", tag="vf_holdline")
            # Anchored to a corner of the VIEW, not to a data point, which is
            # why update_vf_corner has to re-place it every frame rather than
            # only on redraw: panning moves the corner, not the curve.
            dpg.add_plot_annotation(tag="vf_corner", label="",
                                    default_value=(0.0, 0.0),
                                    offset=(-self.s(8), -self.s(8)),
                                    show=False)
        # Every V/F point is a drag target, so the dots have to be big
        # enough to aim at: DPG's 4 px default disappears at 150% DPI.
        dpg.bind_item_theme("vf_cur",
                            self.series_theme(dpg.mvPlotMarker_Circle, 5, 2))
        dpg.bind_item_theme("vf_edit",
                            self.series_theme(dpg.mvPlotMarker_Circle, 6, 3))
        dpg.bind_item_theme("vf_selpt",
                            self.series_theme(dpg.mvPlotMarker_Diamond,
                                              12, 3))
        with dpg.theme() as capth:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvPlotCol_Line, WARN,
                                    category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_LineWeight,
                                    self.s(2), category=dpg.mvThemeCat_Plots)
        dpg.bind_item_theme("vf_capline", capth)
        # a third colour, not a second amber one: cap, floor and hold are three
        # different things and two of them bound the same band
        with dpg.theme() as floorth:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvPlotCol_Line, VIOLET,
                                    category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_LineWeight,
                                    self.s(2), category=dpg.mvThemeCat_Plots)
        dpg.bind_item_theme("vf_floorline", floorth)
        with dpg.theme() as hardth:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvPlotCol_Line, BAD,
                                    category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_LineWeight,
                                    self.s(3), category=dpg.mvThemeCat_Plots)
        dpg.bind_item_theme("vf_hardline", hardth)
        with dpg.theme() as holdth:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvPlotCol_Line, GOOD,
                                    category=dpg.mvThemeCat_Plots)
                dpg.add_theme_style(dpg.mvPlotStyleVar_LineWeight,
                                    self.s(3), category=dpg.mvThemeCat_Plots)
        dpg.bind_item_theme("vf_holdline", holdth)
        # NOTE: no per-point drag widgets - every dot stays draggable without
        # one item per point. The grab is a PIXEL hit test against the marker
        # (see nearest_idx): the Tk-era "nearest by voltage, anywhere on the
        # plot" rule made empty sky a drag handle for whatever point shared
        # that column, which is how a pan attempt became a 300 MHz edit.

        # THE PRE-CLICK WARNING, and the whole reason Apply is one press again.
        # It sits BETWEEN the plot and the buttons because that is the reading
        # path to the click, and it is a filled, bordered, colour-banded box
        # rather than a fourth line of text: vf_info and vf_status are both
        # status lines a few pixels above it, and a status line is exactly what
        # this must not be mistaken for. It describes the NEXT click, not the
        # last one.
        # scrollbar deliberately NOT suppressed here (the tiles do suppress
        # theirs): plan_h measures this box, and if it ever measures short the
        # tail must still be reachable rather than silently cut off.
        # plot-wide mouse + keyboard control. The left button is shared: the
        # plot pans with it, and these handlers steal it for a drag only while
        # the press actually landed on a dot (end_drag hands it back).
        with dpg.handler_registry():
            dpg.add_mouse_click_handler(button=dpg.mvMouseButton_Left,
                                        callback=self.on_plot_click)
            dpg.add_mouse_drag_handler(button=dpg.mvMouseButton_Left,
                                       callback=self.on_plot_drag)
            dpg.add_mouse_release_handler(button=dpg.mvMouseButton_Left,
                                          callback=self.on_plot_release)
            for key, step in ((dpg.mvKey_W, 1), (dpg.mvKey_S, -1)):
                dpg.add_key_press_handler(key, user_data=step,
                                          callback=self.on_key_move)
            for key, step in ((dpg.mvKey_A, -1), (dpg.mvKey_D, 1)):
                dpg.add_key_press_handler(key, user_data=step,
                                          callback=self.on_key_select)
            dpg.add_key_press_handler(dpg.mvKey_H, callback=self.on_key_hold)
            dpg.add_key_press_handler(dpg.mvKey_Z, callback=self.on_key_undo)
            dpg.add_key_press_handler(dpg.mvKey_Y, callback=self.on_key_redo)

    def wf(self, idx):
        """Working (edited) frequency in kHz for a point index."""
        p = self.vf_by_idx[idx]
        return int(round(p["freq_mhz"] * 1000
                         + (self.vf_work[idx] - self.vf_orig[idx])
                         / self.vf_freq_div()))

    def vf_read(self, force=False, pts=None):
        """Rebase the editor on the hardware curve. `pts` lets a caller that has
        JUST read the curve hand those points over instead of paying for a
        second NVAPI round trip on the UI thread - and it guarantees the editor
        rebases on exactly the points the post-write prediction check was
        verified against, not on a later read that may have moved."""
        if not self.vf_applicable():
            return
        pending = sum(1 for i in self.vf_work
                      if self.vf_work.get(i) != self.vf_orig.get(i))
        if pending and not force:
            # Re-reading rebases the working copy, which would throw the edits
            # away with no undo. Make the user ask twice.
            if not self._discard_armed:
                self._discard_armed = True
                self.log(f"{pending} unapplied edit(s) would be discarded - "
                         f"press Read curve again to confirm, or Apply first",
                         False)
                return
        self._discard_armed = False
        if pts is None:
            pts, err = self.gpu.read_vf_curve()
            if err:
                if dpg.does_item_exist("vf_info"):
                    state = ("Curve refresh failed; showing previous read: "
                             if self.vf_points else "Curve unavailable: ")
                    dpg.set_value("vf_info", state + err)
                    dpg.configure_item("vf_info", color=WARN)
                self.log(err, False)
                return
        self.vf_points = pts
        self.vf_by_idx = {p["idx"]: p for p in pts}
        self.vf_orig = {p["idx"]: p["delta_khz"] for p in pts}
        self.vf_work = dict(self.vf_orig)
        # the working copy has just been rebased on the hardware, so any staged
        # plan is gone and the note describing it must go with it - the banner
        # would otherwise keep warning about a plan that no longer exists. The
        # hard-mod acknowledgement goes at the same moment and for the same
        # reason: it authorised THAT plan, and a write arrives back here.
        self._plan_note = None
        self.clear_hard_ack()
        # The undo history goes too, and it has to. Every snapshot is a set of
        # deltas that only means anything against the baseline it was taken
        # under; after a rebase, restoring one would re-stage edits measured
        # from a curve the card no longer has. Undoing a WRITE is a different
        # feature with a different mechanism - the autosave point Apply takes,
        # reachable from 'Undo last write'.
        self._undo.clear()
        self._redo.clear()
        # also reseed when a re-read comes back WITHOUT the selected index: wf()
        # is a bare dict lookup, so a stale selection raises KeyError out of
        # sync_sel_inputs below and aborts vf_read before the redraw, the axis
        # clamp and the success log - DPG swallows that to stderr, so the tab
        # would just freeze mid-update with nothing in the log.
        if self.vf_sel is None or self.vf_sel not in self.vf_by_idx:
            self.vf_sel = pts[len(pts) // 2]["idx"]
        # the index box may only name a point that EXISTS: an input_int carries
        # DPG's default 0..100 bounds (wrong for any real curve) and ignores
        # them on entry, and an index the curve does not have would leave the
        # box showing one point while every nudge drove another
        if dpg.does_item_exist("vf_idx"):
            dpg.configure_item("vf_idx", min_value=min(self.vf_by_idx),
                               max_value=max(self.vf_by_idx),
                               min_clamped=True, max_clamped=True)
        # and the ramp floor to the voltages this curve HAS - same reason, one
        # dimension over. A floor below the lowest point plans against the whole
        # table (including the idle rungs the ramp exists to leave alone) and a
        # floor above the top one plans against nothing at all.
        if dpg.does_item_exist("rfloor"):
            vlo = min(p["volt_mv"] for p in pts)
            vhi = max(p["volt_mv"] for p in pts)
            dpg.configure_item("rfloor", min_value=vlo, max_value=vhi,
                               min_clamped=True, max_clamped=True)
            # set_value bypasses DPG's clamp, so a default outside this card's
            # range would sit in the box unenforced until first edited
            dpg.set_value("rfloor",
                          min(vhi, max(vlo, float(dpg.get_value("rfloor")))))
        if dpg.does_item_exist("hdf_floor"):
            vlo = min(p["volt_mv"] for p in pts)
            vhi = max(p["volt_mv"] for p in pts)
            dpg.configure_item("hdf_floor", min_value=vlo, max_value=vhi,
                               min_clamped=True, max_clamped=True)
            dpg.set_value("hdf_floor",
                          min(vhi, max(vlo, float(dpg.get_value("hdf_floor")))))
        # The hard-de-flatten target is SEEDED from the curve's own peak on every
        # read, uncapped - peak_info's max clock. It only has to be high enough
        # to hold the card in P0, and the curve's peak is the one number on
        # screen that is certainly high enough and certainly reachable. Seeded
        # rather than left alone for the same reason vf_set is: a target carried
        # over from another curve names a frequency this one may not have.
        if dpg.does_item_exist("hdf_target"):
            pk, _pi, _pm, _n = GPU.peak_info(pts)
            if pk:
                dpg.set_value("hdf_target", int(pk))
        cap = dpg.get_value("vcap")
        peak, pidx, pmv, _npk = GPU.peak_info(pts, cap)
        flats = self.count_flats(pts, cap)
        self.sync_sel_inputs()
        self.vf_redraw()          # rewrites vf_info from the working copy
        # constrain panning, but auto-fit only ONCE: refitting on every read
        # (and after Re-phase / Apply) threw the user's zoom away
        self.clamp_axes(fit=not self._fitted)
        self._fitted = True
        self.log(f"curve read: peak {peak:.0f} MHz, parks idx {pidx} @ "
                 f"{pmv:.2f} mV, {flats} flat run(s) below {cap:.0f} mV", True)

    @staticmethod
    def count_flats(pts, cap):
        """Number of flat runs below the cap - the diagnostic that says whether
        de-flatten has anything to do, and how many bins it can win back.
        Same walk as the Tk build so the number means the same thing."""
        flats, run = 0, 1
        for a, b in zip(pts, pts[1:]):
            if below_cap(b["volt_mv"], cap) and b["freq_mhz"] <= a["freq_mhz"]:
                run += 1
            else:
                flats, run = flats + (1 if run > 1 else 0), 1
        return flats + (1 if run > 1 else 0)

    def fit_view(self):
        self.clamp_axes(fit=True)

    # Y pan/zoom bounds. These are NOT derived from the curve, and that is the
    # whole point: get_plot_mouse_pos - a drag's only source of position - is
    # bounded by the visible axis range, so a ceiling of "highest point + 200"
    # is also a hard CLOCK ceiling, and one that shrinks to whatever the curve
    # happens to be right now. A Titan RTX clears 2300 MHz under LN2, so the
    # headroom is fixed and generous; the constraint still exists only to stop
    # the pan-to-infinity that made the plot impossible to get back.
    # (The write path was never the limit - apply_vf_deltas takes +/-1 GHz.)
    VF_Y_CEIL = 3000.0
    VF_Y_FLOOR = 0.0

    def clamp_axes(self, fit=False):
        """Stop the plot being dragged off to infinity: constrain pan/zoom to a
        little beyond the actual data horizontally, and to LN2-scale headroom
        vertically. Re-run on every redraw so a curve edited ABOVE the fixed
        ceiling carries the ceiling up with it instead of hitting a wall."""
        if not self.vf_points:
            return
        xs = [p["volt_mv"] for p in self.vf_points]
        ys = [self.wf(p["idx"]) / 1000.0 for p in self.vf_points]
        x0, x1 = min(xs) - 25, max(xs) + 25
        y0 = min(self.VF_Y_FLOOR, min(ys) - 120)
        y1 = max(self.VF_Y_CEIL, max(ys) + 200)
        try:
            # Constraints bound how far the view may pan/zoom but still allow
            # zooming; hard set_axis_limits would freeze the view entirely.
            dpg.set_axis_limits_constraints("vf_x", x0, x1)
            dpg.set_axis_limits_constraints("vf_y", y0, y1)
            dpg.set_axis_zoom_constraints("vf_x", 20, x1 - x0)
            dpg.set_axis_zoom_constraints("vf_y", 100, y1 - y0)
            if fit:
                dpg.fit_axis_data("vf_x")
                dpg.fit_axis_data("vf_y")
            self.clear_once("axisclamp")
        except Exception as e:
            # deduplicated now that this runs on every redraw: a drag would
            # otherwise write ~60 identical failures a second into the log
            self.log_once("axisclamp", f"axis clamp: {e}")

    def work_pts(self):
        """The WORKING curve in read_vf_curve() shape, so the planner and every
        summary see exactly what the 'edited' line on the plot shows. Planning
        off a fresh hardware read instead would write a curve the user was never
        shown, and then discard the edits that were."""
        return [{"idx": i, "volt_mv": self.vf_by_idx[i]["volt_mv"],
                 "freq_mhz": self.wf(i) / 1000, "delta_khz": self.vf_work[i]}
                for i in sorted(self.vf_work)]

    def update_vf_info(self):
        """Ceiling / peak / park / flat-run summary of the curve ON SCREEN.
        Recomputed from the WORKING copy on every redraw, the way Tk's editor
        rebuilt it on every _draw: these two numbers decide where the boost
        arbiter parks, and left frozen at the last hardware read they describe
        the curve the staged edits replaced - the user would commit a write
        judging it by a pre-edit park point."""
        if not self.vf_points:
            return
        pts = self.work_pts()
        cap = float(dpg.get_value("vcap"))
        peak, pidx, pmv, npk = GPU.peak_info(pts, cap)
        under = [p for p in pts if below_cap(p["volt_mv"], cap)]
        top = under[-1] if under else None
        pend = sum(1 for i in self.vf_work
                   if self.vf_work[i] != self.vf_orig[i])
        dpg.set_value("vf_info",
                      f"{len(pts)} points   "
                      + (f"top ≤cap: idx {top['idx']} @ "
                         f"{top['volt_mv']:.2f} mV = {top['freq_mhz']:.0f} MHz   "
                         if top else "")
                      + f"peak {peak:.0f} MHz held by {npk} point(s), lowest = "
                        f"idx {pidx} @ {pmv:.2f} mV (where the card parks)   "
                      + f"flat runs below cap: {self.count_flats(pts, cap)}"
                      + (f"   [staged curve, {pend} edit(s) not yet written]"
                         if pend else ""))
        dpg.configure_item("vf_info", color=WARN if pend else DIM)

    VCAP_STEP = 6.25        # the VF table's own voltage spacing
    # On the grid (175 * 6.25), so the box shows a real point from the first
    # frame rather than a number that only becomes one once the field is
    # touched. Whether the RAIL reaches it is a per-card question: this one
    # stops near 1093.75, which is idx 103 and exactly this default.
    VCAP_DEFAULT = 1093.75
    # Bottom of the regular ramp band, on the same grid. 1000.00 is not an
    # arbitrary round number: it is where this card's V/F table stops being
    # uniform. Below it the stock curve already steps 12.50 mV / 15 MHz with
    # nothing shadowed, so a ramp there would rewrite points that are already
    # as fine-grained as the grid allows; above it the steps blow out to 31-56
    # mV and 17 of 21 points become unreachable. It is also the widest band
    # whose ramp does not clip on this card - 15 rungs down from 2130 lands on
    # exactly the 1905 stock already has at 1000.00 mV.
    RAMP_FLOOR_DEFAULT = 1000.00

    def rfloor_changed(self, sender=None, app_data=None, user_data=None):
        """Snap the ramp floor onto the 6.25 mV VF-point grid, DOWNWARD, for the
        same reasons as vcap_changed - the +/- buttons step 6.25 mV from
        whatever is in the box, and an unsnapped start walks values no curve has.

        Note the two bounds round the band in OPPOSITE directions and both round
        it inwards: the cap resolves to the highest point at or BELOW it, the
        floor to the lowest point at or ABOVE it (below_cap / above_floor). So
        snapping the floor down can only ever make the box name a voltage the
        band does not reach down to - never quietly annex a point under it."""
        v = float(dpg.get_value("rfloor"))
        snapped = math.floor(v / self.VCAP_STEP + 1e-9) * self.VCAP_STEP
        if abs(snapped - v) > 1e-6:
            dpg.set_value("rfloor", snapped)
        self.vf_redraw()

    def hdf_floor_changed(self, sender=None, app_data=None, user_data=None):
        """Same 6.25 mV snap as the cap and the ramp floor. This one is also the
        voltage the GPU will be told it is running at, so the number in the box
        is a claim about the hardware mod as much as a planner bound."""
        v = float(dpg.get_value("hdf_floor"))
        snapped = math.floor(v / self.VCAP_STEP + 1e-9) * self.VCAP_STEP
        if abs(snapped - v) > 1e-6:
            dpg.set_value("hdf_floor", snapped)
        self.vf_redraw()

    def hdf_target_changed(self, sender=None, app_data=None, user_data=None):
        """Snap the target DOWN to the 15 MHz grid. compute_hard_deflatten does
        this too, but doing it in the box as well is the difference between the
        user being told what will happen and being shown it: a mid-bin target
        floors on evaluation, and the ONE frequency this whole mechanism depends
        on would quietly become two."""
        v = int(dpg.get_value("hdf_target"))
        step = self.step_mhz()
        snapped = (v // step) * step
        if snapped != v:
            dpg.set_value("hdf_target", snapped)

    def hdf_ack_changed(self, sender=None, app_data=None, user_data=None):
        """Ticking the acknowledgement puts the hard floor on the plot; unticking
        takes it off. The redraw is the whole callback - the gate itself is read
        at the moment the button is pressed, not cached here, so there is one
        place that decides whether this mode may run."""
        self.vf_redraw()

    def clear_hard_ack(self):
        """Untick the acknowledgement. Called wherever the working copy is reset
        (vf_read, vf_revert), i.e. whenever the plan it authorised stops
        existing - a write goes through vf_read(force) on its way back, so one
        tick buys exactly one hard de-flatten. It also means the tick cannot
        persist across sessions even by accident: a fresh process starts with the
        box clear, and nothing in this app ever writes it to disk."""
        if dpg.does_item_exist("hdf_ack") and dpg.get_value("hdf_ack"):
            dpg.set_value("hdf_ack", False)

    def vcap_changed(self, sender=None, app_data=None, user_data=None):
        """Snap the cap onto the 6.25 mV VF-point grid. The +/- buttons step by
        6.25 mV from whatever is in the box, so an unsnapped start walks
        1097.25, 1103.50 ... and never names a voltage any curve has.

        DOWNWARD, like every other snap in this app: below_cap() already
        resolves a cap to the highest point at or below it, so flooring makes
        the number in the box the cap that is actually planned against, and a
        typo can only ever ask for LESS voltage than typed, never more.

        Note the cap cannot raise the delivered voltage past what the RAIL
        delivers, which on this card stops near 1093.75 mV. It is NOT bounded
        by where the table ends: on TU102 the 128-point table runs to idx 127 @
        1243.75 mV, so a cap typed above the rail still resolves to a real
        table point rather than being clamped to the reachable ceiling. (Under
        the old 103-point read the table appeared to stop at 1087.50, which is
        why this docstring used to claim 1094 and 1300 resolve alike. They do
        not.) And when the top of the curve is a flat run the arbiter drops to
        its LOWEST voltage anyway - on TU102 8 points hold 1965 MHz from 1050.00
        to 1093.75, so the card parks at idx 96 @ 1050.00 whatever the cap says.

        GP102 is the same story with different numbers, which is why none of
        them belong in code: 80 GPU points, and 17 of them hold 1911 MHz from
        1081.25 mV up, while the rail stops near 1062.5.
        Raising the ceiling is De-flatten's or a ramp's job, not this field's -
        this field only says where the band those two plan against ENDS (the
        ramp floor box says where it begins)."""
        v = float(dpg.get_value("vcap"))
        # epsilon: float slop must not drop a value that IS on the grid to the
        # point below it, which would make every keystroke walk the cap down
        snapped = math.floor(v / self.VCAP_STEP + 1e-9) * self.VCAP_STEP
        if abs(snapped - v) > 1e-6:
            dpg.set_value("vcap", snapped)
        self.vf_redraw()

    def vf_redraw(self):
        if dpg.does_item_exist("vf_capline"):
            dpg.set_value("vf_capline", [[float(dpg.get_value("vcap"))]])
        if dpg.does_item_exist("vf_floorline"):
            dpg.set_value("vf_floorline", [[float(dpg.get_value("rfloor"))]])
        if dpg.does_item_exist("vf_hardline"):
            # empty list = no line drawn, so the armed state and the picture
            # cannot disagree
            dpg.set_value("vf_hardline",
                          [[float(dpg.get_value("hdf_floor"))]]
                          if dpg.get_value("hdf_ack") else [[]])
        # BEFORE the early return: every path that changes what Apply would
        # write ends here, and the banner is the only thing standing between a
        # staged plan and a single click - it may never be one redraw stale.
        self.update_plan_banner()
        if not self.vf_points:
            return
        xs = [p["volt_mv"] for p in self.vf_points]
        cur = [self.vf_by_idx[p["idx"]]["freq_mhz"] for p in self.vf_points]
        edit = [self.wf(p["idx"]) / 1000.0 for p in self.vf_points]
        dpg.set_value("vf_cur", [xs, cur])
        dpg.set_value("vf_edit", [xs, edit])
        self.update_vf_info()
        # The pan bound is what a drag can reach, so it has to follow the
        # WORKING curve as it is edited, not sit where the last hardware read
        # left it - otherwise the ceiling goes stale the moment editing starts.
        self.clamp_axes()
        if self.vf_sel is not None and self.vf_sel in self.vf_by_idx:
            p = self.vf_by_idx[self.vf_sel]
            dpg.set_value("vf_selpt",
                          [[p["volt_mv"]], [self.wf(self.vf_sel) / 1000.0]])

            pend = sum(1 for i in self.vf_work
                       if self.vf_work[i] != self.vf_orig[i])
            dpg.set_value(
                "vf_sel_info",
                f"idx {self.vf_sel}   {p['volt_mv']:.2f} mV   "
                f"{self.wf(self.vf_sel)/1000:.0f} MHz   "
                f"delta {self.vf_work[self.vf_sel]/self.vf_freq_div()/1000:+.0f} MHz   |   "
                f"edits pending: {pend}")

    def update_vf_corner(self):
        """Put the SELECTED point in the plot's bottom-right corner, where DPG
        used to print the mouse position. Called per frame, not per redraw: the
        anchor is the corner of the VIEW, so every pan and zoom moves it while
        the curve and the selection stand still."""
        if not dpg.does_item_exist("vf_corner"):
            return
        if (self.vf_sel is None or self.vf_sel not in self.vf_by_idx
                or self.vf_sel not in self.vf_work):
            dpg.configure_item("vf_corner", show=False)
            return
        try:
            x1 = dpg.get_axis_limits("vf_x")[1]
            y0 = dpg.get_axis_limits("vf_y")[0]
        except Exception:
            return
        p = self.vf_by_idx[self.vf_sel]
        txt = (f"idx {self.vf_sel}   {p['volt_mv']:.2f} mV   "
               f"{self.wf(self.vf_sel) / 1000:.0f} MHz   "
               f"delta {self.vf_work[self.vf_sel] / self.vf_freq_div() / 1000:+.0f}")
        # clamped=True keeps the label inside the plot once it is anchored to
        # the corner, so the offset only has to lift it off the axis lines
        if dpg.get_item_label("vf_corner") != txt:
            dpg.configure_item("vf_corner", label=txt)
        if not dpg.is_item_shown("vf_corner"):
            dpg.configure_item("vf_corner", show=True)
        dpg.set_value("vf_corner", (x1, y0))

    SHIFT_MULT = 3          # hold Shift to move 3 bins at a time

    def typing(self):
        """True while a text/number box has focus, so W/A/S/D typed into an
        input box never also retunes the curve."""
        boxes = [f"name_pp{p}" for p in getattr(self, "_power_policies", None) or {}]
        boxes += [f"in_{key}" for key in getattr(self, "_slider_ranges", None) or {}]
        return any(dpg.does_item_exist(t)
                   and (dpg.is_item_focused(t) or dpg.is_item_active(t))
                   for t in ("vcap", "vf_idx", "vf_set", "lock_min", "lock_max",
                             "log", "info", "prof_name", "hr_mv", *boxes))

    def plot_units_per_px(self):
        """(mV per pixel, MHz per pixel) for the V/F plot AS CURRENTLY VIEWED,
        or None before the plot has a size. DPG exposes no plot<->pixel
        transform, so derive one: the axis limits are what the plot's rect
        shows. get_item_rect_size covers the axis labels and tick text as well
        as the data area, so the rect is a few percent too BIG and the returned
        units-per-pixel a few percent too SMALL - which makes every distance
        converted with it read a few percent too LARGE. The grab test is
        therefore slightly STRICTER than its nominal radius, never more
        forgiving, and that is the safe direction for a test whose false
        positive is an unintended edit."""
        try:
            w, h = dpg.get_item_rect_size("vf_plot")[:2]
            x0, x1 = dpg.get_axis_limits("vf_x")[:2]
            y0, y1 = dpg.get_axis_limits("vf_y")[:2]
        except Exception:
            return None
        if w <= 0 or h <= 0 or x1 <= x0 or y1 <= y0:
            return None
        return (x1 - x0) / w, (y1 - y0) / h

    # Grab radius, in pixels before DPI scaling. The dot it aims at is drawn at
    # self.s(6), so this forgives a shaky 4K cursor without reaching the
    # next dot along - VF points are 6.25 mV apart, which is far wider than
    # this at any zoom that shows fewer than ~150 points.
    GRAB_PX = 14

    def nearest_idx(self, volt_mv, freq_mhz):
        """The point the cursor is actually ON, or None if it is on none.

        Voltage alone is not a hit test. The columns are 6.25 mV apart while
        the plot is ~1000 MHz tall, so "nearest by mV" matches a click anywhere
        in a column - empty sky included - and the caller then yanks that point
        to the cursor. Two accidental multi-hundred-MHz edits came from exactly
        that. Distance therefore has to be measured in PIXELS: the two axes'
        units are not comparable, and only the pixel view is what the user is
        aiming at."""
        if not self.vf_points:
            return None
        scale = self.plot_units_per_px()
        if scale is None:
            return None
        xu, yu = scale

        def dpx(p):
            return (abs(p["volt_mv"] - volt_mv) / xu,
                    abs(self.wf(p["idx"]) / 1000.0 - freq_mhz) / yu)

        near = min(self.vf_points, key=lambda p: math.hypot(*dpx(p)))
        # a true RADIUS, which is what the tooltip, the shortcut list and the
        # README all promise. `dx <= r and dy <= r` is a SQUARE, and its corners
        # reach 1.41x the stated distance - a grab the words on screen say is a
        # miss.
        return (near["idx"] if math.hypot(*dpx(near)) <= self.s(self.GRAB_PX)
                else None)

    def on_plot_click(self, sender=None, app_data=None, user_data=None):
        """Left-click ON a dot selects it and begins a drag. A press that lands
        anywhere else is left alone for the plot to pan with.

        EVERY exit that does not take a grab clears the drag state first. A new
        press ends whatever the last one held, and a _drag_idx surviving a MISS
        is the accidental-edit bug the pixel hit test was added to prevent,
        reached by another door: click empty sky, then drag anywhere, and the
        previously grabbed point is yanked to the cursor."""
        if not self.vf_points or not dpg.is_item_hovered("vf_plot"):
            self.end_drag()
            return
        try:
            x, y = dpg.get_plot_mouse_pos()[:2]
        except Exception:
            self.end_drag()
            return
        idx = self.nearest_idx(x, y)
        if idx is None:
            self.end_drag()
            return
        self._drag_idx = idx
        # ONE undo point per grab, taken here rather than in on_plot_drag: the
        # drag callback fires every frame the mouse moves, so snapshotting there
        # would fill the history with sub-pixel steps and make Ctrl+Z useless.
        # A grab that never moves the point leaves a no-op entry, which is
        # cheaper than the alternative and still undoes to the same curve.
        self.push_undo(f"drag idx {idx}")
        # Left now belongs to the pan, so it has to be taken away for the life
        # of the grab or the curve and the view would move together. X2 is a
        # button this app never uses, i.e. a pan that cannot be triggered.
        self.set_pan_button(dpg.mvMouseButton_X2)
        self.vf_select(idx)

    def on_plot_drag(self, sender=None, app_data=None, user_data=None):
        """Move the grabbed dot vertically. Voltage is fixed by the VF table, so
        only Y matters, and it snaps to whole 15 MHz bins."""
        if self._drag_idx is None or not self.vf_points:
            return
        try:
            x, y = dpg.get_plot_mouse_pos()[:2]
        except Exception:
            return
        self.set_work_freq(self._drag_idx, y * 1000.0)
        self.sync_sel_inputs()
        self.vf_redraw()

    def on_plot_release(self, sender=None, app_data=None, user_data=None):
        self.end_drag()

    def set_pan_button(self, button):
        if not dpg.does_item_exist("vf_plot"):
            return
        try:
            dpg.configure_item("vf_plot", pan_button=button)
        except Exception as e:
            self.log_once("panbtn", f"plot pan button: {e}")

    def end_drag(self):
        """The one way out of a dot drag. The pan button is a MODE, not an
        event, so it is restored UNCONDITIONALLY here rather than only when a
        drag was in flight: this handler is registry-wide, so it also catches
        the release that happens outside the plot, and a single missed restore
        would leave the plot permanently unpannable."""
        self._drag_idx = None
        self.set_pan_button(dpg.mvMouseButton_Left)

    def drag_watchdog(self):
        """End a grab whose mouse-up never arrived. This CANNOT live inside
        on_plot_drag, where it used to: DPG's mvMouseDragHandler is
        ImGui::IsMouseDragging(button), which already requires MouseDown[button]
        - so a 'the button is up' test there is false by construction and the
        branch was dead. The case that really strands a grab is focus loss,
        where ImGui clears MouseDown without ever delivering a release; that
        stops the drag handler firing at all, so the check has to run per frame
        instead. Left unfixed, the plot stays permanently unpannable (pan is
        parked on X2 for the life of the grab)."""
        if self._drag_idx is None:
            return
        try:
            down = dpg.is_mouse_button_down(dpg.mvMouseButton_Left)
        except Exception:
            return
        if not down:
            self.end_drag()

    def on_key_move(self, sender=None, app_data=None, user_data=None):
        """W / S nudge the selected dot by one 15 MHz bin (x3 with Shift)."""
        if self.vf_sel is None or not self.vf_points or self.typing():
            return
        mult = self.SHIFT_MULT if dpg.is_key_down(dpg.mvKey_ModShift) else 1
        self.vf_nudge(int(user_data or 1) * self.step_mhz() * mult)

    def on_key_select(self, sender=None, app_data=None, user_data=None):
        """A / D step the selection along the curve (x3 with Shift)."""
        if self.vf_sel is None or not self.vf_points or self.typing():
            return
        mult = self.SHIFT_MULT if dpg.is_key_down(dpg.mvKey_ModShift) else 1
        order = [p["idx"] for p in self.vf_points]
        try:
            pos = order.index(self.vf_sel)
        except ValueError:
            return
        pos = max(0, min(len(order) - 1, pos + int(user_data or 1) * mult))
        self.vf_select(order[pos])

    # ---- hold this point (Ctrl+H) ----------------------------------------- #
    # ---- undo / redo for the working copy --------------------------------- #
    # This is UNDO FOR THE EDITOR, not for the card. It moves the STAGED plan
    # backwards and forwards and never touches hardware - the undo that reaches
    # the GPU is the autosave point Apply takes ('Undo last write'). Keeping the
    # two separate matters: Ctrl+Z after an Apply must not silently re-write the
    # table, which is exactly what a single merged history would do.
    UNDO_MAX = 64

    def push_undo(self, label):
        """Snapshot the working copy before a mutation. Every stage-changing
        operation calls this, so one Ctrl+Z undoes one user action rather than
        one point."""
        self._undo.append((label, dict(self.vf_work)))
        if len(self._undo) > self.UNDO_MAX:
            self._undo.pop(0)
        # A new edit invalidates the redo branch, same as every editor.
        self._redo.clear()

    def _restore_work(self, snap):
        self.vf_work = dict(snap)
        self.sync_sel_inputs()
        self.vf_redraw()

    def vf_undo(self):
        if not self._undo:
            self.log("nothing to undo", None)
            return
        label, snap = self._undo.pop()
        self._redo.append((label, dict(self.vf_work)))
        self._restore_work(snap)
        pend = sum(1 for i in self.vf_work
                   if self.vf_work.get(i) != self.vf_orig.get(i))
        self.log(f"undo: {label} ({len(self._undo)} more) - {pend} edit(s) "
                 f"still staged", None)

    def vf_redo(self):
        if not self._redo:
            self.log("nothing to redo", None)
            return
        label, snap = self._redo.pop()
        self._undo.append((label, dict(self.vf_work)))
        self._restore_work(snap)
        self.log(f"redo: {label} ({len(self._redo)} more)", None)

    def on_key_undo(self, sender=None, app_data=None, user_data=None):
        """Ctrl+Z. Same two guards as Ctrl+H: the registry is window-wide, so a
        bare Z must not fire and neither must Ctrl+Z typed into a number box -
        where it is the text box's own undo and stealing it would be worse than
        not having the shortcut."""
        if self.typing() or not dpg.is_key_down(dpg.mvKey_ModCtrl):
            return
        # Auto-repeat is ON in DPG's key-press handler, so a leaned-on Ctrl+Z
        # would unwind the whole stack in half a second. Rate-limited like the
        # hold toggle - though here the cost is a lost plan, not a driver write.
        now = time.monotonic()
        if now - self._undo_t < self.HOLD_REPEAT_S:
            return
        self._undo_t = now
        if dpg.is_key_down(dpg.mvKey_ModShift):   # Ctrl+Shift+Z = redo
            self.vf_redo()
        else:
            self.vf_undo()

    def on_key_redo(self, sender=None, app_data=None, user_data=None):
        """Ctrl+Y."""
        if self.typing() or not dpg.is_key_down(dpg.mvKey_ModCtrl):
            return
        now = time.monotonic()
        if now - self._undo_t < self.HOLD_REPEAT_S:
            return
        self._undo_t = now
        self.vf_redo()

    HOLD_REPEAT_S = 0.4

    def on_key_hold(self, sender=None, app_data=None, user_data=None):
        """Ctrl+H. The registry is window-wide, so both guards matter: a bare H
        must not pin the clock, and Ctrl+H typed into a number box must not
        either (same rule as W/A/S/D)."""
        if self.typing() or not dpg.is_key_down(dpg.mvKey_ModCtrl):
            return
        # DPG's key-press handler is ImGui::IsKeyPressed(key) with repeat ON, so
        # a key leaned on auto-repeats ~20x/sec after 275 ms. That is what W/S
        # want; here every fire is a driver write, and the repeat would toggle
        # the clock lock on and off twenty times a second. One deliberate press,
        # one toggle.
        now = time.monotonic()
        if now - self._hold_t < self.HOLD_REPEAT_S:
            return
        self._hold_t = now
        self.hold_toggle()

    def lockable_list(self):
        """Graphics clocks nvmlDeviceSetGpuLockedClocks will accept, from the
        TOP memory-clock row - the row lock_gpu_clocks validates against, since
        static['gfx_min'/'gfx_max'] are read from that same row. Cached: it is
        one NVML enumeration per memory state, it cannot change while the driver
        is loaded, and this runs on the UI thread from a keystroke.

        Empty is not cached (`not`, not `is None`): a driver that failed to
        enumerate would otherwise refuse every hold for the rest of the run."""
        if not self._lockable:
            rows = self.gpu.lockable_clocks_by_mem()
            self._lockable = sorted(max(rows, key=lambda r: r[0])[1]) \
                if rows else []
        return self._lockable

    def snap_lockable(self, mhz):
        """Highest lockable clock at or below `mhz`, or None if there is none.
        DOWN only, like every other snap here: a V/F point's frequency is often
        not IN the lockable table at all (this card's curve reaches 2175 MHz
        against a 2160 MHz table), and a request may lose a bin but must never
        gain clock nobody asked for.

        NOT on the Ctrl+H path any more. The hold moved to the V/F point lock,
        which takes a VOLTAGE and lets the hardware resolve it, so there is
        nothing to snap; this stays as the NVML mechanism's own rule, where the
        lockable table is what the request has to land in. Nothing calls it at
        present - kept rather than deleted because the rule is the correct one
        for that mechanism and re-deriving it later would be re-deriving a
        measurement (see 'Lockable clocks are not a ceiling' in README)."""
        below = [c for c in self.lockable_list() if c <= mhz]
        return max(below) if below else None

    def hold_toggle(self):
        if self._clk_lock and self._clk_lock["kind"] == self.LOCK_VF:
            # straight through the Release button's own handler: one release
            # path means the banner and the driver cannot end up disagreeing
            self.release_lock()
        else:
            self.hold_point()

    def hold_point(self):
        """Druta's answer to Afterburner's Ctrl+L curve lock: pin the card
        onto the selected V/F point with the per-domain V/F point lock (NvAPI
        setter 0x39442CFB over the getter 0xE440B867's own buffer).

        This is a VOLTAGE request, not a frequency one, so there is no
        snap-to-a-lockable-clock step here: the hardware resolves the request
        itself, onto the highest point at or below it. The old
        nvmlDeviceSetGpuLockedClocks path is still what the Clocks menu drives,
        but it is the weaker hold - measured on this card, it leaves memory at
        810 MHz on an idle card, where the V/F lock keeps true P0 (mem 7000) at
        ~5% utilisation.

        What the hardware delivers can sit BELOW what was asked for, twice
        over: the request resolves DOWN to a point, and the arbiter then runs
        that point's frequency at the lowest voltage carrying it. So nothing
        here claims the selected point was held - it reads back and reports the
        point the card is really on (see GPU.resolve_vf_point)."""
        if not self.guard():
            return
        if self.vf_sel is None or self.vf_sel not in self.vf_by_idx:
            self.log("hold: no point selected - read the curve first", False)
            return
        idx = self.vf_sel
        p = self.vf_by_idx[idx]
        # the point's own voltage, so the "at or below" rule resolves back onto
        # the point that was picked. Voltage is fixed by the VF table and the
        # editor cannot move it, so unlike the old frequency-based hold this
        # number can never be a staged edit.
        req_mv = p["volt_mv"]
        req_uv = int(round(req_mv * 1000))
        if not self.handover(self.LOCK_VF):
            return
        # Moving an existing hold (Max it on a held card): the old point's raise
        # comes off BEFORE the new lock is set, while the old lock still pins
        # the rail - otherwise the new request would run under the old raise.
        gpu = self.headroom_backend()
        record = gpu.hold_headroom_record() if gpu else None
        if isinstance(record, dict) and abs(record["hold_mv"] - req_mv) > 1e-6:
            if not self.restore_headroom_before_unpin("the new hold"):
                return
        previous = dict(self._clk_lock) if self._clk_lock else None
        owned_domain = previous.get("domain") if previous else None
        try:
            current, error = self.gpu.read_vf_lock_status(domain=owned_domain)
        except Exception as exc:
            current, error = None, str(exc)
        if error:
            self.log(f"hold: cannot choose the current lock domain: {error}", False)
            # an earlier hold still in force may have just lost its raise
            self.sync_hold_headroom(replan=True)
            return
        domain = (owned_domain if owned_domain is not None else
                  current["domain"] if current else VF_LOCK_DOMAIN)
        try:
            ok, m = self.gpu.set_vf_lock(req_uv, domain=domain)
        except Exception as exc:
            ok, m = False, f"V/F hold failed: {exc}"
        if not ok:
            if self.vf_recovery_pending():
                self.set_lock_state({"kind": self.LOCK_VF, "verified": False,
                                     "recovery": True, "req_mv": req_mv,
                                     "domain": domain,
                                     "previous_lock": previous})
            else:
                self.sync_hold_headroom(replan=True)
            self.log(m, False)
            return
        # the driver echoes the REQUEST back, so this read-back proves only
        # that the lock is ours and still in force - which is the thing worth
        # proving on a machine where another tuner may be re-asserting its own
        try:
            st, error = self.gpu.read_vf_lock_status(domain=domain)
        except Exception as exc:
            st, error = None, str(exc)
        if error:
            # The setter confirmed the hold. Losing the next observation is
            # not a release: keep ownership so Release/exit still cleans it up.
            self.set_lock_state({"kind": self.LOCK_VF, "verified": False,
                                 "req_mv": req_mv, "domain": domain})
            self.log(f"hold accepted, but its current state could not be read: {error}. "
                     "Ownership is retained for Release/exit.", False)
            return
        if st is None:
            self.log("hold: the write was accepted but the card now reports no "
                     "V/F lock - something else took it back", False)
            self.set_lock_state(None)
            return
        if st["volt_uV"] != req_uv:
            self.log("hold: another request replaced this window's V/F hold; "
                     "its ownership is no longer claimed", False)
            self.set_lock_state(None)
            return
        # Where the card actually ends up is derived from the curve, because
        # the lock struct cannot say (see GPU.resolve_vf_point). Resolved
        # against the curve the PLOT is showing, not a fresh read, so the
        # banner and the picture agree. The point identity that comes out of
        # this is exact either way - point voltages are fixed on the 6.25 mV
        # grid and never move - but the MHz is only as fresh as the last
        # 'Read curve': the driver re-evaluates the curve with temperature, and
        # a cool card was measured a whole 15 MHz bin above a warm one.
        got = GPU.resolve_vf_point(self.vf_points or [], st["volt_mv"])
        if got is None:
            # only reachable if the curve went empty under us - the request is
            # a point's own voltage, so it normally resolves back onto that
            # point at worst. Fall back to naming what was ASKED for, and say
            # that is what the readout now means.
            self.log(f"held at {st['volt_mv']:.2f} mV, but no point on the curve "
                     f"sits at or below that - the readout below names the "
                     f"point requested, not a point read back", False)
            got = p
        self.set_lock_state({"kind": self.LOCK_VF,
                             "idx": idx, "req_mv": req_mv,
                             "domain": st["domain"],
                             "got_idx": got["idx"], "got_mv": got["volt_mv"],
                             "got_mhz": got["freq_mhz"]})
        if got["idx"] != idx:
            self.log(f"asked for point {idx} @ {req_mv:.2f} mV; the card holds "
                     f"point {got['idx']} @ {got['volt_mv']:.2f} mV "
                     f"({got['freq_mhz']:.0f} MHz) - the highest point at or "
                     f"below the request", None)
        if self.vf_work.get(idx) != self.vf_orig.get(idx):
            self.log(f"note: point {idx} has a staged edit that is not in the "
                     f"card yet - the frequency held is the one the card's "
                     f"curve carries at this voltage", None)
        self.log(f"holding point {got['idx']} @ {got['volt_mv']:.2f} mV = "
                 f"{got['freq_mhz']:.0f} MHz via the V/F point lock on domain "
                 f"{st['domain']}. Ctrl+H releases", True)

    def vf_select(self, idx):
        if not self.vf_points:
            return
        if idx not in self.vf_by_idx:
            # An index the curve does not carry must not be left sitting in the
            # box: it would name one point while the nudge buttons and Set MHz
            # drove the one that is really selected. Put the truth back.
            self.sync_sel_inputs()
            self.log_once("vf_idx", f"idx {idx} is not on this curve - "
                                    f"selection stays on idx {self.vf_sel}")
            return
        self.clear_once("vf_idx")
        self.vf_sel = idx
        self.sync_sel_inputs()
        self.vf_redraw()

    def sync_sel_inputs(self):
        """Keep the index box and the Set-MHz box showing the SELECTED point.
        Without this the boxes read 0 while another point is selected, and
        'Set MHz' would drive the point to the bottom of its range."""
        # membership, not just None: wf() indexes vf_by_idx directly, and this
        # runs from inside vf_read, where a KeyError would abort the rebase.
        if self.vf_sel is None or self.vf_sel not in self.vf_by_idx:
            return
        if dpg.does_item_exist("vf_idx"):
            dpg.set_value("vf_idx", self.vf_sel)
        if dpg.does_item_exist("vf_set"):
            dpg.set_value("vf_set", int(round(self.wf(self.vf_sel) / 1000)))

    def set_work_freq(self, idx, target_khz):
        """Move by whole physical clock bins, stored in raw delta units."""
        step = self.step_khz()
        raw_step = self.vf_delta_step_khz()
        d0 = self.vf_orig[idx]
        lim = GPU.MAX_ABS_DELTA_KHZ
        base_f = int(round(self.vf_by_idx[idx]["freq_mhz"] * 1000))
        # Round half-UP, not Python's round(): round() is half-to-EVEN, so a
        # drag that lands exactly between two bins snaps up or down depending on
        # the parity of the neighbouring bin - the same gesture at two places on
        # the curve moves by different amounts. The plot drag feeds arbitrary
        # floats, so this is live, not theoretical. Same rule as the Tk editor.
        bins = int(math.floor((target_khz - base_f) / step + 0.5))
        if bins > 0:
            bins = min(bins, (lim - d0) // raw_step)
        elif bins < 0:
            bins = max(bins, -((lim + d0) // raw_step))
        self.vf_work[idx] = int(d0 + bins * raw_step)

    def stage_curve_changes(self, changes):
        """Translate planner increments into the existing raw working table.

        Planners use physical frequencies, but carry delta_khz through from
        their input points. Their final column is that raw baseline plus a
        physical increment. Scale only the increment: scaling the whole value
        would double an existing Pascal offset every time another plan stages.
        """
        div = self.vf_freq_div()
        for idx, _v, _o, _n, nd in changes:
            current = self.vf_work[idx]
            self.vf_work[idx] = int(round(current + (nd - current) * div))

    def vf_nudge(self, mhz):
        if self.vf_sel is None or not self.vf_points:
            return
        self.push_undo(f"nudge idx {self.vf_sel} {int(mhz):+} MHz")
        self.set_work_freq(self.vf_sel, self.wf(self.vf_sel) + int(mhz) * 1000)
        self.sync_sel_inputs()
        self.vf_redraw()

    def vf_set_freq(self):
        if self.vf_sel is None or not self.vf_points:
            return
        want_mhz = dpg.get_value("vf_set")
        lo = self.gpu.static.get("gfx_min", 300)
        hi = self.gpu.static.get("gfx_max", 2160)
        if not (lo <= want_mhz <= hi):
            self.log(f"Set MHz: {want_mhz} is outside the supported "
                     f"{lo}-{hi} MHz range", False)
            return
        want = want_mhz * 1000
        base_f = int(round(self.vf_by_idx[self.vf_sel]["freq_mhz"] * 1000))
        grid = self.step_khz()
        bins = int(math.floor((want - base_f) / grid))
        self.push_undo(f"set idx {self.vf_sel} to {want_mhz} MHz")
        self.set_work_freq(self.vf_sel, base_f + bins * grid)
        # write the LANDED frequency back into the box: the request is floored to
        # a bin, so leaving the asked-for number sitting there would make the
        # box disagree with the point it names
        self.sync_sel_inputs()
        self.vf_redraw()
        self.log(f"idx {self.vf_sel}: asked {want/1000:.0f} -> landed "
                 f"{self.wf(self.vf_sel)/1000:.0f} MHz "
                 f"({grid/1000:.4g} MHz grid)")

    def vf_revert(self):
        # Revert is itself undoable: dropping a whole plan by accident is the
        # single most expensive misclick in this editor, and 'Revert' sits one
        # button away from Apply.
        if self.vf_work != self.vf_orig:
            self.push_undo("revert edits")
        self.vf_work = dict(self.vf_orig)
        self._plan_note = None      # the plan it described has just been dropped
        self.clear_hard_ack()       # and so has the thing it authorised
        # the boxes have to follow the working copy back, or Set-MHz still holds
        # the reverted frequency and one click silently re-applies the edit that
        # was just undone
        self.sync_sel_inputs()
        self.vf_redraw()

    @staticmethod
    def curve_top(pts, cap):
        """(top ≤cap, peak) in MHz. ONE definition of both words for every
        message on this tab. They used to be measured in two places under the
        same name 'ceiling' - the planner reports it at the boundary point, one
        VF point PAST the cap, while Apply measured at/below the cap - so the
        same staged plan printed two different MHz numbers and neither line said
        which it meant."""
        top = max((p["freq_mhz"] for p in pts if below_cap(p["volt_mv"], cap)),
                  default=0.0)
        return top, max((p["freq_mhz"] for p in pts), default=0.0)

    # ---- the plan banner (the warning that arrives BEFORE the click) ------- #
    # (head colour, box fill, border) per band. The FILL is the point: colour
    # alone would just make this a fourth coloured status line on a tab that
    # already has three.
    # What plan_h() measures with nothing staged, in UNSCALED pixels (156 px at
    # this desktop's 150%). relayout() hands the plot 0.34 of the height PLUS
    # this, then serves the banner out of that pot first - so at idle the split
    # is exactly what it always was, and every line the banner grows comes off
    # the plot instead of off the bottom of the page. Not measured live, because
    # the thing being asked is "how tall is this box when it has nothing to say",
    # which cannot be measured while it is saying something.
    PLAN_H_IDLE = 104

    PLAN_BANDS = {
        "idle": (DIM, (32, 35, 42, 255), (72, 78, 92, 255)),
        "warn": (WARN, (58, 44, 10, 255), WARN),
        "bad": (BAD, (66, 20, 20, 255), BAD),
    }

    def plan_theme(self, bg, border):
        with dpg.theme() as th:
            with dpg.theme_component(dpg.mvChildWindow):
                dpg.add_theme_color(dpg.mvThemeCol_ChildBg, bg)
                dpg.add_theme_color(dpg.mvThemeCol_Border, border)
                dpg.add_theme_style(dpg.mvStyleVar_ChildBorderSize, self.s(2))
                dpg.add_theme_style(dpg.mvStyleVar_WindowPadding,
                                    self.s(12), self.s(8))
        return th

    def plan_wrap(self):
        try:
            W = dpg.get_viewport_client_width()
        except Exception:
            W = 0
        # wider inset than the page's own wrap: this text is inside a padded,
        # bordered box, so wrapping it at the page width would clip the tail
        return max(self.s(300), W - self.s(80))

    def plan_h(self):
        """Measured height of the plan banner, the way tile_height measures a
        tile. The text is rebuilt on every edit and it wraps, so a fixed height
        would either clip the peak-lowering warning - the one line in this app
        that must never go unread - or leave a slab of empty colour under a
        single short line."""
        wrap = self.plan_wrap()
        lh = self.text_h("Ag", "ui") or self.s(19)
        # generous: get_text_size can read a hair short, and this box is the one
        # place in the app where a few pixels of over-measure costs nothing and
        # an under-measure hides a warning
        h = self.s(30)          # window padding + border, top and bottom
        for tag, font in (("vf_plan_head", "big"), ("vf_plan_body", "ui"),
                          ("vf_plan_reset", "ui")):
            if not dpg.does_item_exist(tag):
                continue
            fallback = self.s(31) if font == "big" else lh
            txt = dpg.get_value(tag) or "Ag"
            h += (self.text_h(txt, font, wrap) or fallback) + self.s(5)
        return int(h)

    # unscaled, and measured rather than guessed for the part that wraps: the
    # checkbox row plus the floor/target/button row, which do not.
    HARD_BLOCK_ROWS = 70

    def hard_block_h(self):
        """Vertical cost of the gated hard-de-flatten block, or 0 while its
        header is collapsed. It sits ABOVE the plot, so an open header pushes
        everything under it down - including 'Apply to GPU', which is the one
        thing that may not go off screen while the banner above it is warning
        about a plan. Same treatment as the banner, then: the plot pays."""
        # A CHILD's visibility, not dpg.is_item_toggled_open(): that flag tracks
        # the user's click and stays False when the header is opened any other
        # way (measured - configure_item(default_open=True) opens the header and
        # leaves toggled_open False). is_item_visible on something inside it
        # answers the question actually being asked, which is whether this block
        # is on the page. It also reads False while another TAB is in front,
        # which is harmless: the plot is not on screen then either, and the next
        # relayout tick (4 Hz) sizes it correctly the moment Control comes back.
        if not (dpg.does_item_exist("hdf_warn")
                and dpg.is_item_visible("hdf_warn")):
            return 0
        return ((self.text_h(dpg.get_value("hdf_warn") or "Ag", "ui",
                             self.plan_wrap()) or self.s(60))
                + self.s(self.HARD_BLOCK_ROWS))

    def size_plan_banner(self):
        """Re-wrap and re-measure. Called from relayout (the window changed
        width) AND from update_plan_banner (the text changed): at 4 Hz the
        relayout tick alone would leave a freshly grown warning clipped for a
        quarter second, which is a quarter second in which the box is lying."""
        if not dpg.does_item_exist("vf_plan"):
            return
        wrap = self.plan_wrap()
        for tag in ("vf_plan_head", "vf_plan_body", "vf_plan_reset"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, wrap=wrap)
        dpg.configure_item("vf_plan", height=self.plan_h())

    def apply_plan(self):
        """Exactly what 'Apply to GPU' would write RIGHT NOW, or None when
        nothing is staged. ONE computation with two consumers - the banner that
        has to be true before the click, and the log receipt written at the
        click - so the description the user acted on and the description in the
        log can never be two different plans."""
        if not self.vf_points:
            return None
        changed = {i: self.vf_work[i] for i in self.vf_work
                   if self.vf_work[i] != self.vf_orig[i]}
        if not changed:
            return None
        cap = float(dpg.get_value("vcap"))
        wpts = self.work_pts()
        top, peak = self.curve_top(wpts, cap)
        _hw_top, hw_peak = self.curve_top(self.vf_points, cap)
        _pk, pidx, pmv, npk = GPU.peak_info(wpts, cap)
        # A plan that drags the peak DOWN (a cap that landed in the low-voltage
        # floor levels the whole upper curve onto it) otherwise reads exactly
        # like a raise - it was the case Tk's confirm dialog existed to catch.
        # A ramp and a hard de-flatten are described by the SAME four words as
        # any other edit - point count, top ≤cap, peak, park - and every one of
        # them reads as good news: the ramp raises all four, and a hard
        # de-flatten's park point moving to 800 mV looks like a triumph rather
        # than a claim about the user's soldering. The note carries what those
        # words cannot - the floor cost, the sub-floor cascade, the mod.
        note = self._plan_note or {}
        return {
            "changed": changed,
            "note": note.get("text", ""),
            "note_hard": bool(note.get("hard")),
            "lowers_peak": peak < hw_peak,
            "warn": (f"WARNING: this LOWERS the curve's peak from "
                     f"{hw_peak:.0f} to {peak:.0f} MHz. "
                     if peak < hw_peak else ""),
            "text": (f"{len(changed)} edited point(s): top ≤{cap:.0f} mV "
                     f"becomes {top:.0f} MHz, peak {peak:.0f} MHz held by "
                     f"{npk} point(s), the card parks at idx {pidx} @ "
                     f"{pmv:.2f} mV"),
        }

    def update_plan_banner(self):
        """Say what the NEXT click on Apply does, continuously. This is the
        whole exchange for single-click Apply: the summary that used to arrive
        with the first of two presses is now on screen before either."""
        if not dpg.does_item_exist("vf_plan_head"):
            return
        plan = self.apply_plan()
        pending = len(plan["changed"]) if plan else 0
        if plan is None:
            band = "idle"
            head = "APPLY TO GPU  ·  nothing staged"
            body = ("Drag a dot, nudge with W/S, Set MHz, De-flatten or Hard "
                    "de-flatten, and this box says exactly what one click on "
                    "'Re-phase and apply V/F curve to GPU' will write - before "
                    "the click, not after it. That click also re-phases the "
                    "table afterwards, which is usually a no-op and is lossy "
                    "when it is not.")
        else:
            # A hard de-flatten is red for the same reason a peak-lowering plan
            # is: both are one click away from a result the user did not want.
            # It does not displace the peak warning - that one names a change
            # to the curve, this one names a prerequisite outside the computer
            # - so lowers_peak keeps the headline and the note is printed
            # either way.
            band = "bad" if (plan["lowers_peak"] or plan["note_hard"]) else "warn"
            head = ("APPLY TO GPU  ·  ONE CLICK LOWERS THE PEAK"
                    if plan["lowers_peak"] else
                    "APPLY TO GPU  ·  HARD DE-FLATTEN - WITHOUT THE VOLTAGE "
                    "MOD THIS WILL CRASH" if plan["note_hard"] else
                    "APPLY TO GPU  ·  ONE CLICK WRITES THIS")
            # The undo-point sentence is the pre-click half of the bargain that
            # bought single-click Apply, so it may only promise what the click
            # really delivers: the snapshot is ATTEMPTED first, and if it comes
            # back without the delta table (or not at all) the status line
            # below says so in red and the write still goes ahead. Promising a
            # restore here that autosave_before then could not take would be
            # the one lie this box cannot afford.
            body = (plan["warn"] + "Writes " + plan["text"]
                    + ".\n"
                    + (plan["note"] + "\n" if plan["note"] else "")
                    + "An undo point is taken immediately before the write "
                      "and Profiles > Undo last write puts this state back - "
                      "unless the status line reports that the snapshot came "
                      "back incomplete, in which case the write still happens "
                      "and the curve is NOT recoverable from it. Zeroing the "
                      "table is always available via 'Reset curve to stock' "
                      "or a reboot.")
        reset = (f"'Reset curve to stock' is one click too: it zeroes all "
                 f"{self.n_vf_rows()} deltas back to the factory curve and "
                 f"discards {pending} staged edit(s).")
        dpg.set_value("vf_plan_head", head)
        dpg.set_value("vf_plan_body", body)
        dpg.set_value("vf_plan_reset", reset)
        # re-theme only on a band change, same reason as the bars and the
        # domain deltas: rebinding a theme every frame is pure churn, and this
        # runs from vf_redraw, i.e. on every frame of a drag
        if self._plan_band != band:
            self._plan_band = band
            dpg.configure_item("vf_plan_head", color=self.PLAN_BANDS[band][0])
            if band in self._plan_themes:
                dpg.bind_item_theme("vf_plan", self._plan_themes[band])
        self.size_plan_banner()

    def vf_apply(self, autosave=True):
        """ONE CLICK. The plan banner directly above this button has been
        saying what the click writes for as long as the edits have existed
        (update_plan_banner), and autosave_before makes the write recoverable -
        which is strictly more than the press-again arm gave, since that only
        described the plan once the user had already committed to pressing."""
        if not self.vf_applicable():
            return
        if not self.guard() or not self.vf_points:
            return
        # RE-PHASE THE STAGED DELTAS, BEFORE PLANNING, so exactly one write
        # happens and the plan describes what that write contains. Doing it
        # after the write (as this did briefly) meant two writes and a banner
        # that had promised the first one.
        #
        # Normally there is nothing to do: set_work_freq moves deltas by whole
        # grid bins, so anything edited here already shares a phase. What does
        # not is the CORE OFFSET slider - it lands in this same table in whole
        # MHz, and on GP102 a +64 MHz offset is 64000 kHz against a 12657 kHz
        # grid. Those arrive in the working copy through Read curve, so they are
        # points the user never touched, which is why this is logged loudly
        # rather than folded silently into the plan.
        rp, _ph = GPU.compute_rephase(dict(self.vf_work),
                                      self.vf_delta_step_khz())
        if rp:
            for i, d in rp.items():
                self.vf_work[i] = int(d)
            self.vf_redraw()
            self.log(f"re-phased {len(rp)} off-phase point(s) (idx "
                     f"{sorted(rp)}) onto one "
                     f"{self.step_khz()/1000:.4g} MHz phase before writing - "
                     f"rounded DOWN, so this is more than the banner above "
                     f"described", None)
        plan = self.apply_plan()
        if plan is None:
            self.log("no edits to apply")
            return
        changed = plan["changed"]
        predicted = {i: self.wf(i) for i in changed}
        # `autosave` is False only for oc_max, which already took a point
        # covering the three knobs it moved first. Taking a second one here
        # would make it the NEWEST, and "Undo last write" reads the newest -
        # so one press would restore the curve while leaving fan, power and
        # voltage maxed, which is exactly what the button promised not to do.
        if autosave:
            self.autosave_before("vf-apply")
        # the log is the only receipt a write leaves anywhere in the app, so
        # the plan goes into it at the moment of commit as well as standing in
        # the banner beforehand - and it lands directly under the undo point
        # that would take it back
        # the planner's note goes into the receipt as well as the banner: a
        # hard de-flatten applied to a card with no voltage mod crashes it, and
        # the log is the only record that survives to say what was written and
        # on what assumption about the hardware it was written
        self.log(plan["warn"] + "writing " + plan["text"]
                 + (". " + plan["note"] if plan["note"] else ""),
                 False if (plan["lowers_peak"] or plan["note_hard"]) else None)
        ok, m = self.gpu.apply_vf_deltas(changed)
        self.report((ok, m))
        if not ok:
            return
        pts, err = self.gpu.read_vf_curve()
        if err:
            # Re-read failed AFTER a successful write: advance BOTH baselines
            # together, or the frequency anchor goes stale while the delta
            # baseline moves and wf() stops describing the hardware. The curve
            # on screen is now predicted, not measured - say so.
            self.log(f"post-write curve re-read failed: {err} - displayed "
                     f"values are predicted, not measured", False)
            for i, f in predicted.items():
                self.vf_by_idx[i]["freq_mhz"] = f / 1000.0
            self.vf_orig = dict(self.vf_work)
            self.vf_redraw()
            return
        actual = {p["idx"]: int(round(p["freq_mhz"] * 1000)) for p in pts}
        bad = {i for i in predicted if i in actual and actual[i] != predicted[i]}
        if bad:
            i0 = next(iter(bad))
            self.log(f"{len(bad)}/{len(predicted)} point(s) landed off "
                     f"prediction (idx {i0}: predicted "
                     f"{predicted[i0]/1000:.0f}, hardware "
                     f"{actual[i0]/1000:.0f} MHz) - clamped, or another tool "
                     f"is writing this table", False)
        # (the phase correction happened BEFORE the write, at the top of this
        # method, so there is nothing to do here and only one write occurred)
        # rebase on the points just read, not on a third NVAPI round trip: two
        # back-to-back curve reads stall the UI thread, and the second one could
        # return something the prediction check above never saw
        self.vf_read(force=True, pts=pts)

    def vf_deflatten(self):
        """Stage the de-flatten plan onto the working copy - PREVIEW only.
        Nothing reaches the GPU until Apply to GPU. This restores the
        look-before-you-write step the Tk build had as a confirm dialog."""
        if not self.vf_applicable():
            return
        if not self.vf_points:
            self.log("read the curve first", False)
            return
        pts = self.work_pts()
        cap = dpg.get_value("vcap")
        gmax = self.gpu.static.get("gfx_max")
        # the planner's own before/after pair is dropped on purpose: `before` is
        # measured at/below the cap and `after` at the boundary point one past
        # it, so printing them as one "ceiling" was two numbers under one word.
        # Everything below is measured off the curve, by curve_top, exactly as
        # the Apply confirmation measures it.
        ch, _cb, _ca, meta = GPU.compute_deflatten(
            pts, cap, max_khz=(gmax * 1000 if gmax else None),
            step_khz=self.step_khz())
        if not ch:
            # Three states land here and only ONE is good news. compute_deflatten
            # returns boundary_idx None when the cap matched no point at all, and
            # unique False when a point below already holds the hardware max -
            # logging either in green reads as "the curve is already optimal"
            # when it means the plan could not be made.
            b = meta.get("boundary_idx")
            if b is None:
                lo = min(p["volt_mv"] for p in pts)
                self.log(f"cap {cap:.0f} mV is below every point on this curve "
                         f"(lowest is {lo:.2f} mV) - nothing matched, no plan",
                         False)
            elif not meta.get("unique", True):
                # Reaching here now means BOTH routes are blocked - the boundary
                # cannot be raised (hardware max) and nothing below it could be
                # lowered either. That used to be the common case; since
                # compute_deflatten learned to lower the shadowing points it is
                # a genuine dead end rather than a missing feature.
                self.log(f"idx {b} cannot be made the unique top: it is at the "
                         f"hardware max and the points shadowing it cannot be "
                         f"lowered either", False)
            else:
                self.log(f"idx {b} is already the unique top at "
                         f"\u2264{cap:.0f} mV - nothing to do", True)
            return
        top_before, peak_before = self.curve_top(pts, cap)
        self.push_undo("limited de-flatten")
        self.stage_curve_changes(ch)
        self.sync_sel_inputs()
        self.vf_redraw()
        top_after, peak_after = self.curve_top(self.work_pts(), cap)
        note = (" (clamped at hw max)" if meta.get("clamped") else "")
        lowered = meta.get("lowered") or 0
        if lowered:
            # The boundary was already at the hardware maximum, so it was made
            # unique by lowering what shadowed it rather than by raising it.
            # Say which happened: one costs nothing at the park point, the other
            # is an overclock, and they should not read the same in the log.
            note += (f" - the boundary was already at the hardware max, so "
                     f"{lowered} shadowing point(s) below it were LOWERED by "
                     f"{meta.get('lowered_by_mhz', 0):.0f} MHz instead of "
                     f"raising it")
        if not meta.get("unique", True):
            note += (" - a point below is already at the max clock and could "
                     "not be lowered either, so the top cannot be made unique")
        # The top ≤cap says nothing about the points ABOVE the boundary, which
        # are all levelled onto the boundary's new value. A cap that lands in
        # the low-voltage floor therefore reads as a tidy +15 MHz while dragging
        # the whole upper curve down to floor clock - the one plan the Tk dialog
        # existed to catch. Report the PEAK too: if the plan pulls it down, say
        # so, and do not colour it green.
        down = peak_after < peak_before
        self.log(f"staged: idx {meta.get('boundary_idx')} (the boundary point "
                 f"past {cap:.0f} mV) becomes the unique top - peak "
                 f"{peak_before:.0f} -> {peak_after:.0f} MHz, top ≤{cap:.0f} mV "
                 f"{top_before:.0f} -> {top_after:.0f} MHz, {len(ch)} point(s) "
                 f"changed" + note
                 + (f" - WARNING: this pulls the curve's PEAK down from "
                    f"{peak_before:.0f} to {peak_after:.0f} MHz. Check the cap "
                    f"line on the plot; 'Revert edits' drops the plan" if down
                    else " - press 'Re-phase and apply V/F curve to GPU' to write"),
                 not down)

    def vf_ramp(self, sender=None, app_data=None, user_data=None):
        """Stage a strictly-increasing ramp onto the working copy - PREVIEW
        only, exactly like De-flatten: nothing reaches the GPU until Apply. See
        GPU.compute_ramp for the reasoning and the measured step table.

        This is the tool for throttling that is going to happen anyway: it gives
        a descending card fine-grained operating points to walk down through.
        `Hard de-flatten` (vf_hard_deflatten) is the opposite transform for the
        opposite problem - throttling that should not happen at all."""
        if not self.vf_applicable():
            return
        if not self.vf_points:
            self.log("read the curve first", False)
            return
        lo = float(dpg.get_value("rfloor"))
        cap = float(dpg.get_value("vcap"))
        pts = self.work_pts()
        # gfx_max belongs to NVML's supported-clock list, not to the V/F
        # delta table. Using it here pins a stock Pascal ramp at 1911 MHz
        # and leaves Max it with no curve edits. Plan from the current curve
        # and the voltage band; the normal V/F write checks still apply.
        ch, _cb, _ca, meta = GPU.compute_ramp(
            pts, lo, cap, step_khz=self.step_khz())
        if not ch:
            # Two ways to get here and only one is good news, same distinction
            # de-flatten draws: an empty band is a bound that matched nothing,
            # not a curve that is already a ramp.
            if not meta.get("rungs"):
                self.log(f"no curve points between {lo:.2f} and {cap:.2f} mV - "
                         f"the floor is above the cap, or both bounds sit off "
                         f"this curve; nothing to plan", False)
            else:
                self.log(f"{meta['rungs']} point(s) from {meta['lo_mv']:.2f} to "
                         f"{meta['cap_mv']:.2f} mV: no whole-bin changes needed "
                         f"for this ramp - nothing to apply", True)
            return
        self.push_undo("de-flatten")
        self.stage_curve_changes(ch)
        self.sync_sel_inputs()

        # Written TIGHT, and that is a constraint rather than a style: the
        # banner measures itself and grows, and a note long enough to push
        # 'Apply to GPU' below the fold has defeated the reason the banner sits
        # between the plot and the button. The full version of the hard-mod
        # explanation lives in the button's tooltip and in the README; what is
        # here is what must be read without hovering anything.
        cost = meta["floor_cost_mhz"]
        # `rungs` is what was asked for, `delivered` is what the card will run:
        # the driver reshapes the evaluated curve and the delta table cannot show
        # it (GPU.evaluate_curve_law). Quoting only the first would be quoting
        # the one number that is not the point of the feature.
        band = (f"{meta['rungs']} rungs → {meta['delivered']} distinct "
                f"operating points, {meta['lo_mv']:.2f} → "
                f"{meta['cap_mv']:.2f} mV, top {meta['top_mhz']:.0f} MHz")
        # Dropped rungs are not a failure and must not read as one: the band was
        # wider than the headroom, and the alternative to dropping them was
        # emitting rungs the driver would have flattened onto one value.
        if meta.get("dropped_rungs"):
            band += (f"\n{meta['dropped_rungs']} lower rung(s) dropped - "
                     f"{meta['dropped_reason']}. They keep their stock values, "
                     f"which are already increasing.")
        # The floor is the one number the generic banner cannot reach: it talks
        # about the top ≤cap, the peak and the park point, all of which a ramp
        # RAISES. A clipped ramp pays for that at the bottom of the band, and
        # that is the price the owner has to see before the click, not after.
        if cost > 0:
            floor_txt = (f"Top clipped at the {meta['top_mhz']:.0f} MHz hw max, "
                         f"so the floor pays: {meta['lo_mv']:.2f} mV drops "
                         f"{meta['floor_before_mhz']:.0f} → "
                         f"{meta['floor_after_mhz']:.0f} MHz (-{cost:.0f})")
            if meta.get("shadowed"):
                floor_txt += (f" - below the untouched point under the band "
                              f"({meta['under_band_mhz']:.0f} MHz), so the "
                              f"driver raises the bottom {meta['shadowed']} "
                              f"rung(s) onto it and they arrive as ONE flat")
        else:
            # The ramp starts at the floor's current frequency and raises
            # later points only where whole-bin spacing needs more clock.
            floor_txt = (f"The floor keeps its "
                         f"{meta['floor_after_mhz']:.0f} MHz at "
                         f"{meta['lo_mv']:.2f} mV")
        # The one thing that can ask the rail for something OUTSIDE the band. The
        # ramp alone never causes it - its floor never rises above the frequency
        # that point already had - but a hand-drag that pulled a point under the
        # floor down leaves a gap wider than the driver tolerates, and the write
        # then pulls that point back up. It is the hazard the "leave everything
        # below the floor alone" rule exists to avoid, so it is named.
        if meta.get("lifted_below"):
            floor_txt += (f". {meta['lifted_below']} point(s) BELOW the floor "
                          f"get dragged up too (max +{meta['lift_max_mhz']:.0f} "
                          f"MHz): the driver allows at most 45 MHz between "
                          f"neighbouring points, so the curve under the band is "
                          f"pulled up to meet it - more clock at LOWER voltages "
                          f"than the band asked for")
        note = (f"RAMP - {band}. {floor_txt}. Every rung asks more clock at "
                f"its voltage than stock did - the granularity fix and the "
                f"overclock are one edit, so each rung has to be stable.")
        self.stage_note(note, hard=False)
        if not meta.get("unique", True):
            self.log(f"idx {meta['cap_idx']} does not become the lowest-voltage "
                     f"peak: other curve points still "
                     f"limit where the card parks", False)
        # BRIEF, and not the note. log() mirrors its last line into vf_status,
        # which sits ABOVE the plot and wraps - so logging the full note pushed
        # the plot, the banner and 'Apply to GPU' a hundred pixels down the page
        # to say a second time what the banner is already saying, permanently,
        # right above the button. The note goes in the log at the moment of the
        # WRITE (vf_apply), where a permanent receipt is the point.
        self.log(f"staged: {band}, {len(ch)} point(s) changed"
                 + (f", floor -{cost:.0f} MHz" if cost > 0 else "")
                 + (f", bottom {meta['shadowed']} rung(s) will be flattened by "
                    f"the driver" if meta.get("shadowed") else "")
                 + " - read the plan box above before pressing Apply")

    def stage_note(self, note, hard):
        """Hand a freshly staged plan's note to the banner. ONE place, because
        both transforms need the same two things done to it and one of them is a
        safety property.

        STICKY HARD. Staging a ramp on top of a hard de-flatten does not unstage
        the flat top underneath it - it is still in the working copy and still in
        what one click on Apply would write - so a later, tamer note must not be
        allowed to take the red away."""
        still_hard = hard or bool((self._plan_note or {}).get("hard"))
        if still_hard and not hard:
            note += (" A HARD DE-FLATTEN IS STILL STAGED UNDERNEATH THIS and "
                     "Apply writes both: 'Revert edits' is what drops it.")
        self._plan_note = {"text": note, "hard": still_hard}
        self.vf_redraw()          # rebuilds the banner from _plan_note

    def vf_hard_deflatten(self):
        """Stage a HARD DE-FLATTEN - PREVIEW only, like every other planner here.
        See GPU.compute_hard_deflatten for the mechanism and the measured
        cascade; this method is the gate and the explanation.

        THE OPPOSITE OF THE RAMP. `Ramp ≤ cap` removes flats so a throttling card
        has fine steps to descend through. This builds the biggest flat it can -
        every point at or above the floor set to one frequency - because the
        arbiter runs the LOWEST voltage of a peak-frequency flat run, so the card
        then parks AT the floor. Not performance through granularity: DECEIVING
        THE POWER ESTIMATOR, so the throttling never starts.

        THE GATE IS A CHECKBOX, NOT A TOOLTIP, and it is read here rather than
        cached anywhere: a tooltip is something a user can decline to read, and
        what is being acknowledged is a fact about their soldering iron that no
        amount of software can check. Without the mod the card really is at the
        floor voltage, the flat top demands clocks it cannot hold, the shape-law
        cascade demands high clocks hundreds of millivolts further down, and the
        driver crashes.

        THE CASCADE IS THE THING TO SHOW. "Nothing below the floor is written" is
        true and it is not the same claim as "nothing below the floor changes":
        the 45 MHz shape law drags 16 points below an 800 mV floor upward, as far
        down as 700.00 mV, worst case 1530 -> 1965 MHz - with no delta written to
        any of them. That belongs in front of the user before the click, not in a
        post-mortem, so it goes in the staged plan."""
        if not self.vf_applicable():
            return
        if not self.vf_points:
            self.log("read the curve first", False)
            return
        if not dpg.get_value("hdf_ack"):
            self.log("hard de-flatten refused: tick the hardware-mod "
                     "acknowledgement first. This mode only does anything on a "
                     "card whose core rail is driven externally with `refin_adj` "
                     "(or the equivalent circuit) dead - on any other card it "
                     "demands clocks the real 800 mV cannot hold and crashes the "
                     "driver.", False)
            return
        floor = float(dpg.get_value("hdf_floor"))
        target = int(dpg.get_value("hdf_target"))
        pts = self.work_pts()
        ch, before, after, meta = GPU.compute_hard_deflatten(
            pts, floor, target * 1000, step_khz=self.step_khz())
        if not ch:
            if not meta.get("n_flat"):
                self.log(f"no curve points at or above {floor:.2f} mV - nothing "
                         f"to flatten", False)
            else:
                self.log(f"every point at or above {meta['floor_mv']:.2f} mV is "
                         f"already at {meta['target_mhz']:.0f} MHz - nothing to "
                         f"do", True)
            return
        self.push_undo("hard de-flatten")
        self.stage_curve_changes(ch)
        self.sync_sel_inputs()

        park = (f"the card parks at idx {meta['park_idx']} @ "
                f"{meta['park_mv']:.2f} mV / {meta['park_mhz']:.0f} MHz")
        if not meta["parks_at_floor"]:
            # The one way this plan silently misses: a target low enough that an
            # untouched point below the floor still holds the peak takes the park
            # point with it, and the GPU is then told a voltage nobody chose.
            park += (f", NOT at the {meta['floor_mv']:.2f} mV floor - the target "
                     f"is too low, a point below the floor still holds the peak. "
                     f"Raise the target")
        cascade = ""
        if meta["lifted_below"]:
            cascade = (f" The driver then drags {meta['lifted_below']} point(s) "
                       f"BELOW the floor up with it, as far down as "
                       f"{meta['lift_lowest_mv']:.2f} mV, worst case "
                       f"+{meta['lift_max_mhz']:.0f} MHz - no delta is written to "
                       f"any of them (45 MHz max step, shape law), so this asks "
                       f"the rail for high clocks well under the floor.")
        note = (f"HARD DE-FLATTEN - {meta['n_flat']} point(s) at or above "
                f"{meta['floor_mv']:.2f} mV flattened onto ONE frequency, "
                f"{meta['target_mhz']:.0f} MHz, so {park}. NEEDS THE EXTERNAL "
                f"VOLTAGE MOD: the GPU will believe it is at "
                f"{meta['floor_mv']:.2f} mV and compute low power from that "
                f"belief, which is the entire point - without the mod it really "
                f"IS at {meta['floor_mv']:.2f} mV and this crashes it."
                + cascade)
        self.stage_note(note, hard=True)
        self.log(f"staged: hard de-flatten, {len(ch)} point(s) changed, "
                 f"{meta['n_flat']} flat at {meta['target_mhz']:.0f} MHz from "
                 f"{meta['floor_mv']:.2f} mV, park idx {meta['park_idx']} @ "
                 f"{meta['park_mv']:.2f} mV"
                 + (f", +{meta['lifted_below']} point(s) dragged up below the "
                    f"floor" if meta["lifted_below"] else "")
                 + " - read the plan box above before pressing Apply", False)

    def vf_rephase(self):
        """Stage a phase correction onto the WORKING COPY - preview only, like
        every other planner here.

        It used to write the HARDWARE deltas immediately, and refuse whenever an
        edit was staged. Both were wrong way round: the staged deltas are the
        ones about to be written, so they are the ones whose phases have to
        agree, and re-phasing what the card currently holds while a plan sits on
        top of it corrects a curve that is about to be replaced. With nothing
        staged the working copy IS the hardware, so the no-edit case still does
        what it always did - it just goes through Apply like everything else."""
        if not self.vf_applicable():
            return
        if not self.vf_points:
            self.log("read the curve first", False)
            return
        gm = self.step_khz() / 1000.0
        changes, _phase = GPU.compute_rephase(dict(self.vf_work),
                                              self.vf_delta_step_khz())
        if not changes:
            self.log(f"all {len(self.vf_work)} staged deltas already share one "
                     f"{gm:.4g} MHz phase - nothing to do", True)
            return
        self.push_undo("re-phase")
        for i, d in changes.items():
            self.vf_work[i] = int(d)
        self.sync_sel_inputs()
        self.vf_redraw()
        # Still the lossy one, and saying so matters more now that it stages:
        # the rounding is visible on the plot before the write instead of being
        # discovered in the log after it.
        self.log(f"staged: re-phase, {len(changes)} off-phase point(s) "
                 f"(idx {sorted(changes)}) rounded DOWN onto one {gm:.4g} MHz "
                 f"phase - press the green Apply to write", None)

    def vf_reset(self):
        """Zeroing every delta only moves the card toward stock, but it is still
        a full table write AND it re-reads with force=True, which throws
        staged edits away. ONE CLICK, like Apply: the plan banner above states
        both consequences continuously, and autosave_before makes even the
        discarded edits recoverable. 'Reset all to stock' is the one that still
        arms - it drops every knob at once, not just this table. Behind the
        unlock gate like every other write."""
        if not self.vf_applicable():
            return
        if not self.guard():
            return
        pending = sum(1 for i in self.vf_work
                      if self.vf_work.get(i) != self.vf_orig.get(i))
        self.autosave_before("vf-reset")
        self.log(f"zeroing all {self.n_vf_rows()} V/F deltas back to the "
                 f"factory curve, discarding {pending} staged edit(s)", None)
        ok, m = self.gpu.reset_vf_curve()
        self.report((ok, m))
        if ok:
            self.vf_read(force=True)

    # ====================================================================== #
    #  DEVICE REPORT                                                         #
    # ====================================================================== #
    def lockable_summary(self):
        """The lockable-clock table is per memory clock, not one range. The
        Device tab reports the top-mem row, which hides that; spell it out."""
        rows = self.gpu.lockable_clocks_by_mem()
        if not rows:
            return "        (driver did not enumerate them)"
        return "\n".join(
            f"        mem {m:>5} MHz -> {len(g):>3} clocks, {g[0]}-{g[-1]} MHz"
            for m, g in rows)

    def device_report(self):
        """Everything the RUNNING program knows that a README cannot state:
        per-card, per-driver values read back from NVAPI/NVML at startup. This
        is what belongs in a bug report, so it is built as one pasteable block.

        The hardware explanations that used to live here (quantisation, phase,
        the arbiter rule, the footgun list) moved to docs/. They were
        duplicated prose, and the two copies had already drifted apart."""
        st = self.gpu.static
        cr, mr = st.get("core_off_range"), st.get("mem_off_range")
        return f"""Druta {__version__} - device report

Device : {st.get('name')}
Driver : {st.get('driver')}     VBIOS : {st.get('vbios')}
Memory : {st.get('mem_type')} (id {st.get('mem_type_id','?')}), true-clock divisor {st.get('mem_div')}
Offsets: core {cr} (MHz, 1:1)   mem {mr} (NVML units)   [min, max, applied now]
Power  : {st.get('pl_min_mw','?')}..{st.get('pl_max_mw','?')} mW, default {st.get('pl_def_mw','?')}
Lockable clocks: {st.get('gfx_min','?')}-{st.get('gfx_max','?')} MHz
    nvmlDeviceGetSupportedGraphicsClocks at the TOP memory clock. These are
    the only values SetGpuLockedClocks accepts - NOT a boost ceiling. The
    V/F curve is a separate mechanism (floor((base+delta)/15)*15) and is
    never checked against this list, so the card can and does run above it.
    The list also shrinks with the memory clock on this card:
{self.lockable_summary()}
Backend: {self.gpu.status_line()}

Current-policy diagnostics:
{json.dumps(getattr(self.gpu, 'current_limit_diagnostics', lambda: {})(), indent=2, default=str)}

CAUTION
    The core/mem offset sliders and the V/F curve are the SAME delta table,
    and Afterburner writes it too - drive clocks from ONE tool at a time.

See docs/README.md for the clock-quantisation and phase rules, the two-knob
voltage mechanism, what is reversible, and the footguns this tool
deliberately does not put behind a button."""

    def copy_device_report(self):
        try:
            dpg.set_clipboard_text(self.device_report())
            self.log("device report copied to clipboard", ok=True)
        except Exception as e:
            self.log(f"clipboard unavailable: {e}", ok=False)

    # ====================================================================== #
    #  PROFILES                                                              #
    # ====================================================================== #
    def write_tuning_action(self, kind, value, writer, *, index=None):
        """Save the selected request before an ordinary control write."""
        with self.gpu._lock:
            try:
                if kind == "power":
                    state = profiles.capture_power_action(self.gpu)
                    # A same-number action can still add/remove a session pin.
                    same = False
                elif kind == "fan":
                    state = profiles.capture_fan(self.gpu)
                    missing = profiles.incomplete(state)
                    if missing:
                        raise ValueError("; ".join(missing))
                    fans = state["fan_control_state"]["fans"]
                    same = all(not row["manual"] if value is None else
                               row["manual"] and row["level"] == value for row in fans)
                else:
                    state = profiles.capture_tuning_action(self.gpu, kind, index)
                    data = state["tuning_action"]
                    wanted = (value * data["scale"] if kind == "memory" else round(value) * 1000 if kind == "domain"
                              else round(value * 1000) if kind == "rail_offset" else value)
                    same = data["value"] == wanted
                if same:
                    return True, f"{kind} request already matches; nothing written"
                name, _, missing = profiles.autosave_state(f"tuning-{kind}", state)
                if missing:
                    raise ValueError("; ".join(missing))
                self.log(f"Undo point saved as '{name}'", None)
            except Exception as exc:
                if kind == "power" and value == "stock":
                    self.log(f"Could not save power Undo: {exc}; continuing the explicit Stock action", False)
                elif kind == "fan" and value is None:
                    self.log(f"Could not save fan Undo: {exc}; returning fan control to the driver", False)
                else:
                    return False, f"Could not save {kind} Undo: {exc}; nothing written"
            try:
                result = writer()
                if kind == "boost" and result[0] and self.gpu.read_voltage_boost() != value:
                    return False, "Voltage boost request readback mismatch; Undo snapshot retained"
                return result
            except Exception as exc:
                return False, f"{kind} write failed: {exc}; Undo snapshot retained if captured"

    def refresh_tuning_action(self, state):
        data = state["tuning_action"]
        try:
            fresh = profiles.capture_tuning_action(self.gpu, data["kind"], data["index"])["tuning_action"]
            if data["kind"] == "memory":
                key, value = "mem", fresh["value"] / fresh["scale"]
            elif data["kind"] == "rail_offset":
                key, value = "rail", fresh["value"] / 1000
            elif data["kind"] == "boost":
                key, value = "volt", fresh["value"]
                self.sync_hold_headroom(replan=True)
            else:
                knob = next((k for k in self.DOMAIN_KNOBS if k.ctrl == data["index"]), None)
                if knob is None:
                    return
                key, value = knob.key, fresh["value"] / 1000
            for prefix in ("sl_", "in_"):
                if dpg.does_item_exist(prefix + key):
                    dpg.set_value(prefix + key, value)
        except Exception as exc:
            self.log(f"Could not refresh tuning request: {exc}", False)

    def autosave_before(self, action, *, scope=None):
        """Undo point taken IMMEDIATELY before a destructive write. This is the
        other half of single-click Apply: the banner makes the click informed,
        this makes it reversible. Returns True only when a snapshot was taken
        AND it is whole.

        WHICH writes call this, and why not the rest. Every write that can
        destroy state you cannot read back off a slider takes one: 'Apply to
        GPU', 'Reset curve to stock', 'Re-phase', the core-offset Apply,
        'Reset all to stock' and a profile Load. All six write the same
        delta table, whose previous contents appear nowhere on screen - and
        Re-phase is the only genuinely LOSSY write in the app (off-phase deltas
        are rounded down and the original remainders are gone, so not even
        'Reset curve to stock' can recover them).
        Ordinary tuning actions use write_tuning_action for their scoped
        snapshots. Clock locks retain their explicit Release action.

        A failed or partial snapshot does NOT block the write - three of the
        callers only ever move the card toward stock, and refusing to let
        someone back out because a JSON file would not open is the wrong
        failure. It says so as an error instead, which reddens the V/F tab's
        status line as well as the log."""
        try:
            options = {"scope": scope} if scope is not None else {}
            name, _path, missing = profiles.autosave(
                self.gpu, action, getattr(self, "rail", None), **options)
        except Exception as e:
            if scope == "fan":
                self.log(f"could not save fan undo state before {action}: {e}; nothing changed", False)
                return False
            self.log(f"could NOT save an undo point before {action}: {e} - "
                     f"the write is going ahead unprotected", False)
            return False
        if missing:
            if scope == "fan":
                self.log(f"fan undo point is incomplete: {'; '.join(missing)}; nothing changed", False)
                return False
            # An incomplete snapshot must not be announced as an undo point.
            # The one field that goes missing is the V/F delta table, i.e.
            # precisely what the write about to happen overwrites: restore()
            # would put every other knob back and leave the curve where the
            # write left it, while the log claimed the state was saved.
            self.log(f"undo point '{name}' is INCOMPLETE: {'; '.join(missing)}."
                     f" 'Undo last write' will NOT put the curve back - the "
                     f"write is going ahead anyway", False)
            return False
        self.log(f"undo point saved as '{name}' - Profiles > Undo last "
                 f"write restores it", None)
        return True

    def save_profile(self):
        """Named snapshot of every knob this tool can write. Saving touches no
        GPU state at all, so unlike load it is not behind guard()."""
        if not self.profile_capture_ready():
            return
        name = (dpg.get_value("prof_name") or "").strip()
        if not name:
            self.log("give the profile a name first", False)
            return
        try:
            if getattr(self, "_profile_save_scope", None) == "voltage_requests":
                state = profiles.capture_voltage_requests(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "voltage_controls":
                state = profiles.capture_voltage_controls(self.gpu, self._profile_save_kind)
            elif getattr(self, "_profile_save_scope", None) == "clock_vf":
                state = profiles.capture_clock_vf(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "lowpower_requests":
                from . import lowpower_profiles
                state = lowpower_profiles.capture(self, self._profile_save_kind, self._profile_save_index)
            elif getattr(self, "_profile_save_scope", None) == "tuning_action":
                state = profiles.capture_tuning_action(self.gpu, self._profile_save_kind, self._profile_save_index)
            elif getattr(self, "_profile_save_scope", None) == "power_action":
                state = profiles.capture_power_action(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "pcie_speed":
                state = profiles.capture_pcie_speed(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "power_integral":
                state = profiles.capture_power_integral(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "rail_limits":
                state = profiles.capture_rail_limits(self.gpu)
            elif getattr(self, "_profile_save_scope", None) == "fan":
                state = profiles.capture_fan(self.gpu)
            else:
                state = profiles.capture(self.gpu, self.rail)
            if getattr(self, "_profile_save_scope", None) in ("tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits", "fan"):
                missing = profiles.incomplete(state)
                if missing:
                    raise ValueError("; ".join(missing))
            path = profiles.save(name, state)
        except Exception as e:
            self.log(f"save profile '{name}': {e}", False)
            return
        if dpg.does_item_exist("win_save"):
            dpg.configure_item("win_save", show=False)
        self.log(f"saved '{os.path.basename(path)}' - "
                 f"{profiles.summarize(state)}", True)
        self.refresh_profile_list()

    def ordinary_profile_contents(self):
        """Build choices using the same capability and label sources as the sliders."""
        choices = {"Full tune": (None, None, None),
                   "Memory offset": ("tuning_action", "memory", None),
                   "Voltage boost": ("tuning_action", "boost", None),
                   "Rail limits": ("rail_limits", None, None),
                   "Fan policy": ("fan", None, None),
                   "Power-policy feedback bounds": ("power_integral", None, None),
                   "PCIe speed": ("pcie_speed", None, None),
                   "Coupled power/current requests": ("power_action", None, None)}
        try:
            profiles.capture_tuning_action(self.gpu, "rail_offset")
            choices["NVVDD offset"] = ("tuning_action", "rail_offset", None)
        except Exception:
            pass
        try:
            try:
                rows = (self.gpu.read() or {}).get("clk_domains")
            except Exception:
                rows = None
            controls = set(self.gpu.clkdom_controls_for_ui(rows))
            domains = set(self.gpu.clkdom_domains())
            for knob in self.DOMAIN_KNOBS:
                if (knob.ctrl in controls and knob.ctrl in domains
                        and self.gpu.clkdom_offset_slider_offered(knob.ctrl)):
                    label = self.domain_knob_label(knob, rows)[0]
                    if label in choices:
                        label = f"{label} (control {knob.ctrl})"
                    choices[label] = ("tuning_action", "domain", knob.ctrl)
        except Exception as exc:
            self.log(f"Could not list clock-domain profile contents: {exc}", False)
        return choices

    def select_profile_contents(self, sender=None, app_data=None, user_data=None):
        choices = getattr(self, "_ordinary_profile_contents", {})
        selection = choices.get(app_data, choices.get("Full tune", (None, None, None)))
        self._profile_save_scope, self._profile_save_kind, self._profile_save_index = selection
        if dpg.does_item_exist("prof_save_description"):
            dpg.configure_item("prof_save_description", show=selection[0] is None)
            dpg.configure_item("prof_save_ordinary_description", show=selection[0] is not None)
        if selection[0] is not None and dpg.does_item_exist("prof_save_ordinary_description"):
            dpg.set_value("prof_save_ordinary_description",
                          f"Saves current applied settings for {app_data}. Staged edits are not saved. "
                          "Load manually from Profiles; no startup or post-reset replay. "
                          "Saving writes nothing to the GPU.")

    def open_save_profile(self, sender=None, app_data=None, user_data=None):
        if not self.profile_capture_ready():
            return
        self._profile_save_scope = "voltage_requests" if user_data == "voltage_requests" else None
        if user_data == "clock_vf":
            self._profile_save_scope = "clock_vf"
        self._profile_save_kind = None
        self._profile_save_index = None
        if user_data in ("gate", "rel_bounds", "constants", "switch_delay"):
            self._profile_save_scope = "voltage_controls"
            self._profile_save_kind = user_data
        if isinstance(user_data, tuple) and len(user_data) == 3 and user_data[0] in ("lowpower_requests", "pcie_speed"):
            self._profile_save_scope, self._profile_save_kind, self._profile_save_index = user_data
        ordinary = self._profile_save_scope is None
        if ordinary:
            self._ordinary_profile_contents = self.ordinary_profile_contents()
        if dpg.does_item_exist("prof_save_contents"):
            dpg.configure_item("prof_save_contents", show=ordinary,
                               items=list(self._ordinary_profile_contents) if ordinary else [])
            if ordinary:
                dpg.set_value("prof_save_contents", "Full tune")
        if dpg.does_item_exist("prof_save_description"):
            dpg.configure_item("prof_save_ordinary_description", show=self._profile_save_scope == "pcie_speed")
            if self._profile_save_scope == "pcie_speed":
                dpg.set_value("prof_save_ordinary_description", "Saves the current PCIe target. Load manually; no startup or post-reset replay.")
            dpg.configure_item("prof_save_description", show=ordinary)
            dpg.configure_item("prof_save_requests_description", show=self._profile_save_scope == "voltage_requests")
            dpg.configure_item("prof_save_controls_description", show=self._profile_save_scope == "voltage_controls")
            dpg.configure_item("prof_save_lowpower_description", show=self._profile_save_scope == "lowpower_requests")
            dpg.configure_item("prof_save_vf_description", show=self._profile_save_scope == "clock_vf")
        # seeded with a timestamp so the box is never empty: profiles are
        # slugged onto disk by name, so an unnamed one would be "unnamed.json"
        # and the next save would silently overwrite it
        if dpg.does_item_exist("prof_name") and not dpg.get_value("prof_name"):
            dpg.set_value("prof_name", time.strftime("tune-%Y%m%d-%H%M"))
        self.show_win(user_data="win_save")

    def profile_capture_ready(self):
        if (getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)
                or getattr(self, "_closing", False)):
            self.log("wait for verification and profile restoration before saving a profile", False)
            return False
        return True

    def open_profiles(self, sender=None, app_data=None, user_data=None):
        self.refresh_profile_list()
        self.show_win(user_data="win_profiles")

    # header / width in UNSCALED px, same shape as DOM_COLS. 'contents' is the
    # widest because summarize() is what tells one autosave from another - the
    # names are all timestamps.
    PROF_COLS = (("profile", 240), ("saved", 160), ("contents", 470),
                 ("", 150))
    # tag prefix for the per-row Load buttons. They are built and destroyed on
    # every refresh, so they need a predictable name to be pruned OUT of
    # _ctl_widgets again - see refresh_profile_list.
    PROF_LOAD_TAG = "prof_load_"

    def refresh_profile_list(self):
        """Rebuild the rows from disk, newest first (list_profiles sorts them).
        Deleting a table's children takes its COLUMNS with them, so those are
        re-added here rather than only at build time."""
        if not dpg.does_item_exist("prof_table"):
            return
        viewport_w = dpg.get_viewport_client_width()
        viewport_h = dpg.get_viewport_client_height()
        width = min(self.s(1080), max(400, viewport_w - self.s(40))) if viewport_w else self.s(1080)
        height = min(self.s(560), max(300, viewport_h - self.s(40))) if viewport_h else self.s(560)
        dpg.configure_item("win_profiles", width=width, height=height,
                           pos=[self.s(20), self.s(20)])
        factor = (width - self.s(40)) / self.s(sum(w for _, w in self.PROF_COLS) + 40)
        columns = [(label, max(1, int(self.s(w) * factor))) for label, w in self.PROF_COLS]
        for tag in ("prof_load_note", "prof_startup_note", "prof_startup_status", "prof_warn"):
            if dpg.does_item_exist(tag):
                dpg.configure_item(tag, wrap=width - self.s(40))
        manager = getattr(self, "_startup_manager", None)
        config = (manager.config or {}) if manager else {}
        if dpg.does_item_exist("prof_startup_status"):
            status = (f"Windows sign-in profile: {config.get('name')} (saved copy)"
                      if config.get("enabled") else "Windows sign-in profile: off")
            if manager and manager.reason:
                status += ". " + manager.reason
            dpg.set_value("prof_startup_status", status)
        # a pending cross-card confirmation is keyed to one row; rebuilding the
        # rows out from under it would leave the warning pointing at nothing
        self.set_pending_load(None)
        # the Load buttons about to be destroyed leave the unlock gate with
        # them, or the list would grow by one dead tag per refresh forever
        self._ctl_widgets = [t for t in self._ctl_widgets
                             if not str(t).startswith(self.PROF_LOAD_TAG)]
        dpg.delete_item("prof_table", children_only=True)
        for label, w in columns:
            dpg.add_table_column(label=label, parent="prof_table",
                                 width_fixed=True,
                                 init_width_or_weight=w)
        try:
            rows = profiles.list_profiles()
        except Exception as e:
            rows = []
            self.log(f"profile list: {e}", False)
        if not rows:
            with dpg.table_row(parent="prof_table"):
                dpg.add_text("no profiles saved yet", color=DIM)
            return
        for row_i, (name, _path, when, is_auto) in enumerate(rows):
            try:
                state = profiles.load(name)
                summary = profiles.summarize(state)
            except Exception as e:
                state, summary = None, f"unreadable: {e}"
            with dpg.table_row(parent="prof_table"):
                # autosaves are the app's own undo points, not tunes anyone
                # chose to keep, so they are dimmed - a hand-named profile has
                # to stand out in a list that is mostly machine-made
                dpg.add_text(name, color=DIM if is_auto else TEXT,
                             wrap=columns[0][1] - self.s(10))
                dpg.add_text(when or "?", color=DIM)
                dpg.add_text(summary, color=TEXT if state else BAD,
                             wrap=columns[2][1] - self.s(10))
                if state is None:
                    dpg.add_text("--", color=DIM)
                else:
                    tag = f"{self.PROF_LOAD_TAG}{row_i}"
                    with dpg.group():
                        dpg.add_button(label="Load", tag=tag, width=-1,
                                       user_data=name,
                                       callback=lambda s, a, u: self.load_profile(u))
                        if not is_auto and state.get("scope") not in ("fan", "combined", "voltage_requests", "voltage_controls", "lowpower_requests", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
                            dpg.add_button(label="Load at startup", width=-1,
                                           user_data=name,
                                           callback=lambda s, a, u: self.set_startup_profile(u))
                    self._ctl_widgets.append(tag)
        # the rows were just created, so they are born ignoring the gate - one
        # pass puts every write control, new and old, back in step with it
        self.sync_lock_ui()

    def set_pending_load(self, pend):
        """Show or clear the cross-card warning. It lives in the Profiles
        window and not only in the log, because the log is on another tab and
        this is the one message that has to be read where the button is."""
        self._pending_load = pend
        if not dpg.does_item_exist("prof_warn"):
            return
        detail = (f"A V/F table is {self.n_vf_rows()} frequencies measured on "
                  "one piece of silicon; on another die they are a guess. "
                  if self.vf_applicable() else
                  "Clock and voltage settings were captured on another device. ")
        dpg.set_value("prof_warn", "" if not pend else
                      f"⚠  '{pend[0]}': {pend[1]}.\n{detail}"
                      "Press Load on that row again to restore it anyway.")
        dpg.configure_item("prof_warn", show=bool(pend))
        # a refusal the user cannot see is just a dead button. This is also
        # reached from the menu's 'Undo last write', where the window may not
        # be open at all, so put the confirmation in front of them.
        if pend and dpg.does_item_exist("win_profiles"):
            dpg.configure_item("win_profiles", show=True)
            dpg.focus_item("win_profiles")

    def rail_for_profile(self, state):
        """A saved exact connection can disambiguate discovery without a write."""
        saved = state.get("i2c")
        if not isinstance(saved, dict) or not saved:
            return self.i2c_discovery_candidate(self.rail)
        candidates = getattr(self, "_rail_candidates",
                             [self.i2c_discovery_candidate(self.rail)] if self.rail else [])
        matching = [r for r in candidates
                    if all(saved.get(k) == v for k, v in profiles.rail_identity(r).items())]
        return matching[0] if len(matching) == 1 else None

    def open_combine_profiles(self):
        self._combine_states = []
        dpg.delete_item("combine_rows", children_only=True)
        try:
            for name, _path, _when, _auto in profiles.list_profiles():
                try:
                    state = profiles.load(name)
                    if state.get("scope") == "combined":
                        continue
                    index = len(self._combine_states)
                    self._combine_states.append((name, state))
                    with dpg.group(horizontal=True, parent="combine_rows"):
                        dpg.add_checkbox(tag=f"combine_choice_{index}")
                        dpg.add_text(name, wrap=self.s(250))
                        dpg.add_text(profiles.summarize(state), wrap=self.s(420))
                except Exception as exc:
                    self.log(f"cannot combine '{name}': {exc}", False)
        except Exception as exc:
            self.log(f"profile list: {exc}", False)
        if not self._combine_states:
            dpg.add_text("No saved sections to combine yet. Save a profile from a control section first.",
                         parent="combine_rows", wrap=self.s(700))
        dpg.set_value("combine_name", time.strftime("combined-%Y%m%d-%H%M"))
        dpg.set_value("combine_error", "")
        self.show_win(user_data="win_combine")

    def save_combined_profile(self):
        from . import combined_profiles
        name = (dpg.get_value("combine_name") or "").strip()
        try:
            if not name:
                raise ValueError("give the profile a name first")
            selected = [item for index, item in enumerate(self._combine_states)
                        if dpg.get_value(f"combine_choice_{index}")]
            state = combined_profiles.compose(selected)
            path = profiles.save(name, state)
        except Exception as exc:
            self.log(f"save combined profile: {exc}", False)
            if dpg.does_item_exist("combine_error"):
                dpg.set_value("combine_error", str(exc))
            return
        dpg.configure_item("win_combine", show=False)
        self.log(f"saved '{os.path.basename(path)}' with {len(selected)} components", True)
        self.refresh_profile_list()

    def begin_combined_profile_load(self, name, state, automatic=False):
        from . import combined_profiles
        if automatic:
            self.profile_failure("combined profiles require manual loading", True)
            return
        if not self.guard() or self._i2c_busy:
            self.profile_failure("profile load blocked by another operation or locked controls")
            return
        try:
            items = combined_profiles.validate(state)
            full = next((item['state'] for item in items if item['state'].get('scope') is None), None)
            if full and full.get("i2c") and hasattr(self, "_i2c_discovery_complete") and not self._i2c_discovery_complete:
                raise ValueError("I2C controller detection has not completed; tick I2C rail, wait for detection, then load again")
            chosen = self.rail_for_profile(full) if full else self.rail
            if full:
                warn = profiles.device_mismatch(full, self.gpu)
                if warn and (self._pending_load or (None,))[0] != name:
                    self.set_pending_load((name, warn))
                    return
            self.set_pending_load(None)
            if chosen is not self.rail:
                self.invalidate_i2c_verification()
                self._i2c_recovery_for = None
                self.rail = chosen
                self.refresh_i2c_candidates()
            error = combined_profiles.preflight(self, state)
            if error:
                raise ValueError(error)
            if full:
                ok, message = self._finish_manual_voltage("loading a profile")
                if not ok:
                    raise ValueError(message)
                error = combined_profiles.preflight(self, state)
                if error:
                    raise ValueError(error)
            before = combined_profiles.capture_undo(self, state)
            undo_name, _, missing = profiles.autosave_state(f"load-{name}"[:40], before)
            if missing:
                raise ValueError("could not capture a complete combined undo point")
        except Exception as exc:
            self.profile_failure(f"could not prepare combined profile: {exc}")
            return
        self.log(f"Undo point saved as '{undo_name}'", None)
        if getattr(self, "_held_startup_request", None):
            self._held_startup_request = None
        if full:
            rail_mode = bool(full.get("rail_limits_uv") or full.get("rail_limits_mv"))
            if not rail_mode and any(item['state'].get('scope') == 'rail_limits' for item in items):
                rail_mode = bool(dpg.get_value("vlim_mode"))
            for tag, value in (("xoc_mode", bool(full.get("xoc"))),
                               ("vlim_mode", rail_mode),
                               ("i2c_mode", bool(full.get("i2c")))):
                dpg.set_value(tag, value)
            self.sync_risk_ui()
            if full.get("i2c") and not self.i2c_verified() and profiles.i2c_replay_needed(full, self.rail):
                self.verify_i2c_rail()
                if not self.i2c_verified():
                    if not self._i2c_busy:
                        self.profile_failure("I2C verification could not start")
                        return
                    self._profile_pending = (name, state, False)
                    self.sync_lock_ui()
                    for tag in ("unlock", "xoc_mode", "i2c_mode", "vlim_mode"):
                        dpg.configure_item(tag, enabled=False)
                    self.log("profile waits for fresh I2C verification under load", None)
                    return
        self.finish_profile_load(name, state, False)

    def finish_combined_profile_load(self, name, state, automatic=False):
        from . import combined_profiles
        if automatic:
            self.profile_failure("combined profiles require manual loading", True)
            return
        self._profile_applying = True
        try:
            results = combined_profiles.restore(self, state)
        except Exception as exc:
            results = [(False, f"combined profile restore failed: {exc}")]
        finally:
            self._profile_applying = False
        for ok, message in results:
            self.log(message, ok)
        if not results or any(not ok for ok, _ in results):
            self.profile_failure("combined profile not fully applied; see per-control results")
        else:
            self.log(f"profile '{name}' applied", True)
        for item in combined_profiles.validate(state):
            child = item['state']
            scope = child.get('scope')
            if scope is None:
                if getattr(self.rail, "current_dac", False):
                    self._current_dac_failure(self.rail, (False, "profile current-DAC restore failed"))
                elif getattr(self.rail, "multi_state_offset", False):
                    self._multi_state_offset_failure((False, "profile load-state offset restore failed"))
            if scope == 'lowpower_requests':
                self.refresh_lowpower_profile(child)
            elif scope in ('fan', 'voltage_requests', 'voltage_controls', 'clock_vf', 'voltage_offsets', 'tuning_action', 'power_action', 'power_integral', 'pcie_speed', 'rail_limits'):
                self.refresh_scoped_profile(child)
            else:
                self.refresh_full_profile(child)
        self.refresh_profile_list()

    def load_profile(self, name):
        """Restoring is a destructive write like any other, so it goes through
        the unlock gate, takes its own undo point first, and reports every knob
        restore() moved - a profile that half-applied must not look clean."""
        if not self.guard():
            return
        try:
            state = profiles.load(name)
        except Exception as e:
            self.log(f"load '{name}': {e}", False)
            return
        if state.get("scope") == "combined":
            self.begin_combined_profile_load(name, state)
            return
        if state.get("scope") == "lowpower_requests":
            self.set_pending_load(None)
            self.begin_lowpower_profile_load(name, state)
            return
        if state.get("scope") in ("fan", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
            self.set_pending_load(None)
            self.begin_voltage_request_profile_load(name, state)
            return
        if (state.get("i2c") and hasattr(self, "_i2c_discovery_complete")
                and not self._i2c_discovery_complete):
            self.profile_failure(
                "I2C controller detection has not completed; tick I2C rail, wait for detection, then load again")
            return
        error = profiles.preflight(self.gpu, state, self.rail_for_profile(state))
        if error:
            self.profile_failure(error)
            return
        warn = profiles.device_mismatch(state, self.gpu)
        if warn and (self._pending_load or (None,))[0] != name:
            self.set_pending_load((name, warn))
            self.log(f"'{name}' {warn} - nothing written; confirm it in "
                     f"Profiles > Load profile before this is restored", False)
            return
        self.set_pending_load(None)
        self.begin_profile_load(name, state)

    def begin_profile_load(self, name, state, automatic=False):
        if automatic and state.get("scope") == "fan":
            self.profile_failure("fan policy profiles require manual loading", True)
            return
        if state.get("scope") == "combined":
            self.begin_combined_profile_load(name, state, automatic)
            return
        if state.get("scope") == "lowpower_requests":
            self.begin_lowpower_profile_load(name, state, automatic)
            return
        if state.get("scope") in ("fan", "voltage_requests", "voltage_controls", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
            self.begin_voltage_request_profile_load(name, state, automatic)
            return
        if not self.guard() or self._i2c_busy:
            self.profile_failure("profile load blocked by another operation or locked controls", automatic)
            return
        ok, message = self._finish_manual_voltage("loading a profile")
        if not ok:
            self.profile_failure(message, automatic)
            return
        if (state.get("i2c") and hasattr(self, "_i2c_discovery_complete")
                and not self._i2c_discovery_complete):
            self.profile_failure(
                "I2C controller detection has not completed; tick I2C rail, wait for detection, then load again",
                automatic)
            return
        error = profiles.preflight(self.gpu, state, self.rail_for_profile(state))
        if automatic:
            error = error or profiles.strict_device_error(state, self.gpu)
            if profiles.incomplete(state):
                error = error or "startup profile is incomplete; save a fresh profile"
        if error:
            self.profile_failure(error, automatic)
            return
        held = getattr(self, "_held_startup_request", None)
        if held and not automatic:
            # the user has taken over: the held one must not run on top later
            self._held_startup_request = None
            self.log(f"startup profile '{held.get('name', '')}' will not run on its own now: "
                     f"a profile was loaded by hand", None)
        chosen = self.rail_for_profile(state)
        if chosen is not self.rail:
            self.invalidate_i2c_verification()
            self._i2c_recovery_for = None
            self.rail = chosen
            self.refresh_i2c_candidates()
        # The action label is bounded: undoing an undo would otherwise compose
        # 'load-autosave-load-autosave-...' into a filename that only grows
        scope = state.get("scope")
        options = {"scope": scope} if scope is not None else {}
        captured = self.autosave_before(f"load-{name}"[:40], **options)
        if automatic and not captured:
            self.profile_failure("could not capture a complete undo point", automatic)
            return
        self.log(f"restoring '{name}' ({state.get('saved_at','?')}): "
                 f"{profiles.summarize(state)}", None)
        if state.get("schema", 1) >= 2:
            for tag, value in (("xoc_mode", bool(state.get("xoc"))),
                               ("vlim_mode", bool(state.get("rail_limits_uv") or state.get("rail_limits_mv"))),
                               ("i2c_mode", bool(state.get("i2c")))):
                dpg.set_value(tag, value)
            self.sync_risk_ui()
        if (state.get("i2c") and not self.i2c_verified()
                and profiles.i2c_replay_needed(state, self.rail)):
            self.verify_i2c_rail()
            # Current-DAC register readback is synchronous. It establishes
            # controller identity/state but never claims a physical-voltage
            # staircase, so restore immediately instead of queuing a fictional
            # "under load" verification.
            if self.i2c_verified():
                self.finish_profile_load(name, state, automatic)
                return
            if not self._i2c_busy:
                self.profile_failure("I2C verification could not start", automatic)
                return
            self._profile_pending = (name, state, automatic)
            self.sync_lock_ui()
            for tag in ("unlock", "xoc_mode", "i2c_mode", "vlim_mode"):
                dpg.configure_item(tag, enabled=False)
            self.log("profile waits for fresh I2C verification under load", None)
            return
        self.finish_profile_load(name, state, automatic)

    def begin_voltage_request_profile_load(self, name, state, automatic=False):
        if automatic:
            self.profile_failure("PCIe speed profiles require manual loading" if state.get("scope") == "pcie_speed"
                                 else "power-policy feedback profiles require manual loading" if state.get("scope") == "power_integral"
                                 else "clock V/F profiles require manual loading" if state.get("scope") == "clock_vf"
                                 else "voltage offset profiles require manual loading" if state.get("scope") == "voltage_offsets"
                                 else "voltage-request profiles require manual loading", True)
            return
        if not self.guard() or self._i2c_busy:
            self.profile_failure("profile load blocked by another operation or locked controls")
            return
        error = profiles.preflight(self.gpu, state)
        if error:
            self.profile_failure(error)
            return
        try:
            capture = (profiles.autosave_pcie_speed if state.get("scope") == "pcie_speed"
                       else profiles.autosave_tuning_action if state.get("scope") == "tuning_action"
                       else profiles.autosave_rail_limits if state.get("scope") == "rail_limits"
                       else profiles.autosave_power_integral if state.get("scope") == "power_integral"
                       else profiles.autosave_power_action if state.get("scope") == "power_action"
                       else profiles.autosave_voltage_offsets if state.get("scope") == "voltage_offsets"
                       else profiles.autosave_clock_vf if state.get("scope") == "clock_vf"
                       else profiles.autosave_voltage_controls if state.get("scope") == "voltage_controls"
                       else profiles.autosave_voltage_requests)
            if state.get("scope") == "fan":
                undo_name, _, missing = profiles.autosave(self.gpu, f"load-{name}"[:40], scope="fan")
            else:
                undo_name, _, missing = capture(self.gpu, f"load-{name}"[:40], state)
            if missing:
                raise ValueError("could not capture a complete selected-field undo point")
        except Exception as exc:
            self.profile_failure(f"could not save undo state: {exc}; nothing changed")
            return
        if getattr(self, "_held_startup_request", None):
            self._held_startup_request = None
            self.log("Held startup profile canceled by manual profile load", None)
        self.log(f"Undo point saved as '{undo_name}'", None)
        self.finish_profile_load(name, state, False)

    def begin_lowpower_profile_load(self, name, state, automatic=False):
        from . import lowpower_profiles
        if automatic:
            self.profile_failure("low-power request profiles require manual loading", True)
            return
        if not self.guard() or self._i2c_busy:
            self.profile_failure("profile load blocked by another operation or locked controls")
            return
        error = lowpower_profiles.preflight(self, state)
        if error:
            self.profile_failure(error)
            return
        try:
            target = lowpower_profiles.validate(state)
            before = lowpower_profiles.capture(self, target["kind"], target["index"])
            undo_name, _, missing = profiles.autosave_state(f"load-{name}"[:40], before)
            if missing:
                raise ValueError("could not capture a complete low-power request undo point")
        except Exception as exc:
            self.profile_failure(f"could not save undo state: {exc}; nothing changed")
            return
        if getattr(self, "_held_startup_request", None):
            self._held_startup_request = None
            self.log("Held startup profile canceled by manual profile load", None)
        self.log(f"Undo point saved as '{undo_name}'", None)
        self.finish_profile_load(name, state, False)

    def poll_profile_load(self):
        if getattr(self, "_i2c_ui_pending", False) and not self._i2c_busy:
            self._i2c_ui_pending = False
            if getattr(self, "_i2c_manual_clock_ui_pending", False):
                self._i2c_manual_clock_ui_pending = False
                lock = getattr(self, "_clk_lock", None) or {}
                self.set_lock_state(lock or None)
                for tag, field in (("lock_min", "lo"), ("lock_max", "hi")):
                    if lock.get(field) is not None and dpg.does_item_exist(tag):
                        dpg.set_value(tag, lock[field])
            self.sync_i2c_write_status()
            self.sync_lock_ui()
        pending = self._profile_pending
        if not pending or self._i2c_busy:
            return
        self._profile_pending = None
        self.sync_lock_ui()
        name, state, automatic = pending
        if not self.i2c_verified():
            self.profile_failure("I2C verification failed; profile was not applied", automatic)
            return
        self.finish_profile_load(name, state, automatic)

    def profile_failure(self, reason, automatic=False):
        self.log("profile not fully applied: " + reason, False)
        manager = getattr(self, "_startup_manager", None)
        if automatic and manager:
            manager.block(reason)
        self.refresh_profile_list()

    def finish_profile_load(self, name, state, automatic=False):
        if automatic and state.get("scope") == "fan":
            self.profile_failure("fan policy profiles require manual loading", True)
            return
        if state.get("scope") == "combined":
            self.finish_combined_profile_load(name, state, automatic)
            return
        if state.get("scope") == "lowpower_requests":
            self.finish_lowpower_profile_load(name, state, automatic)
            return
        if automatic and state.get("scope") in ("fan", "voltage_requests", "voltage_controls", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
            self.profile_failure("PCIe speed profiles require manual loading" if state.get("scope") == "pcie_speed"
                                 else "power-policy feedback profiles require manual loading" if state.get("scope") == "power_integral"
                                 else "clock V/F profiles require manual loading" if state.get("scope") == "clock_vf"
                                 else "voltage offset profiles require manual loading" if state.get("scope") == "voltage_offsets"
                                 else "voltage-request profiles require manual loading", True)
            return
        self._profile_applying = True
        try:
            if state.get("scope") in ("fan", "voltage_requests", "voltage_controls", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
                results = profiles.restore(self.gpu, state)
            else:
                results = profiles.restore(self.gpu, state, rail=self.rail,
                                           i2c_verified=self.i2c_verified())
        except Exception as e:
            results = [(False, f"profile restore failed: {e}")]
        finally:
            self._profile_applying = False
        if state.get("scope") in ("fan", "voltage_requests", "voltage_controls", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
            for ok, msg in results:
                self.log(msg, ok)
            if any(not ok for ok, _ in results):
                self.profile_failure("one or more profile controls failed; see the per-field results")
            else:
                self.log(f"profile '{name}' applied", True)
            self.refresh_scoped_profile(state)
            return
        if getattr(self.rail, "current_dac", False):
            self._current_dac_failure(self.rail, (False, "profile current-DAC restore failed"))
        elif getattr(self.rail, "multi_state_offset", False):
            self._multi_state_offset_failure((False, "profile load-state offset restore failed"))
        for ok, msg in results:
            self.log(msg, ok)
        if any(not ok for ok, _ in results):
            self.profile_failure("one or more settings failed; see the per-control results", automatic)
        else:
            self.log(f"profile '{name}' applied", True)
        self.refresh_full_profile(state)

    def refresh_scoped_profile(self, state):
        registry_panel = getattr(self, "_registry_panel", None)
        if state.get("scope") == "fan":
            self.refresh_fan_profile()
        elif state.get("scope") == "rail_limits":
            self.refresh_volt_limits()
            self.sync_hold_headroom(replan=True)
        elif state.get("scope") == "tuning_action":
            self.refresh_tuning_action(state)
        elif state.get("scope") == "pcie_speed":
            panel = getattr(registry_panel, "pcie_speed_panel", None)
            if panel is not None:
                panel.read()
        elif state.get("scope") == "power_integral":
            panel = getattr(self, "_power_integral_panel", None)
            if panel is not None:
                panel.read()
        elif state.get("scope") == "power_action":
            self.sync_power_slider_from_card()
            self.refresh_current_limits(sync=True)
            self.refresh_power_policies(sync=True)
        elif state.get("scope") == "clock_vf":
            if registry_panel is not None:
                registry_panel.refresh_clock_vf_live()
                registry_panel.invalidate()
        elif state.get("scope") == "voltage_offsets":
            panel = getattr(registry_panel, "voltage_offsets_panel", None)
            if panel is not None:
                panel.refresh()
            if registry_panel is not None:
                registry_panel.invalidate()
        elif state.get("scope") == "voltage_controls":
            refresh = {
                "gate": "refresh_voltage_gate", "rel_bounds": "refresh_rel_live",
                "constants": "refresh_constants_live", "switch_delay": "refresh_voltage_devices",
            }.get(state.get("voltage_controls", {}).get("kind"))
            if registry_panel is not None and refresh:
                getattr(registry_panel, refresh)()
        else:
            panel = getattr(registry_panel, "voltage_requests_panel", None)
            if panel is not None:
                panel.refresh()
        self.refresh_profile_list()

    def refresh_full_profile(self, state):
        self.sync_sliders_from_gpu(state)
        self.apply_profile_policy_names(state)
        self.sync_profile_rail_sliders()
        self.refresh_volt_limits()
        # the delta table is written LAST and wins over the core offset (see
        # profiles.restore) - rebase the editor on what is now in the card
        self.vf_read(force=True)
        # a profile or Undo can move voltage boost (the ceiling's reliability
        # term) or the limits themselves under a hold still in force
        self.sync_hold_headroom(replan=True)

    def sync_profile_rail_sliders(self):
        """Use fresh requests after restore, including a partially failed load."""
        try:
            values = {"rail": self.gpu.read_rail_offset_mv(0)}
            if getattr(self, "_msvdd_domain", None) is not None:
                values["msvdd"] = self.gpu.read_rail_offset_mv(self._msvdd_domain, rail=1)
            domains, _ = self.gpu.read_clk_domain_offsets()
            for knob in self.DOMAIN_KNOBS:
                if knob.ctrl in (domains or {}):
                    values[knob.key] = domains[knob.ctrl]["freq_khz"] / 1000
            if self.rail:
                if getattr(self.rail, "icx_mcu", False):
                    self.refresh_icx_requests()
                elif getattr(self.rail, "current_dac", False):
                    self.refresh_current_dac_settings(
                        preserve_status=bool(getattr(self, "_i2c_restore_failed", False)))
                else:
                    tel = self.rail.telemetry()
                    if getattr(self.rail, "multi_state_offset", False):
                        self.sync_i2c_offset_state(tel)
                    values["i2crail"] = ((tel.get("target_mv") or tel.get("vout_mv"))
                                         if getattr(self.rail, "absolute_voltage", False)
                                         else tel.get("offset_mv"))
            for key, value in values.items():
                if value is not None:
                    for prefix in ("sl_", "in_"):
                        if dpg.does_item_exist(prefix + key):
                            dpg.set_value(prefix + key, float(value) if self.float_knob(key)
                                          else int(round(value)))
        except Exception as e:
            self.log(f"rail/clock sliders could not be refreshed: {e}", False)

    def finish_lowpower_profile_load(self, name, state, automatic=False):
        from . import lowpower_profiles
        if automatic:
            self.profile_failure("low-power request profiles require manual loading", True)
            return
        self._profile_applying = True
        try:
            results = lowpower_profiles.restore(self, state)
        except Exception as exc:
            results = [(False, f"low-power profile restore failed: {exc}")]
        finally:
            self._profile_applying = False
        for ok, message in results:
            self.log(message, ok)
        if any(not ok for ok, _ in results):
            self.profile_failure("low-power request not fully applied; see the per-control result")
        else:
            self.log(f"profile '{name}' applied", True)
        self.refresh_lowpower_profile(state)

    def refresh_lowpower_profile(self, state):
        data = state.get("lowpower_requests", {})
        panel_name = {"difr": "difr_live_panel", "elpg": "gr_gating_live_panel",
                      "elcg": "engine_clock_gating_panel", "blcg": "block_clock_gating_panel",
                      "slcg": "second_level_clock_gating_panel", "individual": "individual_power_gating_panel"}.get(data.get("kind"))
        panel = getattr(getattr(self, "_registry_panel", None), panel_name, None) if panel_name else None
        if panel is not None:
            if data["kind"] == "individual":
                panel.read(user_data=data["index"])
            else:
                panel.read()
        self.refresh_profile_list()

    def set_startup_profile(self, name):
        """Selecting this action approves the displayed tune for Windows logon."""
        if not self.guard():
            return
        try:
            if not is_admin():
                raise ValueError("run Druta as administrator to register its sign-in task")
            manager = self._startup_manager
            if manager is None:
                raise ValueError("startup manager is unavailable")
            state = profiles.load(name)
            if state.get("scope") == "fan":
                raise ValueError("fan policy profiles require manual loading")
            if state.get("scope") == "combined":
                raise ValueError("combined profiles require manual loading")
            if state.get("scope") == "lowpower_requests":
                raise ValueError("low-power request profiles require manual loading")
            if state.get("scope") in ("voltage_requests", "voltage_controls", "clock_vf", "voltage_offsets", "tuning_action", "power_action", "power_integral", "pcie_speed", "rail_limits"):
                raise ValueError("PCIe speed profiles require manual loading" if state.get("scope") == "pcie_speed"
                                 else "power-policy feedback profiles require manual loading" if state.get("scope") == "power_integral"
                                 else "clock V/F profiles require manual loading" if state.get("scope") == "clock_vf"
                                 else "voltage offset profiles require manual loading" if state.get("scope") == "voltage_offsets"
                                 else "voltage-request profiles require manual loading")
            error = profiles.preflight(self.gpu, state, self.rail_for_profile(state))
            error = error or profiles.strict_device_error(state, self.gpu)
            if error:
                raise ValueError(error)
            if profiles.incomplete(state) or state.get("schema", 1) < 2:
                raise ValueError("save a new, complete profile before enabling startup")
            manager.enable(name, state)
            self.log(f"'{name}' will load at Windows sign-in after a clean shutdown. "
                     "Its saved rail/XOC settings are included; I2C is reverified under load "
                     "unless the controller already holds the saved state.", True)
        except Exception as e:
            self.log(f"startup profile: {e}", False)
        self.refresh_profile_list()

    def disable_startup_profile(self):
        try:
            self._startup_manager.disable()
            self.log("Windows sign-in profile disabled", True)
        except Exception as e:
            self.log(f"disable startup profile: {e}", False)
        self.refresh_profile_list()

    def undo_last_write(self):
        """Restore the snapshot taken just before the most recent covered write
        (see autosave_before for which those are). list_profiles() is newest
        first - ordered on a sub-second timestamp, because two autosaves in the
        same second used to tie and be broken by the action label, which could
        hand back the OLDER of the two states. This goes through load_profile,
        i.e. it takes an undo point of its own - undoing an undo is just
        another load, and pressing this twice must not strand anyone."""
        try:
            autos = [r for r in profiles.list_profiles() if r[3]]
        except Exception as e:
            self.log(f"undo: {e}", False)
            return
        if not autos:
            self.log("undo: nothing to undo - a snapshot is written "
                     "immediately before every write that touches the V/F "
                     "delta table (Apply, Reset curve, Re-phase, the core "
                     "offset, Reset all, a profile Load), and none has "
                     "happened yet", False)
            return
        # rows first: a cross-card snapshot bounces into the Profiles window
        # for confirmation (set_pending_load), and an empty table there would
        # leave the user with a warning and no row to confirm it on
        self.refresh_profile_list()
        self.load_profile(autos[0][0])

    def refresh_fan_profile(self):
        """Refresh only a common live manual fan target after restoration."""
        if not (dpg.does_item_exist("sl_fan") or dpg.does_item_exist("in_fan")):
            return
        try:
            fan_state = self.gpu.read_fan_control_state()
            fans = (fan_state or {}).get("fans") or []
            targets = {fan["level"] for fan in fans}
            if fans and all(fan["manual"] for fan in fans) and len(targets) == 1:
                value = int(targets.pop())
                for tag in ("sl_fan", "in_fan"):
                    if dpg.does_item_exist(tag):
                        dpg.set_value(tag, value)
            elif any(fan["manual"] for fan in fans):
                self.log("fans have different targets or policies; the shared "
                         "fan slider was left unchanged", None)
        except Exception as e:
            self.log(f"fan target could not be read: {e}; slider left unchanged", False)

    def sync_sliders_from_gpu(self, state=None):
        """Put the knobs back in step with the CARD after a restore. Read back
        rather than echoing the profile: a knob whose write the driver refused
        would otherwise leave its slider displaying a value the card never
        took, which is the exact lie the sliders' own clamp exists to stop."""
        try:
            d = self.gpu.read()
        except Exception as e:
            self.log(f"sliders not re-synced: {e} - they may not match the "
                     f"card until the next Apply", False)
            return
        mscale = self.gpu.mem_offset_scale()[0] or 1
        moff = d.get("mem_off")
        for tag, val in (("sl_core", d.get("core_off")),
                         ("sl_mem", moff / mscale
                          if isinstance(moff, (int, float)) else None),
                         ("sl_pl", d["pl_requested_mw"] / 1000
                          if d.get("pl_requested_mw") is not None else None)):
            if val is not None and dpg.does_item_exist(tag):
                dpg.set_value(tag, val if tag in ("sl_mem", "sl_pl") else int(val))
        vb = self.gpu.read_voltage_boost()
        if vb is not None and dpg.does_item_exist("sl_volt"):
            dpg.set_value("sl_volt", max(0, min(100, int(vb))))
        if state:
            self.refresh_fan_profile()
        self.refresh_current_limits(sync=True)
        self.refresh_power_policies(sync=True)
        self.sync_knob_boxes()

    # ====================================================================== #
    #  MENU BAR + TOOL WINDOWS                                               #
    # ====================================================================== #
    def show_win(self, sender=None, app_data=None, user_data=None):
        """Open one of the tool windows. They are built once and hidden, not
        created per click, so a second open restores the size and position the
        user left them at. Focusing is not optional: an already-open window
        sitting behind the main one would make the menu item look dead."""
        tag = user_data
        if not dpg.does_item_exist(tag):
            return
        dpg.configure_item(tag, show=True)
        dpg.focus_item(tag)

    def build_menu_bar(self):
        """dpg.viewport_menu_bar is a TOP-LEVEL container - it belongs to the
        viewport, not to 'root', so it must be built OUTSIDE that window. DPG
        then draws it over the primary window rather than insetting it, which
        is what the menu_pad spacer in run() and menu_h() in relayout() are
        both paying for."""
        st = self.gpu.static
        gmin = st.get("gfx_min", 300)
        gmax = st.get("gfx_max", 2160)
        with dpg.viewport_menu_bar(tag="menubar"):
            idle = getattr(self, "_window_idle", None)
            dpg.add_button(label="Pause display + monitoring", tag="pause_display",
                           callback=self.pause_display, enabled=idle is not None)
            with dpg.tooltip("pause_display"):
                dpg.add_text("Minimize to stop drawing and routine telemetry reads.\n"
                             + ("Restore from the taskbar; Ctrl+Shift+F11 is unavailable.\n"
                                if idle is not None and not idle.hotkey_available else
                                "Restore from the taskbar or press Ctrl+Shift+F11.\n")
                             +
                             "Required hold maintenance and work already in progress continue.",
                             tag="pause_display_hint")
            dpg.add_checkbox(label="Always refresh", tag="always_refresh",
                             default_value=getattr(self, "_always_refresh", False),
                             callback=self.set_always_refresh)
            with dpg.theme() as refresh_theme:
                with dpg.theme_component(dpg.mvCheckbox):
                    # The normal frame colour matches the menu bar: make the
                    # unchecked state visible as a toggle, not just menu text.
                    dpg.add_theme_color(dpg.mvThemeCol_FrameBg, (65, 70, 80))
                    dpg.add_theme_color(dpg.mvThemeCol_Border, (105, 115, 130))
                    dpg.add_theme_style(dpg.mvStyleVar_FrameBorderSize, 1)
            dpg.bind_item_theme("always_refresh", refresh_theme)
            with dpg.tooltip("always_refresh"):
                dpg.add_text("Keep rendering and telemetry running, even when minimized.\n"
                             "Off by default: idle at 10 FPS; minimizing pauses both.\n"
                             "Pause display + monitoring overrides this option.")
            with dpg.menu(label="File"):
                dpg.add_menu_item(label="Exit",
                                  callback=lambda s, a, u: dpg.stop_dearpygui())
            with dpg.menu(label="Device"):
                # Picking a card is NOT here any more - it is the combo in the
                # header. A menu is where you put things people go looking
                # for; which GPU every control on screen is pointed at is
                # something they need to SEE. Only the second-window action
                # stays, because that one genuinely is occasional.
                with dpg.menu(label="Open a second window on"):
                    if not self.gpu_list:
                        dpg.add_text("no NVIDIA GPU enumerated", color=BAD)
                    for g in self.gpu_list:
                        dpg.add_menu_item(
                            label=f"{g['name']}   {g['slot']}",
                            user_data=g["slot"],
                            callback=self.open_gpu_window)
                    dpg.add_text("for watching both at once, or holding\n"
                                 "a lock on one while tuning the other",
                                 color=DIM)
                dpg.add_separator()
                dpg.add_menu_item(label="Device report...", user_data="win_device",
                                  callback=self.show_win)
                dpg.add_menu_item(label="Copy device report",
                                  callback=self.copy_device_report)
                dpg.add_menu_item(label="Refresh capabilities",
                                  callback=self.refresh_capabilities)
                dpg.add_menu_item(label="Restart GPU device (PnP)...",
                                  callback=self.open_device_restart)
                dpg.add_separator()
                # nvtune is NOT shipped with Druta, so the Timings tab needs to
                # be pointed at it once. This is that once.
                #
                # Not a licensing constraint: nvtune is GPL-3.0-or-later, the
                # same licence as Druta, at github.com/sebastianmarrufo/nvtune.
                # It is what loading its driver COSTS. nvtunedrv.sys is
                # self-signed with a test certificate, so using it means Secure
                # Boot off, Memory Integrity off, testsigning on, and that
                # certificate imported into LocalMachine\Root - after which it
                # can sign anything the machine trusts. That is a machine-wide
                # security decision about nvtune, and it should be taken from
                # nvtune's author with nvtune's instructions in hand, not
                # arrive inside a monitoring tool.
                dpg.add_menu_item(label="Locate nvtune...",
                                  callback=self.open_locate_nvtune)
                dpg.add_menu_item(label="Forget nvtune location",
                                  callback=self.forget_nvtune)
                # WHERE THIS LIVES IS THE POINT. While nvtune cannot be
                # loaded, the Timings tab carries the button, because that is
                # the one screen where the operator is stuck. Once it loads,
                # the tab drops it and this is all that is left: still
                # reachable - test signing can be turned back off, or need
                # re-applying after a Windows update - but no longer in the
                # way of a tab that now works.
                dpg.add_menu_item(label="Enable test signing...",
                                  callback=self.open_testsign)
                dpg.add_separator()
                dpg.add_menu_item(label="Shunt mod (corrected power)...",
                                  callback=self.open_shunt)
            # Up here rather than on the Control tab for the same reason as the
            # clock lock: these are whole-machine actions, not one more knob.
            # 'Undo last write' is the safety net that lets Apply and Reset
            # curve be one click - see autosave_before.
            with dpg.menu(label="Profiles"):
                dpg.add_menu_item(label="Save profile...",
                                  tag="mi_save_profile", callback=self.open_save_profile)
                dpg.add_menu_item(label="Load profile...",
                                  callback=self.open_profiles)
                dpg.add_separator()
                # in _ctl_widgets like every other write control: this reaches
                # load_profile, which writes the whole delta table. guard()
                # already refuses it while the gate is clear, but a control
                # that stays lit is a control that looks like it will work.
                dpg.add_menu_item(label="Undo last write", tag="mi_undo",
                                  callback=self.undo_last_write)
                self._ctl_widgets.append("mi_undo")
                dpg.add_text("restores the snapshot taken automatically\n"
                             "immediately before the most recent write.\n"
                             "It is a write itself, so it takes one too.",
                             color=DIM)
            # The clock lock lives up here because it was eating the widest row
            # on the Control tab. It is the same widgets with the same tags, so
            # guard() and the unlock gate (_ctl_widgets, below) still cover it.
            # This is the NVML frequency lock. Ctrl+H drives the OTHER
            # mechanism (the V/F point lock) - see set_lock_state and LOCK_NAME
            # for why one record has to say which of the two is in force, and
            # handover() for what happens when this menu is used while a Ctrl+H
            # hold is up.
            with dpg.menu(label="Clocks"):
                # DEMOTED here from the V/F button row. It answers a narrower
                # question than the main de-flatten - it only makes the cap
                # point the unique top, leaving every flat below it in place -
                # which is what you want for severe thermal throttling with
                # aggressive undervolting, and not what you want the rest of
                # the time. The full ramp is the default now.
                if self.vf_applicable():
                    dpg.add_text("LIMITED DE-FLATTEN", color=ACCENT)
                    dpg.add_text("Makes only the cap point the unique top; leaves\n"
                                 "the rest of the band alone. Niche - the V/F tab's\n"
                                 "'De-flatten' rebuilds the whole band and is the\n"
                                 "one to reach for first.", color=DIM)
                    dpg.add_button(label="Limited de-flatten ≤ cap",
                                   tag="go_deflat_ltd", width=self.s(230),
                                   callback=self.vf_deflatten)
                    dpg.add_separator()
                    # Default ON (vfheadroom). A hold on the effective voltage
                    # ceiling runs below the clock it shows, and GPU-Z and the
                    # header both show the programmed clock, so nobody finds
                    # the loss by looking. The margin is a fixed safe margin,
                    # the same for every card (vfheadroom).
                    dpg.add_text("VOLTAGE-LIMIT HEADROOM", color=ACCENT)
                arch_of = getattr(type(self.gpu), "hold_headroom_architecture", None)
                hr_arch = arch_of(self.gpu) if callable(arch_of) else False
                if self.vf_applicable() and hr_arch is False:
                    dpg.add_text("Not available: Druta cannot change this GPU\n"
                                 "generation's voltage limits. On Turing and newer\n"
                                 "the clock check in the log still reports a card\n"
                                 "running below the clock it shows.", color=DIM)
                    dpg.add_separator()
                elif self.vf_applicable():
                    if hr_arch is None:
                        dpg.add_text("GPU architecture not read yet - headroom is\n"
                                     "tried again at the next hold.", color=WARN)
                    dpg.add_checkbox(label="Keep headroom above a held point (strongly recommended)",
                                     tag="hr_on", default_value=self.headroom_on,
                                     callback=self.headroom_changed)
                    dpg.add_input_float(tag="hr_mv", label="margin mV",
                                        default_value=self.headroom_mv, step=6.25,
                                        format="%.2f", width=self.s(130),
                                        min_value=vfheadroom.MIN_MARGIN_MV,
                                        max_value=vfheadroom.MAX_MARGIN_MV,
                                        min_clamped=True, max_clamped=True,
                                        on_enter=True, callback=self.headroom_changed)
                    dpg.add_text("While Ctrl+H or Max it holds a point, the voltage\n"
                                 "limits are raised to the held voltage + margin, so\n"
                                 "the hold is not sitting on the ceiling. A point held\n"
                                 "ON the ceiling runs slower than the clock it shows.\n"
                                 "The held point's voltage stays the same; the rail\n"
                                 "may run up to the margin higher (one TITAN RTX ran\n"
                                 "its rail up to 18.75 mV higher, one RTX 3070 Ti the\n"
                                 "full 25 mV). The limits go back when the hold ends.\n"
                                 "A point ABOVE the ceiling gets no raise (the card\n"
                                 "would climb past the ceiling you set, by more than\n"
                                 "the margin) - you get a warning instead.\n"
                                 "Where the card reports a live rail voltage it is\n"
                                 "watched: above the raised ceiling (beyond this\n"
                                 "card's own reading offset), the raise is undone.\n"
                                 "25 mV is a fixed safe margin for every card, not\n"
                                 "tuned per card or generation. On one TITAN RTX and\n"
                                 "one RTX 3070 Ti it removed the loss.",
                                 color=DIM)
                    dpg.add_button(label="Restore raised limits now", tag="hr_restore",
                                   width=self.s(230), callback=self.restore_raised_limits_now)
                    dpg.add_separator()
                dpg.add_text("GPU CLOCK LOCK", color=ACCENT)
                if self.gpu.arch() == GPU.ARCH_KEPLER:
                    dpg.add_text("NVML GPU and memory clock locks are unavailable on Kepler.", color=DIM)
                elif self.gpu.arch() == GPU.ARCH_MAXWELL:
                    dpg.add_text("NVML GPU frequency locks are unavailable on Maxwell.\n"
                                 "Use Lock P0 and max fan for a performance-state hold.", color=DIM)
                elif self.gpu.arch() == GPU.ARCH_PASCAL:
                    dpg.add_text("NVML frequency locking is unavailable on Pascal.\n"
                                 "Use Ctrl+H on the V/F curve to hold a point.", color=DIM)
                else:
                    dpg.add_text(f"{gmin}-{gmax} MHz lockable", color=DIM)
                dpg.add_separator()
                # clamped to the supported range for the same reason as the
                # sliders: an input_int carries DPG's default 0..100 bounds and
                # ignores them on entry, so a typo here reaches lock_gpu_clocks
                # and comes back as a refusal in the log
                # step from the CARD's clock bin, not 15: these two sat at
                # Turing's grid while the buttons and hints beside them were
                # fixed to derive it, so on GP102 the arrows here stepped
                # 15 MHz onto a 12.657 MHz grid.
                lstep = self.step_mhz()
                dpg.add_input_int(tag="lock_min", label="min MHz",
                                  default_value=gmin,
                                  width=self.s(130), step=lstep,
                                  min_value=gmin, max_value=gmax,
                                  min_clamped=True, max_clamped=True)
                dpg.add_input_int(tag="lock_max", label="max MHz",
                                  default_value=gmax,
                                  width=self.s(130), step=lstep,
                                  min_value=gmin, max_value=gmax,
                                  min_clamped=True, max_clamped=True)
                dpg.add_spacer(height=self.s(4))
                with dpg.group(horizontal=True):
                    dpg.add_button(label="Lock", tag="go_lock",
                                   callback=self.apply_lock, width=self.s(90))
                    dpg.add_button(label="Release", tag="go_release",
                                   callback=self.release_lock, width=self.s(90))
                    dpg.add_button(label="Lock max", tag="go_lockmax",
                                   callback=self.lock_max, width=self.s(100))
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text(
                            f"Pins both ends to {gmax} MHz - the top of the\n"
                            "driver's LOCKABLE table.\n\n"
                            "That table is not a boost ceiling: the V/F curve\n"
                            "reaches clocks above it (it is floor((base+delta)\n"
                            "/15)*15, never checked against this list). So if\n"
                            "the card is already boosting past it, locking max\n"
                            "will LOWER the clock. This is for holding one\n"
                            "frequency steady, not for going fast.")
                if self.vf_applicable():
                    dpg.add_text("the result is one line in the Control tab log.\n"
                                 "Ctrl+H on the curve editor is a DIFFERENT lock\n"
                                 "(V/F point, by voltage); taking one releases the\n"
                                 "other, and at idle this one drops memory to 810",
                                 color=DIM)
            self._ctl_widgets += ["lock_min", "lock_max", "go_lock",
                                  "go_release", "go_lockmax"]
            with dpg.menu(label="Help"):
                if self.vf_applicable():
                    dpg.add_menu_item(label="Keyboard shortcuts",
                                      user_data="win_keys", callback=self.show_win)
                # Not optional furniture. This is how a recipient of the
                # onefile exe actually gets at the licence text bundled with
                # it - see resource_path and Druta.spec's datas.
                dpg.add_menu_item(label="Licences", user_data="win_licence",
                                  callback=self.show_win)
                dpg.add_menu_item(label="About", user_data="win_about",
                                  callback=self.show_win)

    # Only the bindings that EXIST in build_vf's handler_registry, and only the
    # gestures on_plot_click / on_plot_drag really implement. A list naming a
    # key nothing implements is worse than no list at all - and so is one
    # describing a gesture the code has since replaced, which is what the
    # Tk-era "nearest by voltage" and "middle-drag pans" rows had become. Both
    # rules bind the same way: anything added to that registry, or any change to
    # which button does what, has to move these rows in the same change.
    def vf_keys(self):
        """Built per card, not a class constant: the bin is 15 MHz on TU102 and
        12.657 on GP102, and a shortcut list that states the wrong one is the
        same defect as a button labelled '+15' that moves 12.657."""
        if not self.vf_applicable():
            return []
        b = self.step_mhz()
        return [
        ("W / S", f"move the selected point +/- {b} MHz (one clock bin)"),
        ("A / D", "select the previous / next point along the curve"),
        ("Shift + W/S",
         f"move {self.SHIFT_MULT} bins at once (+/- {b * self.SHIFT_MULT} MHz)"),
        ("Shift + A/D",
         f"step the selection {self.SHIFT_MULT} points at a time"),
        ("Ctrl + Z", "undo the last staged edit (64 deep). This moves the "
                     "STAGED plan only - it never touches the card. Undoing a "
                     "write is 'Profiles > Undo last write'"),
        ("Ctrl + Y", "redo (Ctrl+Shift+Z does the same)"),
        ("left-click ON a dot",
         "select it. The hit test is in SCREEN PIXELS - the press has to land "
         "within ~14 px of the drawn marker - not 'the nearest point by "
         "voltage', which made empty sky a grab handle for whatever dot shared "
         "that column"),
        ("left-drag ON a dot",
         "move it; snaps to whole clock bins. Vertical only: voltage is fixed "
         "by the VF table"),
        ("left-drag anywhere else",
         "pan the plot. The left button is shared - a press that misses every "
         "dot leaves it with the pan, and the grab hands it straight back on "
         "release. Middle-drag does nothing"),
        ("scroll wheel", "zoom the plot (pan and zoom are bounded; 'Fit view' "
                         "puts the whole curve back on screen)"),
        ("Ctrl + H", "hold the selected point with the V/F point lock: the "
                     "card is pinned to the point by VOLTAGE, and holds true "
                     "P0 while it is. Press again to release. The hardware "
                     "resolves the request DOWN to the highest point at or "
                     "below it, so the point held can be lower than the one "
                     "selected - the status line always names the point the "
                     "card is really on. Both the hold and its release are "
                     "behind 'Unlock controls'"),
        ]

    def build_tool_windows(self):
        """Everything the menu bar opens. Built hidden, at startup, because the
        device report is a snapshot of what the driver said when the app came up
        - the same text the retired Device tab rendered."""
        # wide on purpose: the report's longest lines (the offset ranges, the
        # per-mem-clock lockable table) are what a bug report needs, and a
        # readonly multiline box clips them rather than wrapping
        with dpg.window(label="Device report", tag="win_device", show=False,
                        width=self.s(1000), height=self.s(600),
                        pos=[self.s(70), self.s(70)]):
            dpg.add_button(label="Copy device report",
                           callback=self.copy_device_report,
                           width=self.s(200))
            # tag "info" follows the text here from the Device tab: typing()
            # names it, so W/S must still not retune the curve behind this box
            dpg.add_input_text(tag="info", multiline=True, readonly=True,
                               default_value=self.device_report(),
                               width=-1, height=-1)
            self.bind("info", "mono")

        with dpg.window(label="Save profile", tag="win_save", show=False,
                        width=self.s(560), height=self.s(310),
                        pos=[self.s(200), self.s(180)]):
            dpg.add_combo(label="Contents", tag="prof_save_contents", items=["Full tune"],
                          default_value="Full tune", width=self.s(300), callback=self.select_profile_contents)
            dpg.add_text("", tag="prof_save_ordinary_description", show=False, color=DIM, wrap=self.s(520))
            dpg.add_text("Snapshots clock offsets, power, voltage boost, fan policy, "
                         "confirmed per-rail limits, NVVDD offset, the I2C regulator "
                         "control and XOC mode"
                         + (f", plus all {self.n_vf_rows()} V/F deltas"
                            if self.vf_applicable() else "") + ", as JSON in profiles/ "
                         "next to the app. Saving writes nothing to the GPU.",
                         tag="prof_save_description", color=DIM, wrap=self.s(520))
            dpg.add_text("Saves the six stored voltage offsets for each available rail. "
                         "Load this profile manually from Profiles. The gate, boost, clocks and "
                         "other settings are unchanged. VCRIT effective thresholds remain unverified. "
                         "Startup and post-reset application are disabled for these profiles.",
                         tag="prof_save_requests_description", show=False, color=DIM, wrap=self.s(520))
            dpg.add_text("Saves the available values in this voltage-control section. "
                         "Load manually from Profiles; these settings are never applied at startup "
                         "or after a GPU reset. Saved values are control requests, not measured voltage or latency.",
                         tag="prof_save_controls_description", show=False, color=DIM, wrap=self.s(520))
            dpg.add_text("Saves only this Druta instance's selected low-power request. "
                         "Loading acquires or releases this instance's request; it does not restore other clients' "
                         "requests or guarantee physical gating. Manual load only, with no startup or post-reset replay.",
                         tag="prof_save_lowpower_description", show=False, color=DIM, wrap=self.s(520))
            dpg.add_text("Saves the live V/F monotonicity and smoothing policy flags for manual loading. "
                         "The startup processing mode, curve and registry settings are not part of this profile. "
                         "No automatic startup or post-reset replay.",
                         tag="prof_save_vf_description", show=False, color=DIM, wrap=self.s(520))
            dpg.add_spacer(height=self.s(6))
            # on_enter as well as the button: this box is a name prompt, and
            # Enter is what a name prompt is expected to take. typing() names
            # it too, so W/A/S/D typed in here do not also retune the curve.
            dpg.add_input_text(tag="prof_name", width=-1, hint="profile name",
                               on_enter=True, callback=self.save_profile)
            dpg.add_text("saved under this name, slugged - an existing profile "
                         "of the same name is overwritten", color=DIM,
                         wrap=self.s(520))
            dpg.add_spacer(height=self.s(6))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Save", width=self.s(130),
                               tag="go_save_profile", callback=self.save_profile)
                dpg.add_button(label="Cancel", width=self.s(130),
                               callback=lambda: dpg.configure_item(
                                   "win_save", show=False))

        with dpg.window(label="Combine profiles", tag="win_combine", show=False,
                        width=self.s(800), height=self.s(500), pos=[self.s(120), self.s(120)]):
            dpg.add_text("Choose saved snapshots, including undo points. Combined profiles load manually.", wrap=self.s(750))
            dpg.add_input_text(label="Name", tag="combine_name", width=self.s(350))
            dpg.add_text("", tag="combine_error", color=BAD, wrap=self.s(750))
            with dpg.child_window(tag="combine_rows", width=-1, height=self.s(330)):
                pass
            with dpg.group(horizontal=True):
                dpg.add_button(label="Save combined profile", callback=self.save_combined_profile)
                dpg.add_button(label="Cancel", callback=lambda: dpg.configure_item("win_combine", show=False))

        with dpg.window(label="Profiles", tag="win_profiles", show=False,
                        width=self.s(1080), height=self.s(560),
                        pos=[self.s(90), self.s(90)]):
            dpg.add_text("Load restores saved rail limits, voltage/clock offsets, "
                         "I2C control and XOC mode, power, voltage boost, fan policy"
                         + (" and the V/F table" if self.vf_applicable() else "")
                         + ". An undo point is taken first. I2C is "
                         "verified under load. Every control reports its result "
                         "in the Control log.", tag="prof_load_note", color=WARN, wrap=self.s(1040))
            dpg.add_text("Load at startup keeps a copy and launches Druta at Windows "
                         "sign-in. An abnormal Windows/Druta shutdown or unknown "
                         "shutdown status skips loading for that boot. Selecting "
                         "it again updates the saved startup copy.",
                         tag="prof_startup_note", color=DIM, wrap=self.s(1040))
            dpg.add_text("", tag="prof_startup_status", color=WARN, wrap=self.s(1040))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Refresh", width=self.s(130),
                               callback=self.refresh_profile_list)
                dpg.add_button(label="Save profile...", width=self.s(170),
                               tag="go_open_save_profile", callback=self.open_save_profile)
                dpg.add_button(label="Combine profiles...", width=self.s(170),
                               callback=self.open_combine_profiles)
                dpg.add_button(label="Disable startup loading", width=self.s(210),
                               callback=self.disable_startup_profile)
            dpg.add_text("", tag="prof_warn", color=BAD, show=False,
                         wrap=self.s(1040))
            dpg.add_separator()
            # the table lives in a child_window for the same reason pan_dom
            # does: the autosave ring alone is profiles.KEEP_AUTOSAVES rows, so
            # past its share the LIST scrolls rather than pushing Refresh and
            # the warning line off the top of the window
            with dpg.child_window(width=-1, height=-1):
                with dpg.table(tag="prof_table", header_row=True,
                               no_host_extendX=True,
                               policy=dpg.mvTable_SizingFixedFit,
                               borders_innerH=True, borders_innerV=True):
                    for label, w in self.PROF_COLS:
                        dpg.add_table_column(label=label, width_fixed=True,
                                             init_width_or_weight=self.s(w))

        if self.vf_applicable():
            with dpg.window(label="Keyboard shortcuts", tag="win_keys", show=False,
                            width=self.s(620), height=self.s(460),
                            pos=[self.s(140), self.s(120)]):
                dpg.add_text("V/F CURVE EDITOR", color=ACCENT)
                dpg.add_separator()
                with dpg.table(header_row=False, no_host_extendX=True,
                               policy=dpg.mvTable_SizingFixedFit):
                    dpg.add_table_column(width_fixed=True,
                                         init_width_or_weight=self.s(130))
                    dpg.add_table_column(width_fixed=True,
                                         init_width_or_weight=self.s(430))
                    for keys, what in self.vf_keys():
                        with dpg.table_row():
                            dpg.add_text(keys, color=ACCENT)
                            # wrapped to the column: a fixed-fit table does not
                            # wrap on its own, so the longer rows would run out
                            # past the window edge instead of onto a second line
                            dpg.add_text(what, color=TEXT, wrap=self.s(420))
                dpg.add_spacer(height=self.s(8))
                dpg.add_text("The key handlers are window-wide, not plot-local, but "
                             "they stand down while a text or number box has focus - "
                             "so W/A/S/D typed into the cap, index or MHz box do not "
                             "also retune the curve.", color=DIM, wrap=self.s(580))

        with dpg.window(label="Shunt mod", tag="win_shunt", show=False,
                        width=self.s(900), height=self.s(740),
                        pos=[self.s(150), self.s(110)]):
            dpg.add_text("Shunt-mod corrected power", color=ACCENT)
            dpg.add_text(
                "A board measures rail current as the voltage across a sense "
                "resistor, then divides by the resistance it was BUILT to "
                "expect. Lower that resistance and the card believes it is "
                "drawing less than it is - which is the point, because the "
                "power limit is enforced on the believed number.",
                color=DIM, wrap=self.s(860))
            dpg.add_spacer(height=self.s(4))
            dpg.add_text(
                "Give each rail its ORIGINAL and its EFFECTIVE resistance. "
                "A resistor soldered on top of an existing shunt bridges the "
                "same two pads, so the two are in PARALLEL and the value "
                "HALVES: 5 -> 2.5 mOhm is x2. Replacing the part outright "
                "works the same way - only the two numbers matter, not how "
                "you got there.", color=DIM, wrap=self.s(860))
            dpg.add_spacer(height=self.s(8))
            with dpg.table(tag="shunt_table", header_row=True,
                           policy=dpg.mvTable_SizingFixedFit,
                           borders_innerH=True, borders_outerH=True,
                           borders_innerV=True, borders_outerV=True):
                for lbl, w in (("rail", 130), ("original mOhm", 150),
                               ("effective mOhm", 150), ("multiplier", 110),
                               ("", 90)):
                    dpg.add_table_column(label=lbl, width_fixed=True,
                                         init_width_or_weight=self.s(w))
            dpg.add_spacer(height=self.s(8))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Add 8-pin", width=self.s(130),
                               user_data="pin8", callback=self.shunt_add)
                dpg.add_button(label="Add 6-pin", width=self.s(130),
                               user_data="pin6", callback=self.shunt_add)
                dpg.add_button(label="Add PCIe slot", width=self.s(150),
                               user_data="slot", callback=self.shunt_add)
                dpg.add_spacer(width=self.s(20))
                dpg.add_button(label="Reset to stock (no mod)",
                               width=self.s(220), callback=self.shunt_reset)
            dpg.add_spacer(height=self.s(10))
            dpg.add_separator()
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("Parallel-resistance helper", color=ACCENT)
            dpg.add_text(
                "Enter the original shunt and each resistor stacked across "
                "the same two pads. This calculator does not change a rail; "
                "enter its result above if it is the effective resistance "
                "you measured or installed.", color=DIM, wrap=self.s(860))
            dpg.add_spacer(height=self.s(4))
            with dpg.table(tag="shunt_parallel_table", header_row=True,
                           policy=dpg.mvTable_SizingFixedFit,
                           borders_innerH=True, borders_outerH=True,
                           borders_innerV=True, borders_outerV=True):
                for lbl, w in (("resistor", 180), ("mOhm", 170), ("", 100)):
                    dpg.add_table_column(label=lbl, width_fixed=True,
                                         init_width_or_weight=self.s(w))
            dpg.add_spacer(height=self.s(6))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Add resistor", width=self.s(180),
                               callback=self.shunt_parallel_add)
                dpg.add_spacer(width=self.s(16))
                dpg.add_text("", tag="shunt_parallel_result", color=GOOD)
            dpg.add_spacer(height=self.s(8))
            dpg.add_separator()
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("", tag="shunt_result", wrap=self.s(860))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("", tag="shunt_note", color=DIM, wrap=self.s(860))
            dpg.add_spacer(height=self.s(10))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Save", width=self.s(140),
                               callback=self.shunt_save)
                dpg.add_spacer(width=self.s(14))
                dpg.add_button(label="Close", width=self.s(140),
                               callback=lambda: dpg.configure_item(
                                   "win_shunt", show=False))

        with dpg.window(label="Enable test signing", tag="win_testsign",
                        show=False, modal=True, no_resize=False,
                        width=self.s(860), height=self.s(620),
                        pos=[self.s(140), self.s(90)]):
            dpg.add_text("To load nvtune's driver, Windows must be in test "
                         "signing mode.", color=ACCENT, wrap=self.s(820))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("Run these in an elevated CMD, with Secure Boot "
                         "DISABLED in firmware:", wrap=self.s(820))
            # copiable: a read-only multiline input is selectable and
            # Ctrl+C-able, which a plain text item is not
            dpg.add_input_text(tag="ts_cmds", multiline=True, readonly=True,
                               width=-1, height=self.s(74),
                               default_value="\n".join(
                                   " ".join(c) for c in self.TESTSIGN_CMDS))
            self.bind("ts_cmds", "mono")
            dpg.add_text("Only the third one does the work. Microsoft "
                         "documents `testsigning` as what makes Windows load "
                         "test-signed kernel code; `nointegritychecks` is "
                         "documented as ignored on modern Windows, and "
                         "DISABLE_INTEGRITY_CHECKS is not a documented "
                         "setting at all. The first two are here because they "
                         "are the recipe known to work on this rig.",
                         color=DIM, wrap=self.s(820))
            dpg.add_spacer(height=self.s(6))
            dpg.add_separator()
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("", tag="ts_state", wrap=self.s(820))
            dpg.add_spacer(height=self.s(4))
            dpg.add_text("NOTHING TAKES EFFECT UNTIL YOU REBOOT.",
                         color=WARN, wrap=self.s(820))
            dpg.add_text(
                "This lowers a kernel security boundary for the whole "
                "machine, not just for Druta: any test-signed driver will "
                "load afterwards, and Windows shows a Test Mode watermark. "
                "To undo it, run the same shell with:", wrap=self.s(820))
            dpg.add_input_text(tag="ts_undo", multiline=True, readonly=True,
                               width=-1, height=self.s(74),
                               default_value="\n".join(
                                   " ".join(c) for c in self.TESTSIGN_UNDO))
            self.bind("ts_undo", "mono")
            dpg.add_spacer(height=self.s(8))
            with dpg.group(horizontal=True):
                dpg.add_button(label="OK", width=self.s(120),
                               callback=lambda: dpg.configure_item(
                                   "win_testsign", show=False))
                dpg.add_spacer(width=self.s(16))
                dpg.add_button(
                    label="I accept the risk - run these commands now",
                    tag="ts_run", width=self.s(430), callback=self.run_testsign)
                with dpg.theme() as ts_th:
                    with dpg.theme_component(dpg.mvAll):
                        dpg.add_theme_color(dpg.mvThemeCol_Button, (140, 28, 32))
                        dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                            (180, 38, 42))
                        dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                            (212, 48, 52))
                        dpg.add_theme_color(dpg.mvThemeCol_Text, (255, 236, 236))
                dpg.bind_item_theme("ts_run", ts_th)
            dpg.add_spacer(height=self.s(4))
            dpg.add_text("", tag="ts_result", wrap=self.s(820))

        # The outcome gets its OWN modal rather than a line in the dialog
        # behind it. Two reasons: a bcdedit failure is the thing most worth
        # not scrolling past, and success needs an answer to a question
        # ("reboot?") rather than an acknowledgement.
        with dpg.window(label="Test signing", tag="win_ts_done", show=False,
                        modal=True, width=self.s(720), height=self.s(400),
                        pos=[self.s(200), self.s(150)]):
            dpg.add_text("", tag="tsd_head", wrap=self.s(680))
            dpg.add_spacer(height=self.s(6))
            dpg.add_input_text(tag="tsd_detail", multiline=True, readonly=True,
                               width=-1, height=self.s(190))
            self.bind("tsd_detail", "mono")
            dpg.add_spacer(height=self.s(8))
            with dpg.group(horizontal=True, tag="tsd_ok_row", show=False):
                dpg.add_button(label="Reboot now", tag="tsd_reboot",
                               width=self.s(180), callback=self.reboot_now)
                with dpg.theme() as tsd_th:
                    with dpg.theme_component(dpg.mvAll):
                        dpg.add_theme_color(dpg.mvThemeCol_Button, (140, 28, 32))
                        dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                            (180, 38, 42))
                        dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                            (212, 48, 52))
                        dpg.add_theme_color(dpg.mvThemeCol_Text, (255, 236, 236))
                dpg.bind_item_theme("tsd_reboot", tsd_th)
                dpg.add_spacer(width=self.s(16))
                dpg.add_button(label="Later", width=self.s(160),
                               callback=lambda: dpg.configure_item(
                                   "win_ts_done", show=False))
                dpg.add_spacer(width=self.s(16))
                dpg.add_text("reboot starts in 10s; 'shutdown /a' aborts it",
                             color=DIM)
            with dpg.group(horizontal=True, tag="tsd_bad_row", show=False):
                dpg.add_button(label="Close", width=self.s(160),
                               callback=lambda: dpg.configure_item(
                                   "win_ts_done", show=False))

        # Opened only by check_stale_headroom. Two choices and nothing else:
        # the recorded values are never written back by this session, because
        # its first-read reference was already taken from the raised limits.
        # no_close: closing it must be an explicit answer. An unanswered dialog
        # also withholds new headroom raises and holds back a startup profile.
        with dpg.window(label="Voltage limits still raised", tag="win_headroom_stale",
                        show=False, modal=True, no_close=True,
                        width=self.s(640), height=self.s(380),
                        pos=[self.s(220), self.s(170)]):
            dpg.add_text("", tag="hrs_text", wrap=self.s(600))
            dpg.add_spacer(height=self.s(10))
            with dpg.group(horizontal=True):
                dpg.add_button(label="Restart GPU device (PnP)", tag="hrs_restart",
                               width=self.s(240), callback=self.stale_headroom_restart)
                dpg.add_spacer(width=self.s(16))
                dpg.add_button(label="Keep them for now", width=self.s(180),
                               callback=self.stale_headroom_dismiss)
            dpg.add_spacer(height=self.s(4))
            dpg.add_text("needs Druta running as administrator", tag="hrs_admin_hint",
                         color=DIM)

        with dpg.window(label="Licences", tag="win_licence", show=False,
                        width=self.s(860), height=self.s(640),
                        pos=[self.s(120), self.s(90)]):
            dpg.add_text("Druta  -  GNU General Public License, version 3 or "
                         "later", color=ACCENT)
            dpg.add_text("Copyright (C) 2026 Thermetery Technology Co Limited",
                         color=DIM)
            dpg.add_spacer(height=self.s(4))
            with dpg.tab_bar():
                with dpg.tab(label="GPL-3.0 (Druta)"):
                    dpg.add_input_text(default_value=self.read_licence("COPYING"),
                                       multiline=True, readonly=True,
                                       width=-1, height=self.s(520),
                                       tag="lic_gpl")
                    self.bind("lic_gpl", "mono")
                with dpg.tab(label="Third-party notices"):
                    dpg.add_text(
                        "Licences of software redistributed inside Druta.exe. "
                        "Running from source redistributes none of it.",
                        color=DIM, wrap=self.s(820))
                    dpg.add_input_text(
                        default_value=self.read_licence(
                            "THIRD-PARTY-NOTICES.md"),
                        multiline=True, readonly=True,
                        width=-1, height=self.s(496), tag="lic_third")
                    self.bind("lic_third", "mono")

        # GPLv3 section 5(d): "If the work has interactive user interfaces,
        # each must display Appropriate Legal Notices." Section 0 defines those
        # as "a convenient and prominently visible feature that (1) displays an
        # appropriate copyright notice, and (2) tells the user that there is no
        # warranty for the work ..., that licensees may convey the work under
        # this License, and how to view a copy of this License."
        #
        # This box is that feature - the GPL's own appendix names an "about
        # box" as the GUI equivalent of the terminal startup notice. The
        # s5(d) carve-out ("if the Program has interactive interfaces that do
        # not display Appropriate Legal Notices, your work need not make them
        # do so") does NOT apply: it exempts a modifier from retrofitting
        # notices onto an upstream work that lacked them, and there is no
        # upstream here - Druta is original work.
        with dpg.window(label="About Druta", tag="win_about", show=False,
                        width=self.s(620), height=self.s(430),
                        pos=[self.s(180), self.s(160)]):
            dpg.add_text(f"Thermetery Druta {__version__}", color=ACCENT)
            dpg.add_text(describe_backend(), color=DIM, wrap=self.s(580))
            dpg.add_text("Copyright (C) 2026 Thermetery Technology Co Limited")
            dpg.add_text(
                "This program comes with ABSOLUTELY NO WARRANTY. It is free "
                "software, and you are welcome to redistribute it under the "
                "terms of the GNU General Public License, either version 3 of "
                "the License, or (at your option) any later version. See "
                "Help > Licences for the full text, the COPYING file "
                "distributed with this program, or "
                "<https://www.gnu.org/licenses/gpl-3.0.html>.",
                wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text(
                "Druta bundles third-party software under its own terms - "
                "see Help > Licences. nvtune is a separate program and is "
                "not bundled.", color=DIM, wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text(
                "DRUTA IS AN INDEPENDENT, UNOFFICIAL TOOL. IT IS NOT "
                "AFFILIATED WITH, SPONSORED BY, OR ENDORSED BY NVIDIA "
                "CORPORATION, ASUSTEK COMPUTER INC., OR MICRO-STAR "
                "INTERNATIONAL CO., LTD.", color=WARN, wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_separator()
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("Monitor and tuner for TU102 (Titan RTX) and GP102 "
                         "(Titan Xp). Per-card quantities - V/F point count, "
                         "clock grid, domain names - are probed from the "
                         "driver rather than assumed. Developed against a "
                         "Titan RTX die on a 2080 Ti board, "
                         "and a stock Titan Xp.", wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("docs/README.md, in the source folder shipped beside "
                         f"this app, leads to the hardware documentation: the "
                         f"{self.step_khz() / 1000:.3f} MHz clock "
                         "quantisation and phase rules, the two-knob voltage "
                         "mechanism, what is reversible, and the footguns this "
                         "tool deliberately does not put behind a button.",
                         color=DIM, wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("This window follows one card at a time. Device > "
                         "Card switches in place, rebuilding every control "
                         "from the new card's own measurements; the same menu "
                         "opens a second window if you want to watch both.",
                         color=DIM, wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text("The core/mem offset sliders and the V/F curve are the "
                         "SAME delta table, and Afterburner writes it too - "
                         "drive clocks from ONE tool at a time.", color=WARN,
                         wrap=self.s(580))
            dpg.add_spacer(height=self.s(6))
            dpg.add_text(f"backend: {self.gpu.status_line()}", color=DIM)

    # ====================================================================== #
    #  TIMINGS                                                               #
    # ====================================================================== #
    # THE READ PATH cannot write: timings.py talks to nvtune through a
    # whitelist of read-only subcommands and refuses
    # --commit/--force/set/restore/apply/daemon before a process is created.
    # Writing an FBPA timing register can hang the machine and corrupt VRAM,
    # so that refusal is code, not a convention (see timings._check_argv).
    #
    # THE TAB ITSELF CAN WRITE, through one other module. timingwrite.py is the
    # only thing in Druta that may build a writing argv, and the Edit panel
    # below drives it. This banner used to say the tab could not write at all,
    # which was false from the moment timingwrite.py landed and contradicted
    # TIM_READONLY twenty lines further down.
    #
    # WHAT THE TAB IS FOR: a timing register holds a CYCLE COUNT, and a cycle
    # count is meaningless without the memory clock it was counted against.
    # The same registers read as garbage at idle and as textbook GDDR6 at P0.
    # So every number here is shown WITH the clock its snapshot was taken at,
    # and the comparison view puts what a field's cycle count did next to what
    # the clock did between the same two states - two ratios agreeing is what
    # proves the decode is real.
    TIM_COLS = (("field", 118), ("register", 88), ("bits", 76),
                ("cycles", 62), ("new value", 104),
                ("ns at the capture clock", 250), ("what it is", 560))

    # "This tab cannot write" was still being said here long after it stopped
    # being true - the same claim a comment further up already records as
    # having been wrong. The boundary is between MODULES, not tabs.
    TIM_READONLY = ("Reading goes through nvtune's read-only subcommands: "
                    "timings.py cannot build a writing command line at all. "
                    "Writing lives in one other module, timingwrite.py, and "
                    "THIS TAB DRIVES IT - the Apply button below is that "
                    "module.")

    TIM_WRITEWARN = (
        "WRITING A TIMING REGISTER CAN HANG THE MACHINE AND CORRUPT VRAM. "
        "Measured on our hardware: GP102 (Pascal) accepts these writes; TU102 "
        "(Turing) rejects every one of them at the hardware. A stock backup for "
        "THIS card is taken before the first write, and 'Restore stock' puts it "
        "back. Timings are selected per memory CLOCK BAND, so a write edits the "
        "band the card is in right now.")

    # verdict -> colour for the comparison table. 'flat' is DIM, not red: a
    # field that does not move with the clock is usually a mode or bus
    # turnaround value counted in cycles by design, not a broken decode.
    CMP_COL = {"tracks": GOOD, "flat": DIM, "partial": WARN, "--": DIM}

    def build_timings(self):
        # The capture controls used to sit in a row of their own at the top of
        # the tab, above a paragraph arguing that a P2 capture is as good as a
        # P0 one. Both were written when P0 was hard to reach. Ctrl+H holds it
        # directly now, so the argument is gone and the buttons have moved down
        # beside the edit controls - one block of actions instead of two.
        dpg.add_tab(label="  Timings  (needs nvtune)  ", tag="tab_tim")
        dpg.add_child_window(tag="page_timings", parent="tab_tim",
                             width=-1, height=-1, border=False)
        dpg.push_container_stack("page_timings")
        try:
            dpg.add_text("", tag="tim_busy", color=ACCENT)
            # THE headline. A capture taken at idle is the same class of error
            # as a capture taken across a reclock - an authoritative-looking
            # number measured against the wrong state - so it gets the same
            # loudness, at the top, before the table anyone would read.
            dpg.add_text("", tag="tim_state", color=WARN, wrap=self.s(1100))
            # where the last induced load actually landed, and what lever is
            # left if it landed short
            dpg.add_text("", tag="tim_induce_note", color=WARN, show=False,
                         wrap=self.s(1100))
            # Said once, at the top, in the tab's own colour rather than
            # buried in the read-only paragraph: this is the only tab that
            # does nothing at all without a second program installed, and the
            # tab label alone is easy to miss once the tab is open.
            # THE SETUP SCREEN. Shown INSTEAD of the tab's contents, not above
            # them: without nvtune every control below is inert, and a live
            # -looking table nobody can refresh is worse than an empty tab. It
            # names which of the two halves is missing and puts that half's
            # action first, because "not available" is not something anyone can
            # act on - "the exe is not where I looked" and "the driver is not
            # running" have completely different fixes.
            with dpg.group(tag="tim_needs", show=False):
                dpg.add_spacer(height=self.s(20))
                dpg.add_text("NVTUNE IS NOT LOADED", tag="tim_setup_head",
                             color=BAD)
                self.bind("tim_setup_head", "big")
                dpg.add_spacer(height=self.s(6))
                dpg.add_text("", tag="tim_setup_what", color=TEXT,
                             wrap=self.s(980))
                dpg.add_spacer(height=self.s(10))
                # the specific degradation, from timings.available()
                dpg.add_text("", tag="tim_reason", color=WARN,
                             wrap=self.s(980))
                dpg.add_spacer(height=self.s(16))
                dpg.add_text("", tag="tim_step1", color=ACCENT)
                self.bind("tim_step1", "sel")
                dpg.add_spacer(height=self.s(4))
                with dpg.group(horizontal=True):
                    dpg.add_button(label="Locate nvtune.exe...",
                                   tag="tim_locate", height=self.s(34),
                                   width=self.s(260),
                                   callback=self.open_locate_nvtune)
                    dpg.add_spacer(width=self.s(14))
                    # Its driver is test-signed, so it needs a machine in test
                    # signing mode. The button EXPLAINS before it offers - see
                    # open_testsign; the commands are shown, copiable, and the
                    # red one is dead unless the machine can take them.
                    dpg.add_button(label="Enable test signing...",
                                   tag="tim_testsign", height=self.s(34),
                                   width=self.s(260),
                                   callback=self.open_testsign)
                dpg.add_spacer(height=self.s(16))
                dpg.add_text(
                    "nvtune is a separate program by Sebastian Marrufo, "
                    "GPL-3.0-or-later, not shipped with Druta:",
                    color=DIM, wrap=self.s(980))
                dpg.add_input_text(tag="tim_upstream", readonly=True,
                                   width=self.s(560),
                                   default_value=timings.NVTUNE_HOME)
                self.bind("tim_upstream", "mono")
                dpg.add_spacer(height=self.s(10))
                dpg.add_text(
                    "Everything else in Druta works without it - only this tab "
                    "needs BAR0. Its driver is self-signed, so loading it costs "
                    "Secure Boot, Memory Integrity and driver-signature "
                    "enforcement, machine-wide. Read what the button says "
                    "before you use it.", color=DIM, wrap=self.s(980))
            # EVERYTHING THE TAB DOES, in one group, so it can be taken
            # off screen wholesale when nvtune is not loaded. A dead table
            # over a dead write panel with one small band of explanation
            # at the top is not a state anyone can act on; the setup panel
            # above replaces it entirely.
            with dpg.group(tag="tim_work"):
                dpg.add_spacer(height=self.s(4))
                dpg.add_text(self.TIM_READONLY, tag="tim_ro", color=DIM,
                             wrap=self.s(1100))

                # ---- header: the identity, and THE clock this decode is against #
                with dpg.child_window(tag="pan_tim_hdr", width=-1,
                                      height=self.s(104), border=True,
                                      no_scrollbar=True, no_scroll_with_mouse=True):
                    dpg.add_text("--", tag="tim_ident", color=ACCENT)
                    dpg.add_text("--", tag="tim_clock")
                    dpg.add_text("", tag="tim_warn", color=BAD, show=False,
                                 wrap=self.s(1100))
                    dpg.add_text("", tag="tim_words", color=DIM)
                    for t in ("tim_ident", "tim_clock", "tim_words"):
                        self.bind(t, "mono")

                # NOT behind a collapsing header. It was, on the reasoning that a
                # writing control should take a deliberate act to reach - but the
                # act it actually gated was reading the warning, while the editable
                # cells it describes sat in plain sight in the table below. A fold
                # that hides the explanation and not the controls is worse than no
                # fold, so the whole thing is exposed and the hazard text leads.
                dpg.add_spacer(height=self.s(6))
                dpg.add_text("EDIT TIMINGS  ·  writes to the memory controller",
                             color=BAD)
                dpg.add_text(self.TIM_WRITEWARN, color=BAD,
                             wrap=self.s(1100), tag="tw_warn")
                dpg.add_text("Edit the 'new value' column in the table below. A "
                             "cell is green while it matches the register and red "
                             "once it does not; only red rows are written.",
                             color=DIM, wrap=self.s(1100), tag="tw_hint")
                dpg.add_spacer(height=self.s(4))
                dpg.add_text("no edits - every cell matches the register",
                             tag="tw_plan", color=TEXT, wrap=self.s(1100))
                dpg.add_spacer(height=self.s(4))
                # Two rows, grouped by what the controls DO. `force` modifies Apply
                # and belongs beside it; Revert and Restore are the two ways back
                # and belong together. One ragged row mixing a checkbox with three
                # different button widths is what this replaced.
                with dpg.group(horizontal=True):
                    dpg.add_button(label="Apply to memory controller",
                                   tag="tw_apply", width=self.s(260),
                                   callback=self.tw_apply)
                    dpg.add_spacer(width=self.s(10))
                    dpg.add_checkbox(label="force  (write despite range warnings)",
                                     tag="tw_force")
                dpg.add_spacer(height=self.s(2))
                with dpg.group(horizontal=True):
                    dpg.add_button(label="Revert edits", tag="tw_clear",
                                   width=self.s(150), callback=self.tw_clear)
                    dpg.add_spacer(width=self.s(10))
                    dpg.add_button(label="Restore stock", tag="tw_restore",
                                   width=self.s(150), callback=self.tw_restore)
                with dpg.group(horizontal=True):
                    dpg.add_button(label="Save timing profile...",
                                   tag="tw_save_profile", callback=self.tw_save_profile)
                    dpg.add_button(label="Load timing profile...",
                                   tag="tw_load_profile", callback=self.tw_load_profile)
                dpg.add_text("Save includes the captured values and your edits. "
                             "Load replaces staged edits; review and Apply to write.",
                             color=DIM, wrap=self.s(1100))
                dpg.add_text("", tag="tw_profile_status", color=TEXT, wrap=self.s(1100))
                dpg.add_spacer(height=self.s(6))
                dpg.add_separator()
                dpg.add_spacer(height=self.s(6))
                # READ controls, sharing the write panel's block rather than a row
                # of their own at the top of the tab. The separator above is what
                # keeps them out of the red write block: nothing below it writes a
                # register. (It was described here before it existed - the comment
                # claimed a boundary the layout did not draw.)
                with dpg.group(horizontal=True):
                    # THE read button, and the only one that gets you a reading
                    # worth having. Blue: it is the primary action on this tab, and
                    # it is the one that changes the card's state.
                    dpg.add_button(label="Read memory timings  (will hold P0)",
                                   tag="tim_read", width=self.s(300),
                                   callback=self.timings_read_p0)
                    with dpg.theme() as read_th:
                        with dpg.theme_component(dpg.mvAll):
                            dpg.add_theme_color(dpg.mvThemeCol_Button, (26, 84, 152))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                                (34, 108, 192))
                            dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                                (44, 132, 232))
                            dpg.add_theme_color(dpg.mvThemeCol_Text, (238, 245, 255))
                    dpg.bind_item_theme("tim_read", read_th)
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text(
                            "Puts the card in its top memory band and reads the\n"
                            "timing registers there - the only state whose timings\n"
                            "mean anything.\n\n"
                            "It HOLDS P0 with the V/F point lock, the same lock\n"
                            "Ctrl+H uses, and LEAVES IT ON. That is deliberate:\n"
                            "the band is still up afterwards, so 'Re-read timings'\n"
                            "beside this becomes a cheap sanity check instead of\n"
                            "another round trip. Ctrl+H, Release or 'Reset all to\n"
                            "stock' drop the hold.\n\n"
                            "If the hold cannot be taken - controls locked, no\n"
                            "readable V/F curve - it falls back to a CUDA memcpy\n"
                            "load and captures while that runs, which reaches the\n"
                            "same band but only for as long as the load lasts.\n\n"
                            "If the card is ALREADY at P0 it captures directly:\n"
                            "measured, opening a CUDA context on a P0 card pulls\n"
                            "it DOWN to P2.")
                    dpg.add_spacer(width=self.s(10))
                    # Demoted from "Capture" to what it is actually for. On its own
                    # it usually samples idle, which is the error this whole tab
                    # exists to prevent - it earns its place as the cheap re-read
                    # once the blue button has the band held.
                    dpg.add_button(label="Re-read timings", tag="tim_cap",
                                   width=self.s(150), callback=self.timings_capture)
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text(
                            "Reads the registers again, right now, in whatever\n"
                            "state the card happens to be in, and files the result\n"
                            "under that memory clock.\n\n"
                            "A SANITY CHECK, not the way to get a reading: on an\n"
                            "idle card this returns idle timings, which say nothing\n"
                            "about performance. Use the blue button for a reading\n"
                            "worth having, then this to confirm it is stable.\n\n"
                            "It is also how you capture a SECOND state to prove the\n"
                            "decode: read held at P0, release, let the card idle,\n"
                            "re-read. The comparison below then shows each field's\n"
                            "cycle ratio beside the clock ratio.\n\n"
                            "Nothing here writes to the GPU.")
                    dpg.add_spacer(width=self.s(10))
                    # Armed by default: the memory p-state cannot be forced on this
                    # card, so catching the top band when it happens is worth
                    # having on. Costs nothing while it waits.
                    dpg.add_checkbox(label="Auto-capture at P0", tag="tim_auto",
                                     default_value=True,
                                     callback=self.timings_auto_toggled)
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text(
                            "Captures the first time the card reaches its top\n"
                            "memory state, and again on each re-entry. Start a\n"
                            "game and come back: a valid capture will be waiting.\n\n"
                            "It reads. It never writes.")
                dpg.add_text("", tag="tw_result", color=TEXT, wrap=self.s(1100))
                dpg.add_text("", tag="tw_backup", color=DIM, wrap=self.s(1100))
                dpg.add_spacer(height=self.s(4))
                dpg.add_separator()

                dpg.add_spacer(height=self.s(4))
                with dpg.child_window(tag="pan_tim", width=-1, height=self.s(360)):
                    dpg.add_text("DECODED TIMINGS  ·  broadcast aperture",
                                 tag="tim_title", color=ACCENT)
                    dpg.add_text("", tag="tim_sub", color=DIM, wrap=self.s(1100))
                    dpg.add_separator()
                    with dpg.table(tag="tim_table", header_row=True,
                                   no_host_extendX=True,
                                   policy=dpg.mvTable_SizingFixedFit,
                                   borders_innerH=True, borders_innerV=True):
                        self.tim_columns()

                dpg.add_spacer(height=self.s(4))
                with dpg.child_window(tag="pan_cmp", width=-1, height=self.s(300)):
                    dpg.add_text("CAPTURES COMPARED  ·  cycle ratio vs clock "
                                 "ratio", color=ACCENT)
                    dpg.add_text("", tag="cmp_hint", color=DIM, wrap=self.s(1100))
                    dpg.add_text("", tag="cmp_legend", color=TEXT,
                                 wrap=self.s(1100), show=False)
                    dpg.add_separator()
                    dpg.add_table(tag="cmp_table", header_row=True,
                                  no_host_extendX=True,
                                  policy=dpg.mvTable_SizingFixedFit,
                                  borders_innerH=True, borders_innerV=True)

                dpg.add_spacer(height=self.s(4))
                # Hidden while the partitions agree, which is the normal case on
                # this card - six identical copies of the same table would bury the
                # one line that actually matters.
                with dpg.child_window(tag="pan_div", width=-1, height=self.s(150),
                                      show=False):
                    dpg.add_text("PARTITION DIVERGENCE", color=BAD)
                    dpg.add_text("", tag="div_sub", color=DIM, wrap=self.s(1100))
                    dpg.add_separator()
                    dpg.add_table(tag="div_table", header_row=True,
                                  no_host_extendX=True,
                                  policy=dpg.mvTable_SizingFixedFit,
                                  borders_innerH=True, borders_innerV=True)
        finally:
            dpg.pop_container_stack()

    def tim_columns(self):
        # parent named explicitly: these columns are re-created on every
        # redraw, when there is no container stack to deduce a parent from
        for label, w in self.TIM_COLS:
            dpg.add_table_column(label=label, parent="tim_table",
                                 width_fixed=True,
                                 init_width_or_weight=self.s(w))

    # ---- the editable cell ------------------------------------------------ #
    def tw_theme(self, key, colour):
        """Cached text-colour theme. Built lazily because the table is torn down
        and rebuilt on every capture, and rebuilding a theme per row per capture
        leaks DPG items."""
        th = self._tw_themes.get(key)
        if th is None:
            with dpg.theme() as th:
                with dpg.theme_component(dpg.mvAll):
                    dpg.add_theme_color(dpg.mvThemeCol_Text, colour)
            self._tw_themes[key] = th
        return th

    def tw_cell(self, f, cycles):
        """The 'new value' cell for one field.

        Green while it still equals the cycle count actually in the register,
        red the moment it does not - so 'this row will be written' is visible
        without reading the plan text. A field we would refuse to write anyway
        (structural, or in an inferred-offset register) gets no input at all:
        offering an editable box and then rejecting the click is worse than not
        offering it."""
        tag = f"twv_{f.name}"
        if cycles is None or f.structural or f.inferred:
            dpg.add_text("--", color=DIM)
            self.bind(dpg.last_item(), "mono")
            with dpg.tooltip(dpg.last_item()):
                dpg.add_text(
                    "not writable: " + ("this register's offset is INFERRED, "
                                        "not observed" if f.inferred else
                                        "structural - a training/phase value "
                                        "with no safe direction to nudge"),
                    wrap=self.s(420))
            return
        self._tw_base[f.name] = cycles
        staged = self._tw_pending.get(f.name, cycles)
        dpg.add_input_int(tag=tag, default_value=staged, width=self.s(92),
                          min_value=0, max_value=f.max_value,
                          min_clamped=True, max_clamped=True,
                          step=1, callback=self.tw_cell_edit,
                          user_data=f.name)
        dpg.bind_item_theme(tag, self.tw_theme(
            "chg" if staged != cycles else "ok",
            BAD if staged != cycles else GOOD))

    def tw_cell_edit(self, sender, app_data, user_data):
        name, val = user_data, int(app_data)
        base = self._tw_base.get(name)
        if base is not None and val == base:
            self._tw_pending.pop(name, None)
        else:
            self._tw_pending[name] = val
        tag = f"twv_{name}"
        if dpg.does_item_exist(tag):
            changed = name in self._tw_pending
            dpg.bind_item_theme(tag, self.tw_theme("chg" if changed else "ok",
                                                   BAD if changed else GOOD))
        self.tw_plan()

    # ---- timing profile files (never commit) ------------------------------ #
    def tw_profile_status(self, message, ok=True):
        dpg.set_value("tw_profile_status", message)
        dpg.configure_item("tw_profile_status", color=TEXT if ok else BAD)

    def tw_save_profile(self, sender=None, app_data=None, user_data=None):
        self.open_timing_profile(save=True)

    def tw_load_profile(self, sender=None, app_data=None, user_data=None):
        self.open_timing_profile(save=False)

    def open_timing_profile(self, *, save):
        if getattr(self, "_tim_profile_dialog", False):
            return
        if getattr(self, "_tim_busy", False) or getattr(self, "_closing", False):
            self.tw_profile_status("Wait for the timing capture to finish.", False)
            return
        ft, snap = self._tim_ft, self._tim
        if ft is None or snap is None or not snap.ok:
            self.tw_profile_status("Read memory timings before saving or loading a profile.", False)
            return
        # Freeze what Save means at the click. The picker runs off-thread and
        # neither a new capture nor later edits may silently change that file.
        try:
            document = timingprofiles.make_profile(snap, ft, self._tw_pending) if save else None
        except ValueError as exc:
            self.tw_profile_status(str(exc), False)
            return
        generation, gpu = self._gpu_gen, self.gpu
        pending = dict(self._tw_pending)
        folder = paths.profile_dir() / "timings"
        try:
            folder.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            self.tw_profile_status(f"Cannot open the timing profile folder: {exc}", False)
            return
        self._tim_profile_dialog = True
        self.tw_profile_status("Choose a timing profile file...")

        def worker():
            try:
                loaded = None
                path, error = self.pick_file_native(
                    "Save timing profile" if save else "Load timing profile",
                    str(folder), "timings.json" if save else "",
                    (("Timing profiles (*.json)", "*.json"),), save=save)
                if path and not error:
                    if save:
                        startup.atomic_json(path, document)
                    else:
                        loaded = timingprofiles.read_profile(path, ft)
                self._tim_profile_result = (generation, gpu, pending, save, path,
                                            error, loaded)
            except Exception as exc:
                self._tim_profile_result = (generation, gpu, pending, save, "",
                                            str(exc), None)

        threading.Thread(target=worker, daemon=True, name="Druta-timing-profile").start()

    def poll_timing_profile(self):
        result = getattr(self, "_tim_profile_result", None)
        if result is None:
            return
        self._tim_profile_result = None
        self._tim_profile_dialog = False
        generation, gpu, pending, save, path, error, document = result
        if generation != self._gpu_gen or gpu is not self.gpu:
            self.log("Timing profile dialog belonged to the previous card; nothing loaded.", None)
            return
        if error:
            self.tw_profile_status(error, False)
        elif not path:
            self.tw_profile_status("File selection cancelled.")
        elif save:
            self.tw_profile_status(f"Saved timing profile: {path}")
        elif pending != self._tw_pending:
            self.tw_profile_status("Edits changed while the file picker was open; load again to replace them.", False)
        else:
            self.stage_timing_profile(document, path)

    def stage_timing_profile(self, document, path=""):
        # Revalidate on the UI thread against the current helper table before
        # replacing any edits. No setting is sent to hardware by this method.
        try:
            saved_slot = document.get("slot")
            if saved_slot and saved_slot != self.gpu.slot():
                raise ValueError(f"Profile belongs to {saved_slot}; select that GPU before loading.")
            assignments = timingprofiles.validate_fields(document["fields"], self._tim_ft)
            missing = set(assignments) - self._tw_base.keys()
            if missing:
                raise ValueError("Capture these fields before loading: " + ", ".join(sorted(missing)))
        except (ValueError, KeyError) as exc:
            self.tw_profile_status(str(exc), False)
            return
        self._tw_pending = {name: value for name, value in assignments.items()
                            if value != self._tw_base[name]}
        for name, base in self._tw_base.items():
            tag = f"twv_{name}"
            if dpg.does_item_exist(tag):
                dpg.set_value(tag, self._tw_pending.get(name, base))
                changed = name in self._tw_pending
                dpg.bind_item_theme(tag, self.tw_theme("chg" if changed else "ok",
                                                      BAD if changed else GOOD))
        self.tw_plan()
        capture = document.get("capture") or {}
        card, band = capture.get("gpu"), capture.get("band")
        source = " Source GPU and clock band were not recorded."
        if isinstance(card, dict) and isinstance(band, dict):
            source = (f" Captured on {card.get('codename', '?')} at "
                      f"{band.get('memory_mhz_reported', '?')} MHz reported memory clock "
                      f"(P{band.get('pstate', '?')}).")
        self.tw_profile_status(f"Loaded {len(assignments)} fields; {len(self._tw_pending)} changes staged. "
                               f"Review the preview before Apply. {path}" + source)

    # ---- the write panel -------------------------------------------------- #
    # These run INLINE rather than on the capture worker's thread. A write is
    # four short subprocess spawns (dry run, commit, two reads) and finishes in
    # well under a second; if nvtune ever hangs long enough for that to matter,
    # the memory controller is in a state where a responsive UI is not the
    # problem worth solving.
    def tw_clear(self, sender=None, app_data=None, user_data=None):
        """Put every cell back to the value in the register. Undoes edits; does
        NOT undo a write that already happened - that is 'Restore stock'."""
        self._tw_pending = {}
        for name, base in self._tw_base.items():
            tag = f"twv_{name}"
            if dpg.does_item_exist(tag):
                dpg.set_value(tag, base)
                dpg.bind_item_theme(tag, self.tw_theme("ok", GOOD))
        dpg.set_value("tw_result", "")
        self.tw_plan()

    def tw_plan(self):
        """Refresh the staged-plan text and the Apply button's colour.

        Shows OUR refusals first - they are the ones the user can act on - then
        a read-only preview of the requested write."""
        self.tw_button()
        if not self._tw_pending:
            dpg.set_value("tw_plan", "no edits - every cell matches the "
                                     "register")
            dpg.configure_item("tw_plan", color=TEXT)
            return
        ft = getattr(self, "_tim_ft", None)
        snap = self._tim
        problems = timingwrite.check(self._tw_pending, ft, snap)
        try:
            p = timingwrite.plan(self._tw_pending, self.gpu.slot())
            body = p.summary()
            colour = BAD if not p.ok else WARN if p.needs_force else GOOD
        except Exception as e:                                  # noqa: BLE001
            body, colour = f"preview failed: {e}", BAD
        if problems:
            body = ("REFUSED before nvtune is consulted:\n  - "
                    + "\n  - ".join(problems) + "\n\n" + body)
            colour = BAD
        dpg.set_value("tw_plan", body)
        dpg.configure_item("tw_plan", color=colour)

    def tw_reconcile_capture(self, snap, field_table):
        """Retire only edits confirmed by a fresh read of this card's top band.

        A failed or idle capture cannot say whether a write landed. Check the
        decoded broadcast value against the raw word and every active FBPA
        partition before treating an assignment as resolved.
        """
        if (snap is None or not snap.ok or not snap.mem_stable
                or snap.perf_band is not True or not snap.scopes
                or field_table is None or not same_slot(snap.slot, self.gpu.slot())):
            return
        broadcast = snap.registers.get("broadcast")
        if not isinstance(broadcast, dict):
            return
        for name, requested in tuple(self._tw_pending.items()):
            field = field_table.by_name(name)
            reading = snap.by_name(name)
            if (field is None or reading is None or reading.field != field
                    or field.structural or field.inferred or not field.width_consistent
                    or type(requested) is not int or type(reading.cycles) is not int
                    or reading.cycles != requested):
                continue
            word = broadcast.get(field.register)
            if type(word) is not int or field.extract(word) != requested:
                continue
            if any(type((snap.registers.get(scope) or {}).get(field.register)) is not int
                   or field.extract(snap.registers[scope][field.register]) != requested
                   for scope in snap.scopes):
                continue
            self._tw_pending.pop(name, None)

    def tw_button(self):
        """Apply goes red exactly when clicking it would write to the memory
        controller, and sits neutral when it would do nothing. The button and
        the red cells are the same signal said twice, which is the point: the
        control that does the dangerous thing should look like it."""
        count = len(self._tw_pending)
        band = "armed" if count else "idle"
        button_state = (band, count)
        if self._tw_btn == button_state or not dpg.does_item_exist("tw_apply"):
            return
        self._tw_btn = button_state
        if band == "idle":
            dpg.bind_item_theme("tw_apply", 0)
            dpg.configure_item("tw_apply", label="Apply to memory controller")
            return
        th = self._tw_themes.get("btn")
        if th is None:
            with dpg.theme() as th:
                with dpg.theme_component(dpg.mvAll):
                    dpg.add_theme_color(dpg.mvThemeCol_Button, (122, 30, 34))
                    dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered,
                                        (160, 40, 45))
                    dpg.add_theme_color(dpg.mvThemeCol_ButtonActive,
                                        (190, 50, 55))
                    dpg.add_theme_color(dpg.mvThemeCol_Text, (255, 235, 235))
            self._tw_themes["btn"] = th
        dpg.bind_item_theme("tw_apply", th)
        dpg.configure_item(
            "tw_apply",
            label=f"Apply {count} change(s) to the memory "
                  f"controller")

    def tw_apply(self, sender=None, app_data=None, user_data=None):
        if getattr(self, "_i2c_busy", False) or getattr(self, "_profile_pending", None):
            self.log("wait for I2C verification and restoration before writing timings", False)
            return
        if not self.guard():
            return
        if not self._tw_pending:
            return
        ft = getattr(self, "_tim_ft", None)
        problems = timingwrite.check(self._tw_pending, ft, self._tim)
        ready, reason = self.timing_write_ready()
        if not ready:
            problems.append(reason)
        if problems:
            dpg.set_value("tw_result", "not applied - " + "; ".join(problems))
            dpg.configure_item("tw_result", color=BAD)
            return
        path, made, err = timingwrite.ensure_backup(self.gpu)
        dpg.set_value("tw_backup",
                      (f"stock backup {'taken now' if made else 'already held'}"
                       f": {path}") if not err else f"BACKUP FAILED: {err}")
        if err:
            dpg.set_value("tw_result",
                          "not applied - refusing to write without a stock "
                          "backup for this card")
            dpg.configure_item("tw_result", color=BAD)
            return
        self.autosave_before("timing-write")
        force = bool(dpg.get_value("tw_force"))
        _plan, results = timingwrite.apply(dict(self._tw_pending),
                                           self.gpu.slot(), force=force,
                                           before_commit=self.timing_write_ready)
        lines, worst = [], GOOD
        for r in results:
            lines.append(f"{r.name}: {r.before} → asked {r.requested}, "
                         f"reads {r.after}   "
                         f"{timingwrite.OUTCOME_TEXT[r.outcome]}"
                         + (f"  ({r.detail})" if r.detail else ""))
            if r.outcome == timingwrite.LANDED:
                continue
            worst = WARN if r.outcome == timingwrite.TOOL_REFUSED else BAD
        if any(r.outcome == timingwrite.DROPPED for r in results):
            lines.append("A dropped write REACHED the hardware and was "
                         "rejected there - that is a property of this GPU, not "
                         "of the tool. Measured: TU102 rejects all of them.")
        dpg.set_value("tw_result", "\n".join(lines))
        dpg.configure_item("tw_result", color=worst)
        for ln in lines:
            self.log("timing: " + ln, None)
        self.timings_capture()

    def timing_write_ready(self):
        """Recheck write permission and the live clock band at the commit boundary."""
        if not self.guard():
            return False, "controls are locked or another operation owns the card"
        if not timings.known_timing_layout(getattr(getattr(self, "_tim", None), "codename", None)):
            return False, "the timing register layout is unknown; no timing write"
        floor = getattr(getattr(self, "_tim", None), "band_floor", None)
        if (isinstance(floor, bool) or not isinstance(floor, (int, float))
                or not math.isfinite(floor) or floor <= 0):
            return False, "top memory band is unknown; capture timings again before writing"
        try:
            live = self.gpu.read()
            memory, pstate, offset = live.get("mem"), live.get("pstate"), live.get("mem_off")
        except Exception as exc:
            return False, f"live memory clock could not be checked: {exc}"
        if (isinstance(offset, bool) or not isinstance(offset, (int, float))
                or not math.isfinite(offset)):
            return False, "live memory offset is unknown; no timing write"
        # NVML's offset wire unit is half one reported-clock MHz. Compare the
        # underlying enumerated band, so a deliberate negative memory offset
        # does not turn a real P0 reading into a false idle classification.
        ready = timings.in_performance_band(
            memory, pstate, self._tim.mem_states, self._tim.codename,
            mem_offset=offset / 2.0)
        if ready is not True:
            return False, (f"live memory clock {memory!r}, state {pstate!r}, offset "
                           f"{offset / 2:g} MHz do not confirm the captured top band "
                           f"(nominal floor {floor:g} MHz); no timing write")
        return True, "live memory clock is in the captured top band"

    def tw_restore(self, sender=None, app_data=None, user_data=None):
        if getattr(self, "_i2c_busy", False) or getattr(self, "_profile_pending", None):
            self.log("wait for I2C verification and restoration before restoring timings", False)
            return
        # existing_backup_path, not card_backup_path: a backup taken before the
        # slot joined the filename still restores this card, and offering to
        # restore only the new name would hide it.
        path = (timingwrite.existing_backup_path(self.gpu)
                or timingwrite.card_backup_path(self.gpu))
        code, boot0 = timingwrite.backup_describes(path)
        if code is None:
            dpg.set_value("tw_result", f"no stock backup for this card at {path}")
            dpg.configure_item("tw_result", color=BAD)
            return
        if not timings.known_timing_layout(code):
            dpg.set_value("tw_result", f"restore refused: unknown timing register layout {code}")
            dpg.configure_item("tw_result", color=BAD)
            return
        ok, out = timingwrite.restore(path, self.gpu.slot())
        dpg.set_value("tw_result",
                      f"restore from {code} backup ({boot0}): "
                      + ("done" if ok else "FAILED") + f"\n{out}")
        dpg.configure_item("tw_result", color=GOOD if ok else BAD)
        self.log(f"timing restore from {path}: {'ok' if ok else 'failed'}", ok)
        self._tw_pending = {}
        self.tw_plan()
        self.timings_capture()

    def open_testsign(self, sender=None, app_data=None, user_data=None):
        """Open the dialog, and decide THERE whether the red button is live.

        Every gate is re-read on each open rather than cached: Secure Boot can
        be turned off in firmware and the machine rebooted between one look at
        this dialog and the next, and a stale answer would either block a
        legitimate press or offer one that is going to fail."""
        sb = self.secure_boot_state()
        bl = self.bitlocker_on()
        admin = is_admin()
        lines, blocked = [], []
        if sb is True:
            lines.append("Secure Boot is ON. These commands cannot be applied "
                         "while it is - Windows refuses nointegritychecks "
                         "outright. Turn it off in firmware first.")
            blocked.append("secure boot")
        elif sb is False:
            lines.append("Secure Boot: OFF (checked, not assumed).")
        else:
            lines.append("Secure Boot state could not be read on this machine. "
                         "Confirm it is off yourself before running these.")
        if not admin:
            lines.append("Druta is NOT running as administrator - bcdedit "
                         "will refuse. Restart it elevated.")
            blocked.append("not elevated")
        if bl:
            lines.append(f"BITLOCKER IS ON ({bl}). Changing boot "
                         f"configuration can force a recovery-key prompt at "
                         f"the next boot. Suspend BitLocker first, and have "
                         f"your recovery key to hand before you reboot.")
        elif bl is None:
            lines.append("BitLocker status could not be read. If any volume is "
                         "protected, suspend it first - a boot-config change "
                         "can trigger a recovery-key prompt.")
        dpg.set_value("ts_state", "\n".join(lines))
        dpg.configure_item("ts_state",
                           color=BAD if blocked else (WARN if bl else GOOD))
        dpg.configure_item("ts_run", enabled=not blocked)
        dpg.set_value("ts_result", "")
        dpg.configure_item("win_testsign", show=True)
        dpg.focus_item("win_testsign")

    def run_testsign(self, sender=None, app_data=None, user_data=None):
        """Run the three commands, report each one honestly.

        Refuses again here rather than trusting the button's enabled state -
        the dialog can sit open while the machine changes underneath it, and
        this is a boot-configuration write."""
        if self.secure_boot_state() is True or not is_admin():
            dpg.set_value("ts_result",
                          "refused: re-checked at the click and the machine is "
                          "not ready (Secure Boot on, or not elevated).")
            dpg.configure_item("ts_result", color=BAD)
            return
        out, bad = [], 0
        for cmd in self.TESTSIGN_CMDS:
            shown = " ".join(cmd)
            try:
                r = subprocess.run(cmd, capture_output=True, text=True,
                                   timeout=30,
                                   creationflags=getattr(
                                       subprocess, "CREATE_NO_WINDOW", 0))
                msg = ((r.stdout or "") + (r.stderr or "")).strip() or "ok"
                ok = r.returncode == 0
            except (OSError, subprocess.SubprocessError) as e:
                ok, msg = False, str(e)
            bad += (not ok)
            out.append(f"{'ok  ' if ok else 'FAIL'}  {shown}\n        {msg}")
            self.log(f"testsigning: {shown} -> {msg}", ok)
        dpg.set_value("ts_result", "")
        dpg.configure_item("win_testsign", show=False)

        # Hand the outcome to its own modal. On failure that is the whole
        # point - a bcdedit error is not something to leave as one more line
        # in a dialog. On success it is a QUESTION, because none of this has
        # done anything yet.
        dpg.set_value("tsd_detail", "\n".join(out))
        if bad:
            dpg.set_value("tsd_head",
                          f"{bad} of {len(self.TESTSIGN_CMDS)} commands "
                          f"FAILED. The boot configuration may be partly "
                          f"changed, or not changed at all - read the output "
                          f"below before rebooting, and check "
                          f"'bcdedit /enum {{current}}' yourself.")
            dpg.configure_item("tsd_head", color=BAD)
        else:
            dpg.set_value("tsd_head",
                          "All commands succeeded - and NOTHING HAS CHANGED "
                          "YET. Test signing takes effect at the next boot. "
                          "Reboot now?")
            dpg.configure_item("tsd_head", color=WARN)
        dpg.configure_item("tsd_ok_row", show=not bad)
        dpg.configure_item("tsd_bad_row", show=bool(bad))
        dpg.configure_item("win_ts_done", show=True)
        dpg.focus_item("win_ts_done")

    def reboot_now(self, sender=None, app_data=None, user_data=None):
        """Restart the machine, with a window to change your mind.

        /t 10 rather than /t 0 on purpose: this button sits one click from a
        dialog the operator opened to read, and other applications may have
        unsaved work. Ten seconds and a documented abort ('shutdown /a') is
        the difference between a decision and an accident."""
        try:
            r = subprocess.run(
                ["shutdown", "/r", "/t", "10", "/c",
                 "Druta: applying test signing (shutdown /a aborts)"],
                capture_output=True, text=True, timeout=20,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            msg = ((r.stdout or "") + (r.stderr or "")).strip()
            ok = r.returncode == 0
        except (OSError, subprocess.SubprocessError) as e:
            ok, msg = False, str(e)
        self.log(f"reboot requested: {msg or 'in 10s'}", ok)
        dpg.set_value("tsd_head",
                      "Rebooting in 10 seconds. Run 'shutdown /a' in a shell "
                      "to abort." if ok else
                      f"Could not schedule the reboot: {msg}")
        dpg.configure_item("tsd_head", color=WARN if ok else BAD)

    # ---- selected-device recovery ----------------------------------------- #
    def open_device_restart(self, sender=None, app_data=None, user_data=None):
        """Start the bounded selected-GPU recovery helper without a modal step."""
        from . import devicereset
        if getattr(self, "_closing", False):
            return
        if not devicereset.device_restart_supported():
            # The helper checks this too, but only after this window has
            # closed: it would restart nothing and reopen Druta without a
            # waiting startup profile. Refuse while the window is still open.
            self.log(f"GPU device restart: {devicereset.PNP_RESTART_REQUIREMENT}; Druta stays "
                     "open and no device was restarted", False)
            return
        if not is_admin():
            self.log("GPU device restart requires Druta to run as administrator", False)
            return
        if (getattr(self, "_i2c_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)):
            self.log("wait for I2C verification/profile restoration before restarting", False)
            return
        try:
            target = devicereset.resolve_target(self.gpu.slot())
        except Exception as exc:
            self.log(f"cannot identify the GPU for restart: {exc}", False)
            return
        try:
            devicerecovery.launch_helper(target)
        except (OSError, RuntimeError) as exc:
            self.log(f"could not start GPU recovery helper: {exc}", False)
            return
        self._closing = True
        self._stop.set()
        # Normal exit releases our locks and tears down DPG. The helper waits
        # for process exit, so neither old driver handles nor this D3D device
        # survive into the restart. It never resumes an opted-in profile.
        dpg.stop_dearpygui()

    # ---- switching cards --------------------------------------------------- #
    def reset_card_state(self):
        """Drop everything measured on, or staged against, the outgoing card.

        Every field here is per-card, and the ones that are not are left alone
        on purpose: log_lines is the session's receipt and outlives the switch,
        the theme caches are colour definitions rather than measurements, and
        gpu_list describes the MACHINE, which has not changed.

        The V/F working copy is the important one. It is a table of DELTAS
        against a specific card's factory curve, at that card's point indices;
        carried across, "index 74, +90 MHz" would silently mean a different
        voltage on a table of a different length."""
        # editor
        self.vf_points, self.vf_by_idx, self.vf_sel = None, {}, None
        self.vf_work, self.vf_orig = {}, {}
        self._undo, self._redo = [], []
        self._plan_note = None
        self._fitted = False        # the plot must refit: the cap moves 2160->1911
        self._lockable = None       # probed from the driver's own clock table
        self._drag_idx = None
        # arming flags, so a half-pressed confirm cannot carry over
        self.gpu.msvdd_write_enabled = False
        self.gpu.volt_limits_write_enabled = False
        self.gpu.voltage_xoc_enabled = False
        self._carryover_hi = {}
        self._carryover_lo = {}
        self._current_limits = {}
        # headroom and clock-check state are per card. The set of UUIDs this
        # process has marked is NOT: it is keyed by card, and swap_gpu has
        # already cleared the outgoing card's entry.
        self._headroom_note = None
        self._headroom_unanswered = None
        self._headroom_tripped = None
        self._headroom_unread_left = 0
        self._stale_recheck_logged = False
        getattr(self, "_once", {}).pop("headroom_rails", None)
        self._stale_headroom = None
        # a startup profile held for the outgoing card's marker belongs to that
        # card; the arriving card's own marker check sets the recheck again
        held = getattr(self, "_held_startup_request", None)
        if held:
            self.log(f"startup profile '{held.get('name', '')}' was waiting for the previous "
                     f"card and is not applied to this one; load it by hand", None)
        self._held_startup_request = None
        self._stale_recheck = False
        self._gap_hist, self._gap_seen = [], None
        self._gap_warned = False
        self._discard_armed = False
        self._reset_armed = False
        self._pending_load = None
        # telemetry
        self._snap, self._snap_err, self._snap_t = None, None, None
        self._stale = False
        self._once = {}
        # drawn-appearance caches: these say "the widget already shows this",
        # which stops being true the moment the widgets are rebuilt
        self._bar_band, self._dom_band = {}, {}
        self._dom_name, self._dom_shown = {}, set()
        # what B has shown is the outgoing card's
        self._real = realclock.ClockEvidence()
        self._real_last_d, self._real_col = None, {}
        self._real_fed_t = None
        self._tw_btn = None
        self._plan_band = None
        # timings tab
        with self._tim_lock:
            self._tim = None
            self._tim_avail = None
            self._tim_caps = {}
            self._tim_note = self._tim_what = ""
            self._tim_p0_in = False
            self._tim_auto_t = 0.0
            self._tim_new = False
            self._tim_ft = None
            self._tw_pending, self._tw_base = {}, {}

    def repaint_log(self):
        """Replay the log into the freshly built widgets.

        log() keeps appending to log_lines through a rebuild but skips drawing,
        so without this the pane comes back empty and the session's receipt
        looks lost."""
        if dpg.does_item_exist("log"):
            dpg.set_value("log", "\n".join(reversed(self.log_lines[-40:])))

    def swap_gpu(self, slot):
        """Re-point this window at another card, in place.

        Deletes the header and the tabs and builds them again against the new
        GPU. That is the whole trick: every per-card figure baked into a widget
        comes back through the same code that derived it correctly at startup,
        so there is no list of widgets to keep in step (see build_body).

        Runs on the UI thread - run() drains DPG's manual callback queue before
        refreshing or rendering - so no frame can be drawn against a half-built
        tree. The background workers are handled by the generation stamp rather
        than by blocking, because an induce can hold the card for 25 s and
        refusing to switch for that long would be worse than dropping its
        result."""
        if (getattr(self, "_i2c_manual_voltage", None)
                or getattr(self, "_i2c_manual_clock_for", None)
                or getattr(self, "_clk_lock", None) or self.vf_recovery_pending()
                or getattr(self.gpu, "legacy_p0_owned", lambda: False)()):
            self.log("release the current card's hold or pending V/F recovery before switching", False)
            return False
        if self.headroom_raise_pending():
            self.log("the current card still carries a voltage-limit headroom raise that "
                     "could not be restored; use 'Restore raised limits now' in the Clocks "
                     "menu before switching, so it is not left behind on this card", False)
            return False
        # This process's marker for the outgoing card must be gone (the raise
        # is): a marker left owned by a live process reads as another window's
        # hold to every other Druta instance.
        uuid = self.headroom_uuid()
        if uuid and uuid in self._headroom_marked_uuids():
            self.mirror_headroom_marker()
            if uuid in self._headroom_marked_uuids():
                self.log("the headroom marker for the current card could not be cleared; "
                         "not switching", False)
                return False
        if getattr(self, "_profile_pending", None) or getattr(self, "_i2c_busy", False):
            self.log("wait for I2C/profile loading to finish before switching cards", False)
            return False
        old = self.gpu.static.get("name", "?")
        # Opening a missing/reset card may fail or raise. Keep the current
        # curve, edits, and worker generation intact until it is usable.
        try:
            fresh = open_gpu(slot)
            if not fresh.available():
                self.log(f"cannot switch: {fresh.status_line()}", False)
                return False
        except Exception as exc:
            self.log(f"cannot switch to {slot}: {exc}", False)
            return False
        if not self._close_live_gating_requests(self.gpu):
            return False
        # Synchronize invalidation with the telemetry worker's publication.
        # Driver reads stay outside this lock so switching remains responsive.
        with self._lock:
            self.cancel_i2c_discovery(clear=True)
            self._gpu_gen += 1
            self._rebuilding = True
        try:
            self.hand_over_power_policies(fresh)
            self.reset_card_state()
            self.gpu = fresh
            self.gpu_list = enumerate_gpus()
            # Detection is opt-in. A stale result may never cross this card
            # boundary; the new card starts read-only until it is requested.
            self.clear_i2c_discovery()
            self._i2c_controller_choice = "Unknown -- Full Scan"
            self._i2c_verified = False
            self.build_ui(rebuild=True)
        finally:
            with self._lock:
                self._rebuilding = False
        st = self.gpu.static
        if len(self.gpu_list) > 1:
            dpg.set_viewport_title(f"Thermetery Druta {__version__}  -  {st.get('name')}  "
                                   f"{self.gpu.slot()}")
        self.repaint_log()
        self.relayout()
        self.sync_lock_ui()
        self.log(f"switched from {old} to {st.get('name')} at "
                 f"{self.gpu.slot()}  -  {self.gpu.status_line()}", True)
        if self.gpu.pairing_error:
            self.log(self.gpu.pairing_error, False)
        self.vf_read()
        # The new card's first rail read just happened: a raise a crashed
        # session left on IT is recognisable now, as at startup.
        try:
            self.check_stale_headroom()
        except Exception as exc:                                  # noqa: BLE001
            self.log(f"headroom: check failed - {exc}", False)
        self.timings_capture()
        return True

    # ---- the header card selector ----------------------------------------- #
    def card_labels(self):
        """One entry per GPU, in the same slot order everything else uses."""
        return [self.card_label(g["slot"]) for g in self.gpu_list] or ["no GPU"]

    def card_label(self, slot):
        for g in self.gpu_list:
            if same_slot(g["slot"], slot):
                return f"{g['name']}   {g['slot']}"
        return slot or "no GPU"

    def sync_card_combo(self):
        """Put the combo back on the card actually being driven.

        A dropdown that shows the card you PICKED rather than the card you GOT
        is a lie, and this one can differ: switch_gpu refuses outright while a
        lock is held, and asks twice when there are staged edits. Both leave
        the selection where it was, so the widget has to be walked back."""
        if dpg.does_item_exist("hdr_card"):
            dpg.set_value("hdr_card", self.card_label(self.gpu.slot()))

    def on_pick_card(self, sender=None, app_data=None, user_data=None):
        want = next((g["slot"] for g in self.gpu_list
                     if self.card_label(g["slot"]) == app_data), "")
        if want:
            self.switch_gpu(user_data=want)
        # unconditional: a successful switch rebuilt the header (and this
        # combo) against the new card, and a refused one has to be undone
        self.sync_card_combo()

    def switch_gpu(self, sender=None, app_data=None, user_data=None):
        """Point this window at another card, after checking it is safe to.

        Refuses outright while this window is HOLDING the current card. A clock
        lock or a V/F point lock is state in the driver, not in this window: a
        hold left behind stays on the card it was placed on, while the Release
        button in front of the user would now act on a different GPU. Two clicks
        - Release, then switch - beats one click with an ambiguous target.

        Staged-but-unwritten work is different: losing it costs nothing but the
        typing, so that only arms rather than refuses."""
        slot = user_data
        if not slot:
            return
        if same_slot(slot, self.gpu.slot()):
            return
        target = next((g for g in self.gpu_list
                       if same_slot(g["slot"], slot)), None)
        label = f"{target['name']} at {slot}" if target else slot

        if not self._clk_lock and self.headroom_raise_pending():
            self._switch_armed = None
            self.log(f"not switching to {label}: this card still carries a "
                     f"voltage-limit headroom raise that could not be restored. "
                     f"Use 'Restore raised limits now' in the Clocks menu, then "
                     f"switch.", False)
            return

        if self._clk_lock:
            self._switch_armed = None
            self.log(f"not switching to {label}: this window is holding the "
                     f"current card with the "
                     f"{self.LOCK_NAME[self._clk_lock['kind']]}"
                     f". Release it first - the hold stays on the card it was "
                     f"placed on, and after a switch the Release button would "
                     f"be aimed at the other GPU.", False)
            return

        staged = []
        vf_edits = sum(delta != self.vf_orig.get(idx)
                       for idx, delta in self.vf_work.items())
        if vf_edits:
            staged.append(f"{vf_edits} staged V/F edit(s)")
        if self._tw_pending:
            staged.append(f"{len(self._tw_pending)} staged timing write(s)")
        if staged and self._switch_armed != slot:
            self._switch_armed = slot
            self.log(f"switching to {label} discards " + " and ".join(staged)
                     + " - they are measured against THIS card and mean "
                       "nothing on another. Choose it again to confirm.", False)
            return
        self._switch_armed = None
        self.swap_gpu(slot)

    def open_gpu_window(self, sender=None, app_data=None, user_data=None):
        """Start a SECOND window on another card, leaving this one alone.

        Kept alongside the in-place switch because they answer different
        questions: switching is for moving attention, a second window is for
        watching both cards at once. It is also the only way to hold a lock on
        one card while working on the other, which the in-place switch refuses
        by design."""
        slot = user_data
        if not slot:
            return
        try:
            argv = self.relaunch_argv(slot)
        except RuntimeError as e:
            self.log(f"cannot open a second window: {e}", False)
            return
        try:
            subprocess.Popen(argv, close_fds=True)
        except OSError as e:
            self.log(f"could not start a second window: {e}", False)
            return
        self.log(f"opened a second window on {slot}", True)

    @staticmethod
    def relaunch_argv(slot):
        """This same installation, told to open on `slot`."""
        return startup.application_command("--gpu", slot)

    # ---- locating nvtune, which this build does not ship ------------------ #
    @staticmethod
    def pick_file_native(title, initial_dir="", filename="", spec=(), *, save=False):
        """The WINDOWS file picker, through comdlg32.GetOpenFileNameW.

        Dear PyGui's own file dialog is not usable for this. It renders drives
        as a row of unlabelled buttons ("+ R Drives E C: Users"), has no
        breadcrumb, no places bar, no typing a path, and no shell integration -
        so finding a file outside the default directory is a guessing game. The
        native dialog is the one people already know how to drive.

        ctypes rather than tkinter: tkinter is not in the frozen build (see
        Druta.spec - no _tkinter.pyd in the bundle) and pulling it in to draw
        one dialog would be a strange dependency. comdlg32 is already loaded in
        every Windows process.

        Returns (path, error). Cancel is ("", ""); a real failure carries its
        reason, because a picker that silently returns nothing is
        indistinguishable from a user pressing Cancel - and that is exactly how
        a NameError in this function hid behind a bare except during
        development."""
        try:
            class OFN(ctypes.Structure):
                _fields_ = [
                    ("lStructSize", ctypes.c_uint32),
                    ("hwndOwner", ctypes.c_void_p),
                    ("hInstance", ctypes.c_void_p),
                    ("lpstrFilter", ctypes.c_wchar_p),
                    ("lpstrCustomFilter", ctypes.c_wchar_p),
                    ("nMaxCustFilter", ctypes.c_uint32),
                    ("nFilterIndex", ctypes.c_uint32),
                    ("lpstrFile", ctypes.c_wchar_p),
                    ("nMaxFile", ctypes.c_uint32),
                    ("lpstrFileTitle", ctypes.c_wchar_p),
                    ("nMaxFileTitle", ctypes.c_uint32),
                    ("lpstrInitialDir", ctypes.c_wchar_p),
                    ("lpstrTitle", ctypes.c_wchar_p),
                    ("Flags", ctypes.c_uint32),
                    ("nFileOffset", ctypes.c_uint16),
                    ("nFileExtension", ctypes.c_uint16),
                    ("lpstrDefExt", ctypes.c_wchar_p),
                    ("lCustData", ctypes.c_void_p),
                    ("lpfnHook", ctypes.c_void_p),
                    ("lpTemplateName", ctypes.c_wchar_p),
                    ("pvReserved", ctypes.c_void_p),
                    ("dwReserved", ctypes.c_uint32),
                    ("FlagsEx", ctypes.c_uint32)]

            # the filter is a run of NUL-separated pairs ending in a double NUL
            flt = "".join(f"{label}\0{pattern}\0" for label, pattern in
                          (spec or (("All files", "*.*"),))) + "\0"
            buf = ctypes.create_unicode_buffer(filename or "", 4096)
            ofn = OFN()
            ofn.lStructSize = ctypes.sizeof(OFN)
            ofn.lpstrFilter = flt
            ofn.lpstrFile = ctypes.cast(buf, ctypes.c_wchar_p)
            ofn.nMaxFile = 4096
            ofn.lpstrInitialDir = initial_dir or None
            ofn.lpstrTitle = title
            # EXPLORER gives the modern shell dialog; FILEMUSTEXIST and
            # PATHMUSTEXIST make it reject a typo rather than hand back a path
            # to nothing; NOCHANGEDIR stops it moving OUR working directory,
            # which would quietly break every relative path in the process.
            ofn.Flags = 0x00080000 | 0x00000800 | 0x00000008
            ofn.Flags |= 0x00000002 if save else 0x00001000  # OVERWRITEPROMPT / FILEMUSTEXIST
            if save:
                ofn.lpstrDefExt = "json"
            picker = (ctypes.windll.comdlg32.GetSaveFileNameW if save
                      else ctypes.windll.comdlg32.GetOpenFileNameW)
            if picker(ctypes.byref(ofn)):
                return buf.value, ""
            error = ctypes.windll.comdlg32.CommDlgExtendedError()
            if error:
                return "", f"Windows file picker error 0x{error:04X}"
        except Exception as e:                                  # noqa: BLE001
            return "", f"{type(e).__name__}: {e}"
        return "", ""

    def open_locate_nvtune(self, sender=None, app_data=None, user_data=None):
        """Browse to an nvtune.exe and remember where it is.

        Runs the picker on a worker thread. GetOpenFileNameW is modal and
        blocks until it closes; on the UI thread that would stop
        render_dearpygui_frame for as long as the dialog is open, leaving a
        frozen, non-repainting window behind it - which reads as a hang."""
        cur = timings.find_exe()
        start = os.path.dirname(cur) if cur else os.path.expanduser("~")

        def worker():
            path, err = self.pick_file_native(
                "Locate nvtune.exe", start, timings.NVTUNE_EXE,
                ((f"nvtune ({timings.NVTUNE_EXE})", timings.NVTUNE_EXE),
                 ("Executables (*.exe)", "*.exe"),
                 ("All files (*.*)", "*.*")))
            if err:
                self.log(f"file picker failed: {err}", False)
            elif path:
                self.locate_nvtune_done(app_data={"file_path_name": path})

        threading.Thread(target=worker, daemon=True,
                         name="Druta-filedlg").start()

    def locate_nvtune_done(self, sender=None, app_data=None, user_data=None):
        path = (app_data or {}).get("file_path_name") or ""
        ok, msg = timings.set_configured_exe(path)
        self.log(msg, ok)
        if ok:
            # re-check availability immediately: registering a path and then
            # still seeing "not found" until the next capture would read as the
            # registration having failed
            self.timings_capture()

    def forget_nvtune(self, sender=None, app_data=None, user_data=None):
        ok, msg = timings.set_configured_exe(None)
        self.log(msg + " - falling back to the derived locations", ok)
        if ok:
            self.timings_capture()

    # ---- the worker ------------------------------------------------------- #
    def timings_capture(self, sender=None, app_data=None, user_data=None):
        """Take one snapshot OFF the UI thread. nvtune is a subprocess and
        gpu.read() is a driver round trip; done inline they would stall the
        render loop exactly the way the Tk build stalled the desktop."""
        with self._tim_lock:
            if self._tim_busy:
                return
            self._tim_busy = True
            self._tim_what = "reading…"
        threading.Thread(target=self._timings_worker, daemon=True,
                         name="Druta-timings").start()

    def _timings_worker(self):
        # try/finally around the WHOLE body, matching _induce_worker. Without
        # it, anything raising out of available() or snapshot() kills the thread
        # before _tim_busy is cleared - and refresh_timings() then leaves
        # Capture, Induce and Clear disabled for the rest of the session, with
        # nothing on screen saying why. A dead worker should cost one capture,
        # not the tab.
        av, snap, err = None, None, ""
        gen, gpu = self._gpu_gen, self.gpu
        try:
            av = timings.available()
            snap = timings.snapshot(gpu) if av.ok else None
        except Exception as e:                                  # noqa: BLE001
            err = f"{type(e).__name__}: {e}"
        finally:
            with self._tim_lock:
                # `gpu`, not self.gpu: a switch during the capture leaves this
                # snapshot describing the card it started on, and filing it
                # would put one card's registers under another card's tab with
                # that card's memory divisor applied to the ns column. Written
                # as an if/else rather than an early return because a `return`
                # inside `finally` discards whatever exception was in flight.
                stale = gen != self._gpu_gen
                if not stale:
                    if av is not None:
                        self._tim_avail = av
                    # a plain capture is not the induced one: its landing note
                    # would describe a load that is no longer running
                    self._tim_note = ""
                    self._tim_what = ""
                    if snap is not None:
                        self._tim = snap
                        # Only a snapshot whose clock HELD STILL is filed as a
                        # capture: the captures are keyed by memory clock, and
                        # one taken across a reclock has no single clock to key
                        # it by.
                        if snap.ok and snap.mem_stable and snap.key:
                            self._tim_caps[snap.key] = snap
                    self._tim_new = True
                self._tim_busy = False
        if err and not stale:
            self.log(f"timings capture failed: {err}", False)

    def timings_auto_toggled(self, sender=None, app_data=None,
                             user_data=None):
        """Re-arm on every toggle. Ticking the box while the card is ALREADY
        at P0 should capture now, not wait for the next time it drops out and
        climbs back - that wait could be the rest of the session."""
        self._tim_p0_in = False
        self.log("timings: auto-capture at P0 "
                 + ("armed" if app_data else "off"))

    # ---- waiting for P0, because it cannot be commanded -------------------- #
    def mem_states(self):
        """Every memory clock the driver enumerates, ascending. Card-specific:
        TU102 gives [405, 810, 5001, 6801, 7001] and GP102 [405, 810, 5505,
        5705]. The card can exceed the top entry under load, because a memory
        offset rides on top of the top state."""
        return sorted(self.gpu.static.get("mem_clocks") or [])

    def mem_hint(self, i):
        """'~810 reported / ~203 MHz true' for enumerated state `i`, built from
        THIS card's table. It used to be a hardcoded pair of Turing numbers,
        which on a Pascal card told the user to look for a state it does not
        have."""
        st = self.mem_states()
        if not st:
            return "the top memory state"
        try:
            nvml = st[i]
        except IndexError:
            nvml = st[-1]
        div = self.gpu.static.get("mem_div") or 0
        if not div:
            return f"~{nvml} reported"
        return f"~{nvml} reported / ~{nvml / div:.0f} MHz true"

    def mem_top(self):
        st = self.mem_states()
        return st[-1] if st else None

    def is_p0(self, mem, pstate):
        """The ONE P0 test in the UI, so the status line, the auto-capture
        watcher and the snapshot cannot disagree.

        The p-state decides, not the clock: a CUDA load sits at memory 7228,
        ABOVE the top enumerated 7001, and is still P2. A clock-only test calls
        that P0 and it is not."""
        top = self.mem_top()
        if not top or mem is None:
            return False
        if pstate is not None:
            return pstate == 0 and mem >= top
        return mem >= top

    # ---- induce a load, capture during it --------------------------------- #
    def timings_read_p0(self, sender=None, app_data=None, user_data=None):
        """THE read button: put the card in its top memory band and capture.

        Two ways to get there, and the order matters. The V/F point lock is
        tried FIRST because it actually holds - measured, it keeps true P0 on
        an idle card, where a CUDA load only visits the top band for as long
        as it runs. Holding is better for reading timings in every way that
        counts: the capture is not racing a load, and the band is still there
        afterwards, so 'Re-read timings' beside this button becomes a cheap
        sanity check rather than another 25-second round trip.

        The load is the FALLBACK, for when the hold cannot be taken - controls
        locked, no NVAPI, no readable curve. It is what this button used to do
        unconditionally.

        The hold is left in force. That is the difference the label states:
        this button changes the card's state and says so. Ctrl+H, the Release
        button, or 'Reset all to stock' drop it."""
        if getattr(self, "_i2c_busy", False) or getattr(self, "_profile_pending", None):
            self.log("wait for I2C verification and restoration before starting another load", False)
            return
        with self._tim_lock:
            if self._tim_busy:
                return
            self._tim_busy = True
            self._tim_what = "holding P0…"
        # On the UI thread, before the worker starts: hold_point selects a
        # point and writes widget values, and a background thread has no
        # business doing either.
        held = self.hold_for_read()
        with self._tim_lock:
            self._tim_what = "reading at P0…" if held else "inducing GPU load…"
        threading.Thread(target=self._induce_worker, args=(held,), daemon=True,
                         name="Druta-read-p0").start()

    def hold_for_read(self):
        """Hold the selected card in P0 so a capture lands in the top band.

        Kepler/Maxwell use the legacy request without needing a V/F curve.
        Rechecking a request already owned by this session does not write it
        again, so it remains available with controls locked. Other cards use
        a V/F point; failure leaves the existing direct-read/load fallback.
        """
        owned = getattr(self.gpu, "legacy_p0_owned", lambda: False)()
        if owned or self.legacy_p0_supported():
            if not owned:
                if not self.unlocked():
                    self.log("read: controls are locked, so the P0 hold was skipped - "
                             "falling back to a GPU load", None)
                    return False
                if not self.handover(self.LOCK_P0):
                    return False
            ok = False
            try:
                ok, message = self.gpu.hold_legacy_p0()
                self.log("read: " + message, ok)
            except Exception as exc:
                self.log(f"read: could not confirm the P0 hold ({exc}) - "
                         "falling back to a GPU load", False)
            finally:
                # Even failed verification may leave a request whose release
                # failed. Keep its owner and release route visible.
                self.sync_legacy_p0_lock(verified=ok)
            return bool(ok and self.gpu.legacy_p0_owned())
        if not self.vf_applicable():
            return False
        if not self.unlocked():
            self.log("read: controls are locked, so the P0 hold was skipped - "
                     "falling back to a GPU load", None)
            return False
        if not self.vf_points:
            self.vf_read()
        if not self.vf_points:
            self.log("read: no readable V/F curve to hold - falling back to a "
                     "GPU load", None)
            return False
        if self._clk_lock and self._clk_lock.get("kind") == self.LOCK_VF:
            return (self._clk_lock.get("verified", True)
                    and not self.vf_recovery_pending())
        try:
            self.hold_cap_point(dpg.get_value("vcap"))
        except Exception as e:                                  # noqa: BLE001
            self.log(f"read: could not take the P0 hold ({e}) - falling back "
                     f"to a GPU load", None)
            return False
        return bool(self._clk_lock
                    and self._clk_lock.get("kind") == self.LOCK_VF
                    and self._clk_lock.get("verified", True)
                    and not self.vf_recovery_pending())

    # How long to give the card to climb into its top memory band after the
    # V/F point lock goes on. MEASURED: it arrives in well under a second on
    # this card; the margin is for a card busy with something else.
    HOLD_SETTLE_S = 6.0

    def wait_for_band(self, gpu, seconds=None):
        """Poll until the card is in its top memory band, or give up.

        The lock is a VOLTAGE request and the clocks follow it, so there is a
        gap between 'the lock took' and 'the memory clock is up'. Capturing
        inside that gap would file idle timings under a P0 heading, which is
        the one mistake this tab exists to prevent."""
        deadline = time.monotonic() + (seconds or self.HOLD_SETTLE_S)
        last = (None, None)
        while time.monotonic() < deadline:
            try:
                d = gpu.read()
                last = (d.get("mem"), d.get("pstate"))
                if self.is_p0(*last):
                    return True, last
            except Exception:                                   # noqa: BLE001
                pass
            time.sleep(0.25)
        return False, last

    def _induce_worker(self, held=False):
        note, snap = "", None
        # Same stamp-and-drop as _timings_worker, and it matters more here:
        # this one can spend 25 s running a CUDA load, which is the widest
        # window in the app for the card to change underneath it.
        gen, gpu = self._gpu_gen, self.gpu
        try:
            av = timings.available()
            if not av.ok:
                note = av.reason
            else:
                mem, ps = None, None
                try:
                    d = gpu.read()
                    mem, ps = d.get("mem"), d.get("pstate")
                except Exception:
                    pass
                if self.is_p0(mem, ps):
                    # MEASURED: creating a CUDA context on a card already at P0
                    # drops it to P2 (7428/P0 -> 7228/P2). Running the load
                    # here would destroy the very state we came for.
                    snap = timings.snapshot(gpu)
                    note = (f"Already at P0 (memory {mem}, p-state {ps}) - "
                            f"captured directly, no load started. Opening a "
                            f"CUDA context on a P0 card pulls it DOWN to P2.")
                elif held:
                    # The lock is on but the clocks follow it with a lag, so
                    # wait for the band rather than capture into the gap.
                    up, (mem, ps) = self.wait_for_band(gpu)
                    snap = timings.snapshot(gpu)
                    if up:
                        note = (f"Holding P0 (memory {mem}) - no load needed, "
                                f"and the band stays up "
                                f"after this capture. 'Re-read timings' is now "
                                f"a cheap sanity check. Clocks > Release drops the hold.")
                    else:
                        note = (f"The P0 hold was requested, but the card was "
                                f"still at memory {mem}, p-state {ps} after "
                                f"{self.HOLD_SETTLE_S:.0f}s. Captured anyway - "
                                f"read the state line above before trusting "
                                f"the table.")
                else:
                    ok, why = gpuload.available()
                    if not ok:
                        note = why
                    else:
                        res = gpuload.induce(
                            gpu,
                            on_settled=lambda: timings.snapshot(gpu))
                        snap = res.get("result")
                        note = self.induce_note(res, snap)
        except Exception as e:
            note = f"induce failed: {type(e).__name__}: {e}"
        with self._tim_lock:
            if gen != self._gpu_gen:
                self._tim_busy = False
                return
            self._tim_avail = timings.available()
            if snap is not None:
                self._tim = snap
                if snap.ok and snap.mem_stable and snap.key:
                    self._tim_caps[snap.key] = snap
            self._tim_note = note
            self._tim_busy = False
            self._tim_what = ""
            self._tim_new = True
        if note:
            self.log("timings: " + note.replace("\n", " ")[:180],
                     True if (snap is not None and snap.ok) else False)

    def induce_note(self, res, snap):
        """Say plainly where the load landed.

        A P2 landing is a SUCCESS and is written as one. The registers are
        bit-identical to P0's on this card, so describing P2 as 'short' would
        send the reader chasing a graphics load and a compute-cap flag for
        data they already have - a false shortfall, which is the same kind of
        misinformation as a false authority."""
        if res.get("error"):
            return f"the GPU load did not run: {res['error']}"
        st = res.get("stats") or {}
        how = (f"CUDA memcpy load: {st.get('buf_mib', '?')} MiB x2 out of "
               f"{st.get('free_mib', '?')} MiB free, "
               f"{st.get('gbps_traffic', 0):.0f} GB/s of memory traffic"
               if st else "CUDA memcpy load")
        mem, ps = res.get("mem"), res.get("pstate")
        if snap is not None and snap.ok:
            mem, ps = snap.mem_nvml, snap.pstate
        if snap is not None and snap.at_p0:
            return f"Induced P0 (memory {mem}). {how}."
        if snap is not None and snap.perf_band:
            # This used to be three paragraphs proving a P2 capture is as good
            # as a P0 one. It was written when P0 was hard to reach; Ctrl+H
            # holds it directly now, so the argument is no longer load-bearing
            # and the claim can just be stated.
            return (f"Induced p-state {ps} (memory {mem}) — top clock band, a "
                    f"valid reading. {how}.")
        return (f"Reached memory {mem}, p-state {ps} — below the top clock "
                f"band, so not worth reading. {how}. Hold the card with "
                f"Ctrl+H on the V/F curve, or arm 'Auto-capture'.")

    # An idle card does not sit still at P0. MEASURED here: it bounces
    # 5000/P3 -> 7428/P0 -> 5000/P3 every 3-4 seconds with nothing running, so
    # "one capture per entry" on its own produced four captures in ten seconds.
    AUTO_MIN_GAP = 30.0

    def auto_wanted(self, mem):
        """Is another AUTOMATIC capture worth taking? (The Capture button is
        never gated by this - an explicit press always reads.)

        Auto-capture exists to leave a valid sample waiting for someone who
        walked away. Once one exists for that memory state there is nothing
        further to learn from re-entering it, so a re-entry only captures a
        state not already held - with a time floor as a backstop against a
        clock that lands a few units differently each time."""
        with self._tim_lock:
            have = self._tim_caps.get(mem)
            last = self._tim_auto_t
        if have is not None and have.perf_band:
            return False
        return (time.monotonic() - last) >= self.AUTO_MIN_GAP

    def timings_p0_watch(self, mem, pstate, busy):
        """Edge-trigger a capture when the card ENTERS its top memory state.

        The tab cannot FORCE a memory p-state - nothing on this card can:
        nvmlDeviceSetMemoryLockedClocks answers NOT_SUPPORTED and nvidia-smi
        -lmc fails identically. It can only INDUCE one and be ready when the
        driver decides. This is the ready-and-waiting half; 'Induce P-state'
        is the other.

        Edge-triggered with hysteresis, and the exit threshold is the NEXT
        enumerated state down (6801 here), not the entry one: a clock wobbling
        either side of the top would otherwise re-fire every tick, and this
        spawns a process each time."""
        top = self.mem_top()
        if not top or mem is None:
            return
        if self.is_p0(mem, pstate):
            if not self._tim_p0_in:
                self._tim_p0_in = True
                if (dpg.get_value("tim_auto") and not busy
                        and self.auto_wanted(mem)):
                    self._tim_auto_t = time.monotonic()
                    # a receipt: the point of arming this is to walk away, so
                    # the log has to say it happened while nobody was looking
                    self.log(f"timings: memory reached {mem} (P0, top "
                             f"enumerated {top}) - auto-capturing", True)
                    self.timings_capture()
            return
        states = self.mem_states()
        exit_below = states[-2] if len(states) > 1 else top
        if self._tim_p0_in and mem < exit_below:
            self._tim_p0_in = False

    # ---- drawing ---------------------------------------------------------- #
    def refresh_timing_capture(self, snap=None, av=None):
        """Reconcile a completed capture without consuming its pending paint.

        Run before queued UI actions as well as the panel tick: a hidden tab
        must retire confirmed assignments before Apply can inspect them.
        The helper's field_table cache supplies each new capture; a failed
        lookup is retried on the next capture, not every visible or hidden tick.
        """
        if snap is None:
            with self._tim_lock:
                if not self._tim_new:
                    return
                snap, av = self._tim, self._tim_avail
        if snap is None or not snap.ok:
            return
        gpu = self.gpu
        generation = (getattr(self, "_gpu_gen", 0), getattr(self, "_ui_gen", 0))
        previous = getattr(self, "_tim_model_capture", None)
        if (previous is not None and previous[0] is snap and previous[1] is gpu
                and previous[2:] == generation):
            return
        exe = getattr(av, "exe", None)
        try:
            self._tim_ft = timings.field_table(exe=exe) if exe else timings.field_table()
        except Exception:                                       # noqa: BLE001
            self._tim_ft = None
        self.tw_reconcile_capture(snap, self._tim_ft)
        self._tim_model_capture = (snap, gpu, *generation)

    def refresh_timings(self, d, *, paint=True):
        """Called on the 4 Hz panel tick like every other panel. Cheap unless
        a capture landed: the tables are rebuilt only when there is new data,
        never per tick. A hidden panel still watches an armed P0 capture, but
        leaves new captures pending until their tables can be drawn."""
        self.refresh_timing_capture()
        if not dpg.does_item_exist("tim_cap"):
            return
        mem, ps = d.get("mem"), d.get("pstate")
        with self._tim_lock:
            busy = self._tim_busy
            if paint:
                new, snap, av = self._tim_new, self._tim, self._tim_avail
                caps = dict(self._tim_caps)
                note, what = self._tim_note, self._tim_what
                self._tim_new = False
        if not paint:
            self.timings_p0_watch(mem, ps, busy)
            return
        for tag in ("tim_cap", "tim_read"):
            dpg.configure_item(tag, enabled=not busy)
        dpg.set_value("tim_busy", f"  {what}" if busy else "")
        # The live clock, so the user can see WHEN a state worth capturing is
        # available - and, when it is not, that the tab is waiting for one.
        if mem is not None and not busy:
            div = self.gpu.static.get("mem_div")
            true = f" ({mem / div:.0f} MHz true)" if div else ""
            top = self.mem_top()
            at_p0 = self.is_p0(mem, ps)
            have = "captured" if mem in caps else "not captured"
            wait = ("" if at_p0 or not dpg.get_value("tim_auto")
                    else f" · waiting for P0 (≥{top}, p-state 0)" if top else "")
            dpg.set_value("tim_busy", f"  card is at {mem}{true} · P{ps} · "
                          f"{'P0' if at_p0 else 'below P0'} · {have}{wait}")
            dpg.configure_item("tim_busy", color=GOOD if at_p0 else DIM)
        # armed or not, the edge is tracked so that arming mid-P0 still fires
        self.timings_p0_watch(mem, ps, busy)
        if new:
            try:
                self.draw_timings(snap, av, caps, note)
            except Exception as e:
                self.log_once("timings", f"timings panel: {e}")

    def draw_timings(self, snap, av, caps, note=""):
        # where the last induced load landed, and the remedy if it fell short
        dpg.configure_item("tim_induce_note", show=bool(note))
        if note:
            dpg.set_value("tim_induce_note", note)
        # ---- availability, named specifically ----------------------------- #
        bad = (av is not None and not av.ok)
        # THE WHOLE TAB SWAPS. Setup screen or working tab, never both, and
        # never a working tab that cannot work.
        dpg.configure_item("tim_needs", show=bad)
        dpg.configure_item("tim_work", show=not bad)
        if bad:
            # Which half is missing decides what the screen leads with. A
            # missing exe is a deployment problem and Locate is the answer; a
            # stopped driver is a code-signing problem and test signing is.
            no_exe = not (av and av.exe)
            dpg.set_value("tim_setup_head",
                          "NVTUNE NOT FOUND" if no_exe
                          else "NVTUNE'S DRIVER IS NOT RUNNING")
            dpg.set_value(
                "tim_setup_what",
                "This tab reads and writes the framebuffer-partition memory "
                "timing registers, and it does that through nvtune - a "
                "separate program with its own kernel driver. Druta cannot "
                "reach those registers on its own."
                if no_exe else
                "nvtune.exe was found, but its kernel driver is not running, "
                "so nothing can reach BAR0 yet. The driver is signed with a "
                "self-signed test certificate, which Windows will not load "
                "unless the machine is in test signing mode.")
            dpg.set_value("tim_step1",
                          "Point Druta at it:" if no_exe
                          else "Let Windows load its driver:")
            # the action that is not the answer stays available but stops
            # looking like the thing to press
            dpg.configure_item("tim_locate", enabled=True)
            dpg.configure_item("tim_testsign", enabled=True)
        if bad:
            dpg.set_value("tim_reason", av.reason + "\n\nThe tab is read-only "
                          "either way - nothing here can write a timing "
                          "register.")
        if snap is None or not snap.ok:
            dpg.set_value("tim_state", "")
            dpg.set_value("tim_ident", "no snapshot")
            dpg.set_value("tim_clock", (snap.error if snap else
                                        "nvtune has not been read yet"))
            dpg.configure_item("tim_warn", show=False)
            dpg.set_value("tim_words", "")
            dpg.delete_item("tim_table", children_only=True)
            self.tim_columns()
            self.tw_button()
            if self._tw_pending:
                dpg.set_value("tw_plan", "Timing readback unavailable; staged edits "
                              "are preserved. Capture again before Apply.")
                dpg.configure_item("tw_plan", color=WARN)
            else:
                dpg.set_value("tw_plan", "no edits staged")
                dpg.configure_item("tw_plan", color=TEXT)
            # the captures still have to be redrawn: this path is reached
            # whenever the most recent snapshot failed, and a comparison left
            # standing over captures that no longer exist is a lie
            self.draw_comparison(caps)
            return

        # ---- WHICH MEMORY STATE, before anything else --------------------- #
        # Red, first, and in full. The startup capture almost always lands at
        # idle, and an idle capture presented calmly under a confident ns table
        # is exactly the mistake this tab exists to stop people making.
        # The loud case is an IDLE capture. A P2 capture is bit-identical to a
        # P0 one on this card, so calling it second-rate would be its own
        # false-authority error - the exact thing this banner exists to stop.
        # ONLY WHEN IT IS WRONG. A capture in the top band needs no sentence -
        # the title line below already says which band it is in, and a green
        # paragraph confirming success on every read is the noise that made
        # this banner worth trimming in the first place. What must never be
        # quiet is a capture taken OUTSIDE the band, because that is an
        # authoritative-looking table measured in a state nobody runs work in.
        band = snap.perf_band
        dpg.configure_item("tim_state", show=not band)
        if not band:
            dpg.set_value("tim_state", "⚠ " + snap.state_headline)
            dpg.configure_item("tim_state",
                               color=WARN if band is None else BAD)
        dpg.set_value("tim_title", (
            f"DECODED TIMINGS  ·  broadcast aperture  ·  "
            f"{snap.state_tag}, top clock band" if band else
            "DECODED TIMINGS  ·  IDLE STATE — NOT PERFORMANCE-RELEVANT"))
        dpg.configure_item("tim_title", color=ACCENT if band else BAD)

        # Explicit draws share the same model update as a hidden capture.
        self.refresh_timing_capture(snap, av)

        # ---- header ------------------------------------------------------- #
        dpg.set_value("tim_ident",
                      f"{snap.codename}  ·  PCI {snap.pci_id}  ·  "
                      f"slot {snap.slot}  ·  FBPA aperture {snap.aperture}"
                      f"  ·  BOOT_0 {snap.boot0}")
        true = snap.mem_true_mhz
        clk = (f"sampled at memory clock {snap.mem_nvml} reported"
               + (f"  =  {true:.0f} MHz true ({snap.mem_type})" if true else "")
               + f"   ·   {time.strftime('%H:%M:%S', time.localtime(snap.wall))}"
               f"   ·   {len(snap.scopes)} partitions")
        dpg.set_value("tim_clock", clk)
        dpg.configure_item("tim_clock",
                           color=TEXT if snap.ns_trustworthy else WARN)
        warn = "\n".join("⚠ " + w for w in snap.warnings)
        dpg.configure_item("tim_warn", show=bool(warn))
        dpg.set_value("tim_warn", warn)
        dpg.set_value("tim_words", "   ".join(
            f"{r} {v:#010X}" for r, v in snap.registers["broadcast"].items()))

        # ---- the decode table --------------------------------------------- #
        n_ns = sum(1 for r in snap.readings if r.ns is not None)
        dpg.set_value("tim_sub", (
            f"{len(snap.readings)} fields, bit ranges parsed from `nvtune "
            f"fields` at runtime so the decode cannot drift from the installed "
            f"tool. {n_ns} convert to nanoseconds"
            + ("" if snap.ns_trustworthy else
               " - but NOT shown, because the clock moved during this capture")
            + ". A cycle count is only a time when you know the clock it was "
            "counted against; that clock is on the line above."))
        dpg.delete_item("tim_table", children_only=True)
        self.tim_columns()
        for r in snap.readings:
            f = r.field
            with dpg.table_row(parent="tim_table"):
                dpg.add_text(f.name, color=WARN if f.inferred else TEXT)
                if f.inferred:
                    with dpg.tooltip(dpg.last_item()):
                        dpg.add_text("register offset is INFERRED, not "
                                     "established:\n"
                                     + timings.field_table().note_text(
                                         f.register), wrap=self.s(520))
                dpg.add_text(f.register, color=DIM)
                dpg.add_text(f.bits, color=DIM)
                self.bind(dpg.last_item(), "mono")
                dpg.add_text("--" if r.cycles is None else str(r.cycles))
                self.bind(dpg.last_item(), "mono")
                self.tw_cell(f, r.cycles)
                self.tim_ns_cell(r, snap)
                desc = f.description + (" [structural]" if f.structural else "")
                dpg.add_text(desc, color=DIM if f.structural else TEXT,
                             wrap=self.s(self.TIM_COLS[-1][1] - 14))
        self.tw_plan()
        self.draw_comparison(caps)
        self.draw_divergence(snap)

    def tim_ns_cell(self, r, snap):
        """The one cell this feature exists to get right: a number ONLY when
        the field converts and the clock it would be converted against held
        still. Everything else says which of those failed, in the cell."""
        if not snap.ns_trustworthy:
            # measured: a capture straddling an 810 -> 7428 reclock turned
            # RC's 42 ns into 385 ns. That number must not reach the screen.
            dpg.add_text("clock moved — no ns", color=BAD)
            self.tim_cell_tip("The memory clock changed while these registers "
                              "were being read, so there is no single clock to "
                              "count them against. Capture again once it "
                              "settles.")
            return
        if r.ns is not None:
            # amber only for an IDLE capture: the figure is a true statement
            # about a state nobody runs work in, and it should not read like
            # the answer to "what are my timings". A P2 capture gets plain
            # text - it IS the answer, bit-identical to P0's.
            dpg.add_text(f"{r.ns:8.2f} ns",
                         color=TEXT if snap.perf_band else WARN)
            self.bind(dpg.last_item(), "mono")
            return
        # RFC and WL land here, and they are never given a number
        dpg.add_text("encodes differently — not ns",
                     color=WARN if r.field.ns_unreliable else DIM)
        self.tim_cell_tip(r.ns_refusal or "no nanosecond conversion")

    def tim_cell_tip(self, text):
        with dpg.tooltip(dpg.last_item()):
            dpg.add_text(text, wrap=self.s(460))

    # ---- the payload: two ratios, side by side ---------------------------- #
    def draw_comparison(self, caps):
        """For each field, its cycle count at every captured memory state and
        the ratio between them, NEXT TO the memory-clock ratio over the same
        states. If a field is a cycle count of a fixed physical time, the two
        must agree - that agreement is the whole proof, so it is drawn as two
        numbers in the same cell rather than left for the reader to divide."""
        base, cratios, rows = timings.compare(caps.values())
        dpg.delete_item("cmp_table", children_only=True)
        if len(caps) < 2:
            dpg.configure_item("cmp_legend", show=False)
            dpg.set_value("cmp_hint", (
                f"{len(caps)} capture{'' if len(caps) == 1 else 's'}. Two are "
                "needed, at DIFFERENT memory clocks. Let the card idle until "
                f"the memory clock drops ({self.mem_hint(-2)}) and press "
                f"Capture, then load it to the top state ({self.mem_hint(-1)}) "
                "and press Capture again. The same registers decode to "
                "different cycle counts at the two states, and this table is "
                "where that stops looking like noise and starts being the "
                "proof."))
            return
        snaps = sorted((s for s in caps.values() if s.ok and s.mem_nvml),
                       key=lambda s: s.mem_nvml)
        dpg.set_value("cmp_hint", (
            f"Baseline is the slowest capture. Each column is one captured "
            f"memory state: the cycle count, then × its ratio to the "
            f"baseline. The column heading carries what the CLOCK did over the "
            f"same two states. A field that is a cycle count of a fixed time "
            f"has to move by the clock ratio - the two numbers agreeing is the "
            f"decode being right. Cycle counts are integers, so small ones "
            f"round hard and their ratios are coarse; that is rounding, not "
            f"disagreement."))
        dpg.configure_item("cmp_legend", show=True)
        # every capture labelled with the state it was taken at: a cross-state
        # ratio is what verified the decode, so the idle captures EARN their
        # place here - but not one of them may be mistaken for the reading that
        # describes how the card performs
        dpg.set_value("cmp_legend", "   ".join(
            f"[{s.mem_nvml} reported = "
            + (f"{s.mem_true_mhz:.0f} MHz true" if s.mem_true_mhz else "? MHz")
            + (f", P{s.pstate}" if s.pstate is not None else "")
            + (" — top band, PERFORMANCE-RELEVANT" if s.perf_band
               else " — idle, read-only evidence")
            + f", clock ×{c:.2f}]"
            for s, c in zip(snaps, cratios)))

        dpg.add_table_column(label="field", parent="cmp_table",
                             width_fixed=True, init_width_or_weight=self.s(118))
        dpg.add_table_column(label="register", parent="cmp_table",
                             width_fixed=True, init_width_or_weight=self.s(88))
        for s, c in zip(snaps, cratios):
            tag = s.state_tag
            lab = (f"{s.mem_nvml} {tag}" if c == 1.0
                   else f"{s.mem_nvml} {tag}  (clock ×{c:.2f})")
            dpg.add_table_column(label=lab, parent="cmp_table",
                                 width_fixed=True,
                                 init_width_or_weight=self.s(168))
        dpg.add_table_column(label="verdict", parent="cmp_table",
                             width_fixed=True, init_width_or_weight=self.s(90))
        dpg.add_table_column(label="", parent="cmp_table", width_fixed=True,
                             init_width_or_weight=self.s(430))

        tally = {}
        for row in rows:
            tally[row.verdict] = tally.get(row.verdict, 0) + 1
            with dpg.table_row(parent="cmp_table"):
                dpg.add_text(row.name)
                dpg.add_text(row.register, color=DIM)
                for i, (cyc, rat) in enumerate(zip(row.cycles, row.ratios)):
                    if cyc is None:
                        dpg.add_text("--", color=DIM)
                    elif i == 0:
                        dpg.add_text(f"{cyc:>5}", color=TEXT)
                    else:
                        # measured ratio sits directly under the clock ratio in
                        # the heading; that vertical pairing IS the comparison
                        dpg.add_text(f"{cyc:>5}   ×{rat:5.2f}",
                                     color=self.CMP_COL.get(row.verdict, TEXT))
                    self.bind(dpg.last_item(), "mono")
                dpg.add_text(row.verdict,
                             color=self.CMP_COL.get(row.verdict, TEXT))
                dpg.add_text(row.note, color=DIM, wrap=self.s(416))
        n = tally.get("tracks", 0)
        dpg.set_value("cmp_hint", dpg.get_value("cmp_hint") + (
            f"\n{n} of {len(rows)} fields moved by the memory-clock ratio "
            f"(within the rounding a whole-cycle count carries)"
            f"   ·   {tally.get('flat', 0)} flat"
            f"   ·   {tally.get('partial', 0)} partial"
            f"   ·   {tally.get('--', 0)} no data."))

    def draw_divergence(self, snap):
        """Per-FBPA differences, and NOTHING when there are none. All six
        partitions carry identical words on this card, so the quiet case is one
        line in the table above, not six more tables."""
        dpg.delete_item("div_table", children_only=True)
        if not snap.divergence:
            dpg.configure_item("pan_div", show=False)
            dpg.set_value("tim_sub", dpg.get_value("tim_sub") +
                          f"\nAll {len(snap.scopes)} partitions "
                          f"({', '.join(snap.scopes)}) match the broadcast "
                          f"aperture exactly, so they are not drawn again.")
            return
        dpg.configure_item("pan_div", show=True)
        dpg.set_value("div_sub",
                      f"{len(snap.divergence)} field(s) differ from the "
                      f"broadcast aperture. The broadcast window writes all "
                      f"partitions at once, so a partition reading back "
                      f"differently means one of them is not taking the same "
                      f"timings - worth knowing before trusting the table "
                      f"above as 'the' memory timing.")
        for label, w in (("partition", 110), ("field", 118), ("register", 88),
                         ("broadcast", 90), ("this partition", 110)):
            dpg.add_table_column(label=label, parent="div_table",
                                 width_fixed=True,
                                 init_width_or_weight=self.s(w))
        for dv in snap.divergence:
            with dpg.table_row(parent="div_table"):
                dpg.add_text(dv["scope"], color=WARN)
                dpg.add_text(dv["field"])
                dpg.add_text(dv["register"], color=DIM)
                dpg.add_text(str(dv["broadcast"]))
                self.bind(dpg.last_item(), "mono")
                dpg.add_text(str(dv["value"]), color=BAD)
                self.bind(dpg.last_item(), "mono")

    # ====================================================================== #
    #  main                                                                  #
    # ====================================================================== #
    @staticmethod
    def resource_path(name):
        """Find shipped resources in a checkout, installed package, or bundle."""
        return paths.resource_path(name)

    @classmethod
    def read_licence(cls, name):
        try:
            with open(cls.resource_path(name), encoding="utf-8",
                      errors="replace") as f:
                return f.read()
        except OSError as e:
            # Never fatal, and never silent: if the licence did not make it
            # into the build, the window says so rather than showing nothing,
            # because an empty Licences window looks like a UI bug rather than
            # the compliance problem it actually is.
            return (f"{name} was not found in this build ({e}).\n\n"
                    f"This is a packaging fault - it should be bundled. See\n"
                    f"https://www.gnu.org/licenses/gpl-3.0.html for the "
                    f"licence text, and the project repository for the "
                    f"third-party notices.")

    # ---- shunt-mod corrected power ------------------------------------------ #
    def open_shunt(self, sender=None, app_data=None, user_data=None):
        self.draw_shunt_rows()
        self.draw_shunt_parallel_rows()
        dpg.configure_item("win_shunt", show=True)
        dpg.focus_item("win_shunt")

    def draw_shunt_rows(self):
        """Rebuild the rail table from self.shunt_rails, and re-fold.

        Rebuilt wholesale rather than patched: rows come and go, and a table
        that is edited in place has to keep row tags and list indices in step -
        which is the bug this avoids rather than solves."""
        dpg.delete_item("shunt_table", children_only=True, slot=1)
        for i, rail in enumerate(self.shunt_rails):
            with dpg.table_row(parent="shunt_table"):
                dpg.add_text(shuntmod.RAIL_KINDS[rail["kind"]][0])
                dpg.add_input_float(default_value=float(rail["orig"]),
                                    tag=f"sh_o{i}", width=-1, step=0.5,
                                    format="%.3f", min_value=0.0,
                                    min_clamped=True, user_data=("orig", i),
                                    callback=self.shunt_edit)
                dpg.add_input_float(default_value=float(rail["mod"]),
                                    tag=f"sh_m{i}", width=-1, step=0.5,
                                    format="%.3f", min_value=0.0,
                                    min_clamped=True, user_data=("mod", i),
                                    callback=self.shunt_edit)
                m = shuntmod.rail_multiplier(rail)
                dpg.add_text(f"x{m:.4g}", tag=f"sh_x{i}",
                             color=WARN if abs(m - 1.0) > 1e-9 else DIM)
                dpg.add_button(label="remove", width=-1, user_data=i,
                               callback=self.shunt_remove)
        self.shunt_refold()

    def shunt_refold(self):
        """Recompute the correction and say, in the dialog, what it is."""
        self.shunt = shuntmod.correction(self.shunt_rails)
        sh = self.shunt
        if not sh.active:
            dpg.set_value("shunt_result",
                          "No rail is modified - power is reported as the "
                          "driver gives it.")
            dpg.configure_item("shunt_result", color=DIM)
        elif sh.exact:
            dpg.set_value("shunt_result",
                          f"x{sh.factor:.4g} on the board total. EXACT: every "
                          f"rail carries the same multiplier, so how the load "
                          f"divides between them does not matter.")
            dpg.configure_item("shunt_result", color=GOOD)
        else:
            dpg.set_value("shunt_result",
                          f"x{sh.factor:.4g} on the board total - ESTIMATE, "
                          f"not a measurement. {sh.why}.")
            dpg.configure_item("shunt_result", color=BAD)
        dpg.set_value("shunt_note", "\n".join(shuntmod.describe(
            self.shunt_rails)))

    def shunt_edit(self, sender=None, app_data=None, user_data=None):
        which, i = user_data
        if 0 <= i < len(self.shunt_rails):
            self.shunt_rails[i][which] = float(app_data or 0.0)
            m = shuntmod.rail_multiplier(self.shunt_rails[i])
            if dpg.does_item_exist(f"sh_x{i}"):
                dpg.set_value(f"sh_x{i}", f"x{m:.4g}")
                dpg.configure_item(f"sh_x{i}",
                                   color=WARN if abs(m - 1.0) > 1e-9 else DIM)
        self.shunt_refold()

    def shunt_add(self, sender=None, app_data=None, user_data=None):
        self.shunt_rails.append({"kind": user_data,
                                 "orig": shuntmod.DEFAULT_MOHM,
                                 "mod": shuntmod.DEFAULT_MOHM})
        self.draw_shunt_rows()

    def shunt_remove(self, sender=None, app_data=None, user_data=None):
        if 0 <= user_data < len(self.shunt_rails):
            del self.shunt_rails[user_data]
        self.draw_shunt_rows()

    def shunt_reset(self, sender=None, app_data=None, user_data=None):
        self.shunt_rails = [dict(r) for r in shuntmod.DEFAULT_RAILS]
        self.draw_shunt_rows()

    def shunt_save(self, sender=None, app_data=None, user_data=None):
        ok, msg = shuntmod.save(self.shunt_rails)
        self.log(msg, ok)
        self.shunt_refold()

    # ---- shunt parallel-resistance helper ---------------------------------- #
    def _shunt_parallel_resistors(self):
        """Return the helper inputs, restoring its two-input starting point.

        ``__new__`` based UI tests and older live instances do not necessarily
        have the attribute installed by ``__init__``. Keeping that compatibility
        here also ensures the calculator always retains a base and one stacked
        resistor after rows are removed.
        """
        resistors = getattr(self, "shunt_parallel_resistors", None)
        if not isinstance(resistors, list):
            resistors = []
        while len(resistors) < 2:
            resistors.append(shuntmod.DEFAULT_MOHM)
        self.shunt_parallel_resistors = resistors
        return resistors

    def draw_shunt_parallel_rows(self):
        """Rebuild the small, unsaved parallel-resistance calculator."""
        resistors = self._shunt_parallel_resistors()
        dpg.delete_item("shunt_parallel_table", children_only=True, slot=1)
        for i, resistance in enumerate(resistors):
            with dpg.table_row(parent="shunt_parallel_table"):
                dpg.add_text("Base shunt" if i == 0 else
                             f"Stacked resistor {i}")
                dpg.add_input_float(default_value=float(resistance),
                                    tag=f"sh_pr{i}", width=-1, step=0.5,
                                    format="%.3f", min_value=0.0,
                                    min_clamped=True, user_data=i,
                                    callback=self.shunt_parallel_edit)
                if i < 2:
                    dpg.add_text("")
                else:
                    dpg.add_button(label="remove", width=-1, user_data=i,
                                   callback=self.shunt_parallel_remove)
        self.shunt_parallel_refold()

    def shunt_parallel_refold(self):
        """Display the live equivalent without changing saved rail values."""
        resistors = self._shunt_parallel_resistors()
        equivalent = shuntmod.parallel_resistance(resistors)
        if equivalent is None:
            dpg.set_value("shunt_parallel_result",
                          "Enter positive resistance values.")
            dpg.configure_item("shunt_parallel_result", color=BAD)
            return
        joined = " || ".join(f"{resistance:.4g}" for resistance in resistors)
        dpg.set_value("shunt_parallel_result",
                      f"{joined} mOhm = {equivalent:.4g} mOhm")
        dpg.configure_item("shunt_parallel_result", color=GOOD)

    def shunt_parallel_edit(self, sender=None, app_data=None, user_data=None):
        resistors = self._shunt_parallel_resistors()
        if 0 <= user_data < len(resistors):
            try:
                resistors[user_data] = float(app_data)
            except (TypeError, ValueError):
                # Dear PyGui normally supplies a float, but preserve the last
                # valid input if an embedding sends an intermediate string.
                pass
        self.shunt_parallel_refold()

    def shunt_parallel_add(self, sender=None, app_data=None, user_data=None):
        self._shunt_parallel_resistors().append(shuntmod.DEFAULT_MOHM)
        self.draw_shunt_parallel_rows()

    def shunt_parallel_remove(self, sender=None, app_data=None, user_data=None):
        resistors = self._shunt_parallel_resistors()
        if 2 <= user_data < len(resistors):
            del resistors[user_data]
        self.draw_shunt_parallel_rows()

    # ---- test signing, which nvtune's driver needs -------------------------- #
    # Exactly what gets run, in order, as one copiable block. THE THIRD ONE IS
    # THE LOAD-BEARING COMMAND: Microsoft documents `testsigning` as what makes
    # Windows "load any type of test-signed kernel-mode code", and documents
    # `nointegritychecks` as "ignored by Windows 7 and Windows 8" and as
    # something that "cannot be set when secure boot is enabled".
    # DISABLE_INTEGRITY_CHECKS is not a documented datatype at all. The first
    # two are kept because they are the recipe that is known to work on the rig
    # this was written for - but the dialog says which one does the work rather
    # than teaching all three as equals.
    TESTSIGN_CMDS = [
        ["bcdedit", "/set", "loadoptions", "DISABLE_INTEGRITY_CHECKS"],
        ["bcdedit", "/set", "nointegritychecks", "on"],
        ["bcdedit", "/set", "TESTSIGNING", "ON"],
    ]
    TESTSIGN_UNDO = [
        ["bcdedit", "/deletevalue", "loadoptions"],
        ["bcdedit", "/set", "nointegritychecks", "off"],
        ["bcdedit", "/set", "TESTSIGNING", "OFF"],
    ]

    @staticmethod
    def _ps(script):
        """One short PowerShell probe. Returns stdout, or "" on any failure."""
        try:
            r = subprocess.run(
                ["powershell", "-NoProfile", "-NonInteractive", "-Command",
                 script], capture_output=True, text=True, timeout=25,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            return (r.stdout or "").strip()
        except (OSError, subprocess.SubprocessError):
            return ""

    def secure_boot_state(self):
        """True / False / None(unknown). CHECKED, not asserted.

        The red button used to ask the operator to promise Secure Boot was
        off. It can be read instead, and it must be: Microsoft documents that
        nointegritychecks "cannot be set when secure boot is enabled", so a
        wrong promise buys a half-applied boot configuration and a confusing
        error rather than an honest refusal."""
        out = self._ps("try { [string](Confirm-SecureBootUEFI) } "
                       "catch { 'UNKNOWN' }").lower()
        return True if out == "true" else (False if out == "false" else None)

    def bitlocker_on(self):
        """Any volume with protection ON, or None if it cannot be determined.

        This is the failure here that costs DATA rather than security posture:
        Microsoft's own bcdedit page says to suspend BitLocker before changing
        boot options, because the change can force a recovery-key prompt at
        next boot. Someone without their key is locked out of the machine."""
        out = self._ps(
            "try { $v = Get-BitLockerVolume -ErrorAction Stop | "
            "Where-Object { $_.ProtectionStatus -ne 'Off' }; "
            "if ($v) { ($v.MountPoint) -join ',' } else { 'NONE' } } "
            "catch { 'UNKNOWN' }")
        if not out or out == "UNKNOWN":
            return None
        return "" if out == "NONE" else out

    def _clock_capability_recovery_safe(self):
        """Whether adding rows would interrupt an in-progress edit."""
        if (getattr(self, "_closing", False) or getattr(self, "_rebuilding", False)
                or getattr(self, "_i2c_busy", False)
                or getattr(self, "_i2c_scan_busy", False)
                or getattr(self, "_tim_busy", False)
                or getattr(self, "_profile_pending", None)
                or getattr(self, "_profile_applying", False)
                or getattr(self, "_drag_idx", None) is not None):
            return False
        if (any(v != getattr(self, "vf_orig", {}).get(i)
                for i, v in getattr(self, "vf_work", {}).items())
                or getattr(self, "_tw_pending", {})):
            return False
        for key in getattr(self, "_slider_ranges", {}):
            for tag in (f"sl_{key}", f"in_{key}"):
                if (dpg.does_item_exist(tag)
                        and (dpg.is_item_focused(tag) or dpg.is_item_active(tag))):
                    return False
        if self.typing():
            return False
        # Dear PyGui has no global "modal open" query.  Inspecting the item
        # tree keeps this future-proof when a new modal is added.
        try:
            for item in dpg.get_all_items() or ():
                config = dpg.get_item_configuration(item)
                if config.get("modal") and dpg.is_item_shown(item):
                    return False
        except Exception:
            pass
        return True

    def consume_clock_capability_recovery(self):
        """Apply a worker-published recovery when the main UI is safe to redraw."""
        with getattr(self, "_lock", contextlib.nullcontext()):
            pending = getattr(self, "_clock_capability_recovery", None)
            if pending is None:
                return False
            generation, gpu, token = pending
            if (generation != self._gpu_gen or gpu is not self.gpu
                    or token != getattr(self, "_clock_capability_recovery_token", 0)):
                self._clock_capability_recovery = None
                return False
        if not self._clock_capability_recovery_safe():
            return False
        with getattr(self, "_lock", contextlib.nullcontext()):
            # Consume before trying the UI insertion.  A bad DPG item cannot
            # turn one bounded backend recovery into an every-frame retry.
            if self._clock_capability_recovery != pending:
                return False
            self._clock_capability_recovery = None
        try:
            made = self.insert_recovered_clock_controls()
        except Exception as exc:
            self.log(f"automatic capability update failed: {exc}", False)
            return False
        if made:
            # New rows start with DPG's enabled defaults.  Reapply both gates
            # immediately so a locked or non-XOC session cannot use a newly
            # discovered control before the next ordinary UI refresh.
            self.sync_risk_ui()
            self.sync_lock_ui()
            if not getattr(self, "_clock_capability_recovery_logged", False):
                self.log("recovered clock controls automatically", True)
                self._clock_capability_recovery_logged = True
        return bool(made)

    def refresh_capabilities(self, sender=None, app_data=None, user_data=None):
        """Deliberate read-only retry; retain ownership and staged slider values."""
        if (getattr(self, "_i2c_busy", False) or getattr(self, "_tim_busy", False)
                or getattr(self, "_profile_pending", None) or getattr(self, "_closing", False)):
            self.log("wait for the active operation before refreshing capabilities", False)
            return
        if (any(v != getattr(self, "vf_orig", {}).get(i)
                for i, v in getattr(self, "vf_work", {}).items())
                or getattr(self, "_tw_pending", {})):
            self.log("apply or revert staged curve/timing edits before refreshing capabilities", False)
            return
        # This is a new deliberate probe budget, so any earlier worker result
        # no longer describes the capability state which will be displayed.
        with getattr(self, "_lock", contextlib.nullcontext()):
            self._clock_capability_recovery_token = (
                getattr(self, "_clock_capability_recovery_token", 0) + 1)
            self._clock_capability_recovery = None
        tags = ["unlock", "xoc_mode", "i2c_mode", "vlim_mode", "vlim_link",
                "vcap", "rfloor"]
        tags += [prefix + key for key in getattr(self, "_slider_ranges", {})
                 for prefix in ("sl_", "in_")]
        values = {tag: dpg.get_value(tag) for tag in tags if dpg.does_item_exist(tag)}
        self._rebuilding = True
        self._ui_gen = getattr(self, "_ui_gen", 0) + 1
        try:
            self.gpu.refresh_capabilities()
            self.build_ui(rebuild=True)
            for tag, value in values.items():
                if dpg.does_item_exist(tag):
                    dpg.set_value(tag, value)
            self.sync_risk_ui()
            self.sync_lock_ui()
            if self.vf_points:
                self.vf_redraw()
            self.relayout()
            # the rebuilt tree has an empty hold banner: a hold in force, and
            # what its headroom did, must still say so. A raise that waited on
            # an unreadable rail gets its bounded retries again - the watch
            # makes it, not this read-only refresh.
            self.draw_hold_banner()
            if (getattr(self, "_headroom_note", None) or (None,))[0] == "unread":
                self.note_unread_for_retry()
        except Exception as exc:
            self.log(f"capability refresh failed: {exc}; retry is available", False)
            return
        finally:
            self._rebuilding = False
        self.log("capabilities refreshed from this adapter; no GPU settings written", True)

    def build_ui(self, rebuild=False):
        """Build (or rebuild) everything that depends on which card this is.

        Themes and handler registries are created UNPARENTED, so deleting the
        header, the tabs and the tool windows does not touch them - they
        accumulate. Measured before this existed: +129 items per switch, of
        which 32 themes were merely wasteful and the handler registry was a
        real defect. Every rebuild added a second live registry with its own
        copy of the seven key handlers, so after N switches one press of W
        nudged the selected point N+1 times and one Ctrl+Z walked back N+1
        edits.

        Rather than keep a list of what to clean up - the same list-maintenance
        problem that argued for rebuilding in the first place - each build
        records the ids it created outside the tree, and the next one deletes
        exactly those. Anything a future build method creates unparented is
        covered without being enumerated here."""
        style = getattr(self, "_power_slider_style", None)
        if style is not None:
            style.close()
            self._power_slider_style = None
        for i in self._orphans:
            if dpg.does_item_exist(i):
                dpg.delete_item(i)
        self._orphans = []
        if rebuild:
            # _ctl_widgets is repopulated by the builders; not clearing it
            # would leave the unlock gate holding dead tags from the old tree
            # and every guard() call walking them.
            self._ctl_widgets = []
            # Same for the knob registry, and here it is not only dead tags:
            # the XOC bounds in it are read from the OLD card's driver ranges,
            # and a card switch is exactly when they stop being true. The flag
            # goes with it because the rebuilt XOC checkbox comes up unticked.
            self._slider_ranges = {}
            self._knob_decimals = {}
            self._current_limits = {}
            self._knob_cb = {}
            self._xoc_bounds = False
            self._gate_flashes = {}
            self._tab_press = None
            for tag in ("hdr_row", "gate_bar", "tab_content", "tabs",
                        "win_page_control", "win_page_advanced", "win_page_monitor",
                        "win_page_timings",
                        "menubar", "win_device", "win_save",
                        "win_profiles", "win_keys", "win_about",
                        "win_licence", "win_testsign", "win_ts_done",
                        "win_shunt"):
                if dpg.does_item_exist(tag):
                    dpg.delete_item(tag)
        before = set(dpg.get_all_items())
        self.build_menu_bar()             # viewport-owned, so NOT inside 'root'
        self.build_body()
        self.build_tool_windows()         # hidden until the menu bar asks
        self._orphans = [i for i in set(dpg.get_all_items()) - before
                         if not self._has_parent(i)]

    @staticmethod
    def _has_parent(item):
        try:
            return bool(dpg.get_item_info(item).get("parent"))
        except Exception:                                       # noqa: BLE001
            return True     # unreadable: leave it alone rather than delete it

    def build_body(self):
        """The header row and the three tabs, as children of `root`.

        Split out of run() so a card switch can DELETE and re-run it rather
        than hunting down the per-card values baked into individual widgets.
        An audit of what a switch would otherwise have to patch by hand found
        them in five build methods: the two clock sliders' min/max from
        gfx_min/gfx_max, their step and the nudge buttons' labels from the
        card's clock bin, the core-offset slider's range, the keyboard hint,
        the memory divisor and type on the domains panel, the row counts quoted
        in the Profiles and Device windows, and the About box's grid figure.
        Rebuilding re-derives all of them through the same code that got them
        right at startup - and, unlike a patch list, cannot fall out of date
        when a widget is added.

        `menu_pad` is deliberately NOT in here. It is the spacer relayout()
        keeps in step with the menu bar, has nothing per-card about it, and
        leaving it in place keeps these two rebuilt in the right order after
        root's other children."""
        self.build_shared_header()
        # The unlock strip and the Control / Monitor / Timings selector are
        # siblings of the header, outside every page. Each tab body is its own
        # height=-1 child, so scrolling a page cannot move either of them.
        # Root itself must not scroll: that would hide the header.
        self.build_gate_bar()
        with dpg.tab_bar(tag="tabs", parent="root"):
            # Control first: it is what the app is opened to do. Monitor
            # second. Timings last and labelled, because it is the only tab
            # that needs a separate tool installed to do anything at all.
            self.build_control()      # the V/F editor lives inside this tab
            self.build_advanced()     # registry, live session controls, diagnostics
            self.build_monitor()
            self.build_timings()

    def build_shared_header(self):
        """Keep card identity on the left and immediate recovery at upper right."""
        st = self.gpu.static
        with dpg.table(tag="hdr_row", parent="root", header_row=False,
                       policy=dpg.mvTable_SizingStretchProp, width=-1):
            dpg.add_table_column(width_stretch=True)
            dpg.add_table_column(tag="hdr_panic_column", width_fixed=True,
                                 init_width_or_weight=self.s(360))
            with dpg.table_row():
                with dpg.group():
                    with dpg.group(tag="hdr_identity", horizontal=True):
                        dpg.add_text(f"Thermetery Druta {__version__}", tag="hdr", color=ACCENT)
                        self.bind("hdr", "big")
                        with dpg.group(horizontal=True):
                            dpg.add_text("card", tag="hdr_card_lbl", color=DIM)
                            self.bind("hdr_card_lbl", "sel")
                            dpg.add_combo(self.card_labels(), tag="hdr_card",
                                          default_value=self.card_label(self.gpu.slot()),
                                          width=self.s(420), callback=self.on_pick_card)
                            self.bind("hdr_card", "sel")
                            with dpg.tooltip("hdr_card"):
                                dpg.add_text(
                                    "Which GPU this window drives. Switching rebuilds every\n"
                                    "control from the new card's own measurements.\n\n"
                                    "Refused while this window is holding the card with a\n"
                                    "clock or V/F point lock. Staged edits ask once, then\n"
                                    "go through on a second pick.\n\n"
                                    "Device > Open a second window on... watches both at once.")
                    dpg.add_text(f"{st.get('name')}  •  driver {st.get('driver')}  •  "
                                 f"vbios {st.get('vbios')}"
                                 + ("  •  admin" if st.get("admin") else "  •  NOT admin"),
                                 tag="hdr_details", color=DIM if st.get("admin") else WARN)
                    dpg.add_text("", tag="stale", color=BAD)
                dpg.add_button(
                    label="Panic Button\n(PnP Reset, Deeper than Shift+Ctrl+B)",
                    tag="panic_pnp_reset", width=-1, height=self.s(52),
                    callback=self.open_device_restart,
                )
        with dpg.theme() as panic_theme:
            with dpg.theme_component(dpg.mvAll):
                dpg.add_theme_color(dpg.mvThemeCol_Button, (150, 28, 32))
                dpg.add_theme_color(dpg.mvThemeCol_ButtonHovered, (190, 43, 48))
                dpg.add_theme_color(dpg.mvThemeCol_ButtonActive, (222, 58, 63))
                dpg.add_theme_color(dpg.mvThemeCol_Text, (255, 236, 236))
                dpg.add_theme_style(dpg.mvStyleVar_FrameRounding, self.s(4))
        dpg.bind_item_theme("panic_pnp_reset", panic_theme)

    def page_is_visible(self, page):
        """DPG child windows have no 'visible' state; follow their container.

        Tab labels are all visible, including unselected tabs. A detached
        page instead follows its floating window, independently of the selector.
        """
        if not dpg.does_item_exist(page) or not dpg.is_item_shown(page):
            return False
        tab = next((tab for tab, tag, _ in self.TEAR_PAGES if tag == page), None)
        if tab is None:
            return False
        if self._parent_is(page, tab):
            selected = dpg.get_value("tabs")
            if selected != tab:
                selected = dpg.get_item_alias(selected) if selected else None
            return selected == tab and dpg.is_item_shown(tab)
        parent = dpg.get_item_info(page).get("parent")
        return bool(parent and dpg.does_item_exist(parent) and dpg.is_item_shown(parent)
                    and dpg.get_item_state(parent).get("visible", True))

    def refresh_periodic(self, d, snap_t):
        """Process telemetry independently; paint visible panels when due.

        Unchanged panels refresh once per second; fresh data and edits refresh sooner.
        Explicit write/readback refreshes continue to use the normal helpers.
        """
        def run(name, callback):
            try:
                callback()
                self.clear_once(name)
                return True
            except Exception as exc:
                self.log_once(name, f"{name}: {exc}")
                return False

        now = time.monotonic()
        keys = getattr(self, "_panel_refresh_keys", None)
        if keys is None:
            keys = self._panel_refresh_keys = {}
        # Keep the snapshot alive as long as its identity appears in the cache.
        if d is not getattr(self, "_panel_snapshot", None):
            self._panel_snapshot = d
            keys.clear()
        revision = (getattr(self, "_gpu_gen", 0), getattr(self, "_ui_gen", 0),
                    getattr(self, "_refresh_revision", 0), getattr(self, "_stale", False))

        def due(page):
            tag = "page_" + page
            if not self.page_is_visible(tag):
                keys.pop(page, None)  # Paint immediately when it becomes visible.
                return False
            old = keys.get(page)
            return old is None or old[0] != revision or now - old[1] >= 1.0

        # These are model services, including an explicitly armed P0 capture;
        # hiding Monitor/Timings must not stop them.
        run("real_clocks", lambda: self.refresh_real_clocks(d, paint=False))
        def power_state():
            requested = d.get("pl_requested_mw")
            if self.power_request_carryover(requested):
                self.sync_slider_ranges(self._xoc_bounds)
            self.refresh_power_request_status(requested, paint=False)
        run("power_readback", power_state)
        for page, callback in (
                ("monitor", lambda: self.refresh_monitor(d)),
                ("control", lambda: self.refresh_control(d, periodic=True)),
                ("advanced", self.refresh_power_policies)):
            if due(page) and run(page, callback):
                keys[page] = (revision, now)
        paint_timings = due("timings")
        if self.page_is_visible("page_timings") and getattr(self, "_tim_new", False):
            paint_timings = True
        if run("timings", lambda: self.refresh_timings(d, paint=paint_timings)) and paint_timings:
            keys["timings"] = (revision, now)
        run("power_notes", self.save_power_policy_names)
        run("clock_gap", lambda: self.check_clock_gap(d))
        run("headroom_watch", lambda: self.watch_hold_headroom(d, snap_t))

    def dispatch_callbacks(self):
        """Discard outgoing-card jobs when a callback rebuilds the widget tree."""
        generation = getattr(self, "_gpu_gen", None)
        ui_generation = getattr(self, "_ui_gen", 0)
        for job in dpg.get_callback_queue() or ():
            self.note_ui_activity()
            self._refresh_revision = getattr(self, "_refresh_revision", 0) + 1
            dpg.run_callbacks([job])
            if (getattr(self, "_gpu_gen", None) != generation
                    or getattr(self, "_ui_gen", 0) != ui_generation
                    or not dpg.is_dearpygui_running()):
                break

    def run(self):
        # main() reports this properly (and visibly, on a console-less build)
        # before calling run(); this is the guard for any other caller.
        if not self.gpu.available():
            _tell("No GPU backend: " + self.gpu.status_line())
            return
        dpg.create_context()
        # DPG defaults to a callback worker thread. Card switches rebuild the
        # widget tree, so callbacks must finish on this thread before refresh
        # and rendering touch that tree. Timing/telemetry workers stay separate.
        dpg.configure_app(manual_callback_management=True)
        self._dpg_ready = True
        # Taller than the old 860: the Monitor tab gained the all-domains
        # table, and relayout() only divides up whatever the viewport gives it
        # - at the old height the new panel could show barely half its rows
        # without starving the throttle lamps beside it. Clamped to the real
        # display so a screen smaller than this 4K one still gets a window that
        # fits on it (dpi_scale() has already declared DPI awareness, so
        # GetSystemMetrics reports physical pixels).
        # 1120 -> 1300: the V/F editor gained the plan banner and the editing
        # controls above the plot, and the plot now takes whatever height is
        # left. At the old default there was so little left that the x-axis -
        # the labels naming the voltage each dot sits at - fell off the bottom.
        # The clamp below still applies, so a smaller display is unaffected.
        vh = self.s(1300)
        try:
            screen_h = ctypes.windll.user32.GetSystemMetrics(1)  # SM_CYSCREEN
        except Exception:
            screen_h = 0
        if screen_h:
            # the s(600) floor is applied INSIDE the screen bound, not after
            # it: max() taken last hands any display shorter than s(670) a
            # window taller than itself, which is the one thing this clamp
            # exists to prevent.
            vh = min(vh, max(self.s(600), screen_h - self.s(70)), screen_h)
        # The card is in the TITLE, not only inside the window: two Drutas open
        # on two cards are otherwise identical in the taskbar, and picking the
        # wrong one is picking the wrong GPU to write to.
        title = f"Thermetery Druta {__version__}"
        if len(self.gpu_list) > 1:
            title += f"  -  {self.gpu.static.get('name')}  {self.gpu.slot()}"
        # Wide enough for the Control tab's two columns: each is the knob
        # table plus padding, so the width follows KNOB_COLS rather than being
        # a number that has to be remembered when a column is resized.
        # Both columns, the 18 px spacer between them, and the window's own
        # padding. Shares KNOB_COL_PAD with knob_col_width so the viewport and
        # the columns it has to hold are computed from one number.
        _two_col = 2 * (sum(self.KNOB_COLS) + self.KNOB_COL_PAD) + 36
        dpg.create_viewport(title=title, width=self.s(max(1180, _two_col)),
                            height=vh)
        self.load_fonts()

        with dpg.window(tag="root"):
            # DPG draws the viewport menu bar OVER the primary window instead of
            # insetting it, so without this pad the title row is half-hidden
            # behind File/Device/Profiles/Clocks/Help. relayout() keeps it in
            # step with the bar's measured height. Outside build_ui because it
            # is the one child of root with nothing per-card about it, and
            # leaving it in place keeps the rebuilt rows in the right order.
            dpg.add_spacer(tag="menu_pad", height=self.menu_h())
        self.build_ui()

        dpg.setup_dearpygui()
        dpg.show_viewport()
        dpg.set_primary_window("root", True)
        dpg.set_viewport_resize_callback(self.relayout)
        self.relayout()

        self._window_idle = None
        if not hasattr(self, "_poll_wake"):
            self._poll_wake = threading.Event()

        threading.Thread(target=self.poll_loop, daemon=True,
                         name="Druta-poll").start()
        self.sync_lock_ui()          # the gate must LOOK like whatever it is
        self.log(f"backend: {self.gpu.status_line()}")
        chosen = gpu_backend.choice()
        self.log(describe_backend(), False if chosen is not None and chosen.reason else None)
        if getattr(self, "_recovery_result", None):
            result = self._recovery_result
            self.log("Device recovery: " + result["message"],
                     result["ok"] and not result["reboot_required"])
        self.vf_read()
        # After the first rail read, before any write this session can make:
        # a raise left by a crashed session is only recognisable now.
        try:
            self.check_stale_headroom()
        except Exception as exc:                                  # noqa: BLE001
            self.log(f"headroom: startup check failed - {exc}", False)
        # One read-only timing capture at startup, on its own thread, so the
        # Timings tab has something in it the first time it is opened instead
        # of an empty table and a button. It cannot write and it cannot block:
        # worst case the tab says why nvtune or its driver is unavailable.
        self.timings_capture()

        last = 0.0
        idle_last = 0.0
        self._frame_pacer = refreshpolicy.FramePacer()
        activity_serial = 0
        capture = None
        capture_pending = bool(getattr(self, "_ui_capture_dir", None) or getattr(self, "_ui_pstates_trial_dir", None))
        # try/finally, not a bare loop: the tail below is what stops this app
        # leaving the card pinned, and the lock is the ONE write that outlives
        # the process unread. Anything the loop raises - a DPG call on a
        # deleted item, a driver hiccup inside relayout - must not be able to
        # skip it. Per-call guards inside the loop keep the app alive; this
        # keeps the promise even when one of them is missing.
        try:
            # Keep the native message/hotkey lifetime inside the same cleanup
            # boundary as callbacks and active-control ownership.
            try:
                self._window_idle = windowidle.WindowIdle.attach(title)
                if not self._window_idle.hotkey_available:
                    self.log("Restore shortcut unavailable; restore from the taskbar. "
                             + self._window_idle.hotkey_error, False)
            except Exception as exc:
                self.log(f"Display pause unavailable: {exc}", False)
            if dpg.does_item_exist("pause_display"):
                dpg.configure_item("pause_display", enabled=self._window_idle is not None)
                if self._window_idle is not None and not self._window_idle.hotkey_available:
                    dpg.set_value("pause_display_hint",
                                  "Minimize to stop drawing and routine telemetry reads.\n"
                                  "Restore from the taskbar; Ctrl+Shift+F11 is unavailable.\n"
                                  "Required hold maintenance and work already in progress continue.")
            # A startup profile may itself start verification. Protect that
            # dispatch with the same restore-before-exit finally as callbacks.
            if getattr(self, "_ui_capture_dir", None) and self._startup_request:
                self._startup_request = None
                self.log("Startup profile skipped for the developer UI capture.", False)
            if self._startup_request and getattr(self, "_stale_headroom", None):
                # Its undo point and rail replay would capture or overwrite the
                # raised limits before the user has answered the dialog.
                self._held_startup_request, self._startup_request = self._startup_request, None
                self.log("startup profile held until the raised-voltage-limits dialog is "
                         "answered", None)
                # check_stale_headroom drew the dialog before this hold
                self.refresh_stale_headroom_text()
            elif self._startup_request and getattr(self, "_stale_recheck", False):
                # An earlier session's marker that could not be judged yet: the
                # same risk until the limits read. It runs once the marker is
                # judged gone, or once the dialog it opens is answered.
                self._held_startup_request, self._startup_request = self._startup_request, None
                self.log("startup profile held until a raised-voltage-limits marker left by "
                         "an earlier session can be checked; load it by hand if the "
                         "limits stay unreadable", None)
            elif self._startup_request:
                request, self._startup_request = self._startup_request, None
                self.begin_profile_load(request["name"], request["profile"], automatic=True)
            elif self._startup_manager and self._startup_manager.reason:
                self.log("startup profile skipped: " + self._startup_manager.reason, False)
            while dpg.is_dearpygui_running():
                if self._startup_manager and self._startup_manager.ending:
                    break
                idle = self._window_idle
                if idle is not None:
                    was_paused = getattr(self, "_monitoring_paused", False)
                    minimized = idle.poll()
                    if idle.closed:
                        break
                    self.update_display_pause(minimized)
                    if idle.activity_serial != activity_serial:
                        activity_serial = idle.activity_serial
                        self.note_ui_activity()
                    if was_paused and not self._monitoring_paused:
                        last = 0.0
                        self._panel_refresh_keys = {}
                        self.note_ui_activity()
                if capture is None or not capture.active:
                    # A completed capture may confirm staged edits. Reconcile
                    # before a queued Apply can see them, even with Timings hidden.
                    if getattr(self, "_tim_new", False):
                        try:
                            self.refresh_timing_capture()
                            self.clear_once("timing_capture_model")
                        except Exception as exc:
                            self.log_once("timing_capture_model", f"Timing capture: {exc}")
                    self.dispatch_callbacks()
                if not dpg.is_dearpygui_running():
                    break
                if getattr(self, "_monitoring_paused", False):
                    now = time.perf_counter()
                    if now - idle_last >= 0.25:
                        idle_last = now
                        try:
                            self.idle_maintenance()
                            self.clear_once("idle_maintenance")
                        except Exception as exc:
                            self.log_once("idle_maintenance", f"Paused maintenance: {exc}")
                    idle.wait(0.1)
                    continue
                for diagnostic in gpu_backend.drain_diagnostics():
                    self.log(diagnostic, False)
                if capture is not None and capture.active:
                    try:
                        self.relayout()
                        self.refresh_power_slider_style()
                        dpg.render_dearpygui_frame()
                        capture.tick()
                    except Exception as exc:
                        capture._finish(exc)
                    continue
                # The polling worker may have learned a previously transient
                # clock domain.  This is intentionally consumed here, on the
                # UI thread, after callbacks and before normal panel drawing.
                self.consume_clock_capability_recovery()
                self.poll_i2c_discovery()
                self.poll_profile_load()
                self.poll_timing_profile()
                self.poll_icx_preset()
                now = time.perf_counter()
                if now - last >= 0.25:
                    last = now
                    self.relayout()
                    with self._lock:
                        d, err, snap_t = (self._snap, self._snap_err,
                                          self._snap_t)
                    if err:
                        self.log_once("read", f"read error: {err}")
                    else:
                        self.clear_once("read")
                    self.set_stale(err, snap_t)
                    # Panels refresh even while a read is failing (Tk did the
                    # same: the snapshot is simply the last good one), and each
                    # panel gets its OWN try/except - sharing one meant a
                    # Monitor glitch also silenced the Control tab's live clock
                    # readout, the only confirmation that an applied offset
                    # took effect.
                    if d:
                        self.refresh_periodic(d, snap_t)
                if not capture_pending:
                    delay = self._frame_pacer.delay(
                        continuous=getattr(self, "_always_refresh", False))
                    if delay > 0:
                        # Maintenance has its own 250 ms deadline; an idle
                        # frame must not turn four supervision ticks into 1.4 s.
                        service_wait = max(0.001, last + 0.25 - time.perf_counter())
                        wait = min(delay, service_wait, 0.1)
                        if idle is not None:
                            idle.wait(wait)
                        else:
                            self._stop.wait(wait)
                        continue
                # per FRAME, not on the 4 Hz panel tick: this readout is pinned
                # to a corner of the plot's view, and at 4 Hz it would visibly
                # lag behind the user's own pan. Guarded like the panels above
                # rather than left bare: it ran unprotected directly beneath
                # two deliberate try/excepts, and the drag watchdog now shares
                # the same tick.
                try:
                    self.drag_watchdog()
                    self.poll_tab_tear()
                    self.tick_gate_flashes()
                    # Docking reports the page position a frame late. The
                    # next frame is what pins the selector by keeping root
                    # from growing a scrollbar.
                    self.layout_torn_pages()
                    self.update_vf_corner()
                    self.refresh_power_slider_style()
                    self.clear_once("corner")
                except Exception as e:
                    self.log_once("corner", f"plot corner: {e}")
                dpg.render_dearpygui_frame()
                self._frame_pacer.rendered()
                # DPG can consume input in its own message pump after our poll.
                # Keep a held drag responsive even when it produces no callback.
                if any(dpg.is_mouse_button_down(button) for button in (0, 1, 2)):
                    self.note_ui_activity()
                if capture_pending:
                    capture_pending = False
                    from .registry_ui_trial import RegistryUiTrial
                    from .ui_capture import LiveVminCapture, UiCapture
                    try:
                        trial_dir = getattr(self, "_ui_pstates_trial_dir", None)
                        if trial_dir:
                            if getattr(self, "_ui_registry_trial_kind", "pstates") == "recovery-undo":
                                from .recovery_undo_ui_trial import RecoveryUndoUiTrial
                                capture = RecoveryUndoUiTrial(dpg, self, trial_dir,
                                                              resume=getattr(self, "_ui_pstates_trial_resume", False))
                            else:
                                capture = RegistryUiTrial(dpg, self, trial_dir,
                                                          resume=getattr(self, "_ui_pstates_trial_resume", False),
                                                          kind=getattr(self, "_ui_registry_trial_kind", "pstates"),
                                                          family=getattr(self, "_ui_lpwr_family", None),
                                                          rows=getattr(self, "_ui_lpwr_rows", None))
                        else:
                            rel_bounds = getattr(self, "_ui_capture_rel_bounds", None)
                            if getattr(self, "_ui_capture_recovery", False):
                                from .recovery_ui_capture import RecoveryUiCapture
                                capture = RecoveryUiCapture(dpg, self, self._ui_capture_dir)
                            elif rel_bounds is not None:
                                from .rel_bounds_ui_trial import LiveRelBoundsCapture
                                capture = LiveRelBoundsCapture(dpg, self, self._ui_capture_dir, *rel_bounds)
                            else:
                                capture_type = LiveVminCapture if getattr(self, "_ui_capture_live_vmin", False) else UiCapture
                                capture = capture_type(dpg, self, self._ui_capture_dir)
                    except Exception as exc:
                        self.log("UI capture could not start: " + str(exc), False)
        finally:
            if capture is not None and capture.active:
                capture._finish(RuntimeError("Capture interrupted before completion"))
            self._stop.set()
            self._poll_wake.set()
            try:
                self.save_power_policy_names(force=True)
            except Exception:                                           # noqa: BLE001
                pass
            try:
                self.stop_i2c_verification()
            finally:
                # Both the verifier's log and clock release use live DPG items.
                # Join the writer first; read-only workers must not log to DPG
                # after the context is gone either.
                try:
                    self.release_on_exit()
                finally:
                    self._dpg_ready = False
                    try:
                        if self._window_idle is not None:
                            self._window_idle.close()
                    finally:
                        dpg.destroy_context()


def _tell(text):
    """Say something from the command line, from a build that has no console.

    The shipped EXE is built console=False, which leaves sys.stdout as None -
    so `Druta.exe --list-gpus` would print into nothing and look like it did
    nothing at all. Three ways out, in order of how much they respect where the
    user is looking:

      1. a real stdout (source run, or a console build)    - just print
      2. the console of whatever launched us               - AttachConsole,
         which is what makes this readable from PowerShell or cmd
      3. no console anywhere (Explorer, a shortcut)        - a message box

    The message box is LAST because it is modal: reached when a console was
    available, it would hang a piped invocation waiting for a click."""
    text = str(text)
    out = getattr(sys, "stdout", None)
    if out is not None:
        try:
            print(text)
            return
        except (OSError, ValueError, AttributeError):
            pass
    try:
        k32 = ctypes.windll.kernel32
        if k32.GetConsoleWindow() or k32.AttachConsole(-1):  # PARENT_PROCESS
            with open("CONOUT$", "w", encoding="utf-8", errors="replace") as fh:
                fh.write(text + "\n")
            return
    except (OSError, AttributeError):
        pass
    try:
        ctypes.windll.user32.MessageBoxW(None, text, "Druta", 0x40)
    except Exception:                                       # noqa: BLE001
        pass


def main(argv=None):
    """--gpu SLOT picks the card; --list-gpus reports what is available.

    The slot spelling is nvtune's and NVML's, so the three tools can be pointed
    at one card with one copied string."""
    argv = list(sys.argv[1:] if argv is None else argv)
    # --backend X / --backend=X is stripped before the sub-command dispatch and the option loop,
    # so it may appear anywhere; it reaches the factory (and child processes) as DRUTA_BACKEND.
    # A bad value on the command line is refused here. A bad DRUTA_BACKEND already in the
    # environment is refused only where a backend is built or enumerated (--list-gpus, the app),
    # so --help, --version and the sub-commands that need no backend (registry recovery,
    # --restart-gpu) keep working.
    try:
        consume_argv(argv)
    except ValueError as exc:
        _tell(f"{exc} (try --help)")
        return 2
    if argv and argv[0] == "--backend-compare":
        from . import backend_compare
        return backend_compare.cli(argv[1:], _tell)
    if argv and argv[0] == "--backend-capture":
        from . import backend_compare
        return backend_compare.capture_cli(argv[1:])
    if argv and argv[0] == "--voltage-offsets":
        from . import voltage_offsets_cli
        return voltage_offsets_cli.cli(argv[1:], _tell)
    if argv and argv[0] == "--registry-overrides":
        from . import registry_overrides
        return registry_overrides.cli(argv[1:], _tell)
    if argv and argv[0] == "--registry-recover":
        from . import registry_overrides
        return registry_overrides.recovery_cli(argv[1:], _tell)
    if argv and argv[0] == "--registry-snapshot":
        from . import registry_overrides
        return registry_overrides.snapshot_cli(argv[1:])
    if argv and argv[0] == "--voltage-replay-worker":
        from . import voltage_replay_worker
        return voltage_replay_worker.worker_cli(argv[1:])
    if argv and argv[0] == "--restart-gpu":
        return devicerecovery.cli(argv[1:], _tell)
    slot = None
    automatic = False
    recovery_path = None
    ui_capture_dir = None
    ui_capture_live_vmin = False
    ui_capture_rel_bounds = None
    ui_capture_recovery = False
    ui_pstates_trial_dir = None
    ui_pstates_trial_resume = False
    ui_registry_trial_kind = "pstates"
    ui_lpwr_family = None
    ui_lpwr_rows = None
    while argv:
        a = argv.pop(0)
        if a in ("--version", "-V"):
            _tell(f"Druta {__version__}\n{describe_backend()}")
            return 0
        if a in ("--list-gpus", "-l"):
            try:
                gpu_backend.request()
            except ValueError as exc:
                _tell(str(exc))
                return 2
            try:
                found = enumerate_gpus()
            except BackendRefused as exc:
                _tell(f"GPU backend refused: {exc}")
                return 1
            if not found:
                _tell("no NVIDIA GPU enumerated")
                return 1
            _tell("\n".join(
                f"{g['slot']}  {g['name']}"
                + ("" if g["has_nvapi"] else "   (no NVAPI handle)")
                for g in found))
            return 0
        if a == "--startup-profile":
            automatic = True
        elif a == "--ui-capture-live-rel-bounds":
            if len(argv) < 3 or ui_capture_dir is not None:
                _tell(a + " needs RAIL VALUE_UV and one new directory")
                return 2
            try:
                rail, wanted_uv = int(argv.pop(0)), int(argv.pop(0))
            except ValueError:
                _tell(a + " requires an integer rail and microvolt value")
                return 2
            if rail not in (0, 1) or not 0 < wanted_uv <= 0x7FFFFFFF:
                _tell(a + " requires rail 0 or 1 and positive signed-32-bit microvolts")
                return 2
            ui_capture_dir = os.path.abspath(argv.pop(0))
            ui_capture_rel_bounds = (rail, wanted_uv)
        elif a in ("--ui-capture", "--ui-capture-live-vmin", "--ui-capture-recovery"):
            if not argv or ui_capture_dir is not None:
                _tell(a + " needs one new directory")
                return 2
            ui_capture_dir = os.path.abspath(argv.pop(0))
            ui_capture_live_vmin = a == "--ui-capture-live-vmin"
            ui_capture_recovery = a == "--ui-capture-recovery"
        elif a in ("--ui-capture-lpwr-trial", "--ui-capture-lpwr-rows"):
            if len(argv) < (3 if a == "--ui-capture-lpwr-rows" else 2) or ui_pstates_trial_dir is not None:
                _tell(a + " needs a family and new directory")
                return 2
            ui_lpwr_family = argv.pop(0)
            if ui_lpwr_family not in ("gr_pg", "ms", "nvdec", "nvenc", "ofa", "nvjpg"):
                _tell("Unknown LPWR trial family")
                return 2
            if a == "--ui-capture-lpwr-rows":
                parts = argv.pop(0).split(",")
                if (not parts or any(len(part) != 1 or part not in "01234" for part in parts)
                        or len(set(parts)) != len(parts)):
                    _tell("LPWR rows must be distinct comma-separated indices 0 through 4")
                    return 2
                ui_lpwr_rows = [int(part) for part in parts]
            ui_pstates_trial_dir = os.path.abspath(argv.pop(0))
            ui_registry_trial_kind = "lpwr"
        elif a in ("--ui-capture-pstates-trial", "--ui-capture-power-trial", "--ui-pstates-trial-resume",
                    "--ui-capture-recovery-undo"):
            if not argv or ui_pstates_trial_dir is not None:
                _tell(a + " needs one directory")
                return 2
            ui_pstates_trial_dir = os.path.abspath(argv.pop(0))
            ui_pstates_trial_resume = a == "--ui-pstates-trial-resume"
            ui_registry_trial_kind = ("power" if a == "--ui-capture-power-trial" else
                                      "recovery-undo" if a == "--ui-capture-recovery-undo" else "pstates")
        elif a == "--recovery-result":
            if not argv:
                _tell("--recovery-result needs a receipt path")
                return 2
            recovery_path = argv.pop(0)
        elif a in ("--gpu", "-d"):
            if not argv:
                _tell("--gpu needs a PCI slot, e.g. --gpu 0000:01:00.0")
                return 2
            slot = argv.pop(0)
        elif a in ("-h", "--help"):
            _tell("usage: Druta [--gpu SLOT] [--list-gpus] [--startup-profile]\n\n"
                  "  --gpu SLOT   open on that card, e.g. 0000:02:00.0\n"
                  "  --list-gpus  print the slot and name of every card\n\n"
                  "  --version    print the Druta version and backend request\n\n"
                  "  --backend auto|native|python  which GPU backend to use (default python;\n"
                  "                      same as the DRUTA_BACKEND environment variable)\n\n"
                  "  --backend-compare SLOT NEW_DIRECTORY  read both backends in separate processes\n"
                  "                      save JSON captures and a diff; never apply tuning\n\n"
                  "  --restart-gpu SLOT  restart that GPU through Windows PnP, then reopen\n"
                  "                      requires admin; never reboots the computer\n\n"
                  "  --voltage-offsets --gpu SLOT enable|read|set|capture|replay\n"
                  "                      signed voltage policy offsets; use --voltage-offsets --help\n\n"
                  "  --registry-recover SLOT  undo saved registry overrides without a live GPU backend\n\n"
                  "  --startup-profile  apply the opted-in sign-in profile after shutdown checks\n\n"
                  "  --ui-capture NEW_DIRECTORY  capture a display-only developer walkthrough\n"
                  "  --ui-capture-recovery NEW_DIRECTORY  capture a recovery-result relaunch without writes\n"
                  "  --ui-capture-recovery-undo NEW_DIRECTORY  execute saved Undo and restart the GPU\n"
                  "  --ui-capture-live-vmin NEW_DIRECTORY  apply +5 mV to rail 0 VMIN, capture, then restore\n"
                  "  --ui-capture-live-rel-bounds RAIL VALUE_UV NEW_DIRECTORY  fix both REL head bounds, restore, capture and exit\n"
                  "  --ui-capture-pstates-trial NEW_DIRECTORY  preview, apply and restore the P-state gate\n"
                  "  --ui-capture-power-trial NEW_DIRECTORY  preview, apply and restore a +5 W board maximum\n"
                  "  --ui-capture-lpwr-trial FAMILY NEW_DIRECTORY  preview, apply and restore LPWR row 0\n"
                  "  --ui-capture-lpwr-rows FAMILY ROWS NEW_DIRECTORY  preview, apply and restore selected LPWR rows\n\n"
                  "With no --gpu, Druta opens on the lowest PCI slot.\n"
                  "Device > Card switches cards in a running window.")
            return 0
        else:
            _tell(f"unknown argument {a!r} (try --help)")
            return 2
    recovery_trial = ui_registry_trial_kind == "recovery-undo"
    if ui_pstates_trial_dir and (ui_capture_dir or automatic or
                                bool(recovery_path) != (ui_pstates_trial_resume or recovery_trial)):
        _tell("Registry trial cannot be combined with capture or startup; resume requires a recovery result")
        return 2
    if ui_pstates_trial_dir and ((ui_pstates_trial_resume and not os.path.isdir(ui_pstates_trial_dir))
                                 or (not ui_pstates_trial_resume and os.path.exists(ui_pstates_trial_dir))):
        _tell("Registry trial directory must be new initially and exist for resume")
        return 2
    if ui_pstates_trial_dir and not os.path.isdir(os.path.dirname(ui_pstates_trial_dir)):
        _tell("Registry trial requires an existing parent directory")
        return 2
    if ui_pstates_trial_resume:
        try:
            with open(os.path.join(ui_pstates_trial_dir, "trial.json"), encoding="utf-8") as stream:
                saved_trial = json.load(stream)
            if not isinstance(saved_trial, dict) or saved_trial.get("phase") not in ("applying", "restoring"):
                raise ValueError("invalid trial phase")
            if saved_trial.get("kind") == "recovery-undo":
                if saved_trial.get("phase") != "restoring" or not isinstance(saved_trial.get("receipt"), str):
                    raise ValueError("invalid recovery Undo trial")
                ui_registry_trial_kind = "recovery-undo"
            if saved_trial.get("kind") == "lpwr" and "rows" in saved_trial:
                rows, family = saved_trial["rows"], saved_trial.get("family")
                if (family not in ("gr_pg", "ms", "nvdec", "nvenc", "ofa", "nvjpg")
                        or not isinstance(rows, list) or not rows
                        or any(type(i) is not int or not 0 <= i < 5 for i in rows)
                        or len(set(rows)) != len(rows)):
                    raise ValueError("invalid LPWR rows")
                fields = [f"lpwr.{family}.{i}.enabled" for i in rows]
                if saved_trial.get("fields") != fields or saved_trial.get("field") != fields[0]:
                    raise ValueError("LPWR rows and fields differ")
        except (OSError, ValueError, TypeError):
            _tell("Registry trial resume has invalid saved selection or phase")
            return 2
    if ui_capture_recovery and not recovery_path:
        _tell("--ui-capture-recovery requires --recovery-result")
        return 2
    if ui_capture_dir and (automatic or (recovery_path and not ui_capture_recovery)):
        _tell("--ui-capture cannot be combined with startup profile or recovery relaunch")
        return 2
    if ui_capture_dir and os.path.exists(ui_capture_dir):
        _tell("--ui-capture requires a new directory")
        return 2
    if ui_capture_dir and not os.path.isdir(os.path.dirname(ui_capture_dir)):
        _tell("--ui-capture requires an existing parent directory")
        return 2
    try:
        gpu_backend.request()   # an unknown DRUTA_BACKEND is refused before the app starts
    except ValueError as exc:
        _tell(str(exc))
        return 2
    manager = startup.Startup()
    # A recovery relaunch must never reapply the profile that may have caused
    # the failure, including if both flags are supplied by a caller.
    if recovery_path:
        automatic = False
    request = manager.begin(automatic=automatic)
    clean = False
    try:
        if automatic and manager.lock is None:
            return 0  # another window is already tracking this session
        if request:
            if not is_admin():
                manager.block("startup profile requires administrator rights")
                request = None
            else:
                slot = request["profile"]["device"].get("slot")
        try:
            app = Druta(slot)
        except BackendRefused as exc:
            _tell(f"GPU backend refused: {exc}")
            return 1
        if ui_capture_dir:
            app._ui_capture_dir = ui_capture_dir
            app._ui_capture_live_vmin = ui_capture_live_vmin
            app._ui_capture_recovery = ui_capture_recovery
            if ui_capture_rel_bounds is not None:
                app._ui_capture_rel_bounds = ui_capture_rel_bounds
        if ui_pstates_trial_dir:
            app._ui_pstates_trial_dir = ui_pstates_trial_dir
            app._ui_pstates_trial_resume = ui_pstates_trial_resume
            app._ui_registry_trial_kind = ui_registry_trial_kind
            app._ui_lpwr_family = ui_lpwr_family
            app._ui_lpwr_rows = ui_lpwr_rows
        if recovery_path:
            try:
                app._recovery_result = devicerecovery.read_result(recovery_path, app.gpu.slot())
                app._recovery_result_valid = True
            except (OSError, ValueError) as exc:
                app._recovery_result = {"ok": False, "reboot_required": False,
                                        "message": f"cannot read recovery result: {exc}"}
        app._startup_manager, app._startup_request = manager, request
        try:
            manager.watch_shutdown(app.shutdown_is_clean)
        except Exception as e:
            manager.block(str(e))
            app._startup_request = None
        if not app.gpu.available():
            _tell("No GPU backend: " + app.gpu.status_line()
                  + "\nSaved registry undo can run independently: Druta --registry-recover " + app.gpu.slot()
                  + ("\n\nDevice recovery: " + app._recovery_result["message"]
                     if app._recovery_result else "")
                  + ("\n\ncards present:\n" + "\n".join(
                      f"  {g['slot']}  {g['name']}" for g in app.gpu_list)
                     if app.gpu_list else ""))
            return 1
        app.run()
        clean = app.shutdown_is_clean()
        return 0
    finally:
        manager.close(clean=clean)


if __name__ == "__main__":
    sys.exit(main())
