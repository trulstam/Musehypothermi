// Musehypothermi – minimal regulation firmware for Arduino Uno R4 Minima.
//
// Scope on purpose: two temperature channels, one regulator on the plate, one
// PWM output with direction, and a JSON line protocol. No profiles, no EEPROM,
// no breathing monitor, no calibration tables. Those come back only after this
// layer has been measured on the bench.
//
// Build:  arduino-cli compile --fqbn arduino:renesas_uno:minima firmware/muse_min
// Upload: arduino-cli upload  --fqbn arduino:renesas_uno:minima -p <PORT> firmware/muse_min

#include <Arduino.h>
#include <pwm.h>
#include <string.h>

#include "src/control.h"
#include "src/protocol.h"
#include "src/thermistor.h"

// --- Wiring ---------------------------------------------------------------
// Confirm every one of these against the actual board before driving power.
static constexpr uint8_t kPlatePin = A1;
static constexpr uint8_t kRectalPin = A2;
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
static PwmOut plantPwm(kPwmPin);

static muse::Measurement plate;
static muse::Measurement rectal;
static int plateRaw = -1;
static int rectalRaw = -1;

static uint32_t lastSensorMs = 0;
static uint32_t lastControlMs = 0;
static uint32_t lastStreamMs = 0;
static uint32_t streamPeriodMs = 0;  // 0 = streaming off

static char line[192];
static size_t lineLen = 0;
static char out[768];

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
#else
    plateRaw = analogRead(kPlatePin);
    rectalRaw = analogRead(kRectalPin);
    const muse::Measurement newPlate = muse::readThermistor(thermistor, plateRaw, now);
    const muse::Measurement newRectal = muse::readThermistor(thermistor, rectalRaw, now);

    // An invalid reading does not overwrite the last good value's timestamp:
    // the age of the newest valid measurement is what the blocking logic uses.
    if (newPlate.valid) plate = newPlate;
    else plate.valid = false;
    if (newRectal.valid) rectal = newRectal;
    else rectal.valid = false;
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
    snapshot.simulated = MUSE_SIMULATE;
    emit(muse::formatStatus(out, sizeof(out), controller, snapshot));
}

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
            const bool ok = controller.arm(plate, now);
            emit(muse::formatAck(out, sizeof(out), "arm", ok,
                                 ok ? "" : "plate_measurement_not_usable"));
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
    readSensors(now);

    emit(muse::formatEvent(out, sizeof(out), "boot", muse::kFirmwareVersion));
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
        applyOutput(controller.update(now, plate));
    }

    if (streamPeriodMs > 0 && now - lastStreamMs >= streamPeriodMs) {
        lastStreamMs = now;
        sendStatus(now);
    }
}
