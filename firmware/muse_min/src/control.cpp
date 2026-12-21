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
    plate_setpoint_ = setpoint_;
    outer_integral_ = 0.0f;
    floor_active_ = false;
    integral_ = 0.0f;
    last_error_ = 0.0f;
    have_last_error_ = false;
    have_outer_error_ = false;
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

    // Cascade mode regulates an animal, so it does not start without a core
    // floor. A floor that has to be set deliberately is the point: a default
    // would be a number nobody chose, protecting nothing anyone checked.
    if (mode_ == Mode::Cascade && !(limits_.rectal_min_c > kRectalFloorOff)) {
        return false;
    }

    armed_ = true;
    stopped_ = false;
    integral_ = 0.0f;
    outer_integral_ = 0.0f;
    have_last_error_ = false;
    have_outer_error_ = false;
    last_heartbeat_ms_ = now_ms;
    return true;
}

void Controller::stop() {
    stopped_ = true;
    armed_ = false;
    mode_ = Mode::Off;
    manual_percent_ = 0.0f;
    integral_ = 0.0f;
    outer_integral_ = 0.0f;
    floor_active_ = false;
    have_last_error_ = false;
    have_outer_error_ = false;
    zeroOutput();
    block_ = Block::Stopped;
    block_mask_ = bit(Block::Stopped);
}

