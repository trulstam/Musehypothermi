#pragma once
#include <stdint.h>
class PwmOut {
 public:
    explicit PwmOut(uint8_t) {}
    bool begin(float, float) { return true; }
    bool pulse_perc(float) { return true; }
    bool period_raw(uint32_t) { return true; }
};
