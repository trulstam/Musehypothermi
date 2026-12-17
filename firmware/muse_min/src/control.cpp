#include "control.h"

#include <math.h>

namespace muse {
namespace {

constexpr uint16_t bit(Block block) {
    return static_cast<uint16_t>(1u << static_cast<uint8_t>(block));
}

float clampf(float value, float low, float high) {
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

bool elapsedAtLeast(uint32_t now_ms, uint32_t then_ms, uint32_t span_ms) {
    // Unsigned subtraction handles the 49-day millis() wrap.
    return static_cast<uint32_t>(now_ms - then_ms) >= span_ms;
}

}  // namespace

void Controller::reset(uint32_t now_ms) {
    mode_ = Mode::Off;
    armed_ = false;
    stopped_ = true;
    manual_percent_ = 0.0f;
    integral_ = 0.0f;
    last_error_ = 0.0f;
    have_last_error_ = false;
    last_update_ms_ = now_ms;
    last_heartbeat_ms_ = now_ms;
    zeroOutput();
    block_ = Block::Stopped;
    block_mask_ = bit(Block::Stopped);
}

bool Controller::arm(const Measurement &plate, uint32_t now_ms) {
    // Arming is refused while the measurement the regulator depends on is
    // missing, so the operator cannot enable an actuator we cannot supervise.
    if (!reference_ok_) return false;
    if (!plate.valid) return false;
    if (elapsedAtLeast(now_ms, plate.stamp_ms, limits_.max_age_ms)) return false;
    if (plate.value_c < limits_.plate_min_c || plate.value_c > limits_.plate_max_c) {
        return false;
    }

    armed_ = true;
    stopped_ = false;
    integral_ = 0.0f;
    have_last_error_ = false;
    last_heartbeat_ms_ = now_ms;
    return true;
}

void Controller::stop() {
    stopped_ = true;
    armed_ = false;
    mode_ = Mode::Off;
    manual_percent_ = 0.0f;
    integral_ = 0.0f;
    have_last_error_ = false;
    zeroOutput();
    block_ = Block::Stopped;
    block_mask_ = bit(Block::Stopped);
}

void Controller::setMode(Mode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    integral_ = 0.0f;
    have_last_error_ = false;
    if (mode == Mode::Off) {
        zeroOutput();
    }
}

void Controller::setSetpoint(float celsius) {
    setpoint_ = celsius;
}

void Controller::setManualPercent(float percent) {
    manual_percent_ = percent;
}

void Controller::setGains(const PidGains &gains) {
    gains_ = gains;
}

void Controller::setLimits(const Limits &limits) {
    limits_ = limits;
    if (limits_.max_percent < 0.0f) limits_.max_percent = 0.0f;

    // The absolute envelope always wins, whatever the operator asked for.
    limits_.plate_min_c = clampf(limits_.plate_min_c, kAbsolutePlateMinC, kAbsolutePlateMaxC);
    limits_.plate_max_c = clampf(limits_.plate_max_c, kAbsolutePlateMinC, kAbsolutePlateMaxC);
    if (limits_.plate_max_c < limits_.plate_min_c) {
        limits_.plate_max_c = limits_.plate_min_c;
    }
}

void Controller::heartbeat(uint32_t now_ms) {
    last_heartbeat_ms_ = now_ms;
}

void Controller::zeroOutput() {
    requested_ = 0.0f;
    output_ = 0.0f;
}

Block Controller::evaluate(uint32_t now_ms, const Measurement &plate) {
    block_mask_ = 0;
    Block first = Block::None;

    auto note = [&](Block block) {
        block_mask_ |= bit(block);
        if (first == Block::None) first = block;
    };

    if (stopped_) note(Block::Stopped);
    if (!armed_) note(Block::NotArmed);
    if (!plate.valid) note(Block::PlateInvalid);
    if (elapsedAtLeast(now_ms, plate.stamp_ms, limits_.max_age_ms)) note(Block::PlateStale);
    if (plate.valid &&
        (plate.value_c < limits_.plate_min_c || plate.value_c > limits_.plate_max_c)) {
        note(Block::PlateOutOfRange);
    }
    if (!reference_ok_) note(Block::ReferenceLost);
    if (limits_.heartbeat_ms > 0 &&
        elapsedAtLeast(now_ms, last_heartbeat_ms_, limits_.heartbeat_ms)) {
        note(Block::HeartbeatLost);
    }
    if (mode_ == Mode::Off) note(Block::ModeOff);

    return first;
}

float Controller::update(uint32_t now_ms, const Measurement &plate) {
    const uint32_t dt_ms = static_cast<uint32_t>(now_ms - last_update_ms_);
    last_update_ms_ = now_ms;

    block_ = evaluate(now_ms, plate);

    if (block_ != Block::None) {
        // Any block zeroes the output directly. No filtering, no ramp: the
        // value written to the hardware is zero in the same step.
        integral_ = 0.0f;
        have_last_error_ = false;
        zeroOutput();
        return output_;
    }

    if (mode_ == Mode::Manual) {
        requested_ = manual_percent_;
    } else {
        const float error = setpoint_ - plate.value_c;
        const float dt = dt_ms > 0 ? static_cast<float>(dt_ms) / 1000.0f : 0.0f;

        float derivative = 0.0f;
        if (have_last_error_ && dt > 0.0f) {
            derivative = (error - last_error_) / dt;
        }
        last_error_ = error;
        have_last_error_ = true;

        const float proportional = gains_.kp * error;
        const float candidate_integral = integral_ + gains_.ki * error * dt;
        const float unsaturated = proportional + candidate_integral + gains_.kd * derivative;

        // Conditional integration: stop winding up once the command is
        // already outside the authority we are allowed to use.
        const bool saturated = fabsf(unsaturated) > limits_.max_percent;
        const bool pushing_further = (unsaturated > 0.0f) == (error > 0.0f);
        if (!(saturated && pushing_further)) {
            integral_ = candidate_integral;
        }

        requested_ = proportional + integral_ + gains_.kd * derivative;
    }

    // The hard limit is applied last, after every other calculation, so a
    // lowered limit takes effect in the very next step.
    output_ = clampf(requested_, -limits_.max_percent, limits_.max_percent);
    return output_;
}

const char *Controller::blockName(Block block) {
    switch (block) {
        case Block::None: return "none";
        case Block::Stopped: return "stopped";
        case Block::NotArmed: return "not_armed";
        case Block::PlateInvalid: return "plate_invalid";
        case Block::PlateStale: return "plate_stale";
        case Block::PlateOutOfRange: return "plate_out_of_range";
        case Block::ReferenceLost: return "reference_lost";
        case Block::HeartbeatLost: return "heartbeat_lost";
        case Block::ModeOff: return "mode_off";
    }
    return "unknown";
}

const char *Controller::modeName(Mode mode) {
    switch (mode) {
        case Mode::Off: return "off";
        case Mode::Pid: return "pid";
        case Mode::Manual: return "manual";
    }
    return "unknown";
}

}  // namespace muse
