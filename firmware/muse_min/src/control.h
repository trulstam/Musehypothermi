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
    Cascade,    // regulate core temperature; the plate is the inner loop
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
    RectalInvalid,    // cascade mode only: no usable core measurement
    RectalStale,      // cascade mode only: core measurement too old
};

// Absolute envelope, not settable from the protocol: below freezing the plate
// ices up, and the hardware has no business above this ceiling.
constexpr float kAbsolutePlateMinC = -10.0f;
constexpr float kAbsolutePlateMaxC = 50.0f;

// Sentinel for "no core-temperature floor set". A floor is not a number anyone
// should inherit from a default, so it starts off and cascade mode refuses to
// arm without one.
constexpr float kRectalFloorOff = -100.0f;

// The animal's absolute core limit, 14 C, given by Truls on 21 December 2026.
// A floor below this is not a protection anyone would want, so the firmware
// refuses to store one: the floor may be off, or it may be at or above 14.
// Bench work is unaffected, since a run without an animal sets no floor at all.
constexpr float kRectalFloorMinC = 14.0f;
constexpr float kRectalFloorMaxC = 45.0f;

// Whether a floor may be stored at all. Lives here rather than in the sketch so
// it can be tested: the sketch is glue, and a rule that decides whether an
// animal is protected does not belong in glue.
constexpr bool rectalFloorAcceptable(float celsius) {
    return celsius <= kRectalFloorOff ||
           (celsius >= kRectalFloorMinC && celsius <= kRectalFloorMaxC);
}

struct Limits {
    float max_percent = 20.0f;     // authority in both directions
    // Operating envelope on the plate measurement. The default floor protects
    // an animal on the plate; bench runs without one may lower it, down to the
    // absolute limits above.
    float plate_min_c = 5.0f;
    float plate_max_c = 45.0f;
    uint32_t max_age_ms = 1000;    // older than this counts as stale
    uint32_t heartbeat_ms = 0;     // 0 = no heartbeat required

    // Core-temperature floor. Below it the output may warm but never cool, in
    // every mode, whenever the core measurement is usable. Warming rather than
    // stopping: a stop leaves an animal cold with nothing bringing it back.
    //
    // This is the rule the old firmware lost. The profile carried a
    // rectal_override_target that never reached the board, so the limit existed
    // only in the GUI's idea of what the board was doing.
    float rectal_min_c = kRectalFloorOff;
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
    // Outer loop, core temperature to plate setpoint. Separate gains, because
    // the core is a slower plant than the plate behind a measured 158 s.
    void setOuterGains(const PidGains &gains);
    void setLimits(const Limits &limits);
    void heartbeat(uint32_t now_ms);

    // The ADC reference monitor. false blocks the output, because a moved
    // reference makes every temperature wrong without looking wrong.
    void setReferenceOk(bool ok) { reference_ok_ = ok; }
    bool referenceOk() const { return reference_ok_; }

    // Control step. Returns the percent that must be applied to the hardware;
    // the caller applies it verbatim and never scales or filters it further.
    float update(uint32_t now_ms, const Measurement &plate);

    // Cascade form. The core measurement is required in Mode::Cascade and is
    // used for the floor in every mode. Calling the two-argument form in
    // cascade mode blocks, rather than regulating on a stale idea of the core.
    float update(uint32_t now_ms, const Measurement &plate, const Measurement &rectal);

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
    const PidGains &outerGains() const { return outer_gains_; }
    float integral() const { return integral_; }
    // What the inner loop is actually aiming the plate at. Equal to setpoint()
    // outside cascade mode; in cascade mode it is what the outer loop asked
    // for, after the plate envelope has bounded it.
    float plateSetpoint() const { return plate_setpoint_; }
    // The core target the outer loop is actually working toward. The floor wins
    // over the operator's setpoint, so asking for a core below the floor gets
    // the floor; this reports which number is in force.
    float coreTarget() const {
        return limits_.rectal_min_c > kRectalFloorOff && setpoint_ < limits_.rectal_min_c
                   ? limits_.rectal_min_c
                   : setpoint_;
    }
    // True when the core floor is set and currently holding cooling back. It is
    // reported rather than inferred, so a floor that is not protecting anything
    // cannot look like one that is.
    bool floorActive() const { return floor_active_; }
    bool envelopeHold() const { return envelope_hold_; }

    static const char *blockName(Block block);
    static const char *modeName(Mode mode);

private:
    Block evaluate(uint32_t now_ms, const Measurement &plate, const Measurement &rectal);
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

    PidGains outer_gains_{2.0f, 0.006f, 0.0f};
    float plate_setpoint_ = 25.0f;
    float outer_integral_ = 0.0f;
    bool floor_active_ = false;
    bool envelope_hold_ = false;
    float last_outer_error_ = 0.0f;
    bool have_outer_error_ = false;

    float integral_ = 0.0f;
    float last_error_ = 0.0f;
    bool have_last_error_ = false;
    uint32_t last_update_ms_ = 0;
    uint32_t last_heartbeat_ms_ = 0;
    bool reference_ok_ = true;  // unknown counts as usable; see reference.h
};

}  // namespace muse
