#include "empty_slots.h"

#include <cstddef>
#include <cstdio>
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

// 2H look = no off hand
bool LookTakesBothHands(void* itemTemplate)
{
    uint64_t type[2];
    return itemTemplate && cb.twoHandedType && TemplateType(itemTemplate, type) && cb.twoHandedType(type);
}

bool SetWeaponSockets(void* request, void* itemTemplate, uint8_t slot, uint8_t drawn)
{
    TypeGuid type = Field<TypeGuid>(itemTemplate, TemplateEquipmentType);
    if (!type.lo && !type.hi)
    {
        if (void* root = RootTemplate(itemTemplate))
            type = Field<TypeGuid>(root, TemplateEquipmentType);
    }
    if (!type.lo && !type.hi)
        return false;
    Game<SelectSockets>(AddressId::SelectWeaponSockets)(&type, drawn, slot == 4 || slot == 6, 0, 0, slot,
                                                        &Field<uint32_t>(request, 0x10), &Field<uint32_t>(request, 0x14));
    DEV_LOG("empty slot %u: type %016llx%016llx sockets %08x %08x", slot, type.hi, type.lo,
            Field<uint32_t>(request, 0x10), Field<uint32_t>(request, 0x14));
    return Field<uint32_t>(request, 0x10) != 0xFFFFFFFF;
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
bool RangedSetActive(void* world, uint64_t character, void* slots)
{
    auto in = [&](uint8_t s)
    { auto v = static_cast<uint64_t*>(MapValue<uint8_t>(slots, s)); return v && IsValid(*v); };
    if (in(5) || in(6))
        return true;
    if (in(3) || in(4))
        return false;
    return HasItem(world, character, 3) || HasItem(world, character, 4);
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
                        uint8_t slot)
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
    // Switching weapon sets is an update, not a full rebuild, and updates skip a request with no item if the old entry
    // was empty. Mark it like a full rebuild does.
    if (IsWeaponSlot(slot))
        visualFlags |= 8;
    Field<uint8_t>(&request, 0x54) = slot;
    PutWorldRequest(out, slot, request);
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
    auto submit = [&](VisualRequest& request, uint8_t slot)
    {
        SubmitWorldRequest(out, input, resources, character, slots, request, slot);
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
        if (!itemTemplate || HasItem(world, character, slot))
            continue;
        auto item = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot));
        if (item && IsValid(*item))
            continue;
        if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(camp, slot, context.bodyFlags))
            continue;
        if (IsWeaponSlot(slot) && (slot >= 5) != ranged)
            continue;
        if (slot == 4 || slot == 6)
        { // 2H, no off hand
            auto main = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot - 1));
            if (main && IsValid(*main) && cb.heldTwoHanded(world, *main))
                continue;
            if (!HasItem(world, character, slot - 1) && LookTakesBothHands(looks.templates[slot - 1]))
                continue;
        }

        VisualRequest request;
        Game<InitRequest>(AddressId::InitVisualRequest)(&request);
        const bool built = IsWeaponSlot(slot)
                               ? FillWeaponVisual(&request, itemTemplate, slot) && SetWeaponSockets(&request, itemTemplate, slot, 0)
                               : FillVisuals(&request, itemTemplate, &Field<uint64_t>(context.characterTemplate, 0x2d0), slot);
        if (built)
            submit(request, slot);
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
}

}

void SetLog(void (*log)(const char*, ...))
{
    logFn = log;
}

// the game has nowhere to put a shield so it just vanishes. every skeleton has a Dummy_Sheath_Shield bone that
// nothing uses though, hang it there
SelectSockets originalSelectSockets;
bool OneHandedGrip(const TypeGuid* type, uint8_t slot);

