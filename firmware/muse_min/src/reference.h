// Reference monitor.
//
// Every temperature here is measured against the ADC reference. If AREF is
// left unconnected while the code asks for an external reference, the readings
// stay inside their plausible window and look perfectly valid: on 17 December
// 2026 the plate read 2.38 C that way, with valid=true, while the real
// temperature was 21.7 C. Nothing in the measurement itself reveals that.
//
// The check needs one resistor divider from a board rail into a spare analog
// pin. With a correct reference the divider always lands on the same raw code,
// so a reading outside a narrow window means the reference moved. Until the
// divider is wired the monitor stays disabled and reports unknown.

#pragma once

#include <stdint.h>

namespace muse {

struct ReferenceConfig {
    bool enabled = false;        // true once the divider is wired
    uint16_t expected_raw = 0;   // the code the divider gives with a good reference
    uint16_t tolerance_raw = 200;  // accepted deviation, about 1.2 % of full scale
};

enum class ReferenceState : uint8_t {
    Unknown = 0,  // monitor disabled: we cannot tell
    Ok,
    OutOfWindow,
};

ReferenceState checkReference(const ReferenceConfig &config, int raw);

const char *referenceStateName(ReferenceState state);

}  // namespace muse
