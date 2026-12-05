"""Read-only: how much each policy's effective limit moves between table reads under load (TITAN Xp).

Starts the same CUDA memory-copy load on one adapter, then reads the policy table 12 times about
0.25 s apart and prints, per policy, the distinct (requested, effective limit) values seen. No write.

  py -3.14 drift.py --repo <checkout> --slot 0000:02:00.0 --expect "TITAN Xp"
"""
import argparse
import sys
import time
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--slot", required=True)
    ap.add_argument("--expect", required=True)
    args = ap.parse_args()
    sys.path.insert(0, str(Path(args.repo) / "src"))
    from druta import gpuload, native

    gpu = native.Gpu(args.slot)
    ident = dict(gpu.static)
    if args.expect.lower() not in str(ident.get("name", "")).lower() or ident.get("slot") != args.slot:
        print("REFUSED: opened adapter is not the expected one")
        return 2
    load = gpuload.BandwidthLoad(max_seconds=120, slot=args.slot)
    load.start()
    if not load.wait_started(30):
        print("load did not start:", load.error)
        return 2
    try:
        time.sleep(8.0)
        seen = {}
        for _ in range(12):
            rows, error = gpu.read_power_policies()
            t = gpu.read()
            for r in rows or []:
                seen.setdefault(r["policy"], []).append((r["unit"], r["requested"], r["limit"]))
            print(f"pstate={t.get('pstate')} core={t.get('core')} mem={t.get('mem')} board_mw={gpu.read_power_limit_mw()} error={error}")
            time.sleep(0.25)
        for policy, values in sorted(seen.items()):
            limits = sorted({v[2] for v in values})
            requests = sorted({v[1] for v in values})
            print(f"policy {policy:2} unit={values[0][0]}: requested {requests}; effective limits seen {len(limits)}:"
                  f" {limits[:4]}{' ...' if len(limits) > 4 else ''}")
    finally:
        load.stop()
        load.join(30)
        gpu.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
