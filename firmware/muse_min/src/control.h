// Musehypothermi – minimal control core.
//
// Plain C++17, no Arduino dependencies, so the same code runs in host tests.
// One rule governs this file: exactly one place decides whether the actuator
// may be driven, in which direction, and how hard. Everything else only reads.

#pragma once

#include <stdint.h>

namespace muse {

// A single temperature channel as the control core sees it.
struct Measurement {
    float value_c = 0.0f;
    bool valid = false;        // false = sensor fault, not "no reading yet"
    uint32_t stamp_ms = 0;     // when this value was produced
};

enum class Mode : uint8_t {
    Off = 0,    // no regulation, output zero
    Pid,        // regulate plate temperature toward the setpoint
    Manual,     // hold a fixed commanded percent, for characterisation
};

// Why the output is not being driven. Exactly one reason is reported at a
// time, in the order evaluated, but every active reason is also exposed via
// blockMask() so one acknowledgement cannot hide another.
enum class Block : uint8_t {
    None = 0,
    Stopped,          // explicit stop, needs arm() to clear
    NotArmed,         // never armed since boot or since a stop
    PlateInvalid,     // plate sensor reports a fault
    PlateStale,       // no fresh plate reading
    PlateOutOfRange,  // plate outside the hard envelope
    ReferenceLost,    // ADC reference check failed: every reading is suspect
    HeartbeatLost,    // supervising PC went quiet
    ModeOff,          // operator selected Off
};

// Absolute envelope, not settable from the protocol: below freezing the plate
// ices up, and the hardware has no business above this ceiling.
constexpr float kAbsolutePlateMinC = -10.0f;
constexpr float kAbsolutePlateMaxC = 50.0f;

struct Limits {
    float max_percent = 20.0f;     // authority in both directions
    // Operating envelope on the plate measurement. The default floor protects
    // an animal on the plate; bench runs without one may lower it, down to the
    // absolute limits above.
    float plate_min_c = 5.0f;
    float plate_max_c = 45.0f;
    uint32_t max_age_ms = 1000;    // older than this counts as stale
    uint32_t heartbeat_ms = 0;     // 0 = no heartbeat required
};

struct PidGains {
    float kp = 2.0f;
    float ki = 0.1f;
    float kd = 0.0f;
};

// Positive output percent heats the plate, negative cools it.
class Controller {
public:
    void reset(uint32_t now_ms);

    // Operator intent -----------------------------------------------------
    bool arm(const Measurement &plate, uint32_t now_ms);  // false if refused
    void stop();                                          // always succeeds
    void setMode(Mode mode);
    void setSetpoint(float celsius);
    void setManualPercent(float percent);
    void setGains(const PidGains &gains);
    void setLimits(const Limits &limits);
    void heartbeat(uint32_t now_ms);

    // The ADC reference monitor. false blocks the output, because a moved
    // reference makes every temperature wrong without looking wrong.
    void setReferenceOk(bool ok) { reference_ok_ = ok; }
    bool referenceOk() const { return reference_ok_; }

    // Control step. Returns the percent that must be applied to the hardware;
    // the caller applies it verbatim and never scales or filters it further.
    float update(uint32_t now_ms, const Measurement &plate);

    // Reporting -----------------------------------------------------------
    float output() const { return output_; }
    float requested() const { return requested_; }  // before limiting
    Block block() const { return block_; }
    uint16_t blockMask() const { return block_mask_; }
    bool armed() const { return armed_; }
    Mode mode() const { return mode_; }
    float setpoint() const { return setpoint_; }
    float manualPercent() const { return manual_percent_; }
    const Limits &limits() const { return limits_; }
    const PidGains &gains() const { return gains_; }
    float integral() const { return integral_; }

    static const char *blockName(Block block);
    static const char *modeName(Mode mode);

private:
    Block evaluate(uint32_t now_ms, const Measurement &plate);
    void zeroOutput();

    Limits limits_{};
    PidGains gains_{};
    Mode mode_ = Mode::Off;

    bool armed_ = false;
    bool stopped_ = true;       // a fresh boot is a stopped system
    float setpoint_ = 25.0f;
    float manual_percent_ = 0.0f;

    float output_ = 0.0f;
    float requested_ = 0.0f;
    Block block_ = Block::Stopped;
    uint16_t block_mask_ = 0;

    float integral_ = 0.0f;
    float last_error_ = 0.0f;
    bool have_last_error_ = false;
    uint32_t last_update_ms_ = 0;
    uint32_t last_heartbeat_ms_ = 0;
    bool reference_ok_ = true;  // unknown counts as usable; see reference.h
};

}  // namespace muse
