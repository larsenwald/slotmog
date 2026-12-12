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

}
