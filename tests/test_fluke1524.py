"""Reference-thermometer client: parsing, channel rotation, and no blocking.

Run: python3 tests/test_fluke1524.py
"""

from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import fluke1524  # noqa: E402


class StubPort:
    """A port that answers only what the test queues for it."""

    def __init__(self, answers=None):
        self.written = []
        self.answers = list(answers or [])
        self.outbox = bytearray()

    def write(self, data):
        self.written.append(data.decode("ascii"))
        if self.answers:
            self.outbox.extend(self.answers.pop(0))

    def read(self, size):
        chunk = bytes(self.outbox[:size])
        del self.outbox[:size]
        return chunk


def check(failures, condition, message):
    if not condition:
        print(f"FAIL {message}")
        failures.append(message)


def main() -> int:
    failures = []

    # Parsing, including the forms the manual shows and the fault words.
    cases = [
        ("23.456 C", True, 23.456, "C"),
        ("23.456,C", True, 23.456, "C"),
        ("-1.5E1 C", True, -15.0, "C"),
        ("0.000", True, 0.0, None),
    ]
    for text, valid, value, unit in cases:
        got = fluke1524.parse_reading(text)
        check(failures, got is not None and got["valid"] is valid,
              f"{text!r} should parse as valid={valid}")
        if got and got.get("valid"):
            check(failures, abs(got["value"] - value) < 1e-9,
                  f"{text!r} should give {value}, got {got['value']}")
            check(failures, got["unit"] == unit, f"{text!r} unit should be {unit}")

    # The real instrument answers a bare number: `20.955\r`, no unit.
    bare = fluke1524.parse_reading("20.955")
    check(failures, bare is not None and bare["valid"] and bare["unit"] is None
          and abs(bare["value"] - 20.955) < 1e-9,
          f"a bare number is a reading with no unit, got {bare}")

    # 0.000 is a perfectly real temperature: an ice bath reads exactly this,
    # and it is the low point of the whole calibration. It must stay valid.
    ice = fluke1524.parse_reading("0.000")
    check(failures, ice is not None and ice["valid"] and ice["value"] == 0.0,
          f"0.000 must stay a valid reading, got {ice}")

    # An empty channel answers `0.0,OL`: a placeholder number plus a flag.
    # Taking the number would log zero degrees for a probe that is not there.
    for text in ("0.0,OL", "0.0 OL", "20.9,OL", "0.0,---"):
        got = fluke1524.parse_reading(text)
        check(failures, got is not None and got["valid"] is False,
              f"{text!r} must be reported invalid")
        check(failures, got is not None and "value" not in got,
              f"{text!r} must not produce a value")

    # An over-range or open channel carries no number: a fault, never a zero.
    for text in ("OL", "-----", "no probe"):
        got = fluke1524.parse_reading(text)
        check(failures, got is not None and got["valid"] is False,
              f"{text!r} should be reported invalid")
        check(failures, got is not None and "value" not in got,
              f"{text!r} must not produce a value")
    check(failures, fluke1524.parse_reading("   ") is None, "blank line is not a reading")

    # One request per idle tick, answered, then the next channel.
    port = StubPort([b"20.100 C\r\n", b"21.200 C\r\n", b"22.300 C\r\n"])
    poller = fluke1524.Poller(port, [1, 2])

    first = poller.tick(now=100.0)
    check(failures, first == [], "the first tick only sends, it cannot have an answer yet")
    check(failures, port.written == ["READ? 1\r\n"], f"expected READ? 1, got {port.written}")

    second = poller.tick(now=100.5)
    check(failures, len(second) == 1 and second[0]["channel"] == 1,
          f"the answer belongs to channel 1, got {second}")
    check(failures, second and abs(second[0]["value"] - 20.1) < 1e-9, "value 20.1 expected")

    # The gap after an answer keeps it from asking again in the same instant.
    check(failures, poller.tick(now=100.5) == [] and len(port.written) == 1,
          "a second tick in the same instant must not send another request")

    third = poller.tick(now=101.0)
    check(failures, port.written[-1] == "READ? 2\r\n",
          f"the next request goes to channel 2, got {port.written}")
    check(failures, third == [], "that tick only sends")
    fourth = poller.tick(now=101.5)
    check(failures, len(fourth) == 1 and fourth[0]["channel"] == 2,
          f"the answer belongs to channel 2, got {fourth}")

    # A single channel repeats rather than rotating.
    solo = fluke1524.Poller(StubPort([b"5.0 C\r\n"] * 3), [1])
    solo.tick(now=0.0)
    solo.tick(now=0.5)
    solo.tick(now=1.0)
    check(failures, solo.port.written == ["READ? 1\r\n", "READ? 1\r\n"],
          f"one channel keeps being asked, got {solo.port.written}")

    # Silence must surface as a fault, not as a missing sample.
    quiet = fluke1524.Poller(StubPort(), [1])
    quiet.tick(now=0.0)
    check(failures, quiet.tick(now=2.0) == [], "within the timeout it waits quietly")
    late = quiet.tick(now=10.0)
    check(failures, len(late) == 1 and late[0].get("error") == "timeout",
          f"a silent channel must report a timeout, got {late}")
    check(failures, quiet.timeouts == 1, "the timeout is counted")
    check(failures, late and late[0]["valid"] is False, "a timeout is not a valid reading")

    # A reply split across two reads is still one reading.
    class SplitPort(StubPort):
        def write(self, data):
            self.written.append(data.decode("ascii"))

    split = SplitPort()
    poller = fluke1524.Poller(split, [1])
    poller.tick(now=0.0)
    split.outbox.extend(b"19.9")
    check(failures, poller.tick(now=0.2) == [], "half a line is not a reading yet")
    split.outbox.extend(b"99 C\r\n")
    joined = poller.tick(now=0.4)
    check(failures, len(joined) == 1 and abs(joined[0]["value"] - 19.999) < 1e-9,
          f"the two halves make one reading, got {joined}")

    # Readings from the first seconds are marked, not dropped: a 1524 that has
    # just powered up answers 0.000 a few times, and those must stay out of a
    # calibration curve even though 0.000 can be a real value later.
    warm = fluke1524.Poller(StubPort([b"0.000\r"] * 4), [1], warmup_s=10.0)
    warm.tick(now=1000.0)
    early = warm.tick(now=1000.4)
    check(failures, len(early) == 1 and early[0].get("warmup") is True,
          f"a reading inside the warm-up window is marked, got {early}")
    warm.tick(now=1001.0)
    still_early = warm.tick(now=1001.4)
    check(failures, still_early and still_early[0].get("warmup") is True,
          "the window has not passed yet")
    warm.tick(now=1012.0)
    late_reading = warm.tick(now=1012.4)
    check(failures, len(late_reading) == 1 and "warmup" not in late_reading[0],
          f"past the window a reading carries no mark, got {late_reading}")
    check(failures, late_reading and late_reading[0]["valid"] is True,
          "0.000 past the window is a normal reading")

    # Silence during warm-up is normal and must be marked as such.
    quiet_start = fluke1524.Poller(StubPort(), [1], warmup_s=20.0)
    quiet_start.tick(now=0.0)
    first_timeout = quiet_start.tick(now=5.0)
    check(failures, len(first_timeout) == 1 and first_timeout[0].get("warmup") is True,
          f"a timeout during warm-up is marked, got {first_timeout}")

    print(f"{'FAILED' if failures else 'OK'}: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
