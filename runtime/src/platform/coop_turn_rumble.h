#pragma once
#include <array>
#include <cstdint>
#include "coop_battle_assignment.h"

// COOP_TURN_VIBRATION_V040: independent short pulse over the existing game rumble.
namespace coop_turn_rumble {
constexpr int sources=5, hid=4;
constexpr unsigned legacy_mask=(1u<<0)|(1u<<hid);
inline int strength(int value) { return value<10?10:value>100?100:value; }
inline int duration(int value) {
    return value<=150?100:value<=250?200:value<=400?300:500;
}
struct Motors { float small=0, large=0; };
inline float unit(float x) { return !(x>0)?0:x>=1?1:x; }
inline Motors maximum(Motors a, Motors b) {
    return {a.small>b.small?a.small:b.small,a.large>b.large?a.large:b.large};
}
inline bool equal(Motors a, Motors b) { return a.small==b.small && a.large==b.large; }
// Map the exact same effective owner as input routing to physical source IDs.
inline unsigned targets(int owner, const int* mapping, const bool* present, int players) {
    unsigned connected=0;
    int host=-1;
    if (players<0) players=0;
    if (players>4) players=4;
    for (int p=0;p<players;++p) {
        int id=mapping[p];
        if (id<0 || id>=sources || !present[id]) continue;
        connected|=1u<<p;
        if (host<0) host=p;
    }
    const int selected=coop_battle_assignment::target(owner,connected,host);
    unsigned result=0;
    for (int p=0;p<players;++p)
        if ((connected&(1u<<p)) && coop_battle_assignment::permits(selected,p))
            result|=1u<<mapping[p];
    return result;
}
struct Mixer {
    Motors game{}, pulse{};
    unsigned mask=0;
    std::uint64_t deadline=0;
    void original(float small,float large) { game={unit(small),unit(large)}; }
    void start(unsigned ids,int percent,int ms,std::uint64_t now) {
        mask=ids&((1u<<sources)-1); float x=float(strength(percent))/100.0f;
        pulse={x,x}; deadline=now+duration(ms);
    }
    void cancel() { mask=0; deadline=0; pulse={}; }
    void tick(std::uint64_t now) { if (mask && now>=deadline) cancel(); }
    Motors output(int id) const {
        Motors base=(legacy_mask&(1u<<id))?game:Motors{};
        return (mask&(1u<<id))?maximum(base,pulse):base;
    }
};
// A sequence counts transitions through zero too, so another turn by the
// same character is not confused with an unchanged command menu.
inline std::uint64_t next_event(std::uint64_t previous,unsigned tag) {
    tag&=0xFFFFu;
    if ((previous&0xFFFFu)==tag) return previous;
    return (((previous>>16)+1)<<16)|tag;
}

// COOP_TURN_HANDOFF_V041: track the recipient throughout a command window.
// A reconnect to the original owner does not replay the turn notification.
struct TurnRoute {
    std::uint64_t event=0;
    int owner=0;
    unsigned mask=0;
    bool known=false;
    void suppress(std::uint64_t e) { event=e; known=false; mask=0; owner=0; }
    // 0=no notification, 1=new turn, 2=handoff to fallback host.
    int update(std::uint64_t e,int assigned,unsigned next,bool fallback) {
        const bool fresh=e!=event;
        const bool handoff=!fresh && known && assigned==owner && assigned>0 &&
            fallback && next && next!=mask;
        event=e; owner=assigned; mask=next; known=true;
        return next && (e&0xFFFFu) ? (fresh?1:handoff?2:0) : 0;
    }
};
inline bool owner_present(int owner,const int* mapping,const bool* present,int players) {
    if (owner<1 || owner>4 || owner>players) return false;
    const int id=mapping[owner-1];
    return id>=0 && id<sources && present[id];
}
} // namespace coop_turn_rumble
