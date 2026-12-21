#include "protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace muse {
namespace {

const char *skipSpace(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

// Copies the contents of a JSON string into out. p must point at the opening
// quote. Returns the character after the closing quote, or nullptr.
const char *readString(const char *p, char *out, size_t out_size) {
    if (*p != '"') return nullptr;
    ++p;
    size_t i = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) ++p;  // no escapes are used, but do not break on one
        if (out && i + 1 < out_size) out[i++] = *p;
        ++p;
    }
    if (*p != '"') return nullptr;
    if (out && out_size > 0) out[i] = '\0';
    return p + 1;
}

const char *readNumber(const char *p, float &out, bool &ok) {
    char *end = nullptr;
    const double value = strtod(p, &end);
    ok = (end != p);
    out = static_cast<float>(value);
    return ok ? end : p;
}

CommandKind kindFromName(const char *name) {
    if (strcmp(name, "status") == 0) return CommandKind::Status;
    if (strcmp(name, "arm") == 0) return CommandKind::Arm;
    if (strcmp(name, "stop") == 0) return CommandKind::Stop;
    if (strcmp(name, "mode") == 0) return CommandKind::Mode;
    if (strcmp(name, "setpoint") == 0) return CommandKind::Setpoint;
    if (strcmp(name, "manual") == 0) return CommandKind::Manual;
    if (strcmp(name, "limit") == 0) return CommandKind::Limit;
    if (strcmp(name, "gains") == 0) return CommandKind::Gains;
    if (strcmp(name, "stream") == 0) return CommandKind::Stream;
    if (strcmp(name, "ping") == 0) return CommandKind::Ping;
    if (strcmp(name, "hello") == 0) return CommandKind::Hello;
    if (strcmp(name, "refmon") == 0) return CommandKind::RefMon;
    if (strcmp(name, "envelope") == 0) return CommandKind::Envelope;
    if (strcmp(name, "rectalfloor") == 0) return CommandKind::RectalFloor;
    if (strcmp(name, "outer") == 0) return CommandKind::OuterGains;
    if (strcmp(name, "cal") == 0) return CommandKind::Cal;
    if (strcmp(name, "calsave") == 0) return CommandKind::CalSave;
    if (strcmp(name, "calload") == 0) return CommandKind::CalLoad;
    if (strcmp(name, "calget") == 0) return CommandKind::CalGet;
    return CommandKind::Unknown;
}

void appendMeasurement(char *buf, size_t size, size_t &at, const char *name,
                       const Measurement &m, int raw, uint32_t age_ms) {
    if (at >= size) return;
    if (m.valid) {
        at += snprintf(buf + at, size - at,
                       ",\"%s_c\":%.3f,\"%s_valid\":true,\"%s_age_ms\":%lu,\"%s_raw\":%d",
                       name, static_cast<double>(m.value_c), name, name,
                       static_cast<unsigned long>(age_ms), name, raw);
    } else {
        at += snprintf(buf + at, size - at,
                       ",\"%s_c\":null,\"%s_valid\":false,\"%s_age_ms\":%lu,\"%s_raw\":%d",
                       name, name, name, static_cast<unsigned long>(age_ms), name, raw);
    }
}

}  // namespace

