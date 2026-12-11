#include "empty_slots.h"

#include <cstddef>
#include <intrin.h>
#include "MinHook.h"
#include "game_addresses.h"

namespace empty_slots
{
namespace
{
using AddressId = game_addresses::Id;

FindLooks findLooks;
GetCampMode getCampMode;

template <class T>
T Game(AddressId id)
{
    return game_addresses::Get<T>(id);
}
template <class T>
T& Field(void* object, size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset);
}

using InitRequest = void* (*)(void*);
using CopyVisuals = void* (*)(void*, void*);
using SetFixedString = void (*)(uint32_t*, const uint32_t*);
using FindEquipment = uint64_t* (*)(uint64_t*, void*, uint64_t*, uint8_t, bool);
using SlotVisible = bool (*)(uint8_t, uint8_t, uint8_t);
using ResolveRoot = void* (*)(void*, const uint32_t*);
using SlotFlags = uint32_t (*)(uint8_t, uint8_t);
using ApplyColors = void (*)(void*, void*);

struct VisualRequest
{
    alignas(8) uint8_t bytes[0x58]{};
};
using WorldCharacter = void (*)(void*, void*, void*, void**, void*, uint8_t*);
WorldCharacter originalWorldCharacter;
struct WorldContext
{
    void* characterTemplate = nullptr;
    uint8_t bodyFlags = 0;
};
thread_local WorldContext* worldContext;

void CaptureWorldCharacter(void* input, void* resources, void* callbacks, void** characterTemplate,
                           void* scratch, uint8_t* weaponDisplay)
{
    originalWorldCharacter(input, resources, callbacks, characterTemplate, scratch, weaponDisplay);
    if (worldContext && _ReturnAddress() == Game<void*>(AddressId::WorldTemplateReturn))
    {
        worldContext->characterTemplate = *characterTemplate;
        worldContext->bodyFlags = Field<uint8_t>(input, 0x6c);
    }
}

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
    Game<FindEquipment>(AddressId::FindEquippedItem)(&item, world, &character, slot, false);
    return IsValid(item);
}

void* RootTemplate(void* itemTemplate)
{
    if (!(Field<uint32_t>(itemTemplate, 0x1c) >> 29))
        return itemTemplate;
    return Game<ResolveRoot>(AddressId::ResolveRootTemplate)(*Game<void**>(AddressId::gGlobalTemplateManager), &Field<uint32_t>(itemTemplate, 0x14));
}

bool FillVisuals(void* request, void* itemTemplate, const void* body, uint8_t slot)
{
    void* root = RootTemplate(itemTemplate);
    if (!root)
        return false;
    void* equipment = Field<void*>(root, 0x428);
    if (!equipment)
        return false;
    void* visuals = Game<void* (*)(void*, const void*)>(AddressId::GetEquipmentVisuals)(equipment, body);
    if (Field<int>(visuals, 0xc) < 1)
        return false;
    Game<CopyVisuals>(AddressId::CopyVisualArray)(request, visuals);
    if (Game<bool (*)(void*, const void*)>(AddressId::HasEquipmentVisualFlag)(equipment, body))
        Field<uint32_t>(request, 0x1c) |= 0x20;
    Field<uint32_t>(request, 0x1c) |= Game<SlotFlags>(AddressId::EquipmentSlotFlags)(1, slot);
    if (void* colors = Field<void*>(equipment, 0x330))
    {
        Game<ApplyColors>(AddressId::ApplyTemplateColors)(colors, &Field<uint64_t>(request, 0x38));
        if (Field<int>(request, 0x44))
            Field<uint8_t>(request, 0x53) |= 1;
    }
    return true;
}

template <class Key>
void* MapValue(void* map, uint8_t slot)
{
    if (!map)
        return nullptr;
    int size = Field<int>(map, 8);
    if (size <= 0)
        return nullptr;
    int index = Field<int*>(map, 0)[slot % size];
    auto keys = Field<Key*>(map, 0x20);
    auto next = Field<int*>(map, 0x10);
    for (; index >= 0; index = next[index])
    {
        if (keys[index] == slot)
            return Field<uint8_t*>(map, 0x30) + size_t(index) * 0x10;
    }
    return nullptr;
}

