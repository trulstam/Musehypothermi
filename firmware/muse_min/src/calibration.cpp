#include "calibration.h"

#include <math.h>
#include <string.h>

namespace muse {
namespace {

const char *const kNames[kChannelCount] = {"plate", "rectal", "coolant_in", "coolant_out"};

void putU32(uint8_t *buf, uint32_t value) {
    buf[0] = static_cast<uint8_t>(value & 0xFF);
    buf[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
    buf[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
    buf[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

uint32_t getU32(const uint8_t *buf) {
    return static_cast<uint32_t>(buf[0]) | (static_cast<uint32_t>(buf[1]) << 8) |
           (static_cast<uint32_t>(buf[2]) << 16) | (static_cast<uint32_t>(buf[3]) << 24);
}

// Floats go over the wire as their bit pattern. Both ends are the same
// little-endian compiler on the same board, and a text form would cost
// precision for no gain.
void putF32(uint8_t *buf, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    putU32(buf, bits);
}

float getF32(const uint8_t *buf) {
    const uint32_t bits = getU32(buf);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

}  // namespace

Channel channelFromName(const char *name) {
    if (name == nullptr) {
        return Channel::Count;
    }
    for (size_t i = 0; i < kChannelCount; ++i) {
        if (strcmp(name, kNames[i]) == 0) {
            return static_cast<Channel>(i);
        }
    }
    return Channel::Count;
}

const char *channelName(Channel channel) {
    const size_t index = static_cast<size_t>(channel);
    return index < kChannelCount ? kNames[index] : "unknown";
}

bool calIsSane(const ChannelCal &cal) {
    if (!cal.enabled) {
        return true;  // a disabled entry carries no claim to check
    }
    if (!isfinite(cal.a) || !isfinite(cal.b) || !isfinite(cal.c)) {
        return false;
    }
    if (!isfinite(cal.t_min_c) || !isfinite(cal.t_max_c)) {
        return false;
    }
    if (!(cal.t_max_c > cal.t_min_c)) {
        return false;  // an empty or inverted span would reject every reading
    }
    if (cal.b == 0.0f && cal.c == 0.0f) {
        return false;  // no dependence on resistance at all
    }
    return true;
}

float calApply(const ChannelCal &cal, float resistance_ohm, bool &ok) {
    ok = false;
    if (!cal.enabled || !calIsSane(cal)) {
        return 0.0f;
    }
    if (!(resistance_ohm > 0.0f) || !isfinite(resistance_ohm)) {
        return 0.0f;
    }
    const float ln_r = logf(resistance_ohm);
    const float inv_t = cal.a + cal.b * ln_r + cal.c * ln_r * ln_r * ln_r;
    if (!(inv_t > 0.0f) || !isfinite(inv_t)) {
        return 0.0f;
    }
    const float celsius = 1.0f / inv_t - 273.15f;
    if (!isfinite(celsius)) {
        return 0.0f;
    }
    if (!cal.spanContains(celsius)) {
        // Outside the measured span the fit says nothing. Refusing here is the
        // whole point: the old firmware extrapolated and reported the result as
        // an ordinary temperature.
        return 0.0f;
    }
    ok = true;
    return celsius;
}

uint32_t crc32(const uint8_t *data, size_t length) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

bool serializeCalibration(const CalibrationSet &set, uint8_t *buf, size_t size) {
    if (buf == nullptr || size < kCalBlobSize) {
        return false;
    }
    memset(buf, 0, kCalBlobSize);
    size_t at = 0;
    putU32(buf + at, kCalMagic);
    at += 4;
    buf[at++] = static_cast<uint8_t>(kCalVersion & 0xFF);
    buf[at++] = static_cast<uint8_t>((kCalVersion >> 8) & 0xFF);
    buf[at++] = static_cast<uint8_t>(kChannelCount);
    buf[at++] = 0;  // reserved
    memcpy(buf + at, set.label, sizeof(set.label));
    buf[at + sizeof(set.label) - 1] = '\0';
    at += sizeof(set.label);

    for (size_t i = 0; i < kChannelCount; ++i) {
        const ChannelCal &cal = set.channels[i];
        buf[at] = cal.enabled ? 1 : 0;
        at += 4;  // one flag plus three reserved bytes keeps floats aligned
        putF32(buf + at, cal.a);
        at += 4;
        putF32(buf + at, cal.b);
        at += 4;
        putF32(buf + at, cal.c);
        at += 4;
        putF32(buf + at, cal.t_min_c);
        at += 4;
        putF32(buf + at, cal.t_max_c);
        at += 4;
    }

    putU32(buf + at, crc32(buf, at));
    return true;
}

bool deserializeCalibration(const uint8_t *buf, size_t size, CalibrationSet &out) {
    if (buf == nullptr || size < kCalBlobSize) {
        return false;
    }
    if (getU32(buf) != kCalMagic) {
        return false;
    }
    const uint16_t version = static_cast<uint16_t>(buf[4]) |
                             static_cast<uint16_t>(static_cast<uint16_t>(buf[5]) << 8);
    if (version != kCalVersion) {
        return false;
    }
    if (buf[6] != static_cast<uint8_t>(kChannelCount)) {
        return false;
    }
    const size_t payload = kCalBlobSize - 4;
    if (getU32(buf + payload) != crc32(buf, payload)) {
        return false;  // empty, half-written or corrupt: never half-apply it
    }

    CalibrationSet parsed;
    size_t at = 8;
    memcpy(parsed.label, buf + at, sizeof(parsed.label));
    parsed.label[sizeof(parsed.label) - 1] = '\0';
    at += sizeof(parsed.label);

    for (size_t i = 0; i < kChannelCount; ++i) {
        ChannelCal &cal = parsed.channels[i];
        cal.enabled = buf[at] != 0;
        at += 4;
        cal.a = getF32(buf + at);
        at += 4;
        cal.b = getF32(buf + at);
        at += 4;
        cal.c = getF32(buf + at);
        at += 4;
        cal.t_min_c = getF32(buf + at);
        at += 4;
        cal.t_max_c = getF32(buf + at);
        at += 4;
        if (!calIsSane(cal)) {
            return false;  // a stored record that cannot be trusted is rejected whole
        }
    }

    out = parsed;
    return true;
}

}  // namespace muse
