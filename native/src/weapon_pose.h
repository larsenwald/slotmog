#pragma once
// which bone each weapon hangs from. no game calls in here so pose_check can run it over everything
//
// second try. decide for the pair, not per weapon
#include <cstdint>

namespace weapon_pose {

constexpr uint32_t TwoHandedProperty = 0x400, VersatileProperty = 0x800, MeleeProperty = 0x1000;
constexpr uint32_t NoString = 0xFFFFFFFF;

// from the EquipmentTypes table (ReadType). NONE -> NoString
struct Type {
    bool known = false, shield = false;
    bool alwaysTwoHanded = false;                          // 1H family is really a 2H one
    bool shieldStance = false;                             // shields, modded too. never in the main hand
    uint32_t mainStowed = NoString, mainDrawn = NoString;  // BoneMain...
    uint32_t offStowed = NoString, offDrawn = NoString;    // BoneOffHand...
    uint32_t oneStowed = NoString, oneDrawn = NoString;    // BoneVersatile...: held in one hand
};

enum class Kind : uint8_t { None, Item, Look };   // Look = empty slot with a look

struct Piece {
    Kind kind = Kind::None;
    bool worn = false;         // Item with a look on it
    bool drawn = false;
    Type type;                 // of what's shown
    uint32_t properties = 0;   // ditto
    Type realType;             // the item's own
};

// World: empty slot looks stay put away. Sheet: held
enum class View : uint8_t { World, Sheet };

struct Args {                  // args for the socket selector
    bool drawn = false, offHand = false, oneHanded = false, alternative = false;
};
struct Hand {
    bool shown = false;
    Args args;
    uint32_t bone = NoString;   // overrides args
};
struct Bones {
    uint32_t leftStowed, rightStowed, leftHand, rightHand;   // Dummy_Sheath_Upper_L/_R, Dummy_L_Hand/_R_Hand
};
struct Pose {
    Hand main, off;
};

inline bool Holds2H(Piece const& p) {
    return p.kind != Kind::None && (p.type.alwaysTwoHanded || (p.properties & TwoHandedProperty));
}
inline bool Grips(Piece const& p) { return (p.properties & (TwoHandedProperty | VersatileProperty)) != 0; }

// the game's selector (0x141b53870)
inline uint32_t SelectBone(Type const& t, Args const& a) {
    if (a.alternative && a.drawn) return a.offHand ? t.offDrawn : t.oneDrawn;
    if (a.offHand) return a.drawn ? t.offDrawn : t.offStowed;
    if (a.oneHanded) return a.drawn ? t.oneDrawn : t.oneStowed;
    return a.drawn ? t.mainDrawn : t.mainStowed;
}

inline uint32_t BoneOf(Type const& t, Hand const& h) { return h.bone != NoString ? h.bone : SelectBone(t, h.args); }

// scabbards, wrist crossbows. never in a hand
inline bool WornOnBody(Type const& t) { return t.offDrawn != NoString && t.offDrawn == t.offStowed; }

inline Pose Decide(View view, Piece main, Piece off, bool raging, Bones const& bones) {
    Pose pose;
    if (view == View::World) {
        if (main.kind == Kind::Look) main.drawn = false;
        if (off.kind == Kind::Look) off.drawn = false;
    } else {   // no room, stays put away
        if (off.kind == Kind::Look && main.kind != Kind::None && (Holds2H(main) || Holds2H(off))) off.drawn = false;
        if (main.kind == Kind::Look && off.kind == Kind::Item && Holds2H(main)) main.drawn = false;
    }
    // no bone for a put away shield
    auto shown = [&](Piece const& p) { return p.kind != Kind::None && !(p.type.shield && !p.drawn); };
    pose.main.shown = shown(main);
    pose.off.shown = shown(off);

    // other hand taken? real items always count, looks only if they're worn the same way
    auto taken = [&](Piece const& self, Piece const& other) {
        if (other.kind == Kind::Item) return !(view == View::World && other.type.shield && !other.drawn);
        return other.kind == Kind::Look && shown(other) && other.drawn == self.drawn;
    };
    const bool mainTaken = taken(main, off), offTaken = taken(off, main);
    const bool looks = main.kind == Kind::Look || off.kind == Kind::Look || main.worn || off.worn;

    auto args = [&](Piece const& self, bool isOff, bool otherTaken) {
        Args a;
        a.drawn = self.drawn;
        // off-hand-only look is held in the main hand like the game does. real items stay where they are
        a.offHand = isOff && (view == View::World || otherTaken || (looks && self.kind == Kind::Item));
        a.oneHanded = otherTaken && (self.properties & VersatileProperty);
        a.alternative = raging && (self.properties & MeleeProperty) && Grips(self);
        return a;
    };
    pose.main.args = args(main, false, mainTaken);
    pose.off.args = args(off, true, offTaken);
    if (looks && main.drawn && off.drawn && pose.main.shown && pose.off.shown && Holds2H(main)) pose.main.args.oneHanded = true;

    return pose;
}

}
