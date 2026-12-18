#!/usr/bin/env python3
"""Reference-thermometer client for the Fluke 1524.

The 1524 speaks a SCPI-like language over RS-232 on its 1/8" mini-jack:
9600 baud, 8 data bits, no parity, one stop bit. It has no streaming mode, so
readings are polled, and a reading takes about a second per channel.

That second is the reason this module is a state machine rather than a
blocking read. The plate loop logs at 5 to 10 Hz, and a blocking `READ?` would
stall it for a whole second at a time. `Poller.tick()` sends one request when
the line is idle, drains whatever bytes have arrived, and returns a reading
only once a full line is in. It never waits.

Channel notes for this instrument: channel 1 takes a PRT, a thermistor or a
thermocouple, channel 2 takes a PRT or a thermistor but no thermocouple. So the
calibrated probe and a thermocouple cannot be read at the same time.
"""

from __future__ import annotations

import re
import time
from typing import Any, Dict, List, Optional

BAUD = 9600
#: A reading takes about a second. Give it three before calling the line dead.
RESPONSE_TIMEOUT_S = 3.0
#: Leave the instrument a moment between requests rather than asking flat out.
REQUEST_GAP_S = 0.1
#: The instrument measures about once a second; the serial port hands back the
#: latest measurement in 0.1 to 0.4 s, so polling faster only repeats a value.
UPDATE_PERIOD_S = 1.0
#: Readings this soon after the poller starts are marked `warmup`. A 1524 that
#: has just powered up stays silent a while and then answers `0.000` a few
#: times before real values arrive. Those must not enter a calibration curve —
#: and they cannot simply be dropped as zeros, because 0.000 is exactly what an
#: ice bath reads.
WARMUP_S = 15.0

_NUMBER = re.compile(r"[-+]?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?")


def parse_reading(text: str) -> Optional[Dict[str, Any]]:
    """Pull value and unit out of a `READ?` response.

    The instrument answers with the value and, depending on its settings, a
    unit: `23.456 C`, `23.456,C`, or the bare number. An over- or under-range
    channel answers with a non-numeric word such as `OL`, and an open
    thermocouple does the same, so a response without a number is a fault, not
    a zero.
    """
    text = text.strip()
    if not text:
        return None
    match = _NUMBER.search(text)
    if not match:
        return {"valid": False, "raw": text}
    tail = text[match.end():].strip(" ,\t")
    unit = None
    if tail:
        head, rest = tail[0].upper(), tail[1:].strip(" ,\t")
        if head in ("C", "F", "K") and not rest:
            unit = head
        else:
            # A word after the number is a fault flag, not a unit. An empty
            # channel answers `0.0,OL`: the number is a placeholder, so taking
            # it would log zero degrees for a probe that is not there.
            return {"valid": False, "raw": text}
    return {"valid": True, "value": float(match.group()), "unit": unit, "raw": text}


class Poller:
    """Polls the channels in turn without ever blocking the caller.

    `port` must be opened non-blocking (pyserial `timeout=0`); the poller only
    ever calls `write` and `read`.
    """

    def __init__(self, port: Any, channels: Optional[List[int]] = None,
                 terminator: bytes = b"\r\n", warmup_s: float = WARMUP_S):
        self.port = port
        self.channels = list(channels) if channels else [1]
        self.terminator = terminator
        self._buffer = bytearray()
        self._next = 0          # index into self.channels
        self._pending: Optional[int] = None
        self._sent_at = 0.0
        self._idle_until = 0.0
        self.warmup_s = warmup_s
        self._started: Optional[float] = None
        self.timeouts = 0

    def command(self, text: str) -> None:
        self.port.write(text.encode("ascii") + self.terminator)

    def _lines(self) -> List[str]:
        chunk = self.port.read(256)
        if chunk:
            self._buffer.extend(chunk)
        out = []
        while True:
            cut = min((i for i in (self._buffer.find(b"\r"), self._buffer.find(b"\n"))
                       if i >= 0), default=-1)
            if cut < 0:
                return out
            line = bytes(self._buffer[:cut]).decode("ascii", errors="replace").strip()
            del self._buffer[:cut + 1]
            if line:
                out.append(line)

    def tick(self, now: Optional[float] = None) -> List[Dict[str, Any]]:
        """Advance the exchange. Returns the readings that completed just now."""
        now = time.time() if now is None else now
        if self._started is None:
            self._started = now
        warming = now - self._started < self.warmup_s
        readings = []

        for line in self._lines():
            reading = parse_reading(line)
            if reading is None:
                continue
            reading["channel"] = self._pending
            reading["host_time"] = now
            if warming:
                reading["warmup"] = True
            readings.append(reading)
            self._pending = None
            self._idle_until = now + REQUEST_GAP_S

        if self._pending is not None and now - self._sent_at > RESPONSE_TIMEOUT_S:
            # No answer. Report it rather than hang: a silent reference channel
            # must not look like a missing sample in the log.
            self.timeouts += 1
            timeout_reading = {"channel": self._pending, "valid": False,
                               "raw": "", "error": "timeout", "host_time": now}
            if warming:
                # Silence right after power-up is normal, not a dead line.
                timeout_reading["warmup"] = True
            readings.append(timeout_reading)
            self._pending = None
            self._idle_until = now + REQUEST_GAP_S

        if self._pending is None and now >= self._idle_until and self.channels:
            channel = self.channels[self._next % len(self.channels)]
            self._next += 1
            self._pending = channel
            self._sent_at = now
            self.command(f"READ? {channel}")

        return readings


def describe(reading: Dict[str, Any]) -> str:
    channel = reading.get("channel")
    mark = " (oppvarming)" if reading.get("warmup") else ""
    if not reading.get("valid"):
        why = reading.get("error") or reading.get("raw") or "ingen verdi"
        return f"ref{channel}: FEIL ({why}){mark}"
    unit = reading.get("unit") or "C"
    return f"ref{channel}: {reading['value']:8.3f} °{unit}{mark}"


def open_port(device: str, baud: int = BAUD, control_lines: bool = False):
    """Open the port with DTR and RTS held low unless asked otherwise.

    The link is three-wire, so the control lines carry nothing; some
    instruments reset when they are asserted. pyserial raises them on open, so
    they are cleared before the port is opened, not after.
    """
    import serial  # imported here so the module stays testable without pyserial

    port = serial.Serial()
    port.port = device
    port.baudrate = baud
    port.bytesize = 8
    port.parity = "N"
    port.stopbits = 1
    port.timeout = 0
    if not control_lines:
        port.dtr = False
        port.rts = False
    port.open()
    return port
