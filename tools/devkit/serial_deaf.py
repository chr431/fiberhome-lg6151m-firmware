#!/usr/bin/env python3
"""E1 serial-deaf observer.

Read-only on the serial line: it never writes to the device. It opens COM6,
archives every byte, and records a DEAF event when the USB serial adapter
disappears or read() fails. It keeps polling for the port and records RECOVERED
when the adapter returns. The caller must not issue device writes while the
state is DEAF.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # CI/unit tests do not need pyserial
    serial = None
    list_ports = None


def port_present(port: str) -> bool:
    if list_ports is None:
        return False
    want = port.upper()
    try:
        return any(p.device.upper() == want for p in list_ports.comports())
    except Exception:
        return False


def write_status(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--status", required=True, type=Path)
    ap.add_argument("--duration", type=int, default=180)
    args = ap.parse_args()
    if serial is None:
        print("serial_deaf: pyserial is required for the observer", file=sys.stderr)
        return 2

    state = {
        "schema": "v5.serial_deaf.v1",
        "port": args.port,
        "phase": "starting",
        "deaf_events": 0,
        "recovered_events": 0,
        "started_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "deaf_since": None,
        "last_bytes": 0,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    raw = args.out.open("ab")
    ser = None
    last_port_check = 0.0
    deadline = time.time() + args.duration
    try:
        while time.time() < deadline:
            if ser is None:
                if port_present(args.port):
                    try:
                        ser = serial.Serial(args.port, 921600, timeout=0.2)
                        ser.reset_input_buffer()
                        state["phase"] = "open"
                        state["deaf_since"] = None
                        if state["deaf_events"]:
                            state["recovered_events"] += 1
                            print("RECOVERED %s" % args.port, flush=True)
                        write_status(args.status, state)
                    except (serial.SerialException, OSError) as exc:
                        state["phase"] = "open-failed"
                        state["error"] = str(exc)
                        write_status(args.status, state)
                        time.sleep(1)
                else:
                    if state["phase"] not in {"deaf", "open-failed"}:
                        state["phase"] = "deaf"
                        state["deaf_events"] += 1
                        state["deaf_since"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
                        print("DEAF %s" % args.port, flush=True)
                    write_status(args.status, state)
                    time.sleep(0.5)
                continue
            try:
                now = time.time()
                if now - last_port_check >= 1.0:
                    last_port_check = now
                    if not port_present(args.port):
                        raise serial.SerialException("port disappeared")
                data = ser.read(4096)
                if data:
                    raw.write(data)
                    raw.flush()
                    state["last_bytes"] += len(data)
            except (serial.SerialException, OSError) as exc:
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
                state["phase"] = "deaf"
                state["deaf_events"] += 1
                state["deaf_since"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
                state["error"] = str(exc)
                print("DEAF %s: %s" % (args.port, exc), flush=True)
                write_status(args.status, state)
            time.sleep(0.1)
    finally:
        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass
        raw.close()
        state["phase"] = "stopped"
        state["stopped_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        write_status(args.status, state)
    print(json.dumps({"deaf_events": state["deaf_events"],
                      "recovered_events": state["recovered_events"],
                      "last_bytes": state["last_bytes"]}, sort_keys=True))
    return 0 if state["deaf_events"] and state["recovered_events"] else 3


if __name__ == "__main__":
    raise SystemExit(main())
