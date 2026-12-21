// Musehypothermi – minimal regulation firmware for Arduino Uno R4 Minima.
//
// Scope on purpose: four temperature channels, one regulator on the plate, one
// PWM output with direction, a JSON line protocol, and stored sensor
// calibration. No profiles and no breathing monitor: those come back only after
// this layer has been measured on the bench.
//
// Build:  arduino-cli compile --fqbn arduino:renesas_uno:minima firmware/muse_min
// Upload: arduino-cli upload  --fqbn arduino:renesas_uno:minima -p <PORT> firmware/muse_min

#include <Arduino.h>
#include <EEPROM.h>
#include <pwm.h>
#include <string.h>

#include "src/calibration.h"
#include "src/control.h"
#include "src/protocol.h"
#include "src/reference.h"
#include "src/thermistor.h"


// --- Wiring ---------------------------------------------------------------
// Confirm every one of these against the actual board before driving power.
static constexpr uint8_t kPlatePin = A1;
static constexpr uint8_t kRectalPin = A2;
static constexpr uint8_t kCoolantInPin = A3;   // coolant into the cold side
static constexpr uint8_t kCoolantOutPin = A4;  // coolant out of the cold side
static constexpr uint8_t kReferencePin = A5;   // resistor divider, see src/reference.h
static constexpr uint8_t kPwmPin = D6;      // DRI0041 enable / speed
static constexpr uint8_t kDirPinIn3 = 4;    // H-bridge direction
static constexpr uint8_t kDirPinIn4 = 5;
static constexpr float kPwmFrequencyHz = 500.0f;

// Set to 1 to run a plain thermal model instead of reading the ADC, so the
// protocol and the control core can be exercised without hardware.
#ifndef MUSE_SIMULATE
#define MUSE_SIMULATE 0
#endif

static constexpr uint32_t kControlPeriodMs = 100;
static constexpr uint32_t kSensorPeriodMs = 100;

static muse::Controller controller;
static muse::ThermistorConfig thermistor;

// Sensor calibration lives in RAM and is applied on every reading. Storage is
// only a place to keep it across a reset, so `calibrationStored` tracks whether
// the two agree. They differ from the moment a coefficient is changed until a
// save has been written and read back, and the status says so.
static muse::CalibrationSet calibration;
static bool calibrationStored = false;
static PwmOut plantPwm(kPwmPin);

static muse::Measurement plate;
static muse::Measurement rectal;
static muse::Measurement coolantIn;
static muse::Measurement coolantOut;
static int plateRaw = -1;
static int rectalRaw = -1;
static int coolantInRaw = -1;
static int coolantOutRaw = -1;

// Disabled until the divider is wired: enable it with {"cmd":"refmon","value":<raw>}.
static muse::ReferenceConfig referenceConfig;
static muse::ReferenceState referenceState = muse::ReferenceState::Unknown;
static int referenceRaw = -1;

static uint32_t lastSensorMs = 0;
static uint32_t lastControlMs = 0;
static uint32_t lastStreamMs = 0;
static uint32_t streamPeriodMs = 0;  // 0 = streaming off

static char line[192];
static size_t lineLen = 0;
static char out[1024];

#if MUSE_SIMULATE
static float simPlateC = 22.0f;
static float simRectalC = 37.0f;
#endif

static void emit(size_t written) {
    if (written == 0) return;
    Serial.write(out, written);
    Serial.write('\n');
}

static void applyOutput(float percent) {
    // The controller already decided sign and magnitude. This function only
    // translates to pins; it never clamps, scales or second-guesses.
    if (percent > 0.0f) {
        digitalWrite(kDirPinIn4, LOW);
        digitalWrite(kDirPinIn3, HIGH);
    } else if (percent < 0.0f) {
        digitalWrite(kDirPinIn3, LOW);
        digitalWrite(kDirPinIn4, HIGH);
    } else {
        digitalWrite(kDirPinIn3, LOW);
        digitalWrite(kDirPinIn4, LOW);
    }

    float magnitude = percent < 0.0f ? -percent : percent;
    if (magnitude > 100.0f) magnitude = 100.0f;
    plantPwm.pulse_perc(magnitude);
}

