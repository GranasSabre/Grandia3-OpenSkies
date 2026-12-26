#pragma once
#include <cstdint>

// Empirical indirect call signatures from two distinct play traces.
// This is not a documented game-state flag. Unknown contexts remain shared.
namespace coop_context {
inline unsigned field_bit(std::uint32_t a) {
    switch (a) {
    case 0x264b00: return 1;
    case 0x28ca50: return 2;
    case 0x2648b0: return 4;
    case 0x289650: return 8;
    default: return 0;
    }
}
inline bool shared_hint(std::uint32_t a) {
    switch (a) {
    case 0x2791e0: case 0x2c9740: case 0x278ce0: case 0x1a9080:
    case 0x24a290: case 0x354e70: case 0x2f7600:
        return true;
    default: return false;
    }
}
class Detector {
    unsigned life_[4] = {}, blocked_ = 0, streak_ = 0;
    bool field_ = false;
public:
    bool field() const { return field_; }
    unsigned seen() const {
        unsigned bits = 0;
        for (unsigned i = 0; i < 4; ++i) if (life_[i]) bits |= 1u << i;
        return bits;
    }
    void reset() {
        for (auto& n : life_) n = 0;
        blocked_ = streak_ = 0;
        field_ = false;
    }
    void observe(std::uint32_t a) {
        if (shared_hint(a)) {
            // Return to shared input immediately on a known menu hint.
            blocked_ = 30;
            streak_ = 0;
            field_ = false;
            return;
        }
        const unsigned bits = field_bit(a);
        if (bits) for (unsigned i = 0; i < 4; ++i)
            if (bits & (1u << i)) life_[i] = 30;
    }
    bool tick(bool eligible) {
        if (!eligible) { reset(); return false; }
        for (auto& n : life_) if (n) --n;
        if (blocked_) --blocked_;
        if (!blocked_ && seen() == 15) {
            if (streak_ < 2) ++streak_;
            field_ = streak_ >= 2;
        } else {
            streak_ = 0;
            field_ = false;
        }
        return field_;
    }
};
} // namespace coop_context
