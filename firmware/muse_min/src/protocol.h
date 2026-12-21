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

#include "calibration.h"
#include "control.h"
#include "reference.h"

namespace muse {

constexpr const char *kFirmwareVersion = "muse-min 0.5.0";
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
    RectalFloor,  // core-temperature floor below which cooling is refused
    OuterGains,   // gains of the cascade's outer loop
    Cal,        // set one channel's coefficients in RAM
    CalSave,    // write the set to storage, then read it back and compare
    CalLoad,    // replace the RAM set with what storage holds
    CalGet,     // report what is in RAM, channel by channel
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

    // Calibration payload. The coefficients are Steinhart-Hart; min and max
    // above carry the calibrated span, so they are not repeated here.
    char channel[16] = {0};
    float a = 0.0f, b = 0.0f, c = 0.0f;
    bool has_a = false, has_b = false, has_c = false;
    bool enabled = false, has_enabled = false;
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

    // Which readings rest on a fitted curve and which on the physical beta
    // model. Every logged status line then says for itself whether its
    // temperatures are calibrated, instead of relying on a label typed by hand.
    const char *calibration_label = "none";
    bool plate_calibrated = false;
    bool rectal_calibrated = false;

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

// One line per channel, so a log records which coefficients a run rested on.
// `stored` says whether the same values are also in the board's storage; RAM
// and storage differing is a normal state right up until a save succeeds.
size_t formatCalibration(char *buf, size_t size, Channel channel,
                         const ChannelCal &cal, const char *label, bool stored);

}  // namespace muse