void Controller::setMode(Mode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    integral_ = 0.0f;
    outer_integral_ = 0.0f;
    have_last_error_ = false;
    have_outer_error_ = false;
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

void Controller::setOuterGains(const PidGains &gains) {
    outer_gains_ = gains;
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

Block Controller::evaluate(uint32_t now_ms, const Measurement &plate,
                           const Measurement &rectal) {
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
    // Only the absolute envelope stops the machine. The operator's envelope is
    // handled further down as an asymmetric clamp, because stopping on it does
    // the opposite of what it is for: a plate that has drifted below the
    // operator's floor needs warming, and a stopped machine cannot warm it. The
    // simulation found this directly -- a 30 C plate floor with a 25 C core
    // target let the core fall to room temperature, colder than any target,
    // because the block zeroed the output and then nothing brought it back.
    if (plate.valid &&
        (plate.value_c < kAbsolutePlateMinC || plate.value_c > kAbsolutePlateMaxC)) {
        note(Block::PlateOutOfRange);
    }
    if (!reference_ok_) note(Block::ReferenceLost);
    if (limits_.heartbeat_ms > 0 &&
        elapsedAtLeast(now_ms, last_heartbeat_ms_, limits_.heartbeat_ms)) {
        note(Block::HeartbeatLost);
    }
    if (mode_ == Mode::Off) note(Block::ModeOff);

    // The core measurement is only load-bearing in cascade mode. Elsewhere a
    // missing rectal probe is normal: a characterisation run has no animal.
    if (mode_ == Mode::Cascade) {
        if (!rectal.valid) note(Block::RectalInvalid);
        if (elapsedAtLeast(now_ms, rectal.stamp_ms, limits_.max_age_ms)) {
            note(Block::RectalStale);
        }
    }

    return first;
}

float Controller::update(uint32_t now_ms, const Measurement &plate) {
    // No core measurement offered. In cascade mode this blocks, rather than
    // regulating an animal on a stale idea of its temperature.
    return update(now_ms, plate, Measurement{});
}

float Controller::update(uint32_t now_ms, const Measurement &plate,
                         const Measurement &rectal) {
    const uint32_t dt_ms = static_cast<uint32_t>(now_ms - last_update_ms_);
    last_update_ms_ = now_ms;

    block_ = evaluate(now_ms, plate, rectal);

    if (block_ != Block::None) {
        // Any block zeroes the output directly. No filtering, no ramp: the
        // value written to the hardware is zero in the same step.
        integral_ = 0.0f;
        outer_integral_ = 0.0f;
        have_last_error_ = false;
    have_outer_error_ = false;
        have_outer_error_ = false;
        floor_active_ = false;
        envelope_hold_ = false;
        plate_setpoint_ = setpoint_;
        zeroOutput();
        return output_;
    }

    const float dt = dt_ms > 0 ? static_cast<float>(dt_ms) / 1000.0f : 0.0f;

    // Outer loop: core temperature to a plate setpoint. The setpoint starts at
    // the core target and the outer loop pushes the plate away from it as far
    // as the plate envelope allows -- which is what makes the envelope a real
    // bound on the animal's surroundings and not just advice to the inner loop.
    if (mode_ == Mode::Cascade) {
        // The floor wins over the setpoint. A core below the floor is not a
        // thing the machine may be asked for, so the loop regulates toward the
        // floor instead. Clamping only the plate cannot do this: the animal also
        // loses heat to the room, so a plate held at the floor leaves the core
        // settling below it -- 28.5 against a 30 floor in the simulation, with
        // the estimated ambient coupling. Holding the core at the floor takes a
        // plate warmer than the floor, and only the loop knows how much warmer.
        const float target = coreTarget();
        const float outer_error = target - rectal.value_c;

        // Derivative on the core, which is what anticipates the long coast. The
        // outer gains carried a kd field that nothing read before this; a
        // setting that can be written and silently does nothing is the same
        // class of fault as the lost rectal limit, so it is either used or
        // refused, and here it is used.
        float outer_derivative = 0.0f;
        if (have_outer_error_ && dt > 0.0f) {
            outer_derivative = (outer_error - last_outer_error_) / dt;
        }
        last_outer_error_ = outer_error;
        have_outer_error_ = true;

        const float lead = outer_gains_.kp * outer_error + outer_gains_.kd * outer_derivative;
        const float candidate = outer_integral_ + outer_gains_.ki * outer_error * dt;
        const float proposed = target + lead + candidate;
        const bool at_edge =
            proposed <= limits_.plate_min_c || proposed >= limits_.plate_max_c;
        const bool pushing_further = (proposed > target) == (outer_error > 0.0f);
        if (!(at_edge && pushing_further)) {
            outer_integral_ = candidate;
        }
        plate_setpoint_ = clampf(target + lead + outer_integral_,
                                 limits_.plate_min_c, limits_.plate_max_c);
    } else {
        plate_setpoint_ = setpoint_;
        outer_integral_ = 0.0f;
        have_outer_error_ = false;
    }

    // The core floor, first half: what the plate is allowed to be.
    //
    // A simulation against the measured plant found the hole in doing this with
    // the output sign alone. Ask for a core of 25 under a floor of 30 and the
    // outer loop drives the plate setpoint to 25; holding a plate at 25 in a
    // 21-degree room takes a positive, warming drive, so the sign clamp never
    // fires, and the animal is cooled to 25 by a plate the firmware is heating.
    // What harms the animal is the temperature of the plate it lies on, not the
    // direction of the current. So while the core is below the floor, the plate
    // may not be asked to sit below the floor either.
    floor_active_ = limits_.rectal_min_c > kRectalFloorOff && rectal.valid &&
                    rectal.value_c < limits_.rectal_min_c;
    if (floor_active_ && mode_ != Mode::Cascade) {
        const float lowest = limits_.rectal_min_c < limits_.plate_max_c
                                 ? limits_.rectal_min_c
                                 : limits_.plate_max_c;
        if (plate_setpoint_ < lowest) {
            plate_setpoint_ = lowest;
            if (outer_integral_ < 0.0f) outer_integral_ = 0.0f;
        }
    }

    // The operator's plate envelope, as an asymmetric clamp on the plate
    // setpoint. The inner loop then pulls back toward the envelope by itself.
    envelope_hold_ = plate.valid && (plate.value_c < limits_.plate_min_c ||
                                     plate.value_c > limits_.plate_max_c);

    if (mode_ == Mode::Manual) {
        requested_ = manual_percent_;
    } else {
        const float error = plate_setpoint_ - plate.value_c;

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

    // The core floor, second half: which way the output may push. This is what
    // catches manual mode, where there is no setpoint to clamp. Warming rather
    // than stopping, because a stop leaves an animal cold with nothing bringing
    // it back.
    if (floor_active_ && requested_ < 0.0f) {
        requested_ = 0.0f;
        // Do not let either loop keep integrating toward more cooling while the
        // floor is holding it back.
        if (integral_ < 0.0f) integral_ = 0.0f;
        if (outer_integral_ < 0.0f) outer_integral_ = 0.0f;
    }

    // The operator envelope, as a direction clamp. Below the floor the output
    // may warm but not cool, above the ceiling the reverse -- the same shape as
    // the core floor, and for the same reason. Manual mode is clamped too: an
    // operator holding a drive that is carrying the plate out of the envelope
    // they themselves set is the case this exists for.
    if (envelope_hold_ && plate.valid) {
        if (plate.value_c < limits_.plate_min_c && requested_ < 0.0f) {
            requested_ = 0.0f;
            if (integral_ < 0.0f) integral_ = 0.0f;
            if (outer_integral_ < 0.0f) outer_integral_ = 0.0f;
        } else if (plate.value_c > limits_.plate_max_c && requested_ > 0.0f) {
            requested_ = 0.0f;
            if (integral_ > 0.0f) integral_ = 0.0f;
            if (outer_integral_ > 0.0f) outer_integral_ = 0.0f;
        }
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
        case Block::RectalInvalid: return "rectal_invalid";
        case Block::RectalStale: return "rectal_stale";
    }
    return "unknown";
}

const char *Controller::modeName(Mode mode) {
    switch (mode) {
        case Mode::Off: return "off";
        case Mode::Pid: return "pid";
        case Mode::Manual: return "manual";
        case Mode::Cascade: return "cascade";
    }
    return "unknown";
}

}  // namespace muse
