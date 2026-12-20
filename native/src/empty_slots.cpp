#include "empty_slots.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include "MinHook.h"
#include "game_addresses.h"

namespace empty_slots
{
namespace
{
using AddressId = game_addresses::Id;

Callbacks cb{};
void (*logFn)(const char*, ...) = nullptr;
#ifdef SLOTMOG_RELEASE
#define DEV_LOG(...) ((void)0)
#else
#define DEV_LOG(...) (logFn ? logFn(__VA_ARGS__) : (void)0)
#endif

template <class T>
T Game(AddressId id)
{
    return game_addresses::Get<T>(id);
}
}

void* GameResource(uint32_t type, uint32_t id)
{
    auto global = reinterpret_cast<uint8_t**>(game_addresses::Address(AddressId::ResourceManagerPtr));
    uint8_t* manager = global ? *global : nullptr;
    if (!manager)
        return nullptr;
    auto tls = *reinterpret_cast<uint8_t**>(__readgsqword(0x58));
    const int8_t index = *reinterpret_cast<int8_t*>(tls + 0x5d8);
    auto container = *reinterpret_cast<uint8_t**>(manager + index * 8 + 0x20);
    if (!container)
        return nullptr;
    container += 8;
    using Get = void* (*)(void*, uint32_t, const uint32_t*);
    return (*reinterpret_cast<Get**>(container))[5](container, type, &id);
}

bool MaterialDefaultsReady()
{
    return game_addresses::Address(AddressId::ResourceManagerPtr) && game_addresses::Address(AddressId::GrowColorArray);
}

namespace
{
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
    void* world = nullptr;
    void* input = nullptr;
    bool helmetBuilt = false;
    VisualRequest helmet; // slot 0, built in the head step
};
void BuildEmptyHelmet(WorldContext& context, void* callbacks, void* scratch);
thread_local WorldContext* worldContext;

void CaptureWorldCharacter(void* input, void* resources, void* callbacks, void** characterTemplate,
                           void* scratch, uint8_t* weaponDisplay)
{
    originalWorldCharacter(input, resources, callbacks, characterTemplate, scratch, weaponDisplay);
    if (worldContext && _ReturnAddress() == Game<void*>(AddressId::WorldTemplateReturn))
    {
        worldContext->characterTemplate = *characterTemplate;
        worldContext->bodyFlags = Field<uint8_t>(input, 0x6c);
        BuildEmptyHelmet(*worldContext, callbacks, scratch);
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

constexpr size_t TemplateEquipmentType = 0x578; // ItemTemplate: OverrideableProperty<Guid> EquipmentTypeID
struct TypeGuid
{
    uint64_t lo, hi;
};

// Weapons hang off bones named by the equipment type (Dummy_Sheath_Ranged etc). Empty slot = no item to
// read it from, so call the game's socket selector ourselves with the look's type. Always sheathed.
using SelectSockets = void (*)(const TypeGuid*, uint8_t drawn, uint8_t offHand, uint8_t versatile, uint8_t twoHanded,
                               uint8_t slot, uint32_t* bone, uint32_t* sourceBone);
bool IsShieldType(const TypeGuid& type)
{
    return type.lo == 0x40fc6cebfac6dd3aull && type.hi == 0xd98ac33c6f3991e8ull;
}

TypeGuid EquipmentType(void* itemTemplate)
{
    TypeGuid type = Field<TypeGuid>(itemTemplate, TemplateEquipmentType);
    if (!type.lo && !type.hi)
        if (void* root = RootTemplate(itemTemplate))
            type = Field<TypeGuid>(root, TemplateEquipmentType);
    return type;
}

bool IsShield(void* itemTemplate)
{
    return IsShieldType(EquipmentType(itemTemplate));
}

bool TemplateType(void* itemTemplate, uint64_t type[2])
{
    TypeGuid t = EquipmentType(itemTemplate);
    type[0] = t.lo;
    type[1] = t.hi;
    return t.lo || t.hi;
}

// Weapon Properties for the grip. 0 = unknown, leave it
constexpr uint32_t TwoHandedProperty = 0x400, VersatileProperty = 0x800;
uint32_t GripProperties(void* itemTemplate)
{
    const uint32_t flags = itemTemplate && cb.templateWeaponFlags ? cb.templateWeaponFlags(itemTemplate) : ~0u;
    return flags == ~0u ? 0 : flags & (TwoHandedProperty | VersatileProperty);
}

// 2H look = no off hand
bool LookTakesBothHands(void* itemTemplate)
{
    uint64_t type[2];
    if (!itemTemplate)
        return false;
    if (cb.twoHandedType && TemplateType(itemTemplate, type) && cb.twoHandedType(type))
        return true;
    return (GripProperties(itemTemplate) & TwoHandedProperty) != 0;
}

uint8_t OtherHand(uint8_t slot)
{
    return slot == 3 || slot == 5 ? slot + 1 : slot - 1;
}

// is anything in the other hand (item or visible look)
bool OtherHandBusy(void* world, uint64_t character, const Looks& looks, uint8_t slot)
{
    const uint8_t other = OtherHand(slot);
    return HasItem(world, character, other) || (looks.templates[other] && !IsShield(looks.templates[other]));
}

// otherHandBusy: versatile goes one handed
bool SetWeaponSockets(void* request, void* itemTemplate, uint8_t slot, uint8_t drawn, bool otherHandBusy)
{
    TypeGuid type = Field<TypeGuid>(itemTemplate, TemplateEquipmentType);
    if (!type.lo && !type.hi)
    {
        if (void* root = RootTemplate(itemTemplate))
            type = Field<TypeGuid>(root, TemplateEquipmentType);
    }
    if (!type.lo && !type.hi)
        return false;
    const uint8_t versatile = otherHandBusy && (GripProperties(itemTemplate) & VersatileProperty);
    Game<SelectSockets>(AddressId::SelectWeaponSockets)(&type, drawn, slot == 4 || slot == 6, versatile, 0, slot,
                                                        &Field<uint32_t>(request, 0x10), &Field<uint32_t>(request, 0x14));
    DEV_LOG("empty slot %u: type %016llx%016llx sockets %08x %08x", slot, type.hi, type.lo,
            Field<uint32_t>(request, 0x10), Field<uint32_t>(request, 0x14));
    return Field<uint32_t>(request, 0x10) != 0xFFFFFFFF;
}

}
#ifndef SLOTMOG_RELEASE
uint32_t devLastVisual = 0xFFFFFFFF;
#endif
bool lookModelsOwned = false;
namespace
{

// colours that aren't in the request (+0x38) keep whatever the last dye set, so put all of them in.
// visual (bank 0): { object, material, lod } x 0xC at +0x68. material (bank 5): vec3 params x 0x24 at +0x70
constexpr uint32_t BankVisual = 0, BankMaterial = 5;
struct ColorEntry
{
    uint32_t name;
    float value[3];
    uint8_t enabled, pad[3];
};
static_assert(sizeof(ColorEntry) == 0x14, "request colour entry");
struct ColorList
{
    ColorEntry* items;
    int32_t capacity, size;
};

bool HasColor(const ColorList& list, uint32_t name)
{
    for (int i = 0; i < list.size; ++i)
        if (list.items[i].name == name)
            return true;
    return false;
}

void AddMaterialDefaults(ColorList& list, uint32_t materialId)
{
    auto material = static_cast<uint8_t*>(GameResource(BankMaterial, materialId));
    if (!material)
        return;
    auto params = Field<uint8_t*>(material, 0x70);
    const int count = Field<int32_t>(material, 0x7c);
    if (!params || count <= 0 || count > 256)
        return;
    for (int i = 0; i < count; ++i)
    {
        uint8_t* p = params + i * 0x24;
        const uint32_t name = Field<uint32_t>(p, 0);
        if (name == 0xFFFFFFFF || HasColor(list, name))
            continue;
        if (list.size >= list.capacity)
        {
            Game<void (*)(ColorList*, int)>(AddressId::GrowColorArray)(&list, list.capacity * 2 > list.size + 1 ? list.capacity * 2 : list.size + 1);
            if (list.size >= list.capacity)
                return;
        }
        ColorEntry& e = list.items[list.size];
        e.name = 0xFFFFFFFF;
        Game<SetFixedString>(AddressId::AssignFixedString)(&e.name, &name);
        std::memcpy(e.value, p + 8, sizeof e.value);
        e.enabled = 1;
        e.pad[0] = e.pad[1] = e.pad[2] = 0;
        ++list.size;
    }
}

void AddMaterialDefaultsSEH(void* request)
{
    __try
    {
        auto& list = Field<ColorList>(request, 0x38);
        auto visuals = Field<uint32_t*>(request, 0);
        const int count = Field<int32_t>(request, 0xc);
        if (!visuals || count <= 0 || count > 64)
            return;
        for (int v = 0; v < count; ++v)
        {
            auto visual = static_cast<uint8_t*>(GameResource(BankVisual, visuals[v]));
            if (!visual)
                continue;
            auto objects = Field<uint8_t*>(visual, 0x68);
            const int n = Field<int32_t>(visual, 0x74);
            if (!objects || n <= 0 || n > 256)
                continue;
            uint32_t done[16];
            int doneCount = 0; // LODs share materials
            for (int o = 0; o < n; ++o)
            {
                const uint32_t materialId = Field<uint32_t>(objects + o * 0xC, 4);
                bool seen = false;
                for (int k = 0; k < doneCount; ++k)
                    seen |= done[k] == materialId;
                if (seen)
                    continue;
                if (doneCount < 16)
                    done[doneCount++] = materialId;
                AddMaterialDefaults(list, materialId);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

thread_local bool dyeActive = false;
thread_local Dye dyeValue{};
thread_local bool dyeSet = false; // dyeActive = we answer, dyeSet = with dyeValue (otherwise no dye)

bool FillVisuals(void* request, void* itemTemplate, const void* body, uint8_t slot, const Dye* dye = nullptr)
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
#ifndef SLOTMOG_RELEASE
    if (Field<int>(request, 0xc) > 0 && Field<void*>(request, 0))
    {
        devLastVisual = *Field<uint32_t*>(request, 0);
    }
#endif
    if (dye)
    { // stock colour step but it reads the look's dye
        struct
        {
            uint64_t unused[2];
            uint64_t item;
        } ref{{}, NullItem};
        DyeScope scope(dye);
        Game<void (*)(void*, void*, void*)>(AddressId::ApplyItemColors)(request, &ref, equipment);
    }
    else if (void* colors = Field<void*>(equipment, 0x330))
    {
        Game<ApplyColors>(AddressId::ApplyTemplateColors)(colors, &Field<uint64_t>(request, 0x38));
    }
    if (MaterialDefaultsReady())
        AddMaterialDefaultsSEH(request);
    if (Field<int>(request, 0x44))
        Field<uint8_t>(request, 0x53) |= 1;
    return true;
}

// Weapons use the template's own visual (+0x74), not an armour visual set. Stock builder pushes that id for
// kind 0 items.
bool FillWeaponVisual(void* request, void* itemTemplate, uint8_t slot)
{
    uint32_t visual = Field<uint32_t>(itemTemplate, 0x74);
    if (visual == 0xFFFFFFFF)
        if (void* root = RootTemplate(itemTemplate))
            visual = Field<uint32_t>(root, 0x74);
    if (visual == 0xFFFFFFFF)
        return false;
    struct
    {
        uint32_t* data;
        int capacity;
        int size;
    } one{&visual, 1, 1};
    Game<CopyVisuals>(AddressId::CopyVisualArray)(request, &one);
    Field<uint32_t>(request, 0x1c) |= Game<SlotFlags>(AddressId::EquipmentSlotFlags)(0, slot);
    return true;
}

template <class Key>
void* MapValue(void* map, uint8_t slot);

// Slot map only has the active set's weapons (3/4 melee or 5/6 ranged). Follow that for empty slots too.
// If neither set is in there, an equipped weapon that's missing means its set is the inactive one.
// Nothing equipped at all -> melee
bool IsShield(void* itemTemplate);

// put away shields are missing from the map too so a shield on its own tells us nothing
bool RealShieldIn(void* world, uint64_t character, uint8_t slot)
{
    uint64_t item = NullItem;
    Game<FindEquipment>(AddressId::FindEquippedItem)(&item, world, &character, slot, false);
    void* real = nullptr;
    if (!IsValid(item) || !cb.itemTemplates)
        return false;
    cb.itemTemplates(item, &real);
    return real && IsShield(real);
}

bool RangedSetActive(void* world, uint64_t character, void* slots)
{
    auto in = [&](uint8_t s)
    { auto v = static_cast<uint64_t*>(MapValue<uint8_t>(slots, s)); return v && IsValid(*v); };
    if (in(5) || in(6))
        return true;
    if (in(3) || in(4))
        return false;
    return HasItem(world, character, 3) || (HasItem(world, character, 4) && !RealShieldIn(world, character, 4));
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

void SubmitWorldRequest(void* out, void* input, void* resources, uint64_t character, void* slots, VisualRequest& request,
                        uint8_t slot, uint64_t item = NullItem)
{ // item the model belongs to, can be null
    auto resource = Field<uint32_t>(resources, 0);
    Game<SetFixedString>(AddressId::AssignFixedString)(&Field<uint32_t>(&request, 0x18), &resource);
    Field<uint64_t>(&request, 0x20) = character;
    Field<uint64_t>(&request, 0x48) = item;
    Field<uint16_t>(&request, 0x50) = 0x1d;
    uint8_t& visualFlags = Field<uint8_t>(&request, 0x53);
    visualFlags = (visualFlags & 0xe5) | 2;
    if (!Field<void*>(input, 0x60))
        visualFlags |= 0x10;
    if (slots && (Field<uint8_t>(slots, 0x40) & 1))
        visualFlags |= 8;
    // Switching weapon sets or camp clothes is an update, not a full rebuild, and updates skip a request with no
    // item if the old entry was empty. Which ours always is after a hide. Mark it like a full rebuild does.
    visualFlags |= 8;
    Field<uint8_t>(&request, 0x54) = slot;
    PutWorldRequest(out, slot, request);
}

// helmets need the head step (callbacks +0x28), otherwise the hair sticks out. head data only exists inside the builder
void BuildEmptyHelmet(WorldContext& context, void* callbacks, void* scratch)
{
    if (!context.world || !context.input || !callbacks || !scratch)
        return;
    auto owner = Field<uint64_t*>(context.input, 0x70);
    uint64_t character = owner ? *owner : Field<uint64_t>(context.input, 0x80);
    if (!IsValid(character) || HasItem(context.world, character, 0))
        return;
    Looks looks;
    if (!cb.findLooks(context.world, character, looks) || !looks.templates[0])
        return;
    void* root = RootTemplate(looks.templates[0]);
    void* equipment = root ? Field<void*>(root, 0x428) : nullptr;
    void* head = Field<void*>(callbacks, 0x28);
    if (!equipment || !head || !context.characterTemplate)
        return;
    void* body = &Field<uint64_t>(context.characterTemplate, 0x2d0);
    if (!FillVisuals(&context.helmet, looks.templates[0], body, 0, looks.dyed[0] ? &looks.dyes[0] : nullptr))
        return;
    auto vtable = *static_cast<void***>(head);
    const uint8_t mode = reinterpret_cast<uint8_t (*)(void*, void*)>(vtable[3])(head, scratch);
    if (mode)
    {
        Field<uint8_t>(&context.helmet, 0x52) = mode;
        reinterpret_cast<void (*)(void*, void*, void*, uint8_t, void*, void*)>(vtable[2])(head, &context.helmet, scratch, mode, body, equipment);
    }
    context.helmetBuilt = true;
    DEV_LOG("empty helmet look: head step %u", mode);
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
    if (!cb.findLooks(world, character, looks))
        return;
    uint8_t camp = cb.campMode(world, character);
    auto slots = Field<void*>(input, 0);
    bool ranged = RangedSetActive(world, character, slots);
    // No real weapon in the selected set -> game shows the other set (unarmed with a bow on your back).
    // If we have looks in the selected set show those instead and drop the other set.
    bool hideOtherSet = false;
    const int selected = cb.selectedWeaponSet ? cb.selectedWeaponSet(world, character) : -1;
    if (selected >= 0 && (selected == 1) != ranged)
    {
        const uint8_t first = selected == 1 ? 5 : 3;
        const bool empty = !HasItem(world, character, first) && !HasItem(world, character, first + 1);
        if (empty && (looks.templates[first] || looks.templates[first + 1]))
        {
            ranged = selected == 1;
            hideOtherSet = true;
        }
    }
    auto submit = [&](VisualRequest& request, uint8_t slot, uint64_t item = NullItem)
    {
        SubmitWorldRequest(out, input, resources, character, slots, request, slot, item);
    };
    if (hideOtherSet)
    {
        for (uint8_t slot = ranged ? 3 : 5, last = slot + 1; slot <= last; ++slot)
        {
            auto item = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot));
            if (!item || !IsValid(*item))
                continue;
            VisualRequest request; // no visuals, clears the slot
            Game<InitRequest>(AddressId::InitVisualRequest)(&request);
            submit(request, slot);
            Game<void (*)(void*)>(AddressId::DestroyVisualRequest)(&request);
        }
    }
    for (uint8_t slot = 0; slot < SlotCount; ++slot)
    {
        void* itemTemplate = looks.templates[slot];
        if (!itemTemplate)
            continue;
        auto item = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot));
        if (item && IsValid(*item))
            continue;
        // Put away shield that looks like a weapon goes on that weapon's sheath bone. The game skips it otherwise.
        const bool putAwayShield = slot == 4 && !IsShield(itemTemplate) && RealShieldIn(world, character, slot);
        if (!putAwayShield && HasItem(world, character, slot))
            continue;
        if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(camp, slot, context.bodyFlags))
            continue;
        if (IsWeaponSlot(slot) && (slot >= 5) != ranged)
            continue;
        if (slot == 4 && IsShield(itemTemplate))
            continue; // put away shields don't go anywhere
        // off hand looks on empty slots stay put away, even next to a 2H

        if (slot == 0 && context.helmetBuilt)
        {
            submit(const_cast<WorldContext&>(context).helmet, slot, lookModelsOwned ? character : NullItem);
            continue;
        }
        VisualRequest request;
        Game<InitRequest>(AddressId::InitVisualRequest)(&request);
        const bool built = IsWeaponSlot(slot)
                               ? FillWeaponVisual(&request, itemTemplate, slot) &&
                                     SetWeaponSockets(&request, itemTemplate, slot, 0, OtherHandBusy(world, character, looks, slot))
                               : FillVisuals(&request, itemTemplate, &Field<uint64_t>(context.characterTemplate, 0x2d0), slot,
                                             looks.dyed[slot] ? &looks.dyes[slot] : nullptr);
        // Item whose status effects play on the model. For empty slots that's the character, if lookModelsOwned.
        uint64_t owner = lookModelsOwned ? character : NullItem;
        if (putAwayShield)
            Game<FindEquipment>(AddressId::FindEquippedItem)(&owner, world, &character, slot, false);
        if (built)
            submit(request, slot, owner);
        else if (IsWeaponSlot(slot))
            DEV_LOG("empty slot %u: no request built", slot);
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
    if (!cb.findLooks(*world, *character, looks))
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
    if (cb.afterEquipmentWalk)
        cb.afterEquipmentWalk(world, character, functor);
}

}

void SetLog(void (*log)(const char*, ...))
{
    logFn = log;
}

// grip for a main hand with a look, see OneHandedGrip
SelectSockets originalSelectSockets;
bool OneHandedGrip(const TypeGuid* type, uint8_t slot);

void SelectSocketsWithGrip(const TypeGuid* type, uint8_t drawn, uint8_t offHand, uint8_t versatile, uint8_t twoHanded,
                           uint8_t slot, uint32_t* bone, uint32_t* sourceBone)
{
    // versatile flag here really means "held in one hand". game sets it from the real weapon so a greataxe look
    // ended up in the shield hand
    if (drawn && !offHand && type && (slot == 3 || slot == 5))
    {
        const bool oneHanded = OneHandedGrip(type, slot);
        if (oneHanded != (versatile != 0) && cb.crossmogItem)
        {
            uint64_t character;
            uint8_t itemSlot;
            uint32_t flags;
            if (cb.crossmogItem(type, &character, &itemSlot, &flags))
            {
                versatile = oneHanded;
                if (oneHanded)
                    twoHanded = 0;
            }
        }
    }
    originalSelectSockets(type, drawn, offHand, versatile, twoHanded, slot, bone, sourceBone);
}

// Paperdoll stance comes from the real items, so with an empty hand you just stood there with your arms down and the
// weapon floating. Give it the look's family (WeaponType_OneHanded, +0x1c). Not for the world.
using PickAnimationSet = void (*)(uint64_t* context, char a, char b, uint32_t* out, int c);
using ResolveFamilies = void (*)(void* context, uint64_t* main, uint64_t* off, uint32_t* outMain, uint32_t* outOff);
PickAnimationSet originalPickAnimationSet;
ResolveFamilies originalResolveFamilies;
thread_local uint64_t stanceCharacter = NullItem;

void PickPaperdollAnimationSet(uint64_t* context, char a, char b, uint32_t* out, int c)
{
    const uint64_t previous = stanceCharacter;
    stanceCharacter = context ? context[0] : NullItem;
    originalPickAnimationSet(context, a, b, out, c);
    stanceCharacter = previous;
}

// WeaponType_OneHanded (+0x1c)
// WeaponType_TwoHanded (+0x20)
const uint32_t* FamilyOf(const uint64_t type[2], bool twoHandedFamily = false)
{
    auto record = Game<uint8_t* (*)(const uint64_t*)>(AddressId::FindEquipmentType)(type);
    return record ? reinterpret_cast<const uint32_t*>(record + (twoHandedFamily ? 0x20 : 0x1c)) : nullptr;
}

// 2H stance families. These only have a stance when the off hand is empty
bool TwoHandedFamily(uint32_t family)
{
    if (!cb.keptString || !family || family == 0xFFFFFFFF)
        return false;
    static const char* const names[] = {"Sword2H", "Polearm2H", "Generic2H", "Staff2H", "Spear2H", "Bow2H", "Crossbow2H"};
    static uint32_t families[7]{};
    for (int i = 0; i < 7; ++i)
        if (cb.keptString(families[i], names[i]) == family)
            return true;
    return false;
}

// 2H family if Two-Handed or versatile with a free hand, otherwise 1H
const uint32_t* GripFamily(const uint64_t type[2], uint32_t properties, bool otherHandBusy)
{
    return FamilyOf(type, !otherHandBusy && (properties & (TwoHandedProperty | VersatileProperty)) != 0);
}

// hold it like the look's weapon. quarterstaffs are versatile so a javelin look got the spear stance
void LookGripFamily(uint64_t* main, uint64_t* off, uint32_t* outMain)
{
    if (!outMain || !main || !IsValid(*main) || !cb.lookGrip)
        return;
    uint64_t type[2];
    uint32_t properties;
    if (!cb.lookGrip(*main, type, &properties))
        return;
    const uint32_t* family = GripFamily(type, properties, off && IsValid(*off));
    if (family && *family != 0xFFFFFFFF && *family != *outMain)
        Game<SetFixedString>(AddressId::AssignFixedString)(outMain, family);
}

// there's no greatsword + shield stance, it fell back to the 2H one and the off hand looked broken. use the real
// weapon's family
void RealMainFamilyBesideOffHand(uint64_t* main, uint64_t* off, uint32_t* outMain)
{
    if (!outMain || !main || !off || !IsValid(*main) || !IsValid(*off) || !cb.itemTemplates)
        return;
    if (!TwoHandedFamily(*outMain))
        return;
    void* real = nullptr;
    cb.itemTemplates(*main, &real);
    if (!real)
        return;
    uint64_t type[2];
    if (!TemplateType(real, type))
        return;
    const uint32_t* family = FamilyOf(type);
    if (!family || TwoHandedFamily(*family))
        return;
    Game<SetFixedString>(AddressId::AssignFixedString)(outMain, family);
    DEV_LOG("stance: 2H look + off hand, using the real weapon");
}

void ResolveFamiliesWithLooks(void* context, uint64_t* main, uint64_t* off, uint32_t* outMain, uint32_t* outOff)
{
    originalResolveFamilies(context, main, off, outMain, outOff);
    LookGripFamily(main, off, outMain);
    RealMainFamilyBesideOffHand(main, off, outMain);
    const uint64_t character = stanceCharacter;
    if (!IsValid(character) || !cb.itemType || !cb.twoHandedType)
        return;
    auto global = *Game<uint8_t**>(AddressId::ClientSingleton);
    void* world = global ? Field<void*>(global, 0x1a8) : nullptr;
    if (!world)
        return;
    Looks looks;
    if (!cb.findLooks(world, character, looks))
        return;
    const int selected = cb.selectedWeaponSet ? cb.selectedWeaponSet(world, character) : -1;
    if (selected < 0)
        return;
    const uint8_t mainSlot = selected == 1 ? 5 : 3, offSlot = mainSlot + 1;
    const bool mainReal = main && IsValid(*main), offReal = off && IsValid(*off);
    uint64_t mainType[2]{}, offType[2]{};
    const bool mainLook = !mainReal && looks.templates[mainSlot] && !(offReal && LookTakesBothHands(looks.templates[mainSlot])) &&
                          TemplateType(looks.templates[mainSlot], mainType);
    bool mainTwoHanded = false;
    if (mainReal)
    {
        uint64_t t[2]{};
        mainTwoHanded = cb.itemType(world, *main, t) && cb.twoHandedType(t);
    }
    else if (mainLook)
        mainTwoHanded = LookTakesBothHands(looks.templates[mainSlot]);
    // no shield looks on an empty hand so no shield stance
    const bool offLook = !offReal && !mainTwoHanded && looks.templates[offSlot] && !IsShield(looks.templates[offSlot]) &&
                         TemplateType(looks.templates[offSlot], offType);
    if (!mainLook && !offLook)
        return;
    auto assign = [](uint32_t* out, const uint32_t* family)
    {
        if (out && family)
            Game<SetFixedString>(AddressId::AssignFixedString)(out, family);
    };
    if (mainLook)
        assign(outMain, GripFamily(mainType, GripProperties(looks.templates[mainSlot]), offReal || offLook));
    // not alone anymore -> one hand
    else if (mainReal && offLook && cb.itemType(world, *main, mainType))
        assign(outMain, FamilyOf(mainType));
    if (offLook)
        assign(outOff, FamilyOf(offType));
    DEV_LOG("paperdoll stance: main %s off %s", mainLook ? "look" : (mainReal ? "item" : "-"), offLook ? "look" : (offReal ? "item" : "-"));
}

// same grip the stance code above picks
bool OneHandedGrip(const TypeGuid* type, uint8_t slot)
{
    if (!cb.crossmogItem)
        return false;
    uint64_t character;
    uint8_t itemSlot;
    uint32_t flags;
    if (!cb.crossmogItem(type, &character, &itemSlot, &flags) || itemSlot != slot)
        return false;
    auto global = *Game<uint8_t**>(AddressId::ClientSingleton);
    void* world = global ? Field<void*>(global, 0x1a8) : nullptr;
    if (!world)
        return false;
    const uint8_t other = slot + 1;
    bool otherHeld = HasItem(world, character, other);
    const uint64_t lookType[2] = {type->lo, type->hi};
    if (!otherHeld && !worldContext && !(cb.twoHandedType && cb.twoHandedType(lookType)))
    { // paperdoll: off-hand look
        Looks looks;
        otherHeld = cb.findLooks(world, character, looks) && looks.templates[other] && !IsShield(looks.templates[other]) &&
                    Game<SlotVisible>(AddressId::IsEquipmentVisible)(cb.campMode(world, character), other, 0);
    }
    if (otherHeld)
        return true;
    const uint32_t* family = FamilyOf(lookType, (flags & 0xc00) != 0); // Twohanded | Versatile
    return family && !TwoHandedFamily(*family);
}

bool Install(const Callbacks& callbacks)
{
    cb = callbacks;
    return MH_CreateHook(Game<void*>(AddressId::SelectWeaponSockets), &SelectSocketsWithGrip,
                         reinterpret_cast<void**>(&originalSelectSockets)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::PaperdollWeaponAnimationSet), &PickPaperdollAnimationSet,
                         reinterpret_cast<void**>(&originalPickAnimationSet)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::WeaponAnimationFamilies), &ResolveFamiliesWithLooks,
                         reinterpret_cast<void**>(&originalResolveFamilies)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::ResolveWorldCharacter), &CaptureWorldCharacter,
                         reinterpret_cast<void**>(&originalWorldCharacter)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::IterateEquipment), &MaskIterator,
                         reinterpret_cast<void**>(&originalIterate)) == MH_OK;
}

