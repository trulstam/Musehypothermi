"""Phase timing in tools/muse_monitor.py.

Regression, 17 December 2026: the flow series asked for 120 s and 180 s phases
and got 162 to 283 s. A steady status stream kept readline() returning just
before its timeout, so the read loop never handed control back and the phase
deadline was only checked between reads.

Run: python3 tests/test_monitor_timing.py
"""

from __future__ import annotations

import pathlib
import sys
import time
import types

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

# pyserial is not needed for this test: the module only uses it inside Link,
# and the test supplies its own port object.
sys.modules.setdefault("serial", types.SimpleNamespace(Serial=object))
sys.modules.setdefault(
    "serial.tools", types.SimpleNamespace(list_ports=types.SimpleNamespace(comports=list))
)
sys.modules.setdefault("serial.tools.list_ports", types.SimpleNamespace(comports=list))

import tools.muse_monitor as monitor  # noqa: E402


class EndlessPort:
    """A port that always has another status line ready, like a live stream."""

    def __init__(self):
        self.written = []

    def readline(self):
        time.sleep(0.01)  # a line arrives well before any timeout
        return b'{"type":"status","plate_c":20.0,"plate_valid":true,"output_pct":0.0}\n'

    def write(self, data):
        self.written.append(data)

    def flush(self):
        pass


def make_link(port):
    link = monitor.Link.__new__(monitor.Link)
    link.ser = port
    link.log = None
    return link


def main() -> int:
    failures = 0

    port = EndlessPort()
    link = make_link(port)
    started = time.time()
    monitor.run_sequence(link, [(0.0, 1.0), (-5.0, 1.0)], limit=5.0, hz=5.0,
                        abort_below_c=0.0, abort_above_c=35.0)
    elapsed = time.time() - started

    # Two one-second phases plus the half second the stop takes.
    if not 2.0 <= elapsed <= 3.5:
        print(f"FAIL phases took {elapsed:.2f} s, expected about 2.5 s")
        failures += 1

    # The sequence must never ask for more than the limit allows.
    try:
        monitor.run_sequence(make_link(EndlessPort()), [(-20.0, 1.0)], limit=5.0, hz=5.0,
                            abort_below_c=0.0, abort_above_c=35.0)
        print("FAIL a phase beyond the limit was accepted")
        failures += 1
    except SystemExit:
        pass

    # An abort threshold must end the run rather than wait out the phase.
    class ColdPort(EndlessPort):
        def readline(self):
            time.sleep(0.01)
            return b'{"type":"status","plate_c":-2.0,"plate_valid":true,"output_pct":-5.0}\n'

    started = time.time()
    monitor.run_sequence(make_link(ColdPort()), [(-5.0, 10.0)], limit=5.0, hz=5.0,
                        abort_below_c=0.0, abort_above_c=35.0)
    elapsed = time.time() - started
    if elapsed > 3.0:
        print(f"FAIL abort took {elapsed:.2f} s, expected to stop at once")
        failures += 1

    # --- The cascade run mode. ---------------------------------------------
    # The firmware refuses to arm cascade without a core floor, so the host must
    # not get as far as arming without one either.
    try:
        monitor.run_cascade(make_link(EndlessPort()), 33.0, None, 1.0, 20.0, 5.0,
                            15.0, 40.0, 2.0, 0.006)
        print("FAIL cascade started without a core floor")
        failures += 1
    except SystemExit:
        pass

    # A floor below the animal's absolute limit never reaches the board.
    try:
        monitor.run_cascade(make_link(EndlessPort()), 20.0, 10.0, 1.0, 20.0, 5.0,
                            15.0, 40.0, 2.0, 0.006)
        print("FAIL cascade accepted a floor below the animal limit")
        failures += 1
    except SystemExit:
        pass

    # The floor is read back off a status line before arming. A board reporting
    # a different floor must stop the run, not be trusted because it acked.
    class WrongFloorPort(EndlessPort):
        def readline(self):
            time.sleep(0.01)
            return (b'{"type":"status","plate_c":25.0,"plate_valid":true,'
                    b'"rectal_floor_c":12.0,"block":"none"}\n')

    try:
        monitor.run_cascade(make_link(WrongFloorPort()), 33.0, 30.0, 1.0, 20.0, 5.0,
                            15.0, 40.0, 2.0, 0.006)
        print("FAIL cascade armed against a board holding the wrong floor")
        failures += 1
    except SystemExit:
        pass

    # With the right floor it runs, and arms only after the read-back.
    class GoodFloorPort(EndlessPort):
        def readline(self):
            time.sleep(0.01)
            return (b'{"type":"status","plate_c":25.0,"plate_valid":true,'
                    b'"rectal_valid":true,"rectal_floor_c":30.0,"block":"none"}\n')

    port = GoodFloorPort()
    monitor.run_cascade(make_link(port), 33.0, 30.0, 1.0, 20.0, 5.0,
                        15.0, 40.0, 2.0, 0.006)
    sent = b"".join(port.written)
    if b'"rectalfloor"' not in sent or b'"arm"' not in sent:
        print("FAIL cascade did not set the floor and arm")
        failures += 1
    elif sent.index(b'"rectalfloor"') > sent.index(b'"arm"'):
        print("FAIL cascade armed before setting the floor")
        failures += 1

    # A lost core measurement ends the run rather than riding it out.
    class NoCorePort(EndlessPort):
        def readline(self):
            time.sleep(0.01)
            return (b'{"type":"status","plate_c":25.0,"plate_valid":true,'
                    b'"rectal_valid":false,"rectal_floor_c":30.0,"block":"none"}\n')

    started = time.time()
    monitor.run_cascade(make_link(NoCorePort()), 33.0, 30.0, 10.0, 20.0, 5.0,
                        15.0, 40.0, 2.0, 0.006)
    if time.time() - started > 3.0:
        print("FAIL a lost core measurement did not stop the cascade run")
        failures += 1

    print(f"{9 - failures} of 9 checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
