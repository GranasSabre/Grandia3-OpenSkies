#pragma once
#include "coop_battle_assignment.h"

// COOP_TURN_INDICATOR_V042: same seat selection as game input.
namespace coop_turn_indicator {
struct View {
    unsigned tag = 0;
    int selected = -2; // -1 shared, -2 keyboard fallback, 0..3 reserved player
    bool fallback = false;
};
inline View view(bool enabled, unsigned tag, int owner, unsigned connected, int players) {
    if (!enabled || !tag) return {};
    if (players < 2 || players > 4) return {};
    connected &= (1u << players) - 1u;
    int host = -1;
    for (int p=0; p<players; ++p) if (connected & (1u<<p)) { host=p; break; }
    owner=coop_battle_assignment::normalize(owner);
    const int selected = connected ? coop_battle_assignment::target(owner,connected,host) : -2;
    return {tag,selected,owner>0 && selected>=0 && selected!=owner-1};
}
inline const wchar_t* name(unsigned tag) {
    switch (tag) {
        case 0x8306: return L"Yuki";
        case 0x830B: return L"Alfina";
        case 0x8312: return L"Miranda";
        case 0x831A: return L"Alonso";
        case 0x8321: return L"Ulf";
        case 0x8325: return L"Dahna";
        default: return nullptr;
    }
}
} // namespace coop_turn_indicator