static void readSensors(uint32_t now) {
#if MUSE_SIMULATE
    const float power_w = controller.output() / 100.0f * 120.0f;
    const float dt = 0.1f;
    simPlateC += (power_w - 0.01f * (simPlateC - 22.0f)) * dt / (0.3f * 900.0f);
    simRectalC += (0.02f * (simPlateC - simRectalC) + 0.1f) * dt / (0.03f * 3470.0f);
    plateRaw = -1;
    rectalRaw = -1;
    plate = muse::Measurement{simPlateC, true, now};
    rectal = muse::Measurement{simRectalC, true, now};
    coolantIn = muse::Measurement{20.0f, true, now};
    coolantOut = muse::Measurement{20.5f, true, now};
#else
    plateRaw = analogRead(kPlatePin);
    rectalRaw = analogRead(kRectalPin);
    const muse::Measurement newPlate = muse::readThermistor(
        thermistor, calibration.channels[static_cast<size_t>(muse::Channel::Plate)],
        plateRaw, now);
    const muse::Measurement newRectal = muse::readThermistor(
        thermistor, calibration.channels[static_cast<size_t>(muse::Channel::Rectal)],
        rectalRaw, now);

    // An invalid reading does not overwrite the last good value's timestamp:
    // the age of the newest valid measurement is what the blocking logic uses.
    if (newPlate.valid) plate = newPlate;
    else plate.valid = false;
    if (newRectal.valid) rectal = newRectal;
    else rectal.valid = false;

    coolantInRaw = analogRead(kCoolantInPin);
    coolantOutRaw = analogRead(kCoolantOutPin);
    coolantIn = muse::readThermistor(
        thermistor, calibration.channels[static_cast<size_t>(muse::Channel::CoolantIn)],
        coolantInRaw, now);
    coolantOut = muse::readThermistor(
        thermistor, calibration.channels[static_cast<size_t>(muse::Channel::CoolantOut)],
        coolantOutRaw, now);

    referenceRaw = analogRead(kReferencePin);
    referenceState = muse::checkReference(referenceConfig, referenceRaw);
    controller.setReferenceOk(referenceState != muse::ReferenceState::OutOfWindow);
#endif
}

static void sendStatus(uint32_t now) {
    muse::Snapshot snapshot;
    snapshot.uptime_ms = now;
    snapshot.plate = plate;
    snapshot.rectal = rectal;
    snapshot.plate_raw = plateRaw;
    snapshot.rectal_raw = rectalRaw;
    snapshot.plate_age_ms = now - plate.stamp_ms;
    snapshot.rectal_age_ms = now - rectal.stamp_ms;
    snapshot.coolant_in = coolantIn;
    snapshot.coolant_out = coolantOut;
    snapshot.coolant_in_raw = coolantInRaw;
    snapshot.coolant_out_raw = coolantOutRaw;
    snapshot.calibration_label = calibration.label[0] != '\0' ? calibration.label : "none";
    snapshot.plate_calibrated =
        calibration.channels[static_cast<size_t>(muse::Channel::Plate)].enabled;
    snapshot.rectal_calibrated =
        calibration.channels[static_cast<size_t>(muse::Channel::Rectal)].enabled;
    snapshot.reference = referenceState;
    snapshot.reference_raw = referenceRaw;
    snapshot.reference_expected_raw = referenceConfig.expected_raw;
    snapshot.simulated = MUSE_SIMULATE;
    emit(muse::formatStatus(out, sizeof(out), controller, snapshot));
}


// --- Calibration storage --------------------------------------------------
// The record sits at the start of the emulated EEPROM. Writes happen only on
// an explicit calsave, because the R4 emulates its EEPROM in data flash and
// every write costs an erase cycle.
static constexpr int kCalEepromAddr = 0;

static void emitCalibration(muse::Channel channel) {
    emit(muse::formatCalibration(out, sizeof(out), channel,
                                 calibration.channels[static_cast<size_t>(channel)],
                                 calibration.label, calibrationStored));
}

