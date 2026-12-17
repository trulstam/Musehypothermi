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
    CHECK(written < sizeof(buf) - 1, "the status line fits in the buffer");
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
    test_protocol_parsing();
    test_status_reports_what_the_operator_needs();

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