void* BuildWorld(void* out, void** world, void* input, void* resources, void* fallback, void* callbacks,
                 void* (*original)(void*, void*, void*, void*, void*, void*))
{
    WorldContext context;
    context.world = *world;
    context.input = input;
    Game<InitRequest>(AddressId::InitVisualRequest)(&context.helmet);
    auto previous = worldContext;
    worldContext = &context;
    original(out, world, input, resources, fallback, callbacks);
    worldContext = previous;
    AddWorldLooks(out, *world, input, resources, context);
    Game<void (*)(void*)>(AddressId::DestroyVisualRequest)(&context.helmet);
    return out;
}

// Paperdoll head step for helmets (mode at params +0x21). Without this, hats that keep hair lose it here.
void PaperdollHeadStep(void* request, void* world, uint64_t character, void* itemTemplate, void* params)
{
    const uint8_t mode = Field<uint8_t>(params, 0x21);
    void* root = RootTemplate(itemTemplate);
    void* equipment = root ? Field<void*>(root, 0x428) : nullptr;
    if (!mode || !equipment)
        return;
    struct
    {
        void* data;
        uint8_t owned;
        uint8_t pad[7];
    } held{};
    void* data = nullptr;
    if (void* source = Game<void* (*)(void*, uint64_t)>(AddressId::PaperdollHeadSource)(world, character))
        data = *Game<void** (*)(void*, void*)>(AddressId::PaperdollHeadData)(source, &held);
    Game<void (*)(void*, void*, uint8_t, void*, void*)>(AddressId::ApplyHeadVisuals)(request, data, mode, &Field<uint64_t>(params, 0x10), equipment);
    if (held.owned && held.data)
    {
        Game<void (*)(void*)>(AddressId::DestroyHeadData)(held.data);
        Game<void (*)(void*, void*)>(AddressId::GameFree)(Game<void* (*)()>(AddressId::GameAllocator)(), held.data);
    }
    DEV_LOG("empty helmet look (paperdoll): head step %u", mode);
}