// The board's EEPROM as a byte store. The R4 emulates it in data flash, so
// writes cost erase cycles and happen only on an explicit calsave.
struct EepromStore {
    uint8_t read(size_t index) {
        return EEPROM.read(kCalEepromAddr + static_cast<int>(index));
    }
    void write(size_t index, uint8_t value) {
        EEPROM.write(kCalEepromAddr + static_cast<int>(index), value);
    }
};

static EepromStore eepromStore;

static void handleLine(uint32_t now) {
    muse::Command command;
    if (!muse::parseCommand(line, command)) {
        emit(muse::formatAck(out, sizeof(out), "?", false, "parse_error"));
        return;
    }

    switch (command.kind) {
        case muse::CommandKind::Status:
            sendStatus(now);
            return;

        case muse::CommandKind::Hello:
            emit(muse::formatEvent(out, sizeof(out), "hello", muse::kFirmwareVersion));
            return;

        case muse::CommandKind::Ping:
            controller.heartbeat(now);
            emit(muse::formatAck(out, sizeof(out), "ping", true, ""));
            return;

        case muse::CommandKind::Arm: {
            // Two different refusals, so the reason has to say which. An ack
            // that blames the plate while the real problem is a missing core
            // floor sends the operator looking at the wrong thing.
            const bool needs_floor =
                controller.mode() == muse::Mode::Cascade &&
                !(controller.limits().rectal_min_c > muse::kRectalFloorOff);
            const bool ok = !needs_floor && controller.arm(plate, now);
            emit(muse::formatAck(out, sizeof(out), "arm", ok,
                                 ok ? ""
                                    : (needs_floor ? "no_rectal_floor_set"
                                                   : "plate_measurement_not_usable")));
            return;
        }

        case muse::CommandKind::Stop:
            controller.stop();
            applyOutput(0.0f);
            emit(muse::formatAck(out, sizeof(out), "stop", true, ""));
            return;

        case muse::CommandKind::Mode: {
            bool ok = true;
            if (strcmp(command.text, "pid") == 0) controller.setMode(muse::Mode::Pid);
            else if (strcmp(command.text, "manual") == 0) controller.setMode(muse::Mode::Manual);
            else if (strcmp(command.text, "cascade") == 0) controller.setMode(muse::Mode::Cascade);
            else if (strcmp(command.text, "off") == 0) controller.setMode(muse::Mode::Off);
            else ok = false;
            emit(muse::formatAck(out, sizeof(out), "mode", ok, ok ? command.text : "unknown_mode"));
            return;
        }

        case muse::CommandKind::Setpoint: {
            const bool ok = command.has_value && command.value >= 0.0f && command.value <= 45.0f;
            if (ok) controller.setSetpoint(command.value);
            emit(muse::formatAck(out, sizeof(out), "setpoint", ok, ok ? "" : "out_of_range"));
            return;
        }

        case muse::CommandKind::Manual: {
            const bool ok = command.has_value;
            if (ok) controller.setManualPercent(command.value);
            emit(muse::formatAck(out, sizeof(out), "manual", ok, ok ? "" : "missing_value"));
            return;
        }

        case muse::CommandKind::Limit: {
            const bool ok = command.has_value && command.value >= 0.0f && command.value <= 100.0f;
            if (ok) {
                muse::Limits limits = controller.limits();
                limits.max_percent = command.value;
                controller.setLimits(limits);
            }
            emit(muse::formatAck(out, sizeof(out), "limit", ok, ok ? "" : "out_of_range"));
            return;
        }

        case muse::CommandKind::Envelope: {
            // Operating envelope on the plate. The default floor of 5 C is an
            // animal limit; a bench run without one may lower it. The absolute
            // limits in control.h always win.
            if (!command.has_min && !command.has_max) {
                emit(muse::formatAck(out, sizeof(out), "envelope", false, "missing_min_max"));
                return;
            }
            muse::Limits limits = controller.limits();
            if (command.has_min) limits.plate_min_c = command.min_c;
            if (command.has_max) limits.plate_max_c = command.max_c;
            controller.setLimits(limits);
            emit(muse::formatAck(out, sizeof(out), "envelope", true, ""));
            return;
        }

        case muse::CommandKind::RefMon: {
            // value = the raw code the divider gives with a good reference.
            // 0 disables the monitor, which then reports unknown.
            const bool ok = command.has_value && command.value >= 0.0f &&
                            command.value <= 16383.0f;
            if (ok) {
                referenceConfig.expected_raw = static_cast<uint16_t>(command.value);
                referenceConfig.enabled = command.value > 0.0f;
                if (!referenceConfig.enabled) {
                    referenceState = muse::ReferenceState::Unknown;
                    controller.setReferenceOk(true);
                }
            }
            emit(muse::formatAck(out, sizeof(out), "refmon", ok, ok ? "" : "out_of_range"));
            return;
        }

        case muse::CommandKind::RectalFloor: {
            // A value at or below the sentinel turns the floor off again. That
            // has to be possible for bench work, where there is no animal and
            // the rectal probe may be sitting in ice water.
            if (!command.has_value) {
                emit(muse::formatAck(out, sizeof(out), "rectalfloor", false, "missing_value"));
                return;
            }
            const bool ok = command.value <= muse::kRectalFloorOff ||
                            (command.value >= 0.0f && command.value <= 45.0f);
            if (ok) {
                muse::Limits limits = controller.limits();
                limits.rectal_min_c = command.value <= muse::kRectalFloorOff
                                          ? muse::kRectalFloorOff
                                          : command.value;
                controller.setLimits(limits);
            }
            emit(muse::formatAck(out, sizeof(out), "rectalfloor", ok, ok ? "" : "out_of_range"));
            return;
        }

        case muse::CommandKind::OuterGains: {
            muse::PidGains gains = controller.outerGains();
            if (command.has_kp) gains.kp = command.kp;
            if (command.has_ki) gains.ki = command.ki;
            if (command.has_kd) gains.kd = command.kd;
            controller.setOuterGains(gains);
            emit(muse::formatAck(out, sizeof(out), "outer", true, ""));
            return;
        }

        case muse::CommandKind::Gains: {
            muse::PidGains gains = controller.gains();
            if (command.has_kp) gains.kp = command.kp;
            if (command.has_ki) gains.ki = command.ki;
            if (command.has_kd) gains.kd = command.kd;
            controller.setGains(gains);
            emit(muse::formatAck(out, sizeof(out), "gains", true, ""));
            return;
        }

        case muse::CommandKind::Stream: {
            const bool ok = command.has_value && command.value >= 0.0f && command.value <= 20.0f;
            if (ok) {
                streamPeriodMs = command.value > 0.0f
                                     ? static_cast<uint32_t>(1000.0f / command.value)
                                     : 0;
            }
            emit(muse::formatAck(out, sizeof(out), "stream", ok, ok ? "" : "out_of_range"));
            return;
        }

        case muse::CommandKind::Cal: {
            const muse::Channel channel = muse::channelFromName(command.channel);
            if (channel == muse::Channel::Count) {
                emit(muse::formatAck(out, sizeof(out), "cal", false, "unknown_channel"));
                return;
            }

            muse::ChannelCal candidate =
                calibration.channels[static_cast<size_t>(channel)];
            if (command.has_enabled) candidate.enabled = command.enabled;
            if (command.has_a) candidate.a = command.a;
            if (command.has_b) candidate.b = command.b;
            if (command.has_c) candidate.c = command.c;
            if (command.has_min) candidate.t_min_c = command.min_c;
            if (command.has_max) candidate.t_max_c = command.max_c;

            // Enabling a curve takes all five numbers in the same command, so a
            // half-specified calibration can never go live.
            if (candidate.enabled &&
                !(command.has_a && command.has_b && command.has_c &&
                  command.has_min && command.has_max) &&
                !calibration.channels[static_cast<size_t>(channel)].enabled) {
                emit(muse::formatAck(out, sizeof(out), "cal", false, "incomplete"));
                return;
            }
            if (!muse::calIsSane(candidate)) {
                emit(muse::formatAck(out, sizeof(out), "cal", false, "unsound"));
                return;
            }

            calibration.channels[static_cast<size_t>(channel)] = candidate;
            calibrationStored = false;  // RAM now differs from storage
            emitCalibration(channel);
            emit(muse::formatAck(out, sizeof(out), "cal", true, ""));
            return;
        }

        case muse::CommandKind::CalSave: {
            if (command.text[0] != '\0') {
                strncpy(calibration.label, command.text, sizeof(calibration.label) - 1);
                calibration.label[sizeof(calibration.label) - 1] = '\0';
            }
            const bool verified = muse::saveCalibration(eepromStore, calibration);
            calibrationStored = verified;
            emit(muse::formatAck(out, sizeof(out), "calsave", verified,
                                 verified ? "" : "readback_failed"));
            return;
        }

        case muse::CommandKind::CalLoad: {
            const bool ok = muse::loadCalibration(eepromStore, calibration);
            calibrationStored = ok;
            if (ok) {
                for (size_t i = 0; i < muse::kChannelCount; ++i) {
                    emitCalibration(static_cast<muse::Channel>(i));
                }
            }
            emit(muse::formatAck(out, sizeof(out), "calload", ok, ok ? "" : "no_record"));
            return;
        }

        case muse::CommandKind::CalGet: {
            for (size_t i = 0; i < muse::kChannelCount; ++i) {
                emitCalibration(static_cast<muse::Channel>(i));
            }
            emit(muse::formatAck(out, sizeof(out), "calget", true, ""));
            return;
        }

        default:
            emit(muse::formatAck(out, sizeof(out), "?", false, "unknown_command"));
            return;
    }
}

