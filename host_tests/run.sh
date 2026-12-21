#!/usr/bin/env bash
# Builds and runs the host tests for the control core. No Arduino toolchain needed.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
g++ -std=c++17 -Wall -Wextra -O1 \
  "$here/test_control.cpp" \
  "$here/../firmware/muse_min/src/calibration.cpp" \
  "$here/../firmware/muse_min/src/control.cpp" \
  "$here/../firmware/muse_min/src/protocol.cpp" \
  "$here/../firmware/muse_min/src/reference.cpp" \
  "$here/../firmware/muse_min/src/thermistor.cpp" \
  -o "$out/test_control"
"$out/test_control"

g++ -std=c++17 -Wall -Wextra -O1 \
  "$here/test_cascade_sim.cpp" \
  "$here/../firmware/muse_min/src/control.cpp" \
  -o "$out/test_cascade_sim"
"$out/test_cascade_sim"
