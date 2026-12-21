// Host tests for the control core and the line protocol.
//
// Each test states the behaviour it protects. Several are regression tests for
// faults found in the firmware at 16d998dc; the comment names the fault.
//
// Build and run: host_tests/run.sh

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "../firmware/muse_min/src/calibration.h"
#include "../firmware/muse_min/src/control.h"
#include "../firmware/muse_min/src/protocol.h"
#include "../firmware/muse_min/src/reference.h"
#include "../firmware/muse_min/src/thermistor.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        ++checks;                                                           \
        if (!(cond)) {                                                      \
            ++failures;                                                     \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));    \
        }                                                                   \
    } while (0)

#define CHECK_NEAR(a, b, tol, what)                                         \
    do {                                                                    \
        ++checks;                                                           \
        if (std::fabs((a) - (b)) > (tol)) {                                 \
            ++failures;                                                     \
            std::printf("FAIL %s:%d  %s (%g vs %g)\n", __FILE__, __LINE__,  \
                        (what), static_cast<double>(a),                     \
                        static_cast<double>(b));                            \
        }                                                                   \
    } while (0)

using muse::Block;
using muse::Controller;
using muse::Limits;
using muse::Measurement;
using muse::Mode;
using muse::PidGains;

static Measurement goodPlate(float c, uint32_t now) {
    return Measurement{c, true, now};
}

// A fresh boot drives nothing, whatever the operator asks for.
static void test_boot_is_stopped() {
    Controller c;
    c.reset(0);
    c.setMode(Mode::Pid);
    c.setSetpoint(10.0f);
    const float out = c.update(100, goodPlate(37.0f, 100));
    CHECK(out == 0.0f, "boot must not drive the output");
    CHECK(c.block() == Block::Stopped, "boot reports stopped");
    CHECK(!c.armed(), "boot is not armed");
}

// Arming is refused while the plate measurement cannot be trusted, and the
// operator sees why. Previously an invalid reading travelled on as -273.15 C.
static void test_arm_requires_usable_measurement() {
    Controller c;
    c.reset(0);
    // A plausible value with valid=false: refusal must come from the flag,
    // not from the envelope check happening to catch it.
    CHECK(!c.arm(Measurement{25.0f, false, 100}, 100), "arm refused on invalid plate");
    CHECK(!c.arm(goodPlate(25.0f, 0), 5000), "arm refused on stale plate");
    CHECK(!c.arm(goodPlate(60.0f, 100), 100), "arm refused outside envelope");
    CHECK(c.arm(goodPlate(25.0f, 100), 100), "arm accepted on a good plate");
}

// Regression, task_scheduler.cpp at 16d998dc: a safety block stopped the
// sensor updates it needed to clear itself. Here a block zeroes the output but
// the measurement keeps flowing, so the block clears on its own.
static void test_block_does_not_freeze_the_measurement_chain() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 50.0f;
    c.setLimits(limits);
    CHECK(c.arm(goodPlate(25.0f, 0), 0), "armed");
    c.setMode(Mode::Pid);
    c.setSetpoint(30.0f);

    // Drive first, so the next step has a non-zero command to abandon.
    float out = c.update(100, goodPlate(25.0f, 100));
    CHECK(out > 0.0f, "controller is driving before the fault");

    // Sensor fault: output goes to zero in the same step, not filtered toward it.
    out = c.update(200, Measurement{25.0f, false, 200});
    CHECK(out == 0.0f, "invalid plate zeroes the output");
    CHECK(c.block() == Block::PlateInvalid, "reason is the invalid plate");
    CHECK(c.armed(), "a sensor fault does not disarm");

    // Sensor recovers: the controller resumes without operator action.
    out = c.update(300, goodPlate(25.0f, 300));
    CHECK(c.block() == Block::None, "block clears when the plate is valid again");
    CHECK(out > 0.0f, "regulation resumes after recovery");
}

// A stop must put the hardware command at zero in the same step, not filter
// toward it. Regression: applyOutputSmoothing() left a fraction of the last
// command after an explicit stop.
static void test_stop_is_immediate_and_sticky() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 100.0f;
    c.setLimits(limits);
    c.arm(goodPlate(20.0f, 0), 0);
    c.setMode(Mode::Pid);
    c.setSetpoint(35.0f);
    const float running = c.update(100, goodPlate(20.0f, 100));
    CHECK(running > 10.0f, "controller is driving before the stop");

    c.stop();
    CHECK(c.output() == 0.0f, "stop zeroes the output immediately");
    const float after = c.update(200, goodPlate(20.0f, 200));
    CHECK(after == 0.0f, "output stays zero after a stop");
    CHECK(c.block() == Block::Stopped, "stop keeps reporting stopped");
    CHECK(!c.armed(), "stop disarms, so restarting is deliberate");
}

// A lowered limit must bite in the next step, because it is applied last.
static void test_limit_applies_after_everything_else() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 80.0f;
    c.setLimits(limits);
    c.arm(goodPlate(20.0f, 0), 0);
    c.setMode(Mode::Manual);
    c.setManualPercent(-60.0f);
    CHECK_NEAR(c.update(100, goodPlate(20.0f, 100)), -60.0f, 0.01f, "manual within limit");

    limits.max_percent = 20.0f;
    c.setLimits(limits);
    CHECK_NEAR(c.update(200, goodPlate(20.0f, 200)), -20.0f, 0.01f,
               "new limit applies in the next step");
    CHECK_NEAR(c.requested(), -60.0f, 0.01f, "the request is still reported unclipped");
}

// Every active reason stays visible, so acknowledging one cannot hide another.
// Regression: ProfileManager::abortDueToSafety() cleared emergencyStop while
// failsafe was still active.
static void test_all_active_blocks_are_reported() {
    Controller c;
    c.reset(0);
    const Measurement bad{0.0f, false, 0};
    c.update(100, bad);
    const uint16_t mask = c.blockMask();
    CHECK(mask & (1u << static_cast<uint8_t>(Block::Stopped)), "stopped is in the mask");
    CHECK(mask & (1u << static_cast<uint8_t>(Block::PlateInvalid)), "invalid plate too");
    CHECK(mask & (1u << static_cast<uint8_t>(Block::NotArmed)), "not armed too");
}

