"""TITAN Xp extended board-power probe (issue #103).

Read-only by default: dumps identity, telemetry, board bounds and the whole client
power policy table of ONE adapter chosen by PCI slot. With --steps it enables the
session XOC flag and runs the listed steps through the core's ordinary entries,
then restores the board request and every policy request captured at start, clears
the session pins and puts the XOC flag back. Evidence applies to the tested adapter,
driver and operating point only.

  py -3.14 experiments/probe_extended_power_peers.py --slot 0000:02:00.0 --expect "TITAN Xp" [--load] [--steps board=1999000 wait=2 snap ...]

Steps: board=MW  pol:ID=V (unpinned, range-checked)  pin:ID=V (pinned)  raw:ID=V (limit word, no
range check)  wait=SECONDS  snap[=label]  load=on|off (CUDA memcpy load on the same adapter)
"""
import argparse
import json
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src"))
from druta import native  # noqa: E402

TELEMETRY = ("pstate", "power_w", "pl_requested_mw", "pl_now_mw", "pl_target_pct", "util_gpu", "core", "mem",
             "event_mask", "perf_decrease", "temp_edge", "vcore_mv")
FIELDS = ("requested", "limit", "minimum", "maximum", "default")


def snapshot(gpu, label):
    out = {"label": label, "t": time.time()}
    try:
        tick = gpu.read()
        out["telemetry"] = {k: tick.get(k) for k in TELEMETRY if k in tick}
    except Exception as exc:  # noqa: BLE001 - recorded, not hidden
        out["telemetry_error"] = repr(exc)
    for name, call in (("request_mw", gpu.read_power_limit_mw),
                       ("native_effective", gpu.read_native_power_limit_mw),
                       ("bounds_nominal", lambda: gpu.power_limit_bounds_mw(xoc=False)),
                       ("bounds_xoc", lambda: gpu.power_limit_bounds_mw(xoc=True))):
        try:
            out[name] = call()
        except Exception as exc:  # noqa: BLE001
            out[name + "_error"] = repr(exc)
    try:
        rows, error = gpu.read_power_policies()
        out["policies"], out["policies_error"] = rows, error
    except Exception as exc:  # noqa: BLE001
        out["policies_error"] = repr(exc)
    return out


