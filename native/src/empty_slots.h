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
    uint32_t (*fixedString)(const char* text);                 // a retained FixedString, 0xFFFFFFFF on failure
    void* (*itemTemplates)(uint64_t item, void** real);        // template shown + its
                                                               // own one. nullptr if the slot is hidden
    bool (*itemType)(void* world, uint64_t item, uint64_t type[2]);
    bool (*twoHandedType)(const uint64_t type[2]); // a type that always takes both hands
    // item with another type's look: owner, slot and its real flags
    bool (*crossmogItem)(const void* equipable, uint64_t* character, uint8_t* slot, uint32_t* weaponFlags);
    // runs after every IterateEquipment call, gets the same callback
    void (*afterEquipmentWalk)(void** world, uint64_t* character, void** functor);
    // true = look is dyed, *dye is set
    bool (*lookDye)(uint64_t item, Dye* dye);
};

bool Install(const Callbacks& callbacks);
void SetLog(void (*log)(const char*, ...));
void* BuildWorld(void* out, void** world, void* input, void* resources, void* fallback, void* callbacks,
                 void* (*original)(void*, void*, void*, void*, void*, void*));
void AddPaperdollLook(void* request, uint8_t slot, void* params);

// Dyes. Colours come from the item's Dye component (ResolveItemDye). A look should show the dye of the item
// it came from, not whoever is wearing it, so that read is answered by us while a look is being built.
bool InstallDyes();
// bank type: 0 visual, 5 material, 27 material preset. nullptr if missing
void* GameResource(uint32_t type, uint32_t id);
// True if we found what's needed to recolour in place. Otherwise a recolour rebuilds the model.
bool MaterialDefaultsReady();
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