static void test_heartbeat_blocks_only_when_required() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 50.0f;
    limits.heartbeat_ms = 2000;
    c.setLimits(limits);
    c.arm(goodPlate(20.0f, 0), 0);
    c.setMode(Mode::Manual);
    c.setManualPercent(30.0f);

    CHECK(c.update(1000, goodPlate(20.0f, 1000)) == 30.0f, "runs within the heartbeat window");
    CHECK(c.update(3000, goodPlate(20.0f, 3000)) == 0.0f, "silence zeroes the output");
    CHECK(c.block() == Block::HeartbeatLost, "reason is the lost heartbeat");
    c.heartbeat(3100);
    CHECK(c.update(3200, goodPlate(20.0f, 3200)) == 30.0f, "a ping restores the output");
}

// Positive heats, negative cools. The sign convention has flipped twice in
// this project's history, so it is pinned by a test.
static void test_sign_convention() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 100.0f;
    c.setLimits(limits);
    c.arm(goodPlate(30.0f, 0), 0);
    c.setMode(Mode::Pid);

    c.setSetpoint(35.0f);
    CHECK(c.update(100, goodPlate(30.0f, 100)) > 0.0f, "below setpoint heats");

    c.setSetpoint(25.0f);
    CHECK(c.update(200, goodPlate(30.0f, 200)) < 0.0f, "above setpoint cools");
}

// The integral term must not wind up while the output is already saturated.
static void test_integral_does_not_wind_up() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 10.0f;
    c.setLimits(limits);
    c.arm(goodPlate(20.0f, 0), 0);
    c.setMode(Mode::Pid);
    c.setSetpoint(40.0f);

    for (uint32_t t = 100; t <= 20000; t += 100) {
        c.update(t, goodPlate(20.0f, t));
    }
    CHECK(c.output() == 10.0f, "stays at the limit while saturated");
    CHECK(c.integral() <= 10.0f + 1e-3f, "integral is held back while saturated");
}

// A sensor fault is a flag, never a temperature.
static void test_thermistor_validity() {
    muse::ThermistorConfig config;
    const Measurement open_circuit = muse::readThermistor(config, 16383, 500);
    CHECK(!open_circuit.valid, "full scale reads as a fault");
    CHECK(open_circuit.value_c == 0.0f, "a fault carries no temperature");

    const Measurement shorted = muse::readThermistor(config, 0, 500);
    CHECK(!shorted.valid, "zero reads as a fault");

    // 10 k thermistor at the nominal point sits at half the divider.
    const Measurement nominal = muse::readThermistor(config, 8191, 500);
    CHECK(nominal.valid, "a mid-scale code is valid");
    CHECK_NEAR(nominal.value_c, 25.0f, 0.1f, "mid-scale is the nominal temperature");
    CHECK(nominal.stamp_ms == 500, "the measurement carries its timestamp");
}

// Regression, 17 December 2026: AREF was not connected while the code asked
// for an external reference. The plate read 2.38 C and reported valid=true;
// the real temperature was 21.7 C. A moved reference must block the output.
static void test_reference_monitor() {
    muse::ReferenceConfig config;
    CHECK(muse::checkReference(config, 8000) == muse::ReferenceState::Unknown,
          "a disabled monitor cannot tell");

    config.enabled = true;
    config.expected_raw = 8192;
    config.tolerance_raw = 200;
    CHECK(muse::checkReference(config, 8192) == muse::ReferenceState::Ok, "centre is ok");
    CHECK(muse::checkReference(config, 8392) == muse::ReferenceState::Ok, "edge is ok");
    CHECK(muse::checkReference(config, 8393) == muse::ReferenceState::OutOfWindow,
          "just past the edge fails");
    CHECK(muse::checkReference(config, 0) == muse::ReferenceState::OutOfWindow,
          "a floating pin fails");
    CHECK(muse::checkReference(config, 16383) == muse::ReferenceState::OutOfWindow,
          "full scale fails");
}

static void test_reference_blocks_the_output() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 50.0f;
    c.setLimits(limits);
    CHECK(c.arm(goodPlate(25.0f, 0), 0), "armed with a good reference");
    c.setMode(Mode::Pid);
    c.setSetpoint(30.0f);
    CHECK(c.update(100, goodPlate(25.0f, 100)) > 0.0f, "driving before the reference moves");

    // The plate still reads a plausible value: only the reference check knows.
    c.setReferenceOk(false);
    CHECK(c.update(200, goodPlate(25.0f, 200)) == 0.0f, "a lost reference zeroes the output");
    CHECK(c.block() == Block::ReferenceLost, "reason is the lost reference");
    CHECK(!c.arm(goodPlate(25.0f, 200), 200), "arming is refused while the reference is lost");

    c.setReferenceOk(true);
    CHECK(c.update(300, goodPlate(25.0f, 300)) > 0.0f, "regulation resumes when it returns");
}

// The 5 C floor protects an animal on the plate. A bench run may lower it, but
// never past the absolute envelope, which no command can reach.
static void test_envelope_is_adjustable_within_absolute_limits() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 50.0f;
    limits.plate_min_c = 0.0f;
    c.setLimits(limits);
    CHECK_NEAR(c.limits().plate_min_c, 0.0f, 1e-4f, "floor can be lowered to 0");
    CHECK(c.arm(goodPlate(2.0f, 0), 0), "arming works below the default floor");
    c.setMode(Mode::Manual);
    c.setManualPercent(-15.0f);
    CHECK_NEAR(c.update(100, goodPlate(2.0f, 100)), -15.0f, 0.01f, "runs at 2 C");

    limits.plate_min_c = -50.0f;  // past the absolute limit
    limits.plate_max_c = 200.0f;
    c.setLimits(limits);
    CHECK_NEAR(c.limits().plate_min_c, muse::kAbsolutePlateMinC, 1e-4f,
               "floor is clamped to the absolute minimum");
    CHECK_NEAR(c.limits().plate_max_c, muse::kAbsolutePlateMaxC, 1e-4f,
               "ceiling is clamped to the absolute maximum");

    CHECK(c.update(200, goodPlate(-20.0f, 200)) == 0.0f, "below the absolute floor blocks");
    CHECK(c.block() == Block::PlateOutOfRange, "reason is the envelope");
}

