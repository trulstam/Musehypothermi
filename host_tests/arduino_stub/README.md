# Arduino stubs

Just enough of `Arduino.h`, `pwm.h` and `EEPROM.h` to compile `muse_min.ino` with
g++ on a PC. They implement nothing: `analogRead` returns half scale, the EEPROM
returns zeroes, the serial port swallows everything.

The point is to catch sketch-level mistakes — a wrong type, a missing field, a
name that does not exist — without the Arduino toolchain. The firmware at
`16d998dc` had no build or test setup at all, so nothing noticed this class of
error until someone flashed a board.

Behaviour is still only tested through `src/`, which is plain C++ and has real
tests in `test_control.cpp`. Never add logic here to make a test pass.
