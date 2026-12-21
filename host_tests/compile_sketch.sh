#!/usr/bin/env bash
# Compiles muse_min.ino against the stubs in arduino_stub/, to catch
# sketch-level errors without the Arduino toolchain. Checks that it builds, not
# that it works: the behaviour is tested in test_control.sh.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

# g++ needs the .ino as a .cpp. The Arduino IDE prepends function prototypes;
# this sketch defines everything before use, so a plain copy compiles.
cp "$here/../firmware/muse_min/muse_min.ino" "$out/sketch.cpp"

for simulate in 0 1; do
  g++ -std=c++17 -Wall -Wextra -Werror -DMUSE_SIMULATE=$simulate \
    -I"$here/arduino_stub" -I"$here/../firmware/muse_min" \
    "$out/sketch.cpp" "$here/arduino_stub/main.cpp" \
    "$here"/../firmware/muse_min/src/*.cpp \
    -o "$out/sketch_$simulate"
  echo "muse_min.ino compiles with MUSE_SIMULATE=$simulate"
done