// The operator's plate envelope used to stop the machine. The cascade
// simulation showed that doing the opposite of what it is for: with a 30 C
// plate floor and a 25 C core target, the block zeroed the output, the plate
// drifted to room temperature and the core followed it down to 21 -- colder
// than any target anyone had asked for. A plate below the operator's floor
// needs warming, and a stopped machine cannot warm it.
static void test_operator_envelope_clamps_direction_instead_of_stopping() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.max_percent = 50.0f;
    limits.plate_min_c = 20.0f;
    limits.plate_max_c = 40.0f;
    c.setLimits(limits);
    CHECK(c.arm(goodPlate(30.0f, 0), 0), "armed inside the envelope");
    c.setMode(Mode::Manual);

    // Below the operator's floor: running, not blocked.
    c.setManualPercent(-30.0f);
    const float cooling = c.update(1000, goodPlate(18.0f, 1000));
    CHECK(c.block() == Block::None, "a plate below the operator floor does not block");
    CHECK(c.envelopeHold(), "it reports the envelope hold instead");
    CHECK_NEAR(cooling, 0.0f, 1e-4f, "and cooling is refused there");

    c.setManualPercent(30.0f);
    CHECK_NEAR(c.update(2000, goodPlate(18.0f, 2000)), 30.0f, 1e-4f,
               "while warming back toward the envelope is allowed");

    // Above the ceiling, the other way round.
    c.setManualPercent(30.0f);
    CHECK_NEAR(c.update(3000, goodPlate(45.0f, 3000)), 0.0f, 1e-4f,
               "above the ceiling, heating is refused");
    c.setManualPercent(-30.0f);
    CHECK_NEAR(c.update(4000, goodPlate(45.0f, 4000)), -30.0f, 1e-4f,
               "and cooling back down is allowed");

    // The absolute envelope is still a hard stop: past it we do not trust the
    // measurement enough to drive on it at all.
    CHECK_NEAR(c.update(5000, goodPlate(60.0f, 5000)), 0.0f, 1e-4f,
               "past the absolute ceiling the output is zero");
    CHECK(c.block() == Block::PlateOutOfRange, "and that one blocks");
    CHECK(!c.envelopeHold(), "a block clears the envelope hold");

    // While the hold is on, the loop must not keep integrating toward the
    // direction it is being refused. Otherwise the wind-up is released the
    // instant the plate comes back inside, as a lurch to full cooling.
    Controller wind;
    wind.reset(0);
    wind.setLimits(limits);
    wind.setGains(PidGains{1.0f, 2.0f, 0.0f});
    CHECK(wind.arm(goodPlate(30.0f, 0), 0), "armed for the wind-up check");
    wind.setMode(Mode::Pid);
    wind.setSetpoint(10.0f);  // far below the plate, so the loop wants cooling
    uint32_t t = 0;
    for (int i = 0; i < 60; ++i) {
        t += 1000;
        CHECK_NEAR(wind.update(t, goodPlate(18.0f, t)), 0.0f, 1e-4f,
                   "cooling stays refused below the envelope floor");
    }
    // Back inside the envelope, with nothing left to ask for.
    wind.setSetpoint(30.0f);
    t += 1000;
    const float released = wind.update(t, goodPlate(30.0f, t));
    CHECK(released > -1.0f,
          "and no wound-up cooling is released when the plate returns");

    // Arming is a different question from continuing: it still refuses outside
    // the operator's envelope, so a run cannot be started out of bounds.
    Controller fresh;
    fresh.reset(0);
    fresh.setLimits(limits);
    CHECK(!fresh.arm(goodPlate(18.0f, 0), 0), "arming outside the envelope is still refused");
}

// Truls gave the animal's absolute core limit as 14 C on 21 December 2026. A
// floor below it protects nothing anyone would want protected, so the board
// refuses to store one. Turning the floor off stays possible, because bench work
// has no animal and the rectal probe may be sitting in ice water.
static void test_the_core_floor_cannot_be_set_below_the_animal_limit() {
    CHECK(muse::rectalFloorAcceptable(16.0f), "16 C is accepted");
    CHECK(muse::rectalFloorAcceptable(muse::kRectalFloorMinC), "14 C exactly is accepted");
    CHECK(!muse::rectalFloorAcceptable(13.9f), "just below the limit is refused");
    CHECK(!muse::rectalFloorAcceptable(5.0f), "and a bench-style floor of 5 C is refused");
    CHECK(!muse::rectalFloorAcceptable(0.0f), "zero is refused, not read as off");
    CHECK(muse::rectalFloorAcceptable(muse::kRectalFloorOff), "the sentinel still turns it off");
    CHECK(!muse::rectalFloorAcceptable(46.0f), "and a floor above body temperature is refused");
}

// The outer gains carried a kd field that nothing read. A setting that can be
// written and silently does nothing is the fault this whole restart is about,
// so this pins that it reaches the plate setpoint.
static void test_outer_derivative_reaches_the_plate_setpoint() {
    Limits limits;
    limits.max_percent = 50.0f;
    limits.plate_min_c = 5.0f;
    limits.plate_max_c = 42.0f;
    limits.rectal_min_c = 20.0f;

    auto run = [&](float kd) {
        Controller c;
        c.reset(0);
        c.setLimits(limits);
        c.setGains(PidGains{5.0f, 0.0f, 0.0f});
        c.setOuterGains(PidGains{1.0f, 0.0f, kd});
        c.setMode(Mode::Cascade);
        c.setSetpoint(33.0f);
        CHECK(c.arm(goodPlate(30.0f, 0), 0), "armed");
        // Two steps, with the core falling one degree between them, so the
        // derivative of the error is a known, non-zero number.
        c.update(1000, goodPlate(30.0f, 1000), Measurement{36.0f, true, 1000});
        c.update(2000, goodPlate(30.0f, 2000), Measurement{35.0f, true, 2000});
        return c.plateSetpoint();
    };

    const float without = run(0.0f);
    const float with = run(10.0f);
    // The error went from -3 to -2, so its derivative is +1 per second: a
    // positive kd lifts the setpoint by kd times that.
    CHECK_NEAR(with - without, 10.0f, 0.1f, "kd moves the setpoint by kd times the error rate");
}

