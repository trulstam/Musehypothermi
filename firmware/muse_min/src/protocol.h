// Line protocol between the PC and the controller.
//
// One JSON object per line in both directions, so the same bytes can be read
// by the GUI, a test script or a person watching a serial monitor. No other
// text is ever written to the port: diagnostics are JSON too.
//
// The parser handles flat objects with string or number values only, which is
// all the protocol uses. That removes ArduinoJson from the dependency set and
// lets the same code run in host tests.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "control.h"
#include "reference.h"

namespace muse {

constexpr const char *kFirmwareVersion = "muse-min 0.3.0";
constexpr int kProtocolVersion = 1;

enum class CommandKind : uint8_t {
    Unknown = 0,
    Status,
    Arm,
    Stop,
    Mode,
    Setpoint,
    Manual,
    Limit,
    Gains,
    Stream,
    Ping,
    Hello,
    RefMon,
    Envelope,
};

struct Command {
    CommandKind kind = CommandKind::Unknown;
    float value = 0.0f;
    bool has_value = false;
    char text[16] = {0};     // string payload, e.g. the mode name
    float kp = 0.0f, ki = 0.0f, kd = 0.0f;
    bool has_kp = false, has_ki = false, has_kd = false;
    float min_c = 0.0f, max_c = 0.0f;
    bool has_min = false, has_max = false;
};

// False when the line is not a JSON object or carries no known "cmd".
bool parseCommand(const char *line, Command &out);

struct Snapshot {
    uint32_t uptime_ms = 0;
    Measurement plate;
    Measurement rectal;
    int plate_raw = -1;
    int rectal_raw = -1;
    uint32_t plate_age_ms = 0;
    uint32_t rectal_age_ms = 0;

    // Coolant circuit: measured and reported, never part of the control loop.
    // The parameter b in the thermal model depends on these two.
    Measurement coolant_in;
    Measurement coolant_out;
    int coolant_in_raw = -1;
    int coolant_out_raw = -1;

    ReferenceState reference = ReferenceState::Unknown;
    int reference_raw = -1;
    uint16_t reference_expected_raw = 0;

    bool simulated = false;
};

// Writes one JSON line (without the newline) into buf. Returns the number of
// characters written, excluding the terminator.
size_t formatStatus(char *buf, size_t size, const Controller &controller,
                    const Snapshot &snapshot);

size_t formatEvent(char *buf, size_t size, const char *event, const char *detail);

size_t formatAck(char *buf, size_t size, const char *command, bool accepted,
                 const char *reason);

}  // namespace muse
