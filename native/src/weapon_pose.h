#pragma once
// which bone each weapon hangs from, 1H or 2H, and the stance. no game calls in here so pose_check can run it
// over everything
//
// the game does this per weapon and from the real items, in like three different places. we decide once for the pair
// based on what's shown and give everyone the same answer.
//
// same as the game would do for two real weapons that look like this, plus:
//  - looks you couldn't actually hold are put away
//  - never two on the same bone. use the type's other bone, or plain left/right for modded types without one
#include <cstdint>

namespace weapon_pose {

constexpr uint32_t TwoHandedProperty = 0x400, VersatileProperty = 0x800, MeleeProperty = 0x1000;
constexpr uint32_t NoString = 0xFFFFFFFF;

// from the EquipmentTypes table (ReadType). NONE -> NoString
struct Type {
    bool known = false, shield = false;
    bool alwaysTwoHanded = false;                          // 1H family is really a 2H one
    bool loneOffStance = false;                            // has an off-hand-only stance
    bool shieldStance = false;                             // shields, modded too. never in the main hand
    uint32_t mainStowed = NoString, mainDrawn = NoString;  // BoneMain...
    uint32_t offStowed = NoString, offDrawn = NoString;    // BoneOffHand...
    uint32_t oneStowed = NoString, oneDrawn = NoString;    // BoneVersatile...: held in one hand
    uint32_t family1H = NoString, family2H = NoString;     // WeaponType_OneHanded / _TwoHanded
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
    bool operator==(Args const&) const = default;
};
struct Hand {
    bool shown = false;
    Args args;
    uint32_t bone = NoString;   // overrides args
};
struct Bones {
    uint32_t leftStowed, rightStowed, leftHand, rightHand;   // Dummy_Sheath_Upper_L/_R, Dummy_L_Hand/_R_Hand
    uint32_t loneOffFamily;                                  // Small1H, off hand only
};
struct Pose {
    Hand main, off;
    uint32_t mainFamily = NoString, offFamily = NoString;   // NoString = empty hand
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

// what the game passes for real weapons (0x14199b710 world, 0x141fa9490 sheet)
// shownOther: does it see the other hand's item. world leaves out put away shields
inline Args GameArgs(View view, Piece const& self, Piece const& other, bool isOff, bool raging) {
    const bool otherThere = other.kind == Kind::Item && !(view == View::World && other.type.shield && !other.drawn);
    Args a;
    a.drawn = self.drawn;
    a.offHand = isOff && (view == View::World || otherThere);
    a.oneHanded = otherThere && (self.properties & VersatileProperty);
    a.alternative = raging && (self.properties & MeleeProperty) && Grips(self);
    return a;
}

inline uint32_t BoneOf(Type const& t, Hand const& h) { return h.bone != NoString ? h.bone : SelectBone(t, h.args); }

// scabbards, wrist crossbows. never in a hand
inline bool WornOnBody(Type const& t) { return t.offDrawn != NoString && t.offDrawn == t.offStowed; }

// find another bone that isn't `avoid`, the type's own ones first
inline bool Rehang(Type const& t, Hand& h, uint32_t avoid, uint32_t plain, uint32_t plainOther) {
    const bool drawn = h.args.drawn;
    const Args tries[] = { h.args, { drawn, h.args.offHand, false, false }, { drawn, false, false, false }, { drawn, false, true, false },
                           { drawn, true, false, false } };
    for (Args const& a : tries) {
        if (drawn && a.offHand != h.args.offHand) continue;   // don't swap hands while it's drawn
        const uint32_t bone = SelectBone(t, a);
        if (bone == NoString || bone == avoid) continue;
        h.args = a;
        return true;
    }
    h.bone = plain != avoid ? plain : plainOther;
    return h.bone != NoString && h.bone != avoid;
}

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
    if (looks) {
        if (pose.off.shown && SelectBone(off.type, pose.off.args) == NoString)
            Rehang(off.type, pose.off, NoString, off.drawn ? bones.leftHand : bones.leftStowed, NoString);
        // 2H look on a 1H weapon with something in the off hand, hold it in one hand
        const bool bothDrawn = pose.main.shown && pose.off.shown && main.drawn && off.drawn;
        if (bothDrawn && !WornOnBody(off.type) &&
            (Holds2H(main) || SelectBone(main.type, pose.main.args) == BoneOf(off.type, pose.off))) {
            pose.main.args.oneHanded = true;
            pose.main.args.alternative = false;
        }
        if (pose.main.shown && SelectBone(main.type, pose.main.args) == NoString)
            Rehang(main.type, pose.main, NoString, main.drawn ? bones.rightHand : bones.rightStowed, NoString);
        // same bone, move the off hand one first
        if (pose.main.shown && pose.off.shown && main.drawn == off.drawn && !WornOnBody(off.type) && !WornOnBody(main.type) &&
            BoneOf(main.type, pose.main) == BoneOf(off.type, pose.off)) {
            const uint32_t left = main.drawn ? bones.leftHand : bones.leftStowed, right = main.drawn ? bones.rightHand : bones.rightStowed;
            Rehang(off.type, pose.off, BoneOf(main.type, pose.main), left, right);
        }
    }

    // stance (0x141195530)
    const bool mainHeld = main.kind == Kind::Item || (pose.main.shown && main.drawn);
    const bool offHeld = off.kind == Kind::Item || (pose.off.shown && off.drawn);
    // there's no 2H + off hand stance, use the real weapon's
    auto family = [](Piece const& self, bool otherHeld) {
        if (!otherHeld) return Grips(self) ? self.type.family2H : self.type.family1H;
        const bool own = self.type.alwaysTwoHanded && self.kind == Kind::Item && !self.realType.alwaysTwoHanded && self.realType.family1H != NoString;
        return own ? self.realType.family1H : self.type.family1H;
    };
    if (mainHeld) pose.mainFamily = family(main, offHeld);
    if (offHeld) pose.offFamily = family(off, mainHeld);
    // only a few families have an off-hand-only stance. looks were moved to the main hand above. real items without
    // one get held like a normal single weapon
    if (offHeld && !mainHeld) {
        if (off.kind == Kind::Look && !off.type.shieldStance) { pose.mainFamily = pose.offFamily; pose.offFamily = NoString; }
        else if (off.worn && off.type.loneOffStance) pose.offFamily = off.type.family1H;
        else if (off.worn) pose.offFamily = bones.loneOffFamily;
    }
    return pose;
}

}