static void test_protocol_parsing() {
    muse::Command cmd;
    CHECK(muse::parseCommand("{\"cmd\":\"setpoint\",\"value\":33.5}", cmd), "parses setpoint");
    CHECK(cmd.kind == muse::CommandKind::Setpoint, "kind is setpoint");
    CHECK_NEAR(cmd.value, 33.5f, 1e-4f, "value is 33.5");

    CHECK(muse::parseCommand("  {\"cmd\": \"mode\", \"value\": \"pid\" } ", cmd), "tolerates spacing");
    CHECK(cmd.kind == muse::CommandKind::Mode, "kind is mode");
    CHECK(std::strcmp(cmd.text, "pid") == 0, "string value survives");

    CHECK(muse::parseCommand("{\"cmd\":\"gains\",\"kp\":2.5,\"ki\":0.05,\"kd\":1}", cmd),
          "parses gains");
    CHECK(cmd.has_kp && cmd.has_ki && cmd.has_kd, "all three gains present");

    CHECK(!muse::parseCommand("not json", cmd), "rejects non-JSON");
    CHECK(muse::parseCommand("{\"cmd\":\"envelope\",\"min\":0,\"max\":35}", cmd),
          "parses envelope");
    CHECK(cmd.kind == muse::CommandKind::Envelope && cmd.has_min && cmd.has_max,
          "envelope carries both bounds");
    CHECK_NEAR(cmd.max_c, 35.0f, 1e-4f, "envelope ceiling parsed");

    CHECK(muse::parseCommand("{\"cmd\":\"refmon\",\"value\":8192}", cmd), "parses refmon");
    CHECK(cmd.kind == muse::CommandKind::RefMon && cmd.has_value, "refmon carries its value");

    CHECK(!muse::parseCommand("{\"cmd\":\"fly\"}", cmd), "rejects unknown commands");
    CHECK(!muse::parseCommand("{\"value\":1}", cmd), "rejects a line with no cmd");
}

static void test_status_reports_what_the_operator_needs() {
    Controller c;
    c.reset(0);
    c.arm(goodPlate(24.0f, 0), 0);
    c.setMode(Mode::Pid);
    c.setSetpoint(20.0f);
    c.update(100, goodPlate(24.0f, 100));

    muse::Snapshot snap;
    snap.uptime_ms = 100;
    snap.plate = goodPlate(24.0f, 100);
    snap.rectal = Measurement{0.0f, false, 0};
    snap.plate_raw = 8000;
    snap.rectal_raw = 16383;
    snap.plate_age_ms = 0;
    snap.rectal_age_ms = 100;
    snap.coolant_in = goodPlate(19.5f, 100);
    snap.coolant_out = goodPlate(20.1f, 100);
    snap.coolant_in_raw = 9000;
    snap.coolant_out_raw = 8950;
    snap.reference = muse::ReferenceState::Ok;
    snap.reference_raw = 8192;
    snap.reference_expected_raw = 8192;

    char buf[1024];
    const size_t written = muse::formatStatus(buf, sizeof(buf), c, snap);
    const std::string s(buf, written);
    CHECK(s.find("\"plate_valid\":true") != std::string::npos, "plate validity reported");
    CHECK(s.find("\"rectal_valid\":false") != std::string::npos, "rectal fault reported");
    CHECK(s.find("\"rectal_c\":null") != std::string::npos, "a fault reports null, not a number");
    CHECK(s.find("\"output_pct\"") != std::string::npos, "applied output reported");
    CHECK(s.find("\"requested_pct\"") != std::string::npos, "requested output reported");
    CHECK(s.find("\"block\"") != std::string::npos, "block reason reported");
    CHECK(s.find("\"plate_raw\":8000") != std::string::npos, "raw ADC code preserved");
    CHECK(s.find(muse::kFirmwareVersion) != std::string::npos, "firmware version reported");
    CHECK(s.find("\"coolant_in_c\":19.500") != std::string::npos, "coolant inlet reported");
    CHECK(s.find("\"coolant_out_c\":20.100") != std::string::npos, "coolant outlet reported");
    CHECK(s.find("\"reference\":\"ok\"") != std::string::npos, "reference state reported");
    CHECK(s.find("\"reference_raw\":8192") != std::string::npos, "reference code reported");
    CHECK(s.find("\"plate_min_c\":5.00") != std::string::npos, "envelope floor reported");
    // Provenance: a logged line says for itself whether its temperatures rest
    // on a fitted curve or on the physical model, rather than on a hand-typed
    // label in the run metadata.
    CHECK(s.find("\"cal\":\"none\"") != std::string::npos,
          "an uncalibrated board says so in every status line");
    CHECK(s.find("\"plate_cal\":false") != std::string::npos, "plate calibration state reported");
    CHECK(s.find("\"plate_setpoint_c\":") != std::string::npos,
          "what the inner loop is aiming at is reported");
    CHECK(s.find("\"floor_active\":false") != std::string::npos,
          "whether the core floor is holding is reported, not inferred");
    CHECK(s.find("\"rectal_floor_c\":-100.00") != std::string::npos,
          "an unset floor is visible as unset");
    CHECK(s.find("\"rectal_cal\":false") != std::string::npos, "rectal calibration state reported");
    CHECK(written < sizeof(buf) - 1, "the status line fits in the buffer");
}


// Steinhart-Hart coefficients for a 10 k thermistor with beta 3988, so the
// fitted curve and the physical model should agree closely in the middle of
// the span. The numbers come from solving the three-point fit at 0, 25 and
// 50 degrees for that part.
static muse::ChannelCal sampleCal() {
    muse::ChannelCal cal;
    cal.enabled = true;
    cal.a = 1.1279e-3f;
    cal.b = 2.3429e-4f;
    cal.c = 8.7298e-8f;
    cal.t_min_c = 0.0f;
    cal.t_max_c = 45.0f;
    return cal;
}

static void test_calibration_rejects_nonsense() {
    muse::ChannelCal cal = sampleCal();
    CHECK(muse::calIsSane(cal), "a sound calibration passes");

    muse::ChannelCal inverted = cal;
    inverted.t_min_c = 45.0f;
    inverted.t_max_c = 0.0f;
    CHECK(!muse::calIsSane(inverted), "an inverted span is rejected");

    muse::ChannelCal empty_span = cal;
    empty_span.t_min_c = 20.0f;
    empty_span.t_max_c = 20.0f;
    CHECK(!muse::calIsSane(empty_span), "an empty span is rejected");

    muse::ChannelCal flat = cal;
    flat.b = 0.0f;
    flat.c = 0.0f;
    CHECK(!muse::calIsSane(flat), "a curve with no resistance term is rejected");

    muse::ChannelCal nan_coeff = cal;
    nan_coeff.b = std::nanf("");
    CHECK(!muse::calIsSane(nan_coeff), "a NaN coefficient is rejected");

    muse::ChannelCal off;
    CHECK(muse::calIsSane(off), "a disabled entry makes no claim to check");
}