struct InsertResult
{
    bool inserted;
    uint32_t index;
};
void PutWorldRequest(void* map, uint8_t slot, VisualRequest& request)
{
    const int oldSize = Field<int>(map, 0x2c);
    InsertResult position{};
    Game<void* (*)(void*, InsertResult*, uint8_t*)>(AddressId::InsertVisualMapKey)(map, &position, &slot);
    const int capacity = Field<int>(map, 0x28);
    if (capacity > Field<int>(map, 0x38))
    {
        auto begin = Field<VisualRequest*>(map, 0x30);
        auto end = oldSize ? begin + oldSize : begin;
        Game<int (*)(void*, int, VisualRequest**, VisualRequest**)>(AddressId::GrowVisualMap)(
            &Field<void*>(map, 0x30), capacity, &begin, &end);
    }
    auto& entry = Field<VisualRequest*>(map, 0x30)[position.index];
    if (position.inserted)
    {
        entry = {};
        Game<InitRequest>(AddressId::InitVisualRequest)(&entry);
    }
    Game<CopyVisuals>(AddressId::MoveVisualRequest)(&entry, &request); // move engine arrays
}

void AddWorldLooks(void* out, void* world, void* input, void* resources, const WorldContext& context)
{
    if (!context.characterTemplate || !world || !resources)
        return;
    auto owner = Field<uint64_t*>(input, 0x70);
    uint64_t character = owner ? *owner : Field<uint64_t>(input, 0x80);
    if (!IsValid(character))
        return;
    Looks looks;
    if (!findLooks(world, character, looks))
        return;
    uint8_t camp = getCampMode(world, character);
    auto slots = Field<void*>(input, 0);
    for (uint8_t slot = 0; slot < SlotCount; ++slot)
    {
        void* itemTemplate = looks.templates[slot];
        if (!itemTemplate || IsWeaponSlot(slot) || HasItem(world, character, slot))
            continue;
        auto item = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot));
        if (item && IsValid(*item))
            continue;
        if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(camp, slot, context.bodyFlags))
            continue;

        VisualRequest request;
        Game<InitRequest>(AddressId::InitVisualRequest)(&request);
        if (FillVisuals(&request, itemTemplate, &Field<uint64_t>(context.characterTemplate, 0x2d0), slot))
        {
            auto resource = Field<uint32_t>(resources, 0);
            Game<SetFixedString>(AddressId::AssignFixedString)(&Field<uint32_t>(&request, 0x18), &resource);
            Field<uint64_t>(&request, 0x20) = character;
            Field<uint16_t>(&request, 0x50) = 0x1d;
            uint8_t& visualFlags = Field<uint8_t>(&request, 0x53);
            visualFlags = (visualFlags & 0xe5) | 2;
            if (!Field<void*>(input, 0x60))
                visualFlags |= 0x10;
            if (slots && (Field<uint8_t>(slots, 0x40) & 1))
                visualFlags |= 8;
            Field<uint8_t>(&request, 0x54) = slot;
            PutWorldRequest(out, slot, request);
        }
        Game<void (*)(void*)>(AddressId::DestroyVisualRequest)(&request);
    }
}

using IterateEquipment = void (*)(void**, uint64_t*, void**);
IterateEquipment originalIterate;

