#pragma once
// Platform-independent input merger for the local co-op prototype. XInput's
// digital layout is used here, before applying the existing PS2 button mapping.
#include <array>
#include <cstdint>

namespace coop {
constexpr int max_players = 4;
constexpr uint16_t up = 0x0001, down = 0x0002, left = 0x0004, right = 0x0008;
constexpr uint16_t start = 0x0010, back = 0x0020, lb = 0x0100, rb = 0x0200;
constexpr uint16_t guide = 0x0400;
struct Input {
    bool connected = false;
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
using Inputs = std::array<Input, max_players>;

inline uint16_t cancel_opposites(uint16_t buttons, uint16_t a, uint16_t b) {
    return (buttons & a) && (buttons & b) ? uint16_t(buttons & ~(a | b)) : buttons;
}
inline uint16_t clean_directions(uint16_t buttons) {
    return cancel_opposites(cancel_opposites(buttons, up, down), left, right);
}
inline bool overlay_chord(const Input& p) {
    return p.connected && ((p.buttons & (back | start)) == (back | start) || (p.buttons & guide));
}
// Reserved chords must originate on one physical controller. Only the host
// can save/load/fast-forward using controller shortcuts in this prototype.
inline Input game_input(Input p, bool host) {
    if ((p.buttons & (back | start)) == (back | start)) p.buttons &= ~(back | start);
    if (host && (p.buttons & back)) {
        if (p.buttons & (lb | rb)) p.buttons &= ~(back | lb | rb);
        if (p.rt > 64) { p.buttons &= ~back; p.rt = 0; }
    }
    return p;
}
inline bool stick_active(int16_t x, int16_t y, int threshold) {
    return int64_t(x) * x + int64_t(y) * y > int64_t(threshold) * threshold;
}


// COOP_RESERVED_SLOTS_V014: XInput 0..3, native PlayStation HID 4.
constexpr int hid_source = 4, source_count = 5;
using Sources = std::array<Input, source_count>;
using Assignment = std::array<int, max_players>;
inline bool meaningful(const Input& p) {
    return p.connected && (p.buttons || p.lt > 30 || p.rt > 30 ||
        stick_active(p.lx, p.ly, 7849) || stick_active(p.rx, p.ry, 8689));
}
class AutoAssign {
    // Keep confirmed source IDs in their original detection order, even
    // when disconnected. Unconfirmed XInput ghosts never reserve a player.
    std::array<int, source_count> order{{-1, -1, -1, -1, -1}};
    std::array<bool, source_count> confirmed{};
public:
    void reset() { order.fill(-1); confirmed.fill(false); }
    Assignment update(const Sources& sources, int players) {
        std::array<int, source_count> next{{-1, -1, -1, -1, -1}};
        int n = 0;
        for (int id : order) {
            if (id >= 0 && (confirmed[id] || sources[id].connected)) next[n++] = id;
        }
        for (int id = 0; id < source_count; ++id) {
            if (!sources[id].connected) continue;
            bool seen = false;
            for (int j = 0; j < n; ++j) if (next[j] == id) seen = true;
            if (!seen) next[n++] = id;
            if (id == hid_source || meaningful(sources[id])) confirmed[id] = true;
        }
        order = next;
        Assignment reserved{{-1, -1, -1, -1}};
        int p = 0;
        for (int id : order) {
            if (id >= 0 && confirmed[id] && p < players && p < max_players)
                reserved[p++] = id;
        }
        return reserved;
    }
};
// The current host is a role, not a renumbering of the reserved players.
// A returning P1 automatically resumes the role; P2 never loses its seat.
inline int host_player(const Assignment& reserved, const bool* present) {
    for (int p = 0; p < max_players; ++p) {
        const int id = reserved[p];
        if (id >= 0 && id < source_count && present[id]) return p;
    }
    return -1;
}

class Merger {
    int left_owner = -1, right_owner = -1;
    static void select_stick(const Inputs& inputs, int& owner, bool right_stick, int16_t& x, int16_t& y) {
        const int threshold = right_stick ? 8689 : 7849; // XInput recommended deadzones
        auto active = [&](int i) {
            const auto& p = inputs[i];
            return p.connected && stick_active(right_stick ? p.rx : p.lx, right_stick ? p.ry : p.ly, threshold);
        };
        if (owner < 0 || !active(owner)) {
            owner = -1;
            for (int i = 0; i < max_players; ++i) if (active(i)) { owner = i; break; }
        }
        if (owner >= 0) {
            const auto& p = inputs[owner];
            x = right_stick ? p.rx : p.lx;
            y = right_stick ? p.ry : p.ly;
        }
    }
public:
    void reset() { left_owner = right_owner = -1; }
    Input merge(const Inputs& inputs) {
        Input result;
        for (const auto& p : inputs) if (p.connected) {
            result.connected = true;
            result.buttons |= p.buttons;
            if (p.lt > result.lt) result.lt = p.lt;
            if (p.rt > result.rt) result.rt = p.rt;
        }
        result.buttons = clean_directions(result.buttons);
        select_stick(inputs, left_owner, false, result.lx, result.ly);
        select_stick(inputs, right_owner, true, result.rx, result.ry);
        return result;
    }
};
} // namespace coop