// The fault in 16d998dc: applyCalibration() extrapolated outside the fitted
// span and the result travelled on as an ordinary temperature.
static void test_calibration_never_extrapolates() {
    const muse::ChannelCal cal = sampleCal();
    bool ok = false;

    // 10 k is 25 C, in the middle of the span.
    const float middle = muse::calApply(cal, 10000.0f, ok);
    CHECK(ok, "a resistance inside the span converts");
    CHECK_NEAR(middle, 25.0f, 0.2f, "the fit agrees with the beta model at nominal");

    // About 32.6 k is 0 C, and about 3.6 k is 50 C: one at the edge, one past it.
    muse::calApply(cal, 3600.0f, ok);
    CHECK(!ok, "a reading above the calibrated span is refused, not extrapolated");

    muse::calApply(cal, 200000.0f, ok);
    CHECK(!ok, "a reading far below the span is refused too");

    muse::calApply(cal, 0.0f, ok);
    CHECK(!ok, "zero ohms is a fault, not a temperature");

    muse::calApply(cal, -5.0f, ok);
    CHECK(!ok, "negative ohms is a fault");
}

static void test_calibrated_channel_reads_through_the_fit() {
    muse::ThermistorConfig config;
    const muse::ChannelCal cal = sampleCal();

    // Half scale is one series resistance, so 10 k, so about 25 C.
    const int raw_25 = 8191;
    const muse::Measurement fitted = muse::readThermistor(config, cal, raw_25, 1000);
    CHECK(fitted.valid, "a calibrated channel reads at nominal");
    const muse::Measurement beta = muse::readThermistor(config, raw_25, 1000);
    CHECK(beta.valid, "the beta model reads the same code");
    CHECK_NEAR(fitted.value_c, beta.value_c, 0.3f, "fit and beta model agree at nominal");

    // A board that was never calibrated must still read temperatures.
    muse::ChannelCal disabled;
    const muse::Measurement fallback = muse::readThermistor(config, disabled, raw_25, 1000);
    CHECK(fallback.valid, "a disabled calibration falls back to the beta model");
    CHECK_NEAR(fallback.value_c, beta.value_c, 1e-4f, "the fallback is the beta model exactly");

    // An unsound stored calibration must not take a channel offline silently
    // by converting every reading into a fault; it falls back as well.
    muse::ChannelCal broken = cal;
    broken.t_max_c = broken.t_min_c;
    const muse::Measurement unsound = muse::readThermistor(config, broken, raw_25, 1000);
    CHECK(unsound.valid, "an unsound calibration falls back rather than blinding the channel");

    // A hot plate outside the calibrated span is a fault, not a guess.
    const int raw_hot = 3000;  // a low code is a low resistance, so hot
    const muse::Measurement hot = muse::readThermistor(config, cal, raw_hot, 1000);
    const muse::Measurement hot_beta = muse::readThermistor(config, raw_hot, 1000);
    CHECK(hot_beta.valid && hot_beta.value_c > cal.t_max_c,
          "the chosen code really is above the span");
    CHECK(!hot.valid, "past the calibrated span the channel reports a fault");

    // A fault must still be a flag, never a value.
    CHECK(hot.value_c == 0.0f, "an invalid calibrated reading carries no temperature");
}

static void test_calibration_round_trips_through_storage() {
    muse::CalibrationSet set;
    set.channels[static_cast<size_t>(muse::Channel::Rectal)] = sampleCal();
    std::strncpy(set.label, "A-ICE-2026-12", sizeof(set.label) - 1);

    uint8_t blob[muse::kCalBlobSize];
    CHECK(muse::serializeCalibration(set, blob, sizeof(blob)), "the set serialises");
    CHECK(!muse::serializeCalibration(set, blob, muse::kCalBlobSize - 1),
          "a short buffer is refused rather than overrun");

    muse::CalibrationSet back;
    CHECK(muse::deserializeCalibration(blob, sizeof(blob), back), "the bytes parse again");
    const muse::ChannelCal &r = back.channels[static_cast<size_t>(muse::Channel::Rectal)];
    CHECK(r.enabled, "the enabled flag survives");
    CHECK(r.a == sampleCal().a && r.b == sampleCal().b && r.c == sampleCal().c,
          "the coefficients survive bit for bit");
    CHECK(r.t_min_c == 0.0f && r.t_max_c == 45.0f, "the span survives");
    CHECK(std::strcmp(back.label, "A-ICE-2026-12") == 0, "the label survives");
    CHECK(!back.channels[static_cast<size_t>(muse::Channel::Plate)].enabled,
          "an untouched channel stays disabled");

    // A blank or half-written record must not half-apply.
    uint8_t blank[muse::kCalBlobSize];
    std::memset(blank, 0, sizeof(blank));
    muse::CalibrationSet untouched;
    untouched.channels[0] = sampleCal();
    CHECK(!muse::deserializeCalibration(blank, sizeof(blank), untouched),
          "an empty record is refused");
    CHECK(untouched.channels[0].enabled,
          "a refused record leaves the caller's set alone");

    uint8_t corrupt[muse::kCalBlobSize];
    std::memcpy(corrupt, blob, sizeof(corrupt));
    corrupt[20] ^= 0xFF;  // flip a coefficient bit, leave the CRC alone
    CHECK(!muse::deserializeCalibration(corrupt, sizeof(corrupt), back),
          "a flipped bit is caught by the CRC");

    uint8_t wrong_version[muse::kCalBlobSize];
    std::memcpy(wrong_version, blob, sizeof(wrong_version));
    wrong_version[4] = 99;
    CHECK(!muse::deserializeCalibration(wrong_version, sizeof(wrong_version), back),
          "a record from another firmware version is refused");

    uint8_t wrong_magic[muse::kCalBlobSize];
    std::memcpy(wrong_magic, blob, sizeof(wrong_magic));
    wrong_magic[0] ^= 0xFF;
    CHECK(!muse::deserializeCalibration(wrong_magic, sizeof(wrong_magic), back),
          "a record with the wrong magic is refused");

    // A record whose coefficients are unusable is refused whole, so a bad save
    // cannot come back after a reset and blind a channel.
    muse::CalibrationSet bad;
    bad.channels[1] = sampleCal();
    bad.channels[1].t_max_c = bad.channels[1].t_min_c;
    uint8_t bad_blob[muse::kCalBlobSize];
    muse::serializeCalibration(bad, bad_blob, sizeof(bad_blob));
    CHECK(!muse::deserializeCalibration(bad_blob, sizeof(bad_blob), back),
          "a stored record that fails the sanity check is rejected");
}

