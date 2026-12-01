#include "empty_slots.h"

#include <cstddef>

namespace empty_slots
{
namespace
{

uintptr_t imageBase;
FindLooks findLooks;
GetCampMode getCampMode;

template <class T>
T Game(uintptr_t rva)
{
    return reinterpret_cast<T>(imageBase + rva);
}
template <class T>
T& Field(void* object, size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset);
}

using CopyVisuals = void* (*)(void*, void*);
using FindEquipment = uint64_t* (*)(uint64_t*, void*, uint64_t*, uint8_t, bool);
using SlotVisible = bool (*)(uint8_t, uint8_t, uint8_t);
using ResolveRoot = void* (*)(void*, const uint32_t*);
using SlotFlags = uint32_t (*)(uint8_t, uint8_t);
using ApplyColors = void (*)(void*, void*);

bool IsWeaponSlot(uint8_t slot)
{
    return slot >= 3 && slot <= 6;
}
bool IsValid(uint64_t handle)
{
    return handle != NullItem && (handle >> 54) <= 0x40;
}

bool HasItem(void* world, uint64_t character, uint8_t slot)
{
    uint64_t item = NullItem;
    Game<FindEquipment>(0x11050e0)(&item, world, &character, slot, false);
    return IsValid(item);
}

void* RootTemplate(void* itemTemplate)
{
    if (!(Field<uint32_t>(itemTemplate, 0x1c) >> 29))
        return itemTemplate;
    return Game<ResolveRoot>(0x3aed660)(*Game<void**>(0x6048940), &Field<uint32_t>(itemTemplate, 0x14));
}

bool FillVisuals(void* request, void* itemTemplate, const void* body, uint8_t slot)
{
    void* root = RootTemplate(itemTemplate);
    if (!root)
        return false;
    void* equipment = Field<void*>(root, 0x428);
    if (!equipment)
        return false;
    void* visuals = Game<void* (*)(void*, const void*)>(0x111a3a0)(equipment, body);
    if (Field<int>(visuals, 0xc) < 1)
        return false;
    Game<CopyVisuals>(0x078b4e0)(request, visuals);
    if (Game<bool (*)(void*, const void*)>(0x111a480)(equipment, body))
        Field<uint32_t>(request, 0x1c) |= 0x20;
    Field<uint32_t>(request, 0x1c) |= Game<SlotFlags>(0x1b53830)(1, slot);
    if (void* colors = Field<void*>(equipment, 0x330))
    {
        Game<ApplyColors>(0x3caff10)(colors, &Field<uint64_t>(request, 0x38));
        if (Field<int>(request, 0x44))
            Field<uint8_t>(request, 0x53) |= 1;
    }
    return true;
}

}

bool Install(uintptr_t base, FindLooks lookup, GetCampMode camp)
{
    imageBase = base;
    findLooks = lookup;
    getCampMode = camp;
    return true;
}

void AddPaperdollLook(void* request, uint8_t slot, void* params)
{
    if (slot >= SlotCount || IsWeaponSlot(slot) || Field<uint8_t>(request, 0x58) != 0)
        return;
    uint8_t flags = Field<uint8_t>(params, 0x20);
    if ((flags & 1) || (slot == 0 && !(flags & 2)))
        return;
    auto global = *Game<uint8_t**>(0x5fdb270);
    void* world = global ? Field<void*>(global, 0x1a8) : nullptr;
    uint64_t character = Field<uint64_t>(params, 0x28);
    if (!world || !IsValid(character))
        return;
    Looks looks;
    if (!findLooks(world, character, looks))
        return;
    void* itemTemplate = looks.templates[slot];
    if (!itemTemplate || HasItem(world, character, slot))
        return;
    if (!Game<SlotVisible>(0x4202a40)(getCampMode(world, character), slot, (flags >> 3) & 1))
        return;
    FillVisuals(request, itemTemplate, &Field<uint64_t>(params, 0x10), slot);
}

}
