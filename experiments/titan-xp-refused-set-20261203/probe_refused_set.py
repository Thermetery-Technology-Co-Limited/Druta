"""Does a refused current-policy SET, or Druta's replay after it, drop the core clock? (TITAN Xp)

Under a CUDA memory-copy load on ONE adapter chosen by PCI slot, each case starts from a fresh
board request (stock, then the extended request, so the driver derives its coupled requests
again), waits for a steady clock, sends ONE kind of write and samples telemetry every 0.5 s.

  lone:P=V   one policy CONTROL SET selecting only P with its limit word V; no read-back, no replay
  raw:P=V    Druta's ordinary raw policy write: SET, read back, and on failure replay the original
  none       no write (spontaneous baseline)

The board request, every policy request and the XOC flag are restored at the end.
Evidence applies to the tested adapter, driver and operating point only.

  py -3.14 probe_refused_set.py --repo <checkout> --slot 0000:02:00.0 --expect "TITAN Xp" --board 1999000 \
      --out result.json  case [case ...]      (a case is  none | lone:P=V | raw:P=V | nominal-lone:P=V)
"""
import argparse
import json
import sys
import time
from pathlib import Path

SET = 0x2080E61B
TEL = ("pstate", "power_w", "core", "mem", "event_mask", "perf_decrease", "vcore_mv", "temp_edge")
WATCH = (0, 2, 7, 8, 13)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--slot", required=True)
    ap.add_argument("--expect", required=True)
    ap.add_argument("--board", type=int, required=True, help="extended board request, mW")
    ap.add_argument("--sample-s", type=float, default=20.0)
    ap.add_argument("--extend-s", type=float, default=40.0, help="extra sampling when the clock stays low")
    ap.add_argument("--steady-mhz", type=int, default=1850)
    ap.add_argument("--out", required=True)
    ap.add_argument("cases", nargs="+")
    args = ap.parse_args()

    sys.path.insert(0, str(Path(args.repo) / "src"))
    from druta import gpuload, native

    print("core:", native.load().path)
    gpu = native.Gpu(args.slot)
    ident = dict(gpu.static)
    if args.expect.lower() not in str(ident.get("name", "")).lower() or ident.get("slot") != args.slot:
        print("REFUSED: opened adapter is not the expected one; nothing written")
        return 2
    record = {"identity": {k: ident.get(k) for k in ("name", "slot", "driver", "vbios")}, "argv": sys.argv[1:],
              "cases": []}
    t0 = time.time()

    def tel():
        t = gpu.read()
        return {k: t.get(k) for k in TEL}

    def table():
        layout, info, control, status = gpu._power_policy_table()
        return layout, info, control, status

    def word(layout, policy):
        base, stride = layout["control"]
        return (base + policy * stride) // 4 + 1

    def watch():
        rows, error = gpu.read_power_policies()
        out = {r["policy"]: [r["requested"], r["limit"], r["value"]] for r in rows or [] if r["policy"] in WATCH}
        return out, error

    def sample(seconds, out):
        end = time.time() + seconds
        while time.time() < end:
            s = tel()
            s["t"] = round(time.time() - t0, 2)
            out.append(s)
            time.sleep(0.5)

    def steady(limit_s=45.0):
        # True once the core clock stays at or above steady-mhz for 5 s
        start, good = time.time(), None
        while time.time() - start < limit_s:
            core = tel()["core"] or 0
            if core >= args.steady_mhz:
                good = good or time.time()
                if time.time() - good >= 5.0:
                    return True
            else:
                good = None
            time.sleep(0.5)
        return False

    def fresh(board):
        # stock first, so the extended request is a new one the driver derives from again
        a = gpu.set_power_limit_mw(original)
        time.sleep(2.0)
        b = gpu.set_power_limit_mw(board) if board != original else (True, "stock")
        return [list(a), list(b)], steady()

    def lone(policy, value):
        layout, info, control, status = table()
        request = list(control)
        request[word(layout, policy)] = value
        request[layout.get("control_mask_word", 4)] = 1 << policy
        try:
            gpu._current_limit_rm(SET, request, any_live_policy=True)
            return [True, "SET accepted"]
        except Exception as exc:  # noqa: BLE001 - the refusal is the observation
            return [False, str(exc)]

    load = gpuload.BandwidthLoad(max_seconds=1500, slot=args.slot)
    load.start()
    if not load.wait_started(30):
        print("load did not start:", load.error, "; nothing written")
        return 2
    print("load on", load.device_slot, load.device_name)
    time.sleep(6.0)
    original = gpu.read_power_limit_mw()
    base_rows, base_error = gpu.read_power_policies()
    if original is None or not base_rows:
        load.stop()
        load.join(30)
        print("REFUSED: baseline request or table unreadable; nothing written", base_error)
        return 2
    base_requests = {r["policy"]: r["requested"] for r in base_rows}
    record["baseline"] = {"board_mw": original, "watch": watch()[0], "tel": tel()}
    was_xoc = bool(gpu.voltage_xoc_enabled)
    code = 0
    try:
        gpu.voltage_xoc_enabled = True
        for case in args.cases:
            kind, _, arg = case.partition(":")
            board = original if kind.startswith("nominal") else args.board
            entry = {"case": case, "t": round(time.time() - t0, 2)}
            entry["fresh"], entry["steady"] = fresh(board)
            entry["before"] = watch()[0]
            pre = []
            sample(3.0, pre)
            entry["pre"] = pre
            # a case may chain steps with '+': each earlier step is followed by 6 s of samples
            steps = case.removeprefix("nominal-").split("+")
            entry["writes"], post = [], []
            for n, step in enumerate(steps):
                skind, _, sarg = step.partition(":")
                if skind == "none":
                    result = None
                else:
                    policy, value = (int(x) for x in sarg.split("="))
                    if skind == "lone":
                        result = lone(policy, value)
                    elif skind == "raw":
                        result = list(gpu._write_policy_limit(policy, value))
                    else:
                        raise SystemExit(f"unknown step {step!r}")
                entry["writes"].append({"step": step, "result": result, "t": round(time.time() - t0, 2)})
                if n + 1 < len(steps):
                    sample(6.0, post)
            entry["write"] = entry["writes"][0]["result"]
            entry["write_t"] = entry["writes"][-1]["t"]
            sample(args.sample_s, post)
            tail = [s["core"] or 0 for s in post[-6:]]
            if tail and max(tail) < args.steady_mhz:
                sample(args.extend_s, post)
            entry["post"] = post
            entry["after"] = watch()[0]
            lows = [s for s in post if (s["core"] or 0) < args.steady_mhz]
            entry["summary"] = {
                "pre_core": sorted({s["core"] for s in pre}),
                "post_core_min": min(s["core"] or 0 for s in post),
                "post_core_last": post[-1]["core"],
                "low_samples": len(lows), "samples": len(post),
                "first_low_after_s": round(lows[0]["t"] - entry["write_t"], 2) if lows else None,
            }
            record["cases"].append(entry)
            print(f"\n== {case}: write={entry['write']} steady={entry['steady']} summary={entry['summary']}")
            print("   before", entry["before"])
            print("   after ", entry["after"])
            Path(args.out).write_text(json.dumps(record, indent=1, default=str), encoding="utf-8")
    finally:
        notes = []
        try:
            gpu._power_policy_pins = {}
        except Exception as exc:  # noqa: BLE001
            notes.append(("pins", repr(exc)))
        notes.append(("board", gpu.set_power_limit_mw(original)))
        time.sleep(1.0)
        rows, _ = gpu.read_power_policies()
        for r in rows or []:
            if not r["board"] and r["requested"] != base_requests.get(r["policy"], r["requested"]):
                notes.append((f"policy {r['policy']}", gpu._write_policy_limit(r["policy"], base_requests[r["policy"]])))
        gpu.voltage_xoc_enabled = was_xoc
        time.sleep(1.5)
        rows, _ = gpu.read_power_policies()
        same = {r["policy"]: r["requested"] for r in rows or []} == base_requests
        record["restore"] = {"notes": [list(map(str, n)) for n in notes], "requests_equal_baseline": same,
                             "board_mw": gpu.read_power_limit_mw(), "watch": watch()[0], "tel": tel(),
                             "xoc": bool(gpu.voltage_xoc_enabled)}
        print("\n>>> restore:", record["restore"])
        load.stop()
        load.join(30)
        record["load"] = {"error": load.error, "stats": load.stats}
        Path(args.out).write_text(json.dumps(record, indent=1, default=str), encoding="utf-8")
        print("wrote", args.out)
        gpu.close()
        code = 0 if same else 1
    return code


if __name__ == "__main__":
    sys.exit(main())
