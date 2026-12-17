#include "reference.h"

namespace muse {

ReferenceState checkReference(const ReferenceConfig &config, int raw) {
    if (!config.enabled) return ReferenceState::Unknown;
    if (raw < 0) return ReferenceState::OutOfWindow;

    const int expected = static_cast<int>(config.expected_raw);
    const int tolerance = static_cast<int>(config.tolerance_raw);
    const int deviation = raw > expected ? raw - expected : expected - raw;
    return deviation <= tolerance ? ReferenceState::Ok : ReferenceState::OutOfWindow;
}

const char *referenceStateName(ReferenceState state) {
    switch (state) {
        case ReferenceState::Unknown: return "unknown";
        case ReferenceState::Ok: return "ok";
        case ReferenceState::OutOfWindow: return "out_of_window";
    }
    return "unknown";
}

}  // namespace muse
