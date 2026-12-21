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
    python3 tools/muse_monitor.py -p /dev/ttyACM0 --sequence "0:30,-15:180,0:180,15:180" \
        --limit 15 --run-id C1 --flow "midt" --coolant-c 20 --note "uten last"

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
from typing import Any, Dict, List, Optional

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fluke1524  # noqa: E402  the reference thermometer, optional

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # pragma: no cover - environment problem, not logic
    print("pyserial mangler. Installer med: pip install pyserial", file=sys.stderr)
    raise SystemExit(2)


def find_ports() -> list:
    return [(p.device, p.description) for p in list_ports.comports()]


class Link:
    def __init__(self, port: str, baud: int, log_path: Optional[pathlib.Path],
                 metadata: Optional[Dict[str, Any]] = None):
        self.ser = serial.Serial(port, baud, timeout=0.2)
        self.log = log_path.open("a", encoding="utf-8") if log_path else None
        time.sleep(2.0)  # the R4 resets when the port opens
        self.ser.reset_input_buffer()
        if self.log and metadata:
            # One metadata record per run, so the file stands on its own: which
            # run this is, what was connected, and which calibration it rests on.
            self.log.write(json.dumps({"host_time": time.time(), "dir": "meta",
                                      "meta": metadata}) + "\n")
            self.log.flush()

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

    def poll(self, until: Optional[float] = None) -> list:
        """Read whatever has arrived, for at most a bounded stretch of time.

        A steady status stream keeps readline() returning just before its
        timeout, so an unbounded loop never ends and the caller's phase runs
        long: the flow series on 17 December 2026 asked for 120 s phases and
        got 162 to 244 s. `until` is an absolute time.time() value; callers
        that only drain whatever is pending leave it out and get 0.5 s.
        """
        if until is None:
            until = time.time() + 0.5
        out = []
        while True:
            if time.time() >= until:
                return out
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

    def record_external(self, source: str, payload: Dict[str, Any]) -> None:
        """Log a reading taken by another instrument on the same host clock.

        Both logs land in one file, so the reference and the plate need no
        clock alignment afterwards: the host stamped them both.
        """
        if not self.log:
            return
        entry = {"host_time": payload.get("host_time", time.time()),
                 "dir": "ref", "source": source, "reading": payload}
        self.log.write(json.dumps(entry) + "\n")
        self.log.flush()

    def _record(self, direction: str, text: str, parsed: Optional[Dict[str, Any]]) -> None:
        if not self.log:
            return
        entry = {"host_time": time.time(), "dir": direction, "line": text}
        if parsed is not None:
            entry["parsed"] = parsed
        self.log.write(json.dumps(entry) + "\n")
        self.log.flush()


def service_reference(link: Link, reference: Optional["fluke1524.Poller"]) -> None:
    """Give the reference thermometer a turn. Costs nothing when absent."""
    if reference is None:
        return
    for reading in reference.tick():
        link.record_external("fluke1524", reading)
        print(fluke1524.describe(reading))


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


def run_sequence(link: Link, phases: list, limit: float, hz: float,
                 abort_below_c: float, abort_above_c: float,
                 reference: Optional["fluke1524.Poller"] = None) -> None:
    """Hold a list of (percent, seconds) phases in manual mode, then stop.

    This is the shape every characterisation run in the test plan needs: settle,
    step, return, step the other way, stop. The output limit is set first, and
    nothing in the sequence may exceed it.
    """
    peak = max(abs(p) for p, _ in phases) if phases else 0.0
    if peak > limit:
        raise SystemExit(f"Sekvensen ber om {peak:.1f} %, men grensen er {limit:.1f} %.")

    print(f"Sekvens: {phases}, grense {limit:.1f} %. Ctrl-C stopper og nuller utgangen.")
    link.send({"cmd": "limit", "value": limit})
    link.send({"cmd": "stream", "value": hz})
    link.send({"cmd": "arm"})
    link.send({"cmd": "mode", "value": "manual"})

    last_ping = 0.0
    try:
        for percent, seconds in phases:
            print(f"--- {percent:+.1f} % i {seconds:.0f} s")
            link.send({"cmd": "manual", "value": percent})
            deadline = time.time() + seconds
            while time.time() < deadline:
                service_reference(link, reference)
                if time.time() - last_ping > 1.0:
                    link.send({"cmd": "ping"})
                    last_ping = time.time()
                for message in link.poll(until=min(deadline, time.time() + 0.2)):
                    print(describe(message))
                    plate = message.get("plate_c")
                    if isinstance(plate, (int, float)):
                        if plate < abort_below_c or plate > abort_above_c:
                            print(f"AVBRYTER: platen er {plate:.2f} °C.")
                            return
                    if message.get("type") == "status" and message.get("plate_valid") is False:
                        print("AVBRYTER: platemålingen er ugyldig.")
                        return
                time.sleep(0.05)
    finally:
        link.send({"cmd": "stop"})
        time.sleep(0.5)
        for message in link.poll():
            print(describe(message))