// A byte store that can be told to drop a write, so the readback can be shown
// to catch a save that did not stick.
class FakeStore {
 public:
    uint8_t read(size_t index) { return index < sizeof(bytes_) ? bytes_[index] : 0; }
    void write(size_t index, uint8_t value) {
        if (jammed_ || index == stuck_index_) return;  // never takes a write
        if (index < sizeof(bytes_)) bytes_[index] = value;
    }
    void jamByte(size_t index) { stuck_index_ = index; }
    void jamEverything() { jammed_ = true; }
    void corruptByte(size_t index) { bytes_[index] ^= 0xFF; }

 private:
    uint8_t bytes_[muse::kCalBlobSize] = {0};
    size_t stuck_index_ = static_cast<size_t>(-1);
    bool jammed_ = false;
};

// The fault in 16d998dc: a pending calibration was acknowledged when an
// unrelated heartbeat arrived, so a calibration that never reached the board
// looked stored. Here only a verified readback may be acknowledged.
static void test_save_is_acknowledged_only_after_readback() {
    muse::CalibrationSet set;
    set.channels[static_cast<size_t>(muse::Channel::Rectal)] = sampleCal();
    std::strncpy(set.label, "A-ICE", sizeof(set.label) - 1);

    FakeStore good;
    CHECK(muse::saveCalibration(good, set), "a save that sticks is acknowledged");

    muse::CalibrationSet back;
    CHECK(muse::loadCalibration(good, back), "and loads again afterwards");
    CHECK(back.channels[static_cast<size_t>(muse::Channel::Rectal)].enabled,
          "with the channel still enabled");
    CHECK(std::strcmp(back.label, "A-ICE") == 0, "and the label intact");

    // A single byte that refuses to take the write must sink the whole save.
    // The byte has to be one the record actually changes: the store starts out
    // all zeroes, so jamming a byte that was going to be written as zero proves
    // nothing. Byte 52 sits in the rectal channel's first coefficient.
    FakeStore jammed;
    jammed.jamByte(52);
    CHECK(!muse::saveCalibration(jammed, set),
          "a byte that does not stick is caught by the readback");

    // Even a jammed byte in the CRC itself, where the data would look right.
    FakeStore jammed_crc;
    jammed_crc.jamByte(muse::kCalBlobSize - 1);
    CHECK(!muse::saveCalibration(jammed_crc, set), "a jammed CRC byte is caught too");

    // An empty store holds no record, and loading must not touch the caller's
    // set: a board that was never calibrated keeps whatever is in RAM.
    FakeStore empty;
    muse::CalibrationSet in_ram;
    in_ram.channels[0] = sampleCal();
    CHECK(!muse::loadCalibration(empty, in_ram), "an empty store reports no record");
    CHECK(in_ram.channels[0].enabled, "a failed load leaves RAM alone");

    // The nastiest case, and the reason the readback is compared byte for byte
    // rather than only re-parsed: a store that has an older calibration on it
    // and accepts no new writes. The bytes read back are a perfectly valid
    // record, with a correct CRC, so parsing alone says the save worked. It did
    // not, and the board would then be using someone else's coefficients under
    // the new label.
    FakeStore stale;
    muse::CalibrationSet older;
    older.channels[static_cast<size_t>(muse::Channel::Plate)] = sampleCal();
    std::strncpy(older.label, "OLD", sizeof(older.label) - 1);
    CHECK(muse::saveCalibration(stale, older), "the older record is stored first");
    stale.jamEverything();
    CHECK(!muse::saveCalibration(stale, set),
          "a store that keeps an older valid record reports the save as failed");
    muse::CalibrationSet what_is_there;
    CHECK(muse::loadCalibration(stale, what_is_there) &&
              std::strcmp(what_is_there.label, "OLD") == 0,
          "and what is on the board is still the older record");

    // A record that rots after it was written must not come back as valid.
    FakeStore rotted;
    CHECK(muse::saveCalibration(rotted, set), "saved first");
    rotted.corruptByte(52);
    muse::CalibrationSet after;
    CHECK(!muse::loadCalibration(rotted, after), "a corrupted record is refused on load");
}

