#!/usr/bin/env python3
"""Replay scenario/variant26.csv to ThingsBoard as device telemetry (source = simulated).

The access token is taken from the TB_TOKEN environment variable and is never printed.
Requires only Python 3 and mosquitto_pub.
"""

import argparse
import csv
import json
import os
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

DEVICE_ID = "water-cooling-01"
TOPIC = "v1/devices/me/telemetry"
FLOW_PRESENT_LPM = 0.67
ROOT = Path(__file__).resolve().parent.parent


def iso_utc(ms):
    return datetime.fromtimestamp(ms / 1000, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.") + f"{ms % 1000:03d}Z"


def build_values(row, event_id, seq, ts_ms, no_flow_s):
    values = {
        "schema_version": 1,
        "event_id": event_id,
        "device_id": DEVICE_ID,
        "observed_at": iso_utc(ts_ms),
        "source": "simulated",
        "seq": seq,
    }
    if row["quality"] == "sensor_fault":
        values["temperature_status"] = "fault"
    elif row["quality"] == "invalid_type":
        values.update(temperature=row["temperature"], temperature_unit="C", temperature_status="ok")
    else:
        values.update(temperature=float(row["temperature"]), temperature_unit="C", temperature_status="ok")
    values.update(
        flow_rate=float(row["flow_rate"]),
        flow_unit="L/min",
        no_flow_s=no_flow_s,
        local_alarm=False,
        remote_alarm=False,
        power="on",
    )
    return values


def publish(args, token, payload):
    cmd = ["mosquitto_pub", "-q", "1", "-h", args.host, "-p", str(args.port),
           "-t", TOPIC, "-u", token, "-m", payload]
    return subprocess.run(cmd, capture_output=True, text=True).returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv", default=str(ROOT / "scenario" / "variant26.csv"))
    parser.add_argument("--host", default="mqtt.thingsboard.cloud")
    parser.add_argument("--port", type=int, default=1883)
    parser.add_argument("--fast", action="store_true",
                        help="send without pauses; event times are shifted into the past")
    parser.add_argument("--dry-run", action="store_true", help="print payloads, send nothing")
    args = parser.parse_args()

    token = os.environ.get("TB_TOKEN", "")
    if not args.dry_run and not token:
        sys.exit("TB_TOKEN is not set: run `read -s TB_TOKEN; export TB_TOKEN` first")

    with open(args.csv, newline="") as f:
        rows = list(csv.DictReader(f))

    max_offset_ms = max(int(r["offset_s"]) for r in rows) * 1000
    now_ms = int(time.time() * 1000)
    start_ms = now_ms - max_offset_ms - 5000 if args.fast else now_ms
    boot = f"sim{now_ms // 1000 % 0x10000000:07x}"

    log_dir = ROOT / "logs"
    log_dir.mkdir(exist_ok=True)
    log_path = log_dir / f"scenario_{datetime.now():%Y-%m-%d_%H-%M-%S}.log"
    log = open(log_path, "w")

    def out(line):
        print(line)
        log.write(line + "\n")
        log.flush()

    out(f"scenario {Path(args.csv).name}: {len(rows)} rows, boot_id {boot}, "
        f"{'fast' if args.fast else 'real time'}{', dry run' if args.dry_run else ''}")
    out(f"{'offset':>6}  {'seq':>3}  {'event_id':<36} {'T':>5} {'flow':>5}  {'quality':<12} expected")

    seq = 0
    no_flow_since = None
    last_payload = None
    last_event_id = ""
    failed = 0

    for row in rows:
        offset_ms = int(row["offset_s"]) * 1000
        ts_ms = start_ms + offset_ms
        if not args.fast and not args.dry_run:
            delay = ts_ms / 1000 - time.time()
            if delay > 0:
                time.sleep(delay)

        quality = row["quality"]
        if quality == "duplicate":
            payload, event_id = last_payload, last_event_id
        else:
            seq += 1
            event_id = f"{DEVICE_ID}-{boot}-{seq}"
            if float(row["flow_rate"]) >= FLOW_PRESENT_LPM:
                no_flow_since = None
            elif no_flow_since is None:
                no_flow_since = ts_ms
            no_flow_s = 0 if no_flow_since is None else (ts_ms - no_flow_since) // 1000
            values = build_values(row, event_id, seq, ts_ms, no_flow_s)
            payload = json.dumps({"ts": ts_ms, "values": values}, separators=(",", ":"))

        status = row["expected"]
        if quality == "missing":
            status += " (skipped)"
        elif args.dry_run:
            out(f"         {payload}")
        elif not publish(args, token, payload):
            failed += 1
            status += "  SEND FAILED"

        out(f"{row['offset_s']:>6}  {seq:>3}  {event_id:<36} {row['temperature'] or '-':>5} "
            f"{row['flow_rate']:>5}  {quality:<12} {status}")

        if quality not in ("duplicate", "missing"):
            last_payload, last_event_id = payload, event_id

    out(f"done: {len(rows)} rows, {failed} send failures, log {log_path.relative_to(ROOT)}")
    log.close()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
