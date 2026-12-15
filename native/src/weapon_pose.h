#pragma once
// which bone a weapon hangs from. was in three places in empty_slots.cpp, trying to get it down to one
#include <cstdint>

namespace weapon_pose {

constexpr uint32_t NoString = 0xFFFFFFFF;

// bones from the EquipmentTypes table
struct Type {
    bool twoHanded = false, shield = false;
    uint32_t mainStowed = NoString, mainDrawn = NoString;
    uint32_t offStowed = NoString, offDrawn = NoString;
    uint32_t oneStowed = NoString, oneDrawn = NoString;   // versatile, held in one hand
};

// the game's selector (0x141b53870)
inline uint32_t SelectBone(Type const& t, bool drawn, bool offHand, bool oneHanded) {
    if (offHand) return drawn ? t.offDrawn : t.offStowed;
    if (oneHanded) return drawn ? t.oneDrawn : t.oneStowed;
    return drawn ? t.mainDrawn : t.mainStowed;
}

struct Hands { uint32_t main = NoString, off = NoString; };

// main/off = what's shown there, null if empty
inline Hands Decide(Type const* main, Type const* off, bool drawn) {
    Hands h;
    if (main) h.main = SelectBone(*main, drawn, false, off != nullptr);
    if (off) h.off = SelectBone(*off, drawn, main != nullptr, false);
    if (off && off->shield && !drawn) h.off = off->offStowed;
    if (main && off && main->twoHanded && drawn) h.off = off->offStowed;   // no room
    if (main && h.main == NoString) h.main = SelectBone(*main, drawn, false, false);   // not versatile
    if (off && h.off == NoString) h.off = drawn ? off->mainStowed : off->oneStowed;
    if (off && h.off == NoString) h.off = off->mainStowed;
    if (off && h.main == h.off && !drawn) h.off = off->oneStowed != h.main ? off->oneStowed : off->mainStowed;
    // TODO bows
    return h;
}

}
