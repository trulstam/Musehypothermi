#!/usr/bin/env python3
"""Serial client for the minimal Musehypothermi firmware.

One JSON object per line in both directions. Everything received is written to
a .jsonl log with a host timestamp, so a session can be replayed later.

Examples
--------
    python3 tools/muse_monitor.py --list
    python3 tools/muse_monitor.py -p /dev/ttyACM0 --watch 20
    python3 tools/muse_monitor.py -p /dev/ttyACM0 --cmd '{"cmd":"status"}'
    python3 tools/muse_monitor.py -p /dev/ttyACM0 --step -10 --seconds 60

The --step run is a characterisation: it arms the controller, holds a fixed
output percent for a while in manual mode, then stops. It never regulates, so
it measures the physical response without a loop in the way. Keep the cooling
water running and watch the plate.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys
import time
from typing import Any, Dict, Optional

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # pragma: no cover - environment problem, not logic
    print("pyserial mangler. Installer med: pip install pyserial", file=sys.stderr)
    raise SystemExit(2)


def find_ports() -> list:
    return [(p.device, p.description) for p in list_ports.comports()]


class Link:
    def __init__(self, port: str, baud: int, log_path: Optional[pathlib.Path]):
        self.ser = serial.Serial(port, baud, timeout=0.2)
        self.log = log_path.open("a", encoding="utf-8") if log_path else None
        time.sleep(2.0)  # the R4 resets when the port opens
        self.ser.reset_input_buffer()

    def close(self) -> None:
        try:
            self.send({"cmd": "stop"})
            time.sleep(0.2)
        finally:
            self.ser.close()
            if self.log:
                self.log.close()

    def send(self, payload: Dict[str, Any]) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        self.ser.write((line + "\n").encode("ascii"))
        self.ser.flush()
        self._record("tx", line, None)

    def poll(self) -> list:
        out = []
        while True:
            raw = self.ser.readline()
            if not raw:
                return out
            text = raw.decode("utf-8", errors="replace").strip()
            if not text:
                continue
            try:
                parsed = json.loads(text)
            except json.JSONDecodeError:
                parsed = None
            self._record("rx", text, parsed)
            out.append(parsed if parsed is not None else {"type": "unparsed", "raw": text})

    def _record(self, direction: str, text: str, parsed: Optional[Dict[str, Any]]) -> None:
        if not self.log:
            return
        entry = {"host_time": time.time(), "dir": direction, "line": text}
        if parsed is not None:
            entry["parsed"] = parsed
        self.log.write(json.dumps(entry) + "\n")
        self.log.flush()


def describe(message: Dict[str, Any]) -> str:
    if message.get("type") == "status":
        plate = message.get("plate_c")
        rectal = message.get("rectal_c")
        plate_text = f"{plate:6.2f}" if isinstance(plate, (int, float)) else "  FEIL"
        rectal_text = f"{rectal:6.2f}" if isinstance(rectal, (int, float)) else "  FEIL"
        return (
            f"t={message.get('uptime_ms', 0) / 1000:8.1f}s  "
            f"plate={plate_text}  rectal={rectal_text}  "
            f"sp={message.get('setpoint_c', 0):6.2f}  "
            f"ut={message.get('output_pct', 0):7.2f}%  "
            f"mode={message.get('mode')}  block={message.get('block')}"
        )
    return json.dumps(message, ensure_ascii=False)


def watch(link: Link, seconds: float, hz: float) -> None:
    link.send({"cmd": "hello"})
    link.send({"cmd": "stream", "value": hz})
    deadline = time.time() + seconds
    last_ping = 0.0
    while time.time() < deadline:
        if time.time() - last_ping > 1.0:
            link.send({"cmd": "ping"})
            last_ping = time.time()
        for message in link.poll():
            print(describe(message))
        time.sleep(0.05)
    link.send({"cmd": "stream", "value": 0})


def step_test(link: Link, percent: float, seconds: float, limit: float, hz: float) -> None:
    print(f"Steg: {percent:+.1f} % i {seconds:.0f} s. Ctrl-C stopper og nuller utgangen.")
    link.send({"cmd": "limit", "value": max(abs(percent), limit)})
    link.send({"cmd": "stream", "value": hz})
    link.send({"cmd": "arm"})
    link.send({"cmd": "mode", "value": "manual"})
    link.send({"cmd": "manual", "value": percent})

    deadline = time.time() + seconds
    last_ping = 0.0
    while time.time() < deadline:
        if time.time() - last_ping > 1.0:
            link.send({"cmd": "ping"})
            last_ping = time.time()
        for message in link.poll():
            print(describe(message))
        time.sleep(0.05)

    link.send({"cmd": "stop"})
    time.sleep(0.5)
    for message in link.poll():
        print(describe(message))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                    formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="vis serieporter og avslutt")
    parser.add_argument("-p", "--port", help="serieport, f.eks. /dev/ttyACM0 eller COM5")
    parser.add_argument("-b", "--baud", type=int, default=115200)
    parser.add_argument("--log", default="logs/session.jsonl", help="jsonl-logg, tom streng slår av")
    parser.add_argument("--cmd", help="send én kommando som JSON og skriv ut svaret")
    parser.add_argument("--watch", type=float, metavar="SEK", help="strøm status i så mange sekunder")
    parser.add_argument("--step", type=float, metavar="PROSENT",
                        help="hold et fast pådrag i manuell modus (karakterisering)")
    parser.add_argument("--seconds", type=float, default=60.0, help="varighet for --step")
    parser.add_argument("--limit", type=float, default=20.0, help="øvre pådrag som settes først")
    parser.add_argument("--hz", type=float, default=5.0, help="statusfrekvens")
    args = parser.parse_args()

    if args.list:
        for device, description in find_ports():
            print(f"{device}\t{description}")
        return 0

    if not args.port:
        parser.error("--port kreves (se --list)")

    log_path: Optional[pathlib.Path] = None
    if args.log:
        log_path = pathlib.Path(args.log)
        log_path.parent.mkdir(parents=True, exist_ok=True)

    link = Link(args.port, args.baud, log_path)
    try:
        if args.cmd:
            link.send(json.loads(args.cmd))
            time.sleep(0.4)
            for message in link.poll():
                print(describe(message))
        elif args.step is not None:
            step_test(link, args.step, args.seconds, args.limit, args.hz)
        else:
            watch(link, args.watch if args.watch else 15.0, args.hz)
    except KeyboardInterrupt:
        print("\nAvbrutt, stopper utgangen.")
    finally:
        link.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