bool parseCommand(const char *line, Command &out) {
    out = Command{};
    if (!line) return false;

    const char *p = skipSpace(line);
    if (*p != '{') return false;
    ++p;

    char key[24];
    bool found_cmd = false;

    while (true) {
        p = skipSpace(p);
        if (*p == '}' || *p == '\0') break;

        p = readString(p, key, sizeof(key));
        if (!p) return false;
        p = skipSpace(p);
        if (*p != ':') return false;
        p = skipSpace(p + 1);

        if (*p == '"') {
            char text[16];
            p = readString(p, text, sizeof(text));
            if (!p) return false;
            if (strcmp(key, "cmd") == 0) {
                out.kind = kindFromName(text);
                found_cmd = true;
            } else if (strcmp(key, "value") == 0) {
                strncpy(out.text, text, sizeof(out.text) - 1);
            } else if (strcmp(key, "channel") == 0) {
                strncpy(out.channel, text, sizeof(out.channel) - 1);
            } else if (strcmp(key, "label") == 0) {
                strncpy(out.text, text, sizeof(out.text) - 1);
            }
        } else {
            bool ok = false;
            float value = 0.0f;
            p = readNumber(p, value, ok);
            if (!ok) {
                // true and false matter for one key only; anything else is
                // stepped over without being used.
                if (strcmp(key, "enabled") == 0) {
                    if (strncmp(p, "true", 4) == 0) {
                        out.enabled = true;
                        out.has_enabled = true;
                    } else if (strncmp(p, "false", 5) == 0) {
                        out.enabled = false;
                        out.has_enabled = true;
                    }
                }
                while (*p && *p != ',' && *p != '}') ++p;
            } else if (strcmp(key, "value") == 0) {
                out.value = value;
                out.has_value = true;
            } else if (strcmp(key, "kp") == 0) {
                out.kp = value;
                out.has_kp = true;
            } else if (strcmp(key, "ki") == 0) {
                out.ki = value;
                out.has_ki = true;
            } else if (strcmp(key, "kd") == 0) {
                out.kd = value;
                out.has_kd = true;
            } else if (strcmp(key, "min") == 0) {
                out.min_c = value;
                out.has_min = true;
            } else if (strcmp(key, "max") == 0) {
                out.max_c = value;
                out.has_max = true;
            } else if (strcmp(key, "a") == 0) {
                out.a = value;
                out.has_a = true;
            } else if (strcmp(key, "b") == 0) {
                out.b = value;
                out.has_b = true;
            } else if (strcmp(key, "c") == 0) {
                out.c = value;
                out.has_c = true;
            }
        }

        p = skipSpace(p);
        if (*p == ',') {
            ++p;
            continue;
        }
        if (*p == '}') break;
        if (*p == '\0') break;
        return false;
    }

    return found_cmd && out.kind != CommandKind::Unknown;
}

