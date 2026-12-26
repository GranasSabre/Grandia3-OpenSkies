#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

// COOP_BATTLE_OBSERVER_V031: empirically observed in the US Disc 1 snapshots.
// This header is read-only and has no Windows dependencies.
namespace coop_battle {
constexpr std::uint32_t actor_base = 0x003AB0A0u;
constexpr std::uint32_t actor_stride = 0x380u;
constexpr std::uint32_t active_ptr = 0x003A9934u;
constexpr std::uint32_t record_base = 0x0021D8A0u;
constexpr std::uint32_t record_stride = 0x180u;
constexpr std::uint32_t command_state = 0x00334928u;
constexpr unsigned party_slots = 4;
struct Member {
    std::uint32_t record = 0, tag = 0, model_candidate = 0, extra = 0;
};
// phase: 0 outside/disabled, 1 battle/no confirmed command, 2 command,
// 3 unknown executable/layout. A candidate tag is not an established ID.
struct State {
    unsigned phase = 0;
    int slot = -1;
    std::uint32_t actor = 0, handler = 0;
    Member party[party_slots] = {};
};
inline std::uint32_t read32(const std::uint8_t* ram, std::uint32_t a) {
    return std::uint32_t(ram[a]) | (std::uint32_t(ram[a+1]) << 8) |
        (std::uint32_t(ram[a+2]) << 16) | (std::uint32_t(ram[a+3]) << 24);
}
inline State inspect(const std::uint8_t* ram, std::size_t size, bool eligible) {
    State s;
    if (!eligible) return s;
    s.phase = 3;
    if (!ram || size < 0x00400000u) return s;
    // Check the observed guest function and its dispatch site, not just the
    // overlay header (which remains loaded after the battle).
    static constexpr std::uint8_t entry[] = {
        0xf0,0xff,0xbd,0x27,0x00,0x00,0xb0,0xff,0x08,0x00,0xbf,0xff,
        0xd6,0x74,0x0d,0x0c,0x2d,0x80,0x80,0x00,0x00,0x02,0x02,0x8e
    };
    static constexpr std::uint8_t caller[] = {
        0xb8,0x02,0x02,0x8e,0x00,0x00,0x00,0x00,0x09,0xf8,0x40,0x00,
        0x2d,0x20,0x00,0x02
    };
    if (std::memcmp(ram+command_state, entry, sizeof entry) ||
        std::memcmp(ram+0x00358780u, caller, sizeof caller)) return s;
    s.phase = 1;
    for (unsigned i=0; i<party_slots; ++i) {
        const auto actor = actor_base + i*actor_stride;
        const auto rec = read32(ram, actor+0x360);
        if (read32(ram, actor) != i || rec != record_base+i*record_stride) continue;
        const auto word = read32(ram, rec);
        if (!(word & 0xFFFFu)) continue;
        s.party[i] = {rec, word & 0xFFFFu, read32(ram,rec+4), read32(ram,rec+8)};
    }
    const auto active = read32(ram, active_ptr);
    if (active < actor_base || (active-actor_base)%actor_stride) return s;
    const auto i = (active-actor_base)/actor_stride;
    if (i>=party_slots || !s.party[i].record) return s;
    s.actor=active;
    s.handler=read32(ram,active+0x2B8);
    if (s.handler==command_state) { s.phase=2; s.slot=int(i); }
    return s;
}
} // namespace coop_battle
