// Raw ADC code to temperature, with validity kept as its own field.
//
// The old firmware returned -273.15 as an error marker and let that number
// travel onward as if it were a temperature. Here a fault is a flag, never a
// value.

#pragma once

#include <stdint.h>

#include "calibration.h"
#include "control.h"

namespace muse {

struct ThermistorConfig {
    float reference_v = 4.096f;   // external AREF; set to 5.0 if AR_DEFAULT
    uint16_t adc_full_scale = 16383;  // 14-bit
    float series_ohm = 10000.0f;      // pull-up to the reference
    float nominal_ohm = 10000.0f;     // thermistor at nominal_temp_c
    float nominal_temp_c = 25.0f;
    float beta = 3988.0f;
    uint16_t raw_min = 50;            // below this the divider reads a short
    uint16_t raw_max = 16330;         // above this it reads an open circuit
};

// Raw code to resistance. Returns a negative value when the code is outside
// the trustworthy window, so the caller cannot mistake a fault for an ohm.
float rawToResistance(const ThermistorConfig &config, int raw);

// Returns a Measurement with valid=false when the raw code is outside the
// trustworthy window. value_c is then left at 0 and must not be used.
Measurement readThermistor(const ThermistorConfig &config, int raw, uint32_t now_ms);

// With a calibration enabled the fitted curve replaces the beta model, and a
// result outside the calibrated span is reported invalid rather than
// extrapolated. A disabled or unsound calibration falls back to the beta model,
// so a board that has never been calibrated still reads temperatures.
Measurement readThermistor(const ThermistorConfig &config, const ChannelCal &cal,
                           int raw, uint32_t now_ms);

}  // namespace muse