void AddEmptyMasks(void** world, uint64_t* character, void** functor)
{
    auto context = static_cast<void**>(functor[4]);
    if (!context)
        return;
    Looks looks;
    if (!findLooks(*world, *character, looks))
        return;
    uint64_t inventory = NullItem;
    Game<void (*)(uint64_t*, void**, uint64_t*)>(AddressId::FindEquipmentInventory)(&inventory, world, character);
    void* slots = Game<void* (*)(void*, uint64_t)>(AddressId::GetInventorySlots)(*world, inventory);
    for (uint8_t slot = 0; slot < SlotCount; ++slot)
    {
        void* itemTemplate = looks.templates[slot];
        if (!itemTemplate || IsWeaponSlot(slot))
            continue;
        auto item = static_cast<uint64_t*>(MapValue<uint16_t>(slots, slot));
        if (item && IsValid(*item))
            continue;
        if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(*static_cast<uint8_t*>(context[0]), slot,
                                                              *static_cast<uint8_t*>(context[1])))
            continue;
        uint32_t flags = *static_cast<uint32_t*>(context[5]);
        constexpr unsigned maskBits[SlotCount]{7, 8, 9, 32, 32, 32, 32, 32, 5, 10, 4,
                                               32, 32, 32, 32, 32, 32, 11, 12};
        if (slot == 0)
        {
            if (!*static_cast<uint8_t*>(context[3]))
                continue;
            void* settings = *static_cast<void**>(context[4]);
            if (settings && (Field<uint8_t>(settings, 0xc1) || Field<uint8_t>(settings, 0xc3)) && (flags & (1u << 7)))
                continue;
            // let the stock callback see the helmet's hair tags
            uint64_t empty = NullItem;
            Game<void (*)(void*, uint8_t, uint64_t*)>(AddressId::SlotMaskCallback)(functor + 1, slot, &empty);
        }
        else if (maskBits[slot] < 32 && (flags & (1u << maskBits[slot])))
        {
            continue;
        }
        void* root = RootTemplate(itemTemplate);
        void* equipment = root ? Field<void*>(root, 0x428) : nullptr;
        if (!equipment || !Game<bool (*)(void*, void*)>(AddressId::CanApplyBodyMask)(context[11], *static_cast<void**>(context[12])))
            continue;
        struct Body
        {
            uint64_t first, second;
        };
        Body body = *static_cast<Body*>(context[13]);
        Game<void (*)(void*, Body*, void*, void*)>(AddressId::ApplyBodyMask)(equipment, &body, context[14], context[15]);
    }
}

void MaskIterator(void** world, uint64_t* character, void** functor)
{
    originalIterate(world, character, functor);
    if (_ReturnAddress() == Game<void*>(AddressId::MaskIteratorReturn) && functor[1] == Game<void*>(AddressId::SlotMaskCallback))
        AddEmptyMasks(world, character, functor);
}

}

bool Install(FindLooks lookup, GetCampMode camp)
{
    findLooks = lookup;
    getCampMode = camp;
    return MH_CreateHook(Game<void*>(AddressId::ResolveWorldCharacter), &CaptureWorldCharacter,
                         reinterpret_cast<void**>(&originalWorldCharacter)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::IterateEquipment), &MaskIterator,
                         reinterpret_cast<void**>(&originalIterate)) == MH_OK;
}

void* BuildWorld(void* out, void** world, void* input, void* resources, void* fallback, void* callbacks,
                 void* (*original)(void*, void*, void*, void*, void*, void*))
{
    WorldContext context;
    auto previous = worldContext;
    worldContext = &context;
    original(out, world, input, resources, fallback, callbacks);
    worldContext = previous;
    AddWorldLooks(out, *world, input, resources, context);
    return out;
}

void AddPaperdollLook(void* request, uint8_t slot, void* params)
{
    if (slot >= SlotCount || IsWeaponSlot(slot) || Field<uint8_t>(request, 0x58) != 0)
        return;
    uint8_t flags = Field<uint8_t>(params, 0x20);
    if ((flags & 1) || (slot == 0 && !(flags & 2)))
        return;
    auto global = *Game<uint8_t**>(AddressId::ClientSingleton);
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
    if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(getCampMode(world, character), slot, (flags >> 3) & 1))
        return;
    FillVisuals(request, itemTemplate, &Field<uint64_t>(params, 0x10), slot);
}

}
