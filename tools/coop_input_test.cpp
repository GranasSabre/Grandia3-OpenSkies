// Run: c++ -std=c++20 -Wall -Wextra -pedantic tools/coop_input_test.cpp -o /tmp/coop_input_test && /tmp/coop_input_test
#include "../runtime/src/platform/coop_turn_indicator.h"
#include "../runtime/src/platform/coop_turn_rumble.h"
#include "../runtime/src/platform/coop_battle_state.h"
#include "../runtime/src/platform/coop_context.h"
#include "../runtime/src/platform/coop_input.h"
#include <cassert>
#include <iostream>

int main() {
    namespace a = coop_battle_assignment;
    namespace t = coop_turn_indicator;
    namespace r = coop_turn_rumble;
    assert(coop_battle::inspect(nullptr, 0, true).phase == 3);
    assert(a::index(0xffff) == -1);
    for (const auto& c : a::characters) {
        assert(t::name(c.tag));
        for (int slot = 0; slot < 4; ++slot) {
            const auto party = std::uint64_t(c.tag) << (16 * slot);
            assert(a::party_tag(party, slot) == c.tag && a::in_party(party, c.tag));
            for (int owner = 1; owner <= 4; ++owner) {
                const auto turn = t::view(true, c.tag, owner, 15, 4);
                for (int p = 0; p < 4; ++p)
                    assert(a::permits(turn.selected, p) == (p == owner - 1));
            }
        }
        assert(t::view(true, c.tag, 0, 3, 2).selected == -1);
        assert(t::view(true, c.tag, 2, 0, 2).selected == -2);
        const auto fallback = t::view(true, c.tag, 2, 1, 2);
        assert(fallback.fallback && fallback.selected == 0);
        assert(t::view(true, c.tag, 2, 3, 2).selected == 1);
        r::TurnRoute route;
        const auto event = r::next_event(0, c.tag);
        assert(route.update(event, 2, 2, false) == 1);
        assert(route.update(event, 2, 2, false) == 0);
        assert(route.update(event, 2, 1, true) == 2);
        assert(route.update(event, 2, 2, false) == 0);
    }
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