size_t formatStatus(char *buf, size_t size, const Controller &controller,
                    const Snapshot &snapshot) {
    if (!buf || size == 0) return 0;
    size_t at = 0;

    at += snprintf(buf + at, size - at,
                   "{\"type\":\"status\",\"fw\":\"%s\",\"proto\":%d,\"sim\":%s,"
                   "\"uptime_ms\":%lu",
                   kFirmwareVersion, kProtocolVersion,
                   snapshot.simulated ? "true" : "false",
                   static_cast<unsigned long>(snapshot.uptime_ms));

    appendMeasurement(buf, size, at, "plate", snapshot.plate, snapshot.plate_raw,
                      snapshot.plate_age_ms);
    appendMeasurement(buf, size, at, "rectal", snapshot.rectal, snapshot.rectal_raw,
                      snapshot.rectal_age_ms);
    appendMeasurement(buf, size, at, "coolant_in", snapshot.coolant_in,
                      snapshot.coolant_in_raw, 0);
    appendMeasurement(buf, size, at, "coolant_out", snapshot.coolant_out,
                      snapshot.coolant_out_raw, 0);

    if (at < size) {
        // The cascade: what the core loop asked the plate for, and whether the
        // core floor is holding cooling back right now. The floor is reported
        // rather than inferred from the numbers, so a floor that protects
        // nothing cannot be mistaken for one that does.
        at += snprintf(buf + at, size - at,
                       ",\"core_target_c\":%.2f,\"plate_setpoint_c\":%.2f,"
                       "\"rectal_floor_c\":%.2f,"
                       "\"floor_active\":%s,\"envelope_hold\":%s,"
                       "\"outer_kp\":%.4f,\"outer_ki\":%.5f",
                       static_cast<double>(controller.coreTarget()),
                       static_cast<double>(controller.plateSetpoint()),
                       static_cast<double>(controller.limits().rectal_min_c),
                       controller.floorActive() ? "true" : "false",
                       controller.envelopeHold() ? "true" : "false",
                       static_cast<double>(controller.outerGains().kp),
                       static_cast<double>(controller.outerGains().ki));
    }

    if (at < size) {
        at += snprintf(buf + at, size - at,
                       ",\"cal\":\"%s\",\"plate_cal\":%s,\"rectal_cal\":%s",
                       snapshot.calibration_label ? snapshot.calibration_label : "none",
                       snapshot.plate_calibrated ? "true" : "false",
                       snapshot.rectal_calibrated ? "true" : "false");
    }

    if (at < size) {
        at += snprintf(buf + at, size - at,
                       ",\"reference\":\"%s\",\"reference_raw\":%d,\"reference_expected_raw\":%u",
                       referenceStateName(snapshot.reference), snapshot.reference_raw,
                       static_cast<unsigned>(snapshot.reference_expected_raw));
    }

    if (at < size) {
        at += snprintf(buf + at, size - at,
                       ",\"plate_min_c\":%.2f,\"plate_max_c\":%.2f"
                       ",\"mode\":\"%s\",\"armed\":%s,\"setpoint_c\":%.2f,"
                       "\"requested_pct\":%.2f,\"output_pct\":%.2f,"
                       "\"limit_pct\":%.2f,\"block\":\"%s\",\"block_mask\":%u,"
                       "\"kp\":%.4f,\"ki\":%.4f,\"kd\":%.4f",
                       static_cast<double>(controller.limits().plate_min_c),
                       static_cast<double>(controller.limits().plate_max_c),
                       Controller::modeName(controller.mode()),
                       controller.armed() ? "true" : "false",
                       static_cast<double>(controller.setpoint()),
                       static_cast<double>(controller.requested()),
                       static_cast<double>(controller.output()),
                       static_cast<double>(controller.limits().max_percent),
                       Controller::blockName(controller.block()),
                       static_cast<unsigned>(controller.blockMask()),
                       static_cast<double>(controller.gains().kp),
                       static_cast<double>(controller.gains().ki),
                       static_cast<double>(controller.gains().kd));
    }

    if (at < size) {
        at += snprintf(buf + at, size - at, "}");
    }
    return at < size ? at : size - 1;
}

size_t formatEvent(char *buf, size_t size, const char *event, const char *detail) {
    if (!buf || size == 0) return 0;
    const int written = snprintf(buf, size, "{\"type\":\"event\",\"event\":\"%s\",\"detail\":\"%s\"}",
                                 event ? event : "", detail ? detail : "");
    return written < 0 ? 0 : static_cast<size_t>(written);
}

size_t formatAck(char *buf, size_t size, const char *command, bool accepted,
                 const char *reason) {
    if (!buf || size == 0) return 0;
    const int written = snprintf(buf, size,
                                 "{\"type\":\"ack\",\"cmd\":\"%s\",\"accepted\":%s,\"reason\":\"%s\"}",
                                 command ? command : "", accepted ? "true" : "false",
                                 reason ? reason : "");
    return written < 0 ? 0 : static_cast<size_t>(written);
}

size_t formatCalibration(char *buf, size_t size, Channel channel,
                         const ChannelCal &cal, const char *label, bool stored) {
    if (!buf || size == 0) return 0;
    // The coefficients need their exponents: c is around 1e-7, and %f would
    // print it as zero.
    const int written = snprintf(
        buf, size,
        "{\"type\":\"cal\",\"channel\":\"%s\",\"enabled\":%s,"
        "\"a\":%.9g,\"b\":%.9g,\"c\":%.9g,"
        "\"t_min_c\":%.3f,\"t_max_c\":%.3f,"
        "\"label\":\"%s\",\"stored\":%s}",
        channelName(channel), cal.enabled ? "true" : "false",
        static_cast<double>(cal.a), static_cast<double>(cal.b), static_cast<double>(cal.c),
        static_cast<double>(cal.t_min_c), static_cast<double>(cal.t_max_c),
        label ? label : "", stored ? "true" : "false");
    return written < 0 ? 0 : static_cast<size_t>(written);
}

}  // namespace muse