static void test_calibration_protocol() {
    muse::Command command;
    CHECK(muse::parseCommand(
              "{\"cmd\":\"cal\",\"channel\":\"rectal\",\"enabled\":true,"
              "\"a\":1.1279e-3,\"b\":2.3429e-4,\"c\":8.7298e-8,\"min\":0,\"max\":45}",
              command),
          "a calibration command parses");
    CHECK(command.kind == muse::CommandKind::Cal, "it is a cal command");
    CHECK(std::strcmp(command.channel, "rectal") == 0, "the channel name is carried");
    CHECK(command.has_enabled && command.enabled, "enabled true is carried");
    CHECK(command.has_a && command.has_b && command.has_c, "all three coefficients arrive");
    CHECK_NEAR(command.c, 8.7298e-8f, 1e-12f, "the exponent survives the parser");
    CHECK(command.has_min && command.has_max, "the span arrives");
    CHECK_NEAR(command.max_c, 45.0f, 1e-6f, "the span maximum is right");

    muse::Command floor_cmd;
    CHECK(muse::parseCommand("{\"cmd\":\"rectalfloor\",\"value\":15}", floor_cmd) &&
              floor_cmd.kind == muse::CommandKind::RectalFloor && floor_cmd.has_value,
          "the core floor command parses");
    CHECK_NEAR(floor_cmd.value, 15.0f, 1e-6f, "with its value");

    muse::Command outer;
    CHECK(muse::parseCommand("{\"cmd\":\"outer\",\"kp\":0.8,\"ki\":0.004}", outer) &&
              outer.kind == muse::CommandKind::OuterGains,
          "the outer gains command parses");
    CHECK(outer.has_kp && outer.has_ki && !outer.has_kd,
          "only the gains that were sent are marked present");
    CHECK_NEAR(outer.ki, 0.004f, 1e-9f, "a small integral gain survives the parser");

    muse::Command cascade;
    CHECK(muse::parseCommand("{\"cmd\":\"mode\",\"value\":\"cascade\"}", cascade) &&
              cascade.kind == muse::CommandKind::Mode &&
              std::strcmp(cascade.text, "cascade") == 0,
          "cascade mode can be selected");
    CHECK(std::strcmp(Controller::modeName(Mode::Cascade), "cascade") == 0,
          "and it has a name in the status line");
    CHECK(std::strcmp(Controller::blockName(Block::RectalInvalid), "rectal_invalid") == 0,
          "the new blocks have names too");
    CHECK(std::strcmp(Controller::blockName(Block::RectalStale), "rectal_stale") == 0,
          "both of them");

    muse::Command off;
    CHECK(muse::parseCommand("{\"cmd\":\"cal\",\"channel\":\"plate\",\"enabled\":false}", off),
          "disabling parses");
    CHECK(off.has_enabled && !off.enabled, "enabled false is carried, not skipped");

    muse::Command save;
    CHECK(muse::parseCommand("{\"cmd\":\"calsave\",\"label\":\"A-ICE\"}", save),
          "calsave parses");
    CHECK(save.kind == muse::CommandKind::CalSave, "it is a calsave");
    CHECK(std::strcmp(save.text, "A-ICE") == 0, "the label is carried");

    muse::Command load;
    CHECK(muse::parseCommand("{\"cmd\":\"calload\"}", load) &&
              load.kind == muse::CommandKind::CalLoad, "calload parses");
    muse::Command get;
    CHECK(muse::parseCommand("{\"cmd\":\"calget\"}", get) &&
              get.kind == muse::CommandKind::CalGet, "calget parses");

    CHECK(muse::channelFromName("coolant_in") == muse::Channel::CoolantIn,
          "channel names map");
    CHECK(muse::channelFromName("nonsense") == muse::Channel::Count,
          "an unknown channel is not silently channel zero");
    CHECK(muse::channelFromName(nullptr) == muse::Channel::Count, "a missing name is rejected");

    char buf[256];
    const size_t written = muse::formatCalibration(buf, sizeof(buf), muse::Channel::Rectal,
                                                   sampleCal(), "A-ICE", false);
    const std::string line(buf, written);
    CHECK(line.find("\"channel\":\"rectal\"") != std::string::npos, "the channel is reported");
    CHECK(line.find("\"enabled\":true") != std::string::npos, "the flag is reported");
    CHECK(line.find("\"stored\":false") != std::string::npos,
          "RAM differing from storage is reported, not hidden");
    // %f would print 8.7e-8 as 0.000000, so the exponent has to be there, and
    // nine significant digits let a float round-trip back exactly.
    CHECK(line.find("e-08") != std::string::npos, "the small coefficient keeps its exponent");
    CHECK(line.find("\"c\":8.729") != std::string::npos,
          "the coefficient is printed, not rounded away to zero");
    float echoed = 0.0f;
    const size_t at = line.find("\"c\":");
    CHECK(at != std::string::npos &&
              std::sscanf(line.c_str() + at + 4, "%f", &echoed) == 1 &&
              echoed == sampleCal().c,
          "the printed coefficient parses back to the same float");
    CHECK(written < sizeof(buf) - 1, "the calibration line fits in the buffer");
}


// A core measurement that is valid and fresh at `now`.
static Measurement core(float celsius, uint32_t now) {
    return Measurement{celsius, true, now};
}

static void test_cascade_will_not_arm_without_a_core_floor() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.plate_min_c = 10.0f;
    limits.plate_max_c = 40.0f;
    c.setLimits(limits);
    c.setMode(Mode::Cascade);

    CHECK(!c.arm(core(37.0f, 0), 0),
          "cascade mode refuses to arm while no core floor is set");

    // The same board arms happily in plate mode: the floor is a requirement of
    // regulating an animal, not of running the hardware.
    c.setMode(Mode::Pid);
    CHECK(c.arm(core(37.0f, 0), 0), "plate mode arms without a floor");

    c.stop();
    limits.rectal_min_c = 15.0f;
    c.setLimits(limits);
    c.setMode(Mode::Cascade);
    CHECK(c.arm(core(37.0f, 0), 0), "with a floor set, cascade mode arms");
}

static void test_cascade_requires_a_live_core_measurement() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.plate_min_c = 10.0f;
    limits.plate_max_c = 40.0f;
    limits.rectal_min_c = 15.0f;
    limits.max_age_ms = 1000;
    c.setLimits(limits);
    c.setMode(Mode::Cascade);
    CHECK(c.arm(core(25.0f, 0), 0), "armed");
    c.setSetpoint(33.0f);

    // Regulating normally first, so the later blocks are not just the initial state.
    c.update(100, core(25.0f, 100), core(37.0f, 100));
    CHECK(c.block() == Block::None, "a live pair regulates");

    const Measurement faulty{0.0f, false, 200};
    c.update(200, core(25.0f, 200), faulty);
    CHECK(c.block() == Block::RectalInvalid, "a faulty core measurement blocks");
    CHECK(c.output() == 0.0f, "and the output is zero in the same step");

    // Stale rather than faulty: the number is fine, nobody has sent a new one.
    c.update(300, core(25.0f, 300), core(37.0f, 300));
    CHECK(c.block() == Block::None, "recovers when the measurement comes back");
    c.update(2000, core(25.0f, 2000), core(37.0f, 300));
    CHECK(c.block() == Block::RectalStale, "an old core measurement blocks");

    // The two-argument form offers no core reading at all, so in cascade mode
    // it must block rather than carry on with whatever was last seen.
    c.update(2100, core(25.0f, 2100), core(37.0f, 2100));
    CHECK(c.block() == Block::None, "regulating again");
    c.update(2200, core(25.0f, 2200));
    CHECK(c.block() == Block::RectalInvalid,
          "calling the plate-only form in cascade mode blocks");
}

static void test_cascade_drives_the_plate_setpoint_within_the_envelope() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.plate_min_c = 10.0f;
    limits.plate_max_c = 40.0f;
    limits.rectal_min_c = 15.0f;
    limits.max_percent = 20.0f;
    c.setLimits(limits);
    c.setOuterGains(muse::PidGains{2.0f, 0.0f, 0.0f});
    c.setMode(Mode::Cascade);
    CHECK(c.arm(core(30.0f, 0), 0), "armed");
    c.setSetpoint(33.0f);  // the core target

    // Core above target: the plate must be sent below the target to cool it.
    c.update(100, core(33.0f, 100), core(37.0f, 100));
    CHECK(c.plateSetpoint() < 33.0f,
          "a core above target drives the plate setpoint below the target");

    // Core below target: the plate must be sent above the target.
    c.update(200, core(33.0f, 200), core(30.0f, 200));
    CHECK(c.plateSetpoint() > 33.0f,
          "a core below target drives the plate setpoint above the target");

    // The envelope bounds the derived setpoint. With a core far above target
    // and a gain of 2, the raw demand would be 33 - 2*20 = -7 degrees.
    c.update(300, core(33.0f, 300), core(53.0f, 300));
    CHECK(c.plateSetpoint() >= limits.plate_min_c,
          "the derived setpoint never leaves the plate envelope");
    CHECK_NEAR(c.plateSetpoint(), limits.plate_min_c, 1e-3f,
               "and it sits exactly on the floor of the envelope");

    // Outside cascade mode the plate setpoint is simply the setpoint.
    c.setMode(Mode::Pid);
    c.setSetpoint(28.0f);
    c.update(400, core(30.0f, 400), core(37.0f, 400));
    CHECK_NEAR(c.plateSetpoint(), 28.0f, 1e-6f,
               "in plate mode the plate setpoint is the setpoint");
}

