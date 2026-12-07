// Run: c++ -std=c++20 -Wall -Wextra -pedantic tools/coop_input_test.cpp -o /tmp/coop_input_test && /tmp/coop_input_test
#include "../runtime/src/platform/coop_input.h"
#include <cassert>
#include <iostream>

int main() {
    using namespace coop;
    Merger m;
    Inputs pads{};
    auto result = m.merge(pads);
    assert(!result.connected && !result.buttons && !result.lx);
    pads[0] = {true, uint16_t(up | 0x1000), 30, 0, 0, 0, 0, 18000};
    pads[1] = {true, uint16_t(down | 0x1000 | 0x2000), 60, 90, 20000, 0};
    result = m.merge(pads);
    assert(result.connected && result.buttons == 0x3000 && result.lt == 60 && result.rt == 90);
    assert(result.lx == 20000 && result.ry == 18000);
    pads[0].lx = -30000;
    assert(m.merge(pads).lx == 20000); // existing stick owner retains control
    pads[1].lx = 100; // below deadzone
    assert(m.merge(pads).lx == -30000);
    pads[0].connected = false;
    assert(m.merge(pads).lx == 0 && m.merge(pads).ry == 0);
    pads[2] = {true, left}; pads[3] = {true, right};
    assert(!(m.merge(pads).buttons & (left | right)));
    assert(!overlay_chord({true, back}));
    assert(!overlay_chord({true, start}));
    assert(overlay_chord({true, uint16_t(back | start)}));
    assert(overlay_chord({true, guide}));
    assert(!overlay_chord({false, guide}));
    assert(game_input({true, uint16_t(back | start)}, false).buttons == 0);
    assert(game_input({true, uint16_t(back | rb)}, true).buttons == 0);
    assert(game_input({true, uint16_t(back | lb)}, false).buttons == (back | lb));
    auto fast = game_input({true, back, 0, 100}, true);
    assert(!fast.buttons && !fast.rt);
    pads = {}; m.reset();
    pads[3] = {true, 0, 0, 0, -32768, -32768};
    assert(m.merge(pads).lx == -32768);
    pads[3].connected = false;
    assert(!m.merge(pads).connected);
    std::cout << "Local co-op input tests passed\n";
}