void SelectSocketsWithShield(const TypeGuid* type, uint8_t drawn, uint8_t offHand, uint8_t versatile, uint8_t twoHanded,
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
    if (drawn || !type || !IsShieldType(*type))
        return;
    static uint32_t shieldBone = 0xFFFFFFFF;
    if (shieldBone == 0xFFFFFFFF && cb.fixedString)
        shieldBone = cb.fixedString("Dummy_Sheath_Shield");
    if (shieldBone != 0xFFFFFFFF)
        Game<SetFixedString>(AddressId::AssignFixedString)(bone, &shieldBone);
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
    static uint32_t families[7]{};
    static bool ready = false;
    if (!ready)
    {
        if (!cb.fixedString)
            return false;
        const char* names[] = {"Sword2H", "Polearm2H", "Generic2H", "Staff2H", "Spear2H", "Bow2H", "Crossbow2H"};
        for (int i = 0; i < 7; ++i)
            families[i] = cb.fixedString(names[i]);
        ready = true;
    }
    for (uint32_t f : families)
        if (f == family && f != 0xFFFFFFFF)
            return true;
    return false;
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
        mainTwoHanded = cb.twoHandedType(mainType);
    // shield looks on an empty hand stay on the back, no shield stance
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
        assign(outMain, FamilyOf(mainType));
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
    return MH_CreateHook(Game<void*>(AddressId::SelectWeaponSockets), &SelectSocketsWithShield,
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

// put away shields aren't in the slot map. add it back on its sheath bone if the melee set is showing
void AddSheathedShield(void* out, void* world, void* input, void* resources, const WorldContext& context)
{
    constexpr uint8_t slot = 4;
    if (!context.characterTemplate || !world || !resources || !cb.itemTemplates)
        return;
    auto owner = Field<uint64_t*>(input, 0x70);
    uint64_t character = owner ? *owner : Field<uint64_t>(input, 0x80);
    if (!IsValid(character))
        return;
    auto slots = Field<void*>(input, 0);
    auto inMap = static_cast<uint64_t*>(MapValue<uint8_t>(slots, slot));
    if (inMap && IsValid(*inMap))
        return;
    uint64_t item = NullItem;
    Game<FindEquipment>(AddressId::FindEquippedItem)(&item, world, &character, slot, false);
    if (!IsValid(item) || RangedSetActive(world, character, slots))
        return;
    if (!Game<SlotVisible>(AddressId::IsEquipmentVisible)(cb.campMode(world, character), slot, context.bodyFlags))
        return;
    void* real = nullptr;
    void* shown = cb.itemTemplates(item, &real);
    if (!shown || !real || !IsShield(real))
        return;
    VisualRequest request;
    Game<InitRequest>(AddressId::InitVisualRequest)(&request);
    if (FillWeaponVisual(&request, shown, slot) && SetWeaponSockets(&request, shown, slot, 0))
        SubmitWorldRequest(out, input, resources, character, slots, request, slot);
    Game<void (*)(void*)>(AddressId::DestroyVisualRequest)(&request);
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
    AddSheathedShield(out, *world, input, resources, context);
    return out;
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
        FillVisuals(request, itemTemplate, &Field<uint64_t>(params, 0x10), slot);
        return;
    }
    // paperdoll only shows the selected set
    const int selected = cb.selectedWeaponSet ? cb.selectedWeaponSet(world, character) : -1;
    if (selected < 0 || (slot >= 5) != (selected == 1))
        return;
    if (slot == 4 || slot == 6)
    {
        uint64_t main = NullItem;
        Game<FindEquipment>(AddressId::FindEquippedItem)(&main, world, &character, slot - 1, false);
        if (IsValid(main) && cb.heldTwoHanded(world, main))
            return;
        if (!IsValid(main) && LookTakesBothHands(looks.templates[slot - 1]))
            return;
    }
    // can't hold a 2H look next to a real off hand item, keep it put away
    uint8_t drawn = (flags >> 3) & 1;
    if ((slot == 3 || slot == 5) && LookTakesBothHands(itemTemplate) && HasItem(world, character, slot + 1))
        drawn = 0;
    // always on the back
    if ((slot == 4 || slot == 6) && IsShield(itemTemplate))
        drawn = 0;
    if (FillWeaponVisual(request, itemTemplate, slot))
        SetWeaponSockets(request, itemTemplate, slot, drawn);
}

}