// The rule the old firmware lost: the profile carried a rectal_override_target
// that never reached the board, so the limit lived only in the GUI's idea of
// what the board was doing.
static void test_core_floor_stops_cooling_but_allows_warming() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.plate_min_c = 0.0f;
    limits.plate_max_c = 40.0f;
    limits.rectal_min_c = 15.0f;
    limits.max_percent = 20.0f;
    c.setLimits(limits);
    c.setMode(Mode::Manual);
    CHECK(c.arm(core(20.0f, 0), 0), "armed in manual mode");

    // Above the floor, cooling is allowed.
    c.setManualPercent(-10.0f);
    c.update(100, core(20.0f, 100), core(20.0f, 100));
    CHECK_NEAR(c.output(), -10.0f, 1e-6f, "above the floor the output cools");
    CHECK(!c.floorActive(), "and the floor is reported as not holding");

    // Below the floor, the same command is refused.
    c.update(200, core(20.0f, 200), core(14.0f, 200));
    CHECK(c.output() == 0.0f, "below the floor cooling is refused");
    CHECK(c.floorActive(), "and the floor is reported as holding");
    CHECK(c.block() == Block::None,
          "the floor is a clamp, not a block: the system is still running");

    // Warming below the floor is exactly what should still be possible.
    c.setManualPercent(10.0f);
    c.update(300, core(20.0f, 300), core(14.0f, 300));
    CHECK_NEAR(c.output(), 10.0f, 1e-6f, "warming is still allowed below the floor");
    CHECK(c.floorActive(), "the floor is still reported while the core is low");

    // With no floor set, nothing is clamped. A board that was never told a
    // floor must not pretend to have one.
    Controller unset;
    unset.reset(0);
    Limits no_floor = limits;
    no_floor.rectal_min_c = muse::kRectalFloorOff;
    unset.setLimits(no_floor);
    unset.setMode(Mode::Manual);
    CHECK(unset.arm(core(20.0f, 0), 0), "armed");
    unset.setManualPercent(-10.0f);
    unset.update(100, core(20.0f, 100), core(-40.0f, 100));
    CHECK_NEAR(unset.output(), -10.0f, 1e-6f, "without a floor nothing is clamped");
    CHECK(!unset.floorActive(), "and nothing is reported as holding");

    // An unusable core reading cannot hold the floor, and must not silently
    // look as though it is protecting anything.
    Controller faulty;
    faulty.reset(0);
    faulty.setLimits(limits);
    faulty.setMode(Mode::Manual);
    CHECK(faulty.arm(core(20.0f, 0), 0), "armed");
    faulty.setManualPercent(-10.0f);
    faulty.update(100, core(20.0f, 100), Measurement{14.0f, false, 100});
    CHECK(!faulty.floorActive(),
          "a faulty core reading does not report the floor as protecting");
    CHECK_NEAR(faulty.output(), -10.0f, 1e-6f,
               "and it cannot clamp on a number it does not trust");
}

static void test_core_floor_unwinds_the_integrators() {
    Controller c;
    c.reset(0);
    Limits limits;
    limits.plate_min_c = 0.0f;
    limits.plate_max_c = 40.0f;
    limits.rectal_min_c = 15.0f;
    limits.max_percent = 20.0f;
    c.setLimits(limits);
    // Gentle gains and a small error on purpose: with a large error the
    // proportional term alone saturates, conditional integration holds the
    // integrator at zero, and the test would pass without proving anything.
    c.setGains(muse::PidGains{0.2f, 2.0f, 0.0f});
    c.setMode(Mode::Pid);
    CHECK(c.arm(core(30.0f, 0), 0), "armed");
    c.setSetpoint(28.0f);  // two degrees of cooling demand

    uint32_t now = 0;
    for (int i = 0; i < 20; ++i) {
        now += 100;
        c.update(now, core(30.0f, now), core(20.0f, now));
    }
    CHECK(c.output() < 0.0f, "the loop is cooling hard");
    CHECK(c.integral() < 0.0f, "and the integrator has wound negative");

    // The core drops below the floor. Cooling stops, and the integrator must
    // not stay wound negative: the moment the core recovers, a wound-up
    // integrator would dump the stored demand straight back into cooling.
    now += 100;
    c.update(now, core(30.0f, now), core(14.0f, now));
    CHECK(c.output() == 0.0f, "cooling stops at the floor");
    CHECK(c.integral() >= 0.0f, "and the integrator is not left wound toward cooling");
}

int main() {
    test_boot_is_stopped();
    test_arm_requires_usable_measurement();
    test_block_does_not_freeze_the_measurement_chain();
    test_stop_is_immediate_and_sticky();
    test_limit_applies_after_everything_else();
    test_all_active_blocks_are_reported();
    test_heartbeat_blocks_only_when_required();
    test_sign_convention();
    test_integral_does_not_wind_up();
    test_thermistor_validity();
    test_reference_monitor();
    test_reference_blocks_the_output();
    test_envelope_is_adjustable_within_absolute_limits();
    test_operator_envelope_clamps_direction_instead_of_stopping();
    test_the_core_floor_cannot_be_set_below_the_animal_limit();
    test_outer_derivative_reaches_the_plate_setpoint();
    test_protocol_parsing();
    test_status_reports_what_the_operator_needs();
    test_calibration_rejects_nonsense();
    test_calibration_never_extrapolates();
    test_calibrated_channel_reads_through_the_fit();
    test_calibration_round_trips_through_storage();
    test_save_is_acknowledged_only_after_readback();
    test_calibration_protocol();
    test_cascade_will_not_arm_without_a_core_floor();
    test_cascade_requires_a_live_core_measurement();
    test_cascade_drives_the_plate_setpoint_within_the_envelope();
    test_core_floor_stops_cooling_but_allows_warming();
    test_core_floor_unwinds_the_integrators();

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