void setup() {
    Serial.begin(115200);

    pinMode(kDirPinIn3, OUTPUT);
    pinMode(kDirPinIn4, OUTPUT);
    digitalWrite(kDirPinIn3, LOW);
    digitalWrite(kDirPinIn4, LOW);

    pinMode(kPwmPin, OUTPUT);
    plantPwm.begin(kPwmFrequencyHz, 0.0f);

#if !MUSE_SIMULATE
    analogReadResolution(14);
    // AR_EXTERNAL expects the 4.096 V reference to be wired to AREF. Without
    // it, switch to AR_DEFAULT and set thermistor.reference_v to 5.0.
    analogReference(AR_EXTERNAL);
#endif

    const uint32_t now = millis();
    controller.reset(now);
    lastSensorMs = now;
    lastControlMs = now;

    emit(muse::formatEvent(out, sizeof(out), "boot", muse::kFirmwareVersion));

    // A board with no stored calibration still reads temperatures, through the
    // physical beta model. The event says which of the two is in force, because
    // that is the difference between a calibrated reading and an estimate.
    calibrationStored = muse::loadCalibration(eepromStore, calibration);
    emit(muse::formatEvent(out, sizeof(out), "calibration",
                           calibrationStored ? calibration.label : "none"));
    readSensors(now);
}

void loop() {
    const uint32_t now = millis();

    while (Serial.available()) {
        const char c = static_cast<char>(Serial.read());
        if (c == '\n' || c == '\r') {
            if (lineLen > 0) {
                line[lineLen] = '\0';
                handleLine(now);
                lineLen = 0;
            }
        } else if (lineLen + 1 < sizeof(line)) {
            line[lineLen++] = c;
        } else {
            lineLen = 0;  // overlong line: drop it rather than split a command
            emit(muse::formatAck(out, sizeof(out), "?", false, "line_too_long"));
        }
    }

    if (now - lastSensorMs >= kSensorPeriodMs) {
        lastSensorMs = now;
        readSensors(now);
    }

    if (now - lastControlMs >= kControlPeriodMs) {
        lastControlMs = now;
        applyOutput(controller.update(now, plate, rectal));
    }

    if (streamPeriodMs > 0 && now - lastStreamMs >= streamPeriodMs) {
        lastStreamMs = now;
        sendStatus(now);
    }
}
