#pragma once

#include <cstdint>

namespace empty_slots
{

inline constexpr uint64_t NullItem = 0xffc0000000000000ull;
inline constexpr uint8_t SlotCount = 19;
struct Dye
{
    uint64_t lo, hi;
}; // dye colour preset
struct Looks
{
    void* templates[SlotCount]{};
    Dye dyes[SlotCount]{};
    bool dyed[SlotCount]{};
};
struct StanceLook
{ // look on an equipped weapon
    bool hasType = false, hasFlags = false;
    uint64_t type[2]{};
    uint32_t weaponFlags = 0;
    bool operator==(const StanceLook&) const = default;
};
using FindLooks = bool (*)(void* world, uint64_t character, Looks& looks);
struct Callbacks
{
    FindLooks findLooks;
    uint8_t (*campMode)(void* world, uint64_t character);
    int (*selectedWeaponSet)(void* world, uint64_t character); // 0 melee, 1 ranged, -1 dunno
    uint32_t (*keptString)(uint32_t& id, const char* text);    // string id, recreated if the string table was rebuilt
    void* (*itemTemplates)(uint64_t item, void** real);        // template shown + its
                                                               // own one. nullptr if the slot is hidden
    bool (*itemType)(void* world, uint64_t item, uint64_t type[2]);
    uint32_t (*itemProperties)(void* world, uint64_t item);   // 0 if not a weapon
    bool (*alternativeGrip)(void* world, uint64_t character); // barbarian rage grip
    // runs after every IterateEquipment call, gets the same callback
    void (*afterEquipmentWalk)(void** world, uint64_t* character, void** functor);
    // type and Weapon Properties of the look on an equipped weapon. false = no look
    bool (*lookGrip)(uint64_t item, uint64_t type[2], uint32_t* weaponFlags);
    uint32_t (*templateWeaponFlags)(void* itemTemplate);              // ~0u if unknown
    bool (*serverLook)(void* world, uint64_t item, StanceLook& look); // server item version
    void* (*animationSet)(void* world, uint64_t character);
    void (*stancePicked)(void* world, uint64_t character);
    const char* (*stringText)(uint32_t id);
};

bool Install(const Callbacks& callbacks);
bool InstallStances(); // server stances + fallback for attacks the look's stance doesn't have
void ForgetStances();  // characters are gone
void SetLog(void (*log)(const char*, ...));
void* BuildWorld(void* out, void** world, void* input, void* resources, void* fallback, void* callbacks,
                 void* (*original)(void*, void*, void*, void*, void*, void*));
bool ShieldTemplate(void* itemTemplate);
uint32_t VisualOf(void* itemTemplate); // falls back to the root's
void* RootOf(void* itemTemplate);      // or itself
void AddPaperdollLook(void* request, uint8_t slot, void* params);
struct SheetScope
{ // set while the paperdoll builds a slot
    SheetScope(void* params, bool raging);
    ~SheetScope();
    void* previous;
    alignas(8) unsigned char storage[32];
};

// Dyes. Colours come from the item's Dye component (ResolveItemDye). A look should show the dye of the item
// it came from, not whoever is wearing it, so that read is answered by us while a look is being built.
bool InstallDyes();
// bank type: 0 visual, 5 material, 27 material preset. nullptr if missing
void* GameResource(uint32_t type, uint32_t id);
// True if we found what's needed to recolour in place. Otherwise a recolour rebuilds the model.
bool MaterialDefaultsReady();
// Models on empty slots name the character as their item and get pulled out of the status model queue, so
// they can have the look's effects without the character's. If false they don't get effects at all.
extern bool lookModelsOwned;
#ifndef SLOTMOG_RELEASE
void LogModelChecks();
extern uint32_t devLastVisual; // dev
#endif
struct DyeScope
{ // nullptr = no dye
    explicit DyeScope(const Dye* dye);
    ~DyeScope();
    bool previousActive, previousSet;
    Dye previous;
};

}
