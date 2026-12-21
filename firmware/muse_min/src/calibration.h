// Per-channel sensor calibration, stored on the board and read back.
//
// Two rules follow from faults in the old firmware.
//
// First, a calibration carries the temperature range it was measured over, and
// a reading outside that range is reported invalid rather than extrapolated.
// The old applyCalibration() happily returned a number far outside the fitted
// span, and nothing downstream could tell.
//
// Second, nothing here acknowledges a write. The caller writes, reads the bytes
// back, and compares. The old handle_calibration_payload() acknowledged a
// pending calibration when an unrelated heartbeat arrived, so a calibration
// that never reached the board looked stored.
//
// The fit itself is done on the PC, where there is room for least squares and
// a plot to look at. The board only stores coefficients and applies them.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muse {

enum class Channel : uint8_t {
    Plate = 0,
    Rectal,
    CoolantIn,
    CoolantOut,
    Count,
};

constexpr size_t kChannelCount = static_cast<size_t>(Channel::Count);

// Returns Channel::Count when the name is not one of the four.
Channel channelFromName(const char *name);
const char *channelName(Channel channel);

// Steinhart-Hart over resistance: 1/T = a + b·ln(R) + c·ln(R)³, T in kelvin.
// With enabled false the physical beta model is used instead.
struct ChannelCal {
    bool enabled = false;
    float a = 0.0f;
    float b = 0.0f;
    float c = 0.0f;
    // The span the fit rests on. A reading outside it is invalid, not guessed.
    float t_min_c = 0.0f;
    float t_max_c = 0.0f;

    bool spanContains(float celsius) const {
        return celsius >= t_min_c && celsius <= t_max_c;
    }
};

// False when a coefficient is not finite, or the span is empty or inverted.
// A calibration that fails this is never stored and never applied.
bool calIsSane(const ChannelCal &cal);

// Converts resistance to celsius. ok is false when the coefficients produce
// nothing usable, or the result falls outside the calibrated span.
float calApply(const ChannelCal &cal, float resistance_ohm, bool &ok);

struct CalibrationSet {
    ChannelCal channels[kChannelCount];
    // Free-form label of the calibration run the coefficients came from, so a
    // log can say which measurements a number rests on.
    char label[16] = {0};
};

// Byte layout written to the board's storage. Magic and version let a later
// firmware recognise an older record instead of reading it as garbage; the
// CRC lets a reader tell an empty or half-written record from a good one.
constexpr uint32_t kCalMagic = 0x4D43414Cu;  // "MCAL"
constexpr uint16_t kCalVersion = 1;
constexpr size_t kCalBlobSize = 4 + 2 + 2 + 16 + kChannelCount * 24 + 4;

uint32_t crc32(const uint8_t *data, size_t length);

// Writes exactly kCalBlobSize bytes. Returns false only if the buffer is small.
bool serializeCalibration(const CalibrationSet &set, uint8_t *buf, size_t size);

// False when the magic, version, length or CRC does not match. `out` is left
// untouched in that case, so a corrupt record never half-applies.
bool deserializeCalibration(const uint8_t *buf, size_t size, CalibrationSet &out);

// Write, then read back, then parse what came back.
//
// `Store` is anything with `uint8_t read(size_t)` and `void write(size_t,
// uint8_t)`: the board's EEPROM, or a fake in the tests. A template rather than
// an interface, so the board pays no vtable for it.
//
// The return value is the only thing a caller may acknowledge on. In 16d998dc a
// pending calibration was acknowledged when an unrelated heartbeat arrived, so
// a calibration that never reached the board looked stored. Here the answer is
// true only when the bytes on the board parse back into a sound record.
template <typename Store>
bool saveCalibration(Store &store, const CalibrationSet &set) {
    uint8_t blob[kCalBlobSize];
    if (!serializeCalibration(set, blob, sizeof(blob))) {
        return false;
    }
    for (size_t i = 0; i < sizeof(blob); ++i) {
        store.write(i, blob[i]);
    }

    uint8_t readback[kCalBlobSize];
    for (size_t i = 0; i < sizeof(readback); ++i) {
        readback[i] = store.read(i);
    }
    for (size_t i = 0; i < sizeof(blob); ++i) {
        if (readback[i] != blob[i]) {
            return false;
        }
    }
    // Parse the bytes that are on the board, not the ones we meant to write, so
    // a record this firmware would later reject never counts as saved.
    CalibrationSet parsed;
    return deserializeCalibration(readback, sizeof(readback), parsed);
}

// Replaces `out` only when the stored record is complete and sound.
template <typename Store>
bool loadCalibration(Store &store, CalibrationSet &out) {
    uint8_t blob[kCalBlobSize];
    for (size_t i = 0; i < sizeof(blob); ++i) {
        blob[i] = store.read(i);
    }
    return deserializeCalibration(blob, sizeof(blob), out);
}

}  // namespace muse