def parse_phases(text: str) -> list:
    phases = []
    for part in text.split(","):
        percent, _, seconds = part.strip().partition(":")
        if not seconds:
            raise SystemExit(f"Ugyldig fase: {part!r}. Bruk formen prosent:sekunder.")
        phases.append((float(percent), float(seconds)))
    return phases


def watch(link: Link, seconds: float, hz: float,
          reference: Optional["fluke1524.Poller"] = None) -> None:
    link.send({"cmd": "hello"})
    link.send({"cmd": "stream", "value": hz})
    deadline = time.time() + seconds
    last_ping = 0.0
    while time.time() < deadline:
        service_reference(link, reference)
        if time.time() - last_ping > 1.0:
            link.send({"cmd": "ping"})
            last_ping = time.time()
        for message in link.poll(until=min(deadline, time.time() + 0.2)):
            print(describe(message))
        time.sleep(0.05)
    link.send({"cmd": "stream", "value": 0})


def step_test(link: Link, percent: float, seconds: float, limit: float, hz: float,
              reference: Optional["fluke1524.Poller"] = None) -> None:
    print(f"Steg: {percent:+.1f} % i {seconds:.0f} s. Ctrl-C stopper og nuller utgangen.")
    link.send({"cmd": "limit", "value": max(abs(percent), limit)})
    link.send({"cmd": "stream", "value": hz})
    link.send({"cmd": "arm"})
    link.send({"cmd": "mode", "value": "manual"})
    link.send({"cmd": "manual", "value": percent})

    deadline = time.time() + seconds
    last_ping = 0.0
    while time.time() < deadline:
        service_reference(link, reference)
        if time.time() - last_ping > 1.0:
            link.send({"cmd": "ping"})
            last_ping = time.time()
        for message in link.poll(until=min(deadline, time.time() + 0.2)):
            print(describe(message))
        time.sleep(0.05)

    link.send({"cmd": "stop"})
    time.sleep(0.5)
    for message in link.poll():
        print(describe(message))


# Truls, 21 December 2026: the animal's absolute core limit. The firmware refuses
# to store a floor below it; the host refuses to send one, so the refusal is not
# something the operator has to read out of an ack line mid-run.
ANIMAL_CORE_LIMIT_C = 14.0


