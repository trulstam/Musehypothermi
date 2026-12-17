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

    print(f"{'FAILED' if failures else 'OK'}: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