def show(snap, base=None, brief=False):
    t = snap.get("telemetry", {})
    print(f"\n== {snap['label']} ==")
    print("  request_mw=%s native_effective=%s nominal=%s xoc=%s" % (
        snap.get("request_mw"), snap.get("native_effective"), snap.get("bounds_nominal"), snap.get("bounds_xoc")))
    print("  " + " ".join(f"{k}={t[k]}" for k in TELEMETRY if k in t))
    if snap.get("policies_error"):
        print("  policies_error:", snap["policies_error"])
    old = {r["policy"]: r for r in (base or {}).get("policies", [])}
    print("  pol type ch unit      min       default       max     requested         limit         value pin  flags")
    for r in snap.get("policies", []):
        flags = "".join(c for c, on in (("B", r["board"]), ("W", r["writable"]), ("N", r["named_current"]),
                                        ("c", r["consistent"]), ("r", r["in_range"])) if on)
        b, mark = old.get(r["policy"]), ""
        if b:
            delta = [k for k in FIELDS if b[k] != r[k]]
            mark = ("  <- " + ",".join(f"{k}:{b[k]}->{r[k]}" for k in delta)) if delta else ""
        if brief and base and not mark and not r["board"]:
            continue
        print("  %3d %4s %2s %-4s %9s %12s %10s %13s %13s %13s %-4s %s%s" % (
            r["policy"], r["type"], r["channel"], r["unit"], r["minimum"], r["default"], r["maximum"],
            r["requested"], r["limit"], r["value"], "-" if r["pinned"] is None else r["pinned"], flags,
            (" maybe_board=" + r["maybe_board"]) if r["maybe_board"] else "") + mark)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--slot", required=True)
    ap.add_argument("--expect", required=True, help="substring the adapter name must contain")
    ap.add_argument("--steps", nargs="*", default=[])
    ap.add_argument("--settle-ms", type=int, default=400)
    ap.add_argument("--load", action="store_true", help="run a CUDA memcpy load on the same adapter throughout")
    ap.add_argument("--load-settle-s", type=float, default=6.0)
    ap.add_argument("--brief", action="store_true", help="after the baseline, print only changed rows")
    ap.add_argument("--backend", choices=("native", "python"), default="native",
                    help="native: drutacore.dll through druta.native; python: the 1.9.1 reference nvbackend")
    ap.add_argument("--out")
    args = ap.parse_args()

    if args.backend == "native":
        print("core:", native.load().path)
        gpu = native.Gpu(args.slot)
    else:
        from druta import nvbackend
        print("core: pure-Python nvbackend")
        gpu = nvbackend.GPU(args.slot)
    record = {"identity": dict(gpu.static), "steps": [], "argv": sys.argv[1:]}
    print("identity:", record["identity"])
    if args.expect.lower() not in str(gpu.static.get("name", "")).lower() or gpu.static.get("slot") != args.slot:
        print("REFUSED: opened adapter is not the expected one; nothing written")
        return 2

    def keep(snap, base=None):
        record["steps"].append(snap)
        show(snap, base, args.brief)
        return snap

    from druta import gpuload
    box = {"load": None, "stats": []}

    def load_on():
        if box["load"] is not None:
            return True
        load = gpuload.BandwidthLoad(max_seconds=900, slot=args.slot)
        load.start()
        if not load.wait_started(30):
            print("load did not start:", load.error)
            return False
        print("load on", load.device_slot, load.device_name)
        box["load"] = load
        time.sleep(args.load_settle_s)
        return True

    def load_off():
        load, box["load"] = box["load"], None
        if load is not None:
            load.stop()
            load.join(30)
            box["stats"].append({"error": load.error, "stats": load.stats})
            print("load off:", load.error or "ok")

    if args.load:
        keep(snapshot(gpu, "idle before load"))
        if not load_on():
            print("REFUSED: nothing written")
            return 2
    load = box["load"]
    base = keep(snapshot(gpu, "baseline" + (" under load" if load else "")))
    code = 0
    if args.steps:
        original = base.get("request_mw")
        if original is None or not base.get("policies"):
            print("REFUSED: baseline request or table unreadable; nothing written")
            return 2
        was_xoc = bool(gpu.voltage_xoc_enabled)
        try:
            gpu.voltage_xoc_enabled = True
            for step in args.steps:
                name, _, arg = step.partition("=")
                if name == "wait":
                    time.sleep(float(arg))
                    continue
                if name == "load":
                    (load_on if arg == "on" else load_off)()
                    continue
                if name == "snap":
                    keep(snapshot(gpu, arg or "snap"), base)
                    continue
                if name == "board":
                    result = gpu.set_power_limit_mw(int(arg))
                else:
                    kind, _, policy = name.partition(":")
                    policy, value = int(policy), int(arg)
                    if kind == "raw":
                        result = gpu._write_policy_limit(policy, value)
                    elif kind in ("pol", "pin"):
                        result = gpu.set_power_policy(policy, value, pin=kind == "pin", allow_named=True)
                    else:
                        raise SystemExit(f"unknown step {step!r}")
                print(f"\n>>> {step} -> ok={result[0]} message={result[1]!r}")
                record["steps"].append({"label": step, "result": list(result), "t": time.time()})
                time.sleep(args.settle_ms / 1000)
        finally:
            notes = []
            try:
                gpu._power_policy_pins = {}
            except Exception as exc:  # noqa: BLE001
                notes.append(("pins", repr(exc)))
            notes.append(("board", gpu.set_power_limit_mw(original)))
            time.sleep(args.settle_ms / 1000)
            rows, _ = gpu.read_power_policies()
            want = {r["policy"]: r["requested"] for r in base["policies"]}
            for r in rows or []:
                if not r["board"] and r["requested"] != want.get(r["policy"], r["requested"]):
                    notes.append((f"policy {r['policy']}", gpu._write_policy_limit(r["policy"], want[r["policy"]])))
            gpu.voltage_xoc_enabled = was_xoc
            print("\n>>> restore:", notes)
            time.sleep(1.5)
            final = keep(snapshot(gpu, "restored"), base)
            final["restore"] = [list(map(str, n)) for n in notes]
            same = [(r["policy"], r["requested"]) for r in final.get("policies", [])] == \
                   [(r["policy"], r["requested"]) for r in base["policies"]]
            print("\nrestored requests equal baseline:", same)
            code = 0 if same else 1
    if box["load"] is not None:
        time.sleep(3.0)
        keep(snapshot(gpu, "end, still under load"), base)
        load_off()
    record["load"] = box["stats"]
    if args.out:
        Path(args.out).write_text(json.dumps(record, indent=1, default=str), encoding="utf-8")
        print("wrote", args.out)
    gpu.close()
    return code


if __name__ == "__main__":
    sys.exit(main())