bool ShieldTemplate(void* itemTemplate)
{
    return itemTemplate && IsShield(itemTemplate);
}
void* RootOf(void* itemTemplate)
{
    return itemTemplate ? RootTemplate(itemTemplate) : nullptr;
}

int TypeTakesBothHands(const uint64_t type[2])
{
    const uint32_t* family = cb.keptString ? FamilyOf(type) : nullptr;
    if (!family || *family == 0xFFFFFFFF)
        return -1;
    return TwoHandedFamily(*family) ? 1 : 0;
}

void AddPaperdollLook(void* request, uint8_t slot, void* params)
{
    if (slot >= SlotCount || Field<uint8_t>(request, 0x58) != 0)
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
    if (!cb.findLooks(world, character, looks))
        return;
    void* itemTemplate = looks.templates[slot];
    if (!itemTemplate || HasItem(world, character, slot))
        return;
    if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(cb.campMode(world, character), slot, (flags >> 3) & 1))
        return;
    if (!IsWeaponSlot(slot))
    {
        if (FillVisuals(request, itemTemplate, &Field<uint64_t>(params, 0x10), slot, looks.dyed[slot] ? &looks.dyes[slot] : nullptr))
        {
            if (slot == 0)
                PaperdollHeadStep(request, world, character, itemTemplate, params);
            if (lookModelsOwned)
                Field<uint64_t>(request, 0x48) = character;
        }
        return;
    }
    // paperdoll only shows the selected set
    const int selected = cb.selectedWeaponSet ? cb.selectedWeaponSet(world, character) : -1;
    if (selected < 0 || (slot >= 5) != (selected == 1))
        return;
    // can't hold a 2H look next to a real off hand item, keep it put away
    uint8_t drawn = (flags >> 3) & 1;
    if (slot == 4 || slot == 6)
    { // 2H in the main hand, keep the off hand look put away
        uint64_t main = NullItem;
        Game<FindEquipment>(AddressId::FindEquippedItem)(&main, world, &character, slot - 1, false);
        if (IsValid(main) ? cb.heldTwoHanded(world, main) : LookTakesBothHands(looks.templates[slot - 1]))
            drawn = 0;
    }
    if ((slot == 3 || slot == 5) && LookTakesBothHands(itemTemplate) && HasItem(world, character, slot + 1))
        drawn = 0;
    if (slot == 4 && IsShield(itemTemplate))
        return; // put away shields don't go anywhere
    if (FillWeaponVisual(request, itemTemplate, slot) &&
        SetWeaponSockets(request, itemTemplate, slot, drawn, OtherHandBusy(world, character, looks, slot)) && lookModelsOwned)
        Field<uint64_t>(request, 0x48) = character; // see lookModelsOwned
}

