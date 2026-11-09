// SessionOpenMP -- GPL-3.0-or-later; see LICENSE and LICENSE-EXCEPTION.txt.
// Completed HUD notices, not animation definitions. Game-free, bounded and
// tested by looptest.
#pragma once
#include <cstdint>
#include <cstring>

namespace omp::trickfeed {
constexpr int kLines = 4, kText = 192, kPacket = 17 + kText;
// Snapshots carry uint32 milliseconds/4, not the sender's full QPC epoch.
// Compare modulo that SAME period, including across its ~12-day wrap; never
// subtract a full QPC from a wire clock.
constexpr uint64_t kClockPeriod = (1ull << 32) * 250ull;
inline int64_t AgeUs(uint64_t play, uint64_t event) {
    return (int64_t)((play % kClockPeriod + kClockPeriod -
                      event % kClockPeriod + kClockPeriod / 2) %
                     kClockPeriod) -
           (int64_t)(kClockPeriod / 2);
}
struct Event {
    uint32_t serial = 0;
    uint64_t us = 0;
    uint16_t durationMs = 5000;
    char text[kText] = {};
};
struct Line {
    char text[kText] = {};
    float alpha = 0, row = 0, scale = 1;
};

// Reject malformed UTF-8 and control characters before a remote string reaches
// Slate/ImGui.
inline bool ValidText(const char *s, int n) {
    if (n < 1 || n >= kText)
        return false;
    for (int i = 0; i < n;) {
        const auto c = (uint8_t)s[i++];
        if (c < 0x20 || c == 0x7f)
            return false;
        if (c < 0x80)
            continue;
        int more;
        uint32_t cp, min;
        if (c >= 0xc2 && c <= 0xdf) {
            more = 1;
            cp = c & 31;
            min = 0x80;
        } else if (c >= 0xe0 && c <= 0xef) {
            more = 2;
            cp = c & 15;
            min = 0x800;
        } else if (c >= 0xf0 && c <= 0xf4) {
            more = 3;
            cp = c & 7;
            min = 0x10000;
        } else
            return false;
        while (more--) {
            if (i >= n || ((uint8_t)s[i] & 0xc0) != 0x80)
                return false;
            cp = (cp << 6) | ((uint8_t)s[i++] & 63);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
    }
    return true;
}
inline int Pack(const Event &e, uint8_t *out, int cap) {
    int n = 0;
    while (n < kText && e.text[n])
        ++n;
    if (!e.serial || !e.us || e.durationMs < 250 || e.durationMs > 15000 ||
        !ValidText(e.text, n) || cap < 17 + n)
        return 0;
    out[0] = 1; // payload version, carried by the existing named mod channel
    for (int i = 0; i < 4; ++i)
        out[1 + i] = (uint8_t)(e.serial >> (8 * i));
    for (int i = 0; i < 8; ++i)
        out[5 + i] = (uint8_t)(e.us >> (8 * i));
    out[13] = (uint8_t)e.durationMs;
    out[14] = (uint8_t)(e.durationMs >> 8);
    out[15] = (uint8_t)n;
    out[16] = 0;
    memcpy(out + 17, e.text, n);
    return 17 + n;
}
inline bool Unpack(const uint8_t *d, int n, Event &out) {
    if (n < 18 || d[0] != 1 || d[16] || n != 17 + d[15] ||
        !ValidText((const char *)d + 17, d[15]))
        return false;
    Event e;
    for (int i = 0; i < 4; ++i)
        e.serial |= (uint32_t)d[1 + i] << (8 * i);
    for (int i = 0; i < 8; ++i)
        e.us |= (uint64_t)d[5 + i] << (8 * i);
    e.durationMs = (uint16_t)(d[13] | d[14] << 8);
    if (!e.serial || !e.us || e.durationMs < 250 || e.durationMs > 15000)
        return false;
    memcpy(e.text, d + 17, d[15]);
    out = e;
    return true;
}
class History {
    Event events_[kLines]{};
    uint32_t last_ = 0;

  public:
    void Clear() { *this = History{}; }
    bool Push(const Event &e) {
        if (!e.serial || (last_ && (int32_t)(e.serial - last_) <= 0))
            return false;
        for (int i = kLines - 1; i > 0; --i)
            events_[i] = events_[i - 1];
        events_[0] = e;
        last_ = e.serial;
        return true;
    }
    int Sample(uint64_t playUs, Line *out) const {
        int n = 0;
        for (int i = 0; i < kLines; ++i) {
            const Event &e = events_[i];
            const int64_t elapsed = AgeUs(playUs, e.us);
            if (!e.serial || elapsed < 0)
                continue;
            const float age = (float)elapsed / 1000.0f;
            if (age >= e.durationMs)
                continue;
            // Each newer notice raises this row over 180 ms; its original
            // expiry never changes.
            float row = 0;
            for (int j = 0; j < i; ++j)
                if (AgeUs(playUs, events_[j].us) >= 0) {
                    float t = (float)AgeUs(playUs, events_[j].us) / 180000.0f;
                    if (t > 1)
                        t = 1;
                    row += t * t * (3 - 2 * t);
                }
            Line &l = out[n++];
            memcpy(l.text, e.text, kText);
            l.row = row;
            l.scale = 1.0f / (1.0f + 0.18f * row);
            const float fade = e.durationMs * 0.55f;
            l.alpha = age < fade ? 1.0f
                                 : (e.durationMs - age) / (e.durationMs - fade);
        }
        return n;
    }
};
} // namespace omp::trickfeed
