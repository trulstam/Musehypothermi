#include "thermistor.h"

#include <math.h>

namespace muse {

Measurement readThermistor(const ThermistorConfig &config, int raw, uint32_t now_ms) {
    Measurement result;
    result.stamp_ms = now_ms;

    if (raw < static_cast<int>(config.raw_min) || raw > static_cast<int>(config.raw_max)) {
        result.valid = false;
        return result;
    }

    const float fraction = static_cast<float>(raw) / static_cast<float>(config.adc_full_scale);
    if (fraction <= 0.0f || fraction >= 1.0f) {
        result.valid = false;
        return result;
    }

    // Divider: reference -- series_ohm -- node -- thermistor -- ground.
    const float resistance = config.series_ohm * (fraction / (1.0f - fraction));
    if (!(resistance > 0.0f)) {
        result.valid = false;
        return result;
    }

    const float nominal_k = config.nominal_temp_c + 273.15f;
    const float inv_t = 1.0f / nominal_k +
                        (1.0f / config.beta) * logf(resistance / config.nominal_ohm);
    if (!(inv_t > 0.0f)) {
        result.valid = false;
        return result;
    }

    const float celsius = 1.0f / inv_t - 273.15f;
    if (!isfinite(celsius)) {
        result.valid = false;
        return result;
    }

    result.value_c = celsius;
    result.valid = true;
    return result;
}

}  // namespace muse