DyeScope::DyeScope(const Dye* dye) : previousActive(dyeActive), previousSet(dyeSet), previous(dyeValue)
{
    dyeActive = true;
    dyeSet = dye != nullptr;
    if (dye)
        dyeValue = *dye;
}
DyeScope::~DyeScope()
{
    dyeActive = previousActive;
    dyeSet = previousSet;
    dyeValue = previous;
}

namespace
{
// items wearing a look: stock colours first, then AddMaterialDefaults
using ItemColors = void (*)(void* request, void* ref, void* equipment);
ItemColors originalItemColors;
void ItemColorsWithDefaults(void* request, void* ref, void* equipment)
{
    originalItemColors(request, ref, equipment);
    if (!request || !ref || !MaterialDefaultsReady())
        return;
    const uint64_t item = Field<uint64_t>(ref, 0x10);
    if (!dyeActive)
    { // only ones with a look
        void* real = nullptr;
        void* shown = item != NullItem && cb.itemTemplates ? cb.itemTemplates(item, &real) : nullptr;
        if (!shown || !real || shown == real)
            return;
    }
    AddMaterialDefaultsSEH(request);
    if (Field<int>(request, 0x44))
        Field<uint8_t>(request, 0x53) |= 1;
}

using GetDye = void* (*)(void* world, uint64_t item);
GetDye originalGetDye;
void* GetDyeWithLooks(void* world, uint64_t item)
{
    if (dyeActive)
        return dyeSet ? &dyeValue : nullptr;
    return originalGetDye(world, item);
}
}

bool InstallDyes()
{
    return MH_CreateHook(Game<void*>(AddressId::GetItemDyeComponent), &GetDyeWithLooks,
                         reinterpret_cast<void**>(&originalGetDye)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::ApplyItemColors), &ItemColorsWithDefaults,
                         reinterpret_cast<void**>(&originalItemColors)) == MH_OK;
}

}