def run_cascade(link: Link, core_target_c: float, floor_c: float, seconds: float,
                limit: float, hz: float, plate_min_c: float, plate_max_c: float,
                outer_kp: float, outer_ki: float,
                reference: Optional["fluke1524.Poller"] = None) -> None:
    """Hold a core temperature with the cascade, then stop.

    The core floor is set first and read back out of a status line before arming.
    The firmware refuses to arm cascade without a floor, so an ack alone would be
    enough to proceed -- but an ack says the command parsed, and the status line
    says what the regulator is actually holding. They are different claims, and
    an animal is lying on the difference.
    """
    if floor_c is None:
        raise SystemExit("Kaskade krever --floor-c. Firmwaren nekter å armere uten.")
    if floor_c < ANIMAL_CORE_LIMIT_C:
        raise SystemExit(
            f"Gulvet {floor_c:.1f} °C ligger under dyrets absolutte grense "
            f"{ANIMAL_CORE_LIMIT_C:.0f} °C. Kortet nekter å lagre det.")
    if floor_c < ANIMAL_CORE_LIMIT_C + 1.0:
        print(f"Advarsel: gulvet {floor_c:.1f} °C ligger mindre enn én grad over dyrets "
              f"grense. Kjernen kryper noe under gulvet før den snur.")
    if core_target_c < floor_c:
        print(f"Merk: målet {core_target_c:.1f} °C ligger under gulvet {floor_c:.1f} °C. "
              "Gulvet vinner, så kjernen reguleres mot gulvet.")

    link.send({"cmd": "limit", "value": limit})
    link.send({"cmd": "envelope", "min": plate_min_c, "max": plate_max_c})
    link.send({"cmd": "rectalfloor", "value": floor_c})
    link.send({"cmd": "outer", "kp": outer_kp, "ki": outer_ki})
    link.send({"cmd": "stream", "value": hz})

    # Read the floor back off the board before anything is armed.
    confirmed = None
    deadline = time.time() + 5.0
    while time.time() < deadline and confirmed is None:
        for message in link.poll(until=min(deadline, time.time() + 0.5)):
            print(describe(message))
            if message.get("type") == "status":
                confirmed = message.get("rectal_floor_c")
                break
        time.sleep(0.05)
    if confirmed is None:
        raise SystemExit("Fikk ingen statuslinje å lese gulvet ut av. Armerer ikke.")
    if abs(float(confirmed) - floor_c) > 0.05:
        raise SystemExit(
            f"Kortet holder gulvet {float(confirmed):.2f} °C, ikke {floor_c:.2f} °C. Armerer ikke.")
    print(f"Kjernegulvet bekreftet på kortet: {float(confirmed):.2f} °C.")

    link.send({"cmd": "mode", "value": "cascade"})
    link.send({"cmd": "setpoint", "value": core_target_c})
    link.send({"cmd": "arm"})

    print(f"Kaskade: kjernemål {core_target_c:.1f} °C, gulv {floor_c:.1f} °C, "
          f"plate {plate_min_c:.1f}–{plate_max_c:.1f} °C, grense {limit:.1f} %. "
          "Ctrl-C stopper og nuller utgangen.")

    end = time.time() + seconds
    last_ping = 0.0
    try:
        while time.time() < end:
            service_reference(link, reference)
            if time.time() - last_ping > 1.0:
                link.send({"cmd": "ping"})
                last_ping = time.time()
            for message in link.poll(until=min(end, time.time() + 0.2)):
                print(describe(message))
                if message.get("type") != "status":
                    continue
                # A cascade run stands on the core measurement. Losing it is not
                # a thing to ride out: the firmware blocks, and so do we.
                if message.get("rectal_valid") is False:
                    print("AVBRYTER: kjernemålingen er ugyldig.")
                    return
                block = message.get("block")
                if block not in (None, "none"):
                    print(f"AVBRYTER: kortet blokkerer ({block}).")
                    return
            time.sleep(0.05)
    finally:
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
    parser.add_argument("--stdin-commands", action="store_true",
                        help="les JSON-kommandoer linje for linje fra stdin, f.eks. fra muse_cal.py")
    parser.add_argument("--watch", type=float, metavar="SEK", help="strøm status i så mange sekunder")
    parser.add_argument("--step", type=float, metavar="PROSENT",
                        help="hold et fast pådrag i manuell modus (karakterisering)")
    parser.add_argument("--seconds", type=float, default=60.0, help="varighet for --step")
    parser.add_argument("--limit", type=float, default=20.0, help="øvre pådrag som settes først")
    parser.add_argument("--hz", type=float, default=5.0, help="statusfrekvens")
    parser.add_argument("--sequence", metavar="P:S,...",
                        help="faser som prosent:sekunder, f.eks. \"0:30,-15:180,0:180\"")
    parser.add_argument("--abort-below", type=float, default=5.0,
                        help="avbryt hvis platen går under denne temperaturen")
    parser.add_argument("--abort-above", type=float, default=40.0,
                        help="avbryt hvis platen går over denne temperaturen")
    parser.add_argument("--ref-port", help="serieport til Fluke 1524, f.eks. COM5")
    parser.add_argument("--ref-baud", type=int, default=fluke1524.BAUD)
    parser.add_argument("--ref-channels", default="1",
                        help="kanaler på 1524, f.eks. \"1\" eller \"1,2\" (termopar kun på 1)")
    parser.add_argument("--cascade", type=float, metavar="KJERNE_C",
                        help="hold denne kjernetemperaturen med kaskaden")
    parser.add_argument("--floor-c", type=float,
                        help="kjernegulv i °C: under dette nektes kjøling. Kreves av --cascade. "
                             "Dyrets absolutte grense er 14 °C; anbefalt gulv er 16")
    parser.add_argument("--plate-min-c", type=float, default=15.0,
                        help="platekonvoluttens gulv under --cascade")
    parser.add_argument("--plate-max-c", type=float, default=40.0,
                        help="platekonvoluttens tak under --cascade")
    parser.add_argument("--outer-kp", type=float, default=2.0,
                        help="ytre sløyfes forsterkning")
    parser.add_argument("--outer-ki", type=float, default=0.006,
                        help="ytre sløyfes integralledd")
    parser.add_argument("--run-id", help="kjøringens navn, f.eks. B3 eller C6")
    parser.add_argument("--flow", help="flow-innstilling, f.eks. lav, midt, hoy eller l/min")
    parser.add_argument("--coolant-c", type=float, help="kjølevannets inntakstemperatur")
    parser.add_argument("--ambient-c", type=float, help="romtemperatur")
    parser.add_argument("--mass-g", type=float, help="fantomets veide masse i gram")
    parser.add_argument("--calibration", help="kalibrerings-ID som verdiene hviler på")
    parser.add_argument("--note", help="fri merknad om oppsettet")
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

    metadata = {key: value for key, value in {
        "run_id": args.run_id,
        "flow": args.flow,
        "coolant_c": args.coolant_c,
        "ambient_c": args.ambient_c,
        "mass_g": args.mass_g,
        "calibration": args.calibration,
        "note": args.note,
        "sequence": args.sequence,
        "limit_pct": args.limit,
        "reference": "fluke1524" if args.ref_port else None,
        "reference_channels": args.ref_channels if args.ref_port else None,
        "port": args.port,
    }.items() if value is not None}

    reference = None
    reference_port = None
    if args.ref_port:
        try:
            channels = [int(part) for part in args.ref_channels.split(",") if part.strip()]
        except ValueError:
            raise SystemExit(f"Ugyldige kanaler: {args.ref_channels!r}. Bruk f.eks. 1 eller 1,2.")
        if not channels:
            raise SystemExit("--ref-channels må nevne minst én kanal.")
        reference_port = fluke1524.open_port(args.ref_port, args.ref_baud)
        reference = fluke1524.Poller(reference_port, channels)
        print(f"Referanse: Fluke 1524 på {args.ref_port}, kanal {channels}.")

    link = Link(args.port, args.baud, log_path, metadata)
    try:
        if args.cmd:
            link.send(json.loads(args.cmd))
            time.sleep(0.4)
            for message in link.poll():
                print(describe(message))
        elif args.stdin_commands:
            # One command per line, each answered before the next is sent, so a
            # calsave is never overtaken by the calget that checks it.
            for raw_line in sys.stdin:
                raw_line = raw_line.strip()
                if not raw_line or raw_line.startswith("#"):
                    continue
                try:
                    payload = json.loads(raw_line)
                except json.JSONDecodeError:
                    print(f"Hopper over ugyldig JSON: {raw_line}", file=sys.stderr)
                    continue
                print(f">> {raw_line}")
                link.send(payload)
                for message in link.poll(until=time.time() + 1.0):
                    print(describe(message))
        elif args.cascade is not None:
            run_cascade(link, args.cascade, args.floor_c, args.seconds, args.limit,
                        args.hz, args.plate_min_c, args.plate_max_c,
                        args.outer_kp, args.outer_ki, reference)
        elif args.sequence:
            run_sequence(link, parse_phases(args.sequence), args.limit, args.hz,
                        args.abort_below, args.abort_above, reference)
        elif args.step is not None:
            step_test(link, args.step, args.seconds, args.limit, args.hz, reference)
        else:
            watch(link, args.watch if args.watch else 15.0, args.hz, reference)
    except KeyboardInterrupt:
        print("\nAvbrutt, stopper utgangen.")
    finally:
        link.close()
        if reference_port is not None:
            reference_port.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
