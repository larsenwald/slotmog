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
using FindLooks = bool (*)(void* world, uint64_t character, Looks& looks);
struct Callbacks
{
    FindLooks findLooks;
    uint8_t (*campMode)(void* world, uint64_t character);
    bool (*heldTwoHanded)(void* world, uint64_t item);         // the item is a weapon that takes both hands
    int (*selectedWeaponSet)(void* world, uint64_t character); // 0 melee, 1 ranged, -1 dunno
    uint32_t (*keptString)(uint32_t& id, const char* text);    // string id, recreated if the string table was rebuilt
    void* (*itemTemplates)(uint64_t item, void** real);        // template shown + its
                                                               // own one. nullptr if the slot is hidden
    bool (*itemType)(void* world, uint64_t item, uint64_t type[2]);
    bool (*twoHandedType)(const uint64_t type[2]); // a type that always takes both hands
    // item with another type's look: owner, slot and its real flags
    bool (*crossmogItem)(const void* equipable, uint64_t* character, uint8_t* slot, uint32_t* weaponFlags);
    // runs after every IterateEquipment call, gets the same callback
    void (*afterEquipmentWalk)(void** world, uint64_t* character, void** functor);
    // type and Weapon Properties of the look on an equipped weapon. false = no look
    bool (*lookGrip)(uint64_t item, uint64_t type[2], uint32_t* weaponFlags);
    uint32_t (*templateWeaponFlags)(void* itemTemplate); // ~0u if unknown
};

bool Install(const Callbacks& callbacks);
void SetLog(void (*log)(const char*, ...));
void* BuildWorld(void* out, void** world, void* input, void* resources, void* fallback, void* callbacks,
                 void* (*original)(void*, void*, void*, void*, void*, void*));
bool ShieldTemplate(void* itemTemplate);
void* RootOf(void* itemTemplate); // or itself
// 1 = 1H family is really a 2H one, 0 = no, -1 = unknown type
int TypeTakesBothHands(const uint64_t type[2]);
void AddPaperdollLook(void* request, uint8_t slot, void* params);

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
