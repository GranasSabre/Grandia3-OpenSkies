#pragma once
#include <cstdint>

// COOP_BATTLE_ASSIGNMENT_V032: character tags observed on Disc 1.
namespace coop_battle_assignment {
struct Character { unsigned tag; const char* key; const wchar_t* label; };
inline constexpr Character characters[] = {
    {0x8306, "coop_battle_yuki", L"Kampf: Yuki"},
    {0x830B, "coop_battle_alfina", L"Kampf: Alfina"},
    {0x8312, "coop_battle_miranda", L"Kampf: Miranda"},
    {0x831A, "coop_battle_alonso", L"Kampf: Alonso"},
    {0x8321, "coop_battle_ulf", L"Kampf: Ulf"},
    {0x8325, "coop_battle_dahna", L"Kampf: Dahna"},
};
inline constexpr int count = sizeof(characters)/sizeof(characters[0]);
inline int index(unsigned tag) {
    for (int i=0; i<count; ++i) if (characters[i].tag==tag) return i;
    return -1;
}
inline int normalize(int owner) { return owner>=1 && owner<=4 ? owner : 0; }
// owner=0: shared. Return -1 for shared, -2 for no connected host,
// otherwise the allowed (zero-based) reserved player seat.
inline int target(int owner, unsigned connected_mask, int host) {
    owner=normalize(owner);
    if (!owner) return -1;
    if (connected_mask & (1u << (owner-1))) return owner-1;
    return host>=0 && host<4 && (connected_mask & (1u<<host)) ? host : -2;
}
inline bool permits(int selected, int player) {
    return selected == -1 || selected == player;
}
inline unsigned party_tag(std::uint64_t party, unsigned slot) {
    return slot<4 ? unsigned((party>>(slot*16))&0xFFFFu) : 0;
}
inline bool in_party(std::uint64_t party, unsigned tag) {
    if (!tag) return false;
    for (unsigned i=0;i<4;++i) if (party_tag(party,i)==tag) return true;
    return false;
}
} // namespace coop_battle_assignment
