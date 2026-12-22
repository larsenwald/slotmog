#include "empty_slots.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <map>
#include <mutex>
#include <new>
#include <utility>
#include "MinHook.h"
#include "game_addresses.h"
#include "weapon_pose.h"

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

// record in the EquipmentTypes table, modded types are in there too
constexpr size_t TypeMainStowed = 0x24, TypeMainDrawn = 0x28, TypeOffStowed = 0x2c, TypeOffDrawn = 0x30,
                 TypeOneStowed = 0x34, TypeOneDrawn = 0x38, TypeFamily1H = 0x1c, TypeFamily2H = 0x20;

// 2H stance families. These only have a stance when the off hand is empty
bool TwoHandedFamily(uint32_t family)
{
    if (!cb.keptString || !family || family == weapon_pose::NoString)
        return false;
    static const char* const names[] = {"Sword2H", "Polearm2H", "Generic2H", "Staff2H", "Spear2H", "Bow2H", "Crossbow2H"};
    static uint32_t families[7]{};
    for (int i = 0; i < 7; ++i)
        if (cb.keptString(families[i], names[i]) == family)
            return true;
    return false;
}

// families that have an off-hand-only stance
bool IsFamily(uint32_t family, uint32_t& kept, const char* name)
{
    return cb.keptString && family && cb.keptString(kept, name) == family;
}
uint32_t shieldFamily = 0, smallFamily = 0;

// unset bones are the string "NONE"
uint32_t Bone(void* record, size_t offset)
{
    static uint32_t none = 0;
    const uint32_t id = Field<uint32_t>(record, offset);
    return cb.keptString && cb.keptString(none, "NONE") == id ? weapon_pose::NoString : id;
}

weapon_pose::Bones PlainBones()
{
    static uint32_t ids[4]{};
    if (!cb.keptString)
        return {weapon_pose::NoString, weapon_pose::NoString, weapon_pose::NoString, weapon_pose::NoString, weapon_pose::NoString};
    return {cb.keptString(ids[0], "Dummy_Sheath_Upper_L"), cb.keptString(ids[1], "Dummy_Sheath_Upper_R"),
            cb.keptString(ids[2], "Dummy_L_Hand"), cb.keptString(ids[3], "Dummy_R_Hand"),
            cb.keptString(smallFamily, "Small1H")};
}

weapon_pose::Type ReadType(const uint64_t type[2])
{
    weapon_pose::Type t;
    t.shield = IsShieldType({type[0], type[1]});
    auto record = type[0] || type[1] ? Game<uint8_t* (*)(const uint64_t*)>(AddressId::FindEquipmentType)(type) : nullptr;
    if (!record)
        return t;
    t.known = true;
    t.mainStowed = Bone(record, TypeMainStowed);
    t.mainDrawn = Bone(record, TypeMainDrawn);
    t.offStowed = Bone(record, TypeOffStowed);
    t.offDrawn = Bone(record, TypeOffDrawn);
    t.oneStowed = Bone(record, TypeOneStowed);
    t.oneDrawn = Bone(record, TypeOneDrawn);
    t.family1H = Field<uint32_t>(record, TypeFamily1H);
    t.family2H = Field<uint32_t>(record, TypeFamily2H);
    t.alwaysTwoHanded = TwoHandedFamily(t.family1H);
    t.shieldStance = IsFamily(t.family1H, shieldFamily, "Shield1H");
    t.loneOffStance = t.shieldStance || IsFamily(t.family1H, smallFamily, "Small1H");
    return t;
}

// 0 = unknown
uint32_t TemplateProperties(void* itemTemplate)
{
    const uint32_t flags = itemTemplate && cb.templateWeaponFlags ? cb.templateWeaponFlags(itemTemplate) : ~0u;
    return flags == ~0u ? 0 : flags;
}

weapon_pose::Piece ItemPiece(void* world, uint64_t item, bool drawn)
{
    weapon_pose::Piece p;
    p.kind = weapon_pose::Kind::Item;
    p.drawn = drawn;
    p.properties = cb.itemProperties ? cb.itemProperties(world, item) : 0;
    uint64_t type[2]{}, lookType[2]{}, realType[2]{};
    cb.itemType(world, item, type); // client side, so already the look's type
    void* real = nullptr;
    void* shown = cb.itemTemplates ? cb.itemTemplates(item, &real) : nullptr;
    p.worn = shown && real && shown != real;
    uint32_t properties;
    if (cb.lookGrip && cb.lookGrip(item, lookType, &properties))
    {
        p.worn = true;
        p.properties = properties;
        std::memcpy(type, lookType, sizeof type);
    }
    p.type = ReadType(type);
    p.realType = real && TemplateType(real, realType) ? ReadType(realType) : p.type;
    return p;
}

// same but for a server item
weapon_pose::Piece ServerPiece(void* world, uint64_t item)
{
    weapon_pose::Piece p;
    p.kind = weapon_pose::Kind::Item;
    p.drawn = true;
    p.properties = cb.itemProperties(world, item);
    uint64_t type[2]{};
    cb.itemType(world, item, type);
    p.type = p.realType = ReadType(type);
    StanceLook look;
    if (!cb.serverLook(world, item, look))
        return p;
    p.worn = true;
    if (look.hasType)
        p.type = ReadType(look.type);
    if (look.hasType && look.hasFlags)
        p.properties = look.weaponFlags;
    return p;
}

weapon_pose::Piece LookPiece(void* itemTemplate, bool drawn)
{
    weapon_pose::Piece p;
    uint64_t type[2]{};
    if (!itemTemplate || !TemplateType(itemTemplate, type))
        return p;
    p.type = ReadType(type);
    if (p.type.shield)
        return p; // no shield looks on an empty hand
    p.kind = weapon_pose::Kind::Look;
    p.drawn = drawn;
    p.properties = TemplateProperties(itemTemplate);
    return p;
}

bool HasLooks(const weapon_pose::Piece& a, const weapon_pose::Piece& b)
{
    return a.kind == weapon_pose::Kind::Look || b.kind == weapon_pose::Kind::Look || a.worn || b.worn;
}

struct Pair
{
    weapon_pose::Piece main, off;
};
bool IsOffHand(uint8_t slot)
{
    return slot == 4 || slot == 6;
}
uint8_t MainSlot(uint8_t slot)
{
    return slot >= 5 ? 5 : 3;
}

// paperdoll version, uses whatever set is selected
Pair SheetPair(void* world, uint64_t character, uint8_t mainSlot, bool drawn, uint8_t bodyFlags)
{
    Pair pair;
    Looks looks;
    const bool hasLooks = cb.findLooks(world, character, looks);
    for (uint8_t i = 0; i < 2; ++i)
    {
        const uint8_t slot = mainSlot + i;
        weapon_pose::Piece& piece = i ? pair.off : pair.main;
        uint64_t item = NullItem;
        Game<FindEquipment>(AddressId::FindEquippedItem)(&item, world, &character, slot, false);
        if (IsValid(item))
            piece = ItemPiece(world, item, drawn);
        else if (hasLooks && looks.templates[slot] && Game<SlotVisible>(AddressId::IsEquipmentVisible)(cb.campMode(world, character), slot, bodyFlags))
            piece = LookPiece(looks.templates[slot], drawn);
    }
    return pair;
}

bool Raging(void* world, uint64_t character)
{
    return cb.alternativeGrip && cb.alternativeGrip(world, character);
}

// paperdoll slot being built right now (world uses worldContext)
struct SheetContext
{
    void* world;
    uint64_t character;
    bool drawn, raging;
};
thread_local SheetContext* sheetContext;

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
    uint32_t visual = VisualOf(itemTemplate);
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

void SubmitWorldRequest(void* out, void* input, void* resources, void* slots, VisualRequest& request,
                        uint8_t slot, uint64_t item = NullItem)
{ // item the model belongs to, can be null
    auto resource = Field<uint32_t>(resources, 0);
    Game<SetFixedString>(AddressId::AssignFixedString)(&Field<uint32_t>(&request, 0x18), &resource);
    // The body being dressed, or its copy in photo mode
    // scenes. Cloth collides with this one.
    Field<uint64_t>(&request, 0x20) = Field<uint64_t>(input, 0x80);
    Field<uint64_t>(&request, 0x48) = item;
    Field<uint16_t>(&request, 0x50) = IsWeaponSlot(slot) ? 0x21d : 0x1d; // same flag real weapons get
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

uint64_t WorldCharacterOf(void* input)
{
    auto owner = Field<uint64_t*>(input, 0x70);
    return owner ? *owner : Field<uint64_t>(input, 0x80);
}

// What's in the builder's slot map ({ item, u8 drawn }) plus our looks. Put away shields aren't in it.
Pair WorldPair(void* world, uint64_t character, void* slots, uint8_t mainSlot, uint8_t bodyFlags)
{
    Pair pair;
    Looks looks;
    const bool hasLooks = cb.findLooks(world, character, looks);
    for (uint8_t i = 0; i < 2; ++i)
    {
        const uint8_t slot = mainSlot + i;
        weapon_pose::Piece& piece = i ? pair.off : pair.main;
        auto entry = static_cast<uint8_t*>(MapValue<uint8_t>(slots, slot));
        if (entry && IsValid(Field<uint64_t>(entry, 0)))
            piece = ItemPiece(world, Field<uint64_t>(entry, 0), Field<uint8_t>(entry, 8) != 0);
        else if (hasLooks && looks.templates[slot] && (slot == 4 && RealShieldIn(world, character, slot) || !HasItem(world, character, slot)) &&
                 Game<SlotVisible>(AddressId::IsEquipmentVisible)(cb.campMode(world, character), slot, bodyFlags))
            piece = LookPiece(looks.templates[slot], false);
    }
    return pair;
}

// Ask the selector where an empty slot look hangs (bone + attachment point)
bool SetWeaponSockets(void* request, void* itemTemplate, uint8_t slot, const weapon_pose::Hand& hand);

void AddWorldLooks(void* out, void* world, void* input, void* resources, const WorldContext& context)
{
    if (!context.characterTemplate || !world || !resources)
        return;
    uint64_t character = WorldCharacterOf(input);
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
        SubmitWorldRequest(out, input, resources, slots, request, slot, item);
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
    const Pair pair = WorldPair(world, character, slots, ranged ? 5 : 3, context.bodyFlags);
    const weapon_pose::Pose pose = weapon_pose::Decide(weapon_pose::View::World, pair.main, pair.off, false, PlainBones());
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
        const weapon_pose::Hand& hand = IsOffHand(slot) ? pose.off : pose.main;
        if (IsWeaponSlot(slot) && !hand.shown)
            continue;

        if (slot == 0 && context.helmetBuilt)
        {
            submit(const_cast<WorldContext&>(context).helmet, slot, lookModelsOwned ? character : NullItem);
            continue;
        }
        VisualRequest request;
        Game<InitRequest>(AddressId::InitVisualRequest)(&request);
        const bool built = IsWeaponSlot(slot)
                               ? FillWeaponVisual(&request, itemTemplate, slot) &&
                                     SetWeaponSockets(&request, itemTemplate, slot, hand)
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

// bone selector (0x141b53870). only step in when a look is involved
SelectSockets originalSelectSockets;

void OverrideBone(const weapon_pose::Hand& hand, uint32_t* bone)
{
    if (hand.bone != weapon_pose::NoString && *bone != hand.bone)
        Game<SetFixedString>(AddressId::AssignFixedString)(bone, &hand.bone);
}

// dev: check weapon_pose.h against the real game on every call and count hits as well as misses.
// command is "posecheck"
#ifndef SLOTMOG_RELEASE
std::atomic<uint32_t> modelOk[3], modelBad[3]; // selector args, bone, stance
bool ModelCheck(int what, bool ok)
{
    ++(ok ? modelOk : modelBad)[what];
    return ok;
}
#endif

bool WeaponArgs(uint8_t slot, const weapon_pose::Args& game, weapon_pose::Hand& hand, weapon_pose::Type& shownType)
{
    Pair pair;
    weapon_pose::View view;
    bool raging;
    if (worldContext)
    {
        const uint64_t character = worldContext->input ? WorldCharacterOf(worldContext->input) : NullItem;
        if (!worldContext->world || !IsValid(character))
            return false;
        view = weapon_pose::View::World;
        raging = Raging(worldContext->world, character);
        pair = WorldPair(worldContext->world, character, Field<void*>(worldContext->input, 0), MainSlot(slot), worldContext->bodyFlags);
    }
    else if (sheetContext)
    {
        view = weapon_pose::View::Sheet;
        raging = sheetContext->raging;
        pair = SheetPair(sheetContext->world, sheetContext->character, MainSlot(slot), sheetContext->drawn, sheetContext->drawn);
    }
    else
        return false;
    const weapon_pose::Piece& self = IsOffHand(slot) ? pair.off : pair.main;
    if (self.kind != weapon_pose::Kind::Item)
        return false;
    const weapon_pose::Pose pose = weapon_pose::Decide(view, pair.main, pair.off, raging, PlainBones());
    hand = IsOffHand(slot) ? pose.off : pose.main;
    shownType = self.type;
    const bool looks = HasLooks(pair.main, pair.off);
#ifndef SLOTMOG_RELEASE
    const weapon_pose::Args& out = hand.args;
    if (!looks && !ModelCheck(0, out == game))
        DEV_LOG("pose: MODEL DIFFERS slot %u view %d: game %d%d%d%d model %d%d%d%d", slot, (int)view, game.drawn, game.offHand, game.oneHanded,
                game.alternative, out.drawn, out.offHand, out.oneHanded, out.alternative);
#else
    (void)game;
#endif
    return looks; // no looks, leave it alone
}

void SelectSocketsForPair(const TypeGuid* type, uint8_t drawn, uint8_t offHand, uint8_t versatile, uint8_t alternative,
                          uint8_t slot, uint32_t* bone, uint32_t* sourceBone)
{
    const weapon_pose::Args game{drawn != 0, offHand != 0, versatile != 0, alternative != 0};
    weapon_pose::Hand hand;
    weapon_pose::Type shownType;
    const bool posed = type && IsWeaponSlot(slot) && WeaponArgs(slot, game, hand, shownType);
    if (posed)
    {
        const weapon_pose::Args& a = hand.args;
        DEV_LOG("pose: slot %u %s game %d%d%d%d -> %d%d%d%d", slot, worldContext ? "world" : "sheet", game.drawn, game.offHand, game.oneHanded,
                game.alternative, a.drawn, a.offHand, a.oneHanded, a.alternative);
        drawn = a.drawn;
        offHand = a.offHand;
        versatile = a.oneHanded;
        alternative = a.alternative;
    }
    originalSelectSockets(type, drawn, offHand, versatile, alternative, slot, bone, sourceBone);
#ifndef SLOTMOG_RELEASE
    if (shownType.known)
    {
        uint32_t model = weapon_pose::SelectBone(shownType, {drawn != 0, offHand != 0, versatile != 0, alternative != 0});
        static uint32_t none = 0;
        const uint32_t got = cb.keptString(none, "NONE") == *bone ? weapon_pose::NoString : *bone;
        if (!ModelCheck(1, model == got))
            DEV_LOG("pose: MODEL DIFFERS slot %u bone %08x model %08x", slot, got, model);
        if (posed)
            DEV_LOG("pose: slot %u final bone %08x", slot, hand.bone != weapon_pose::NoString ? hand.bone : got);
    }
#endif
    if (posed)
        OverrideBone(hand, bone);
}

#ifndef SLOTMOG_RELEASE
void LogModelChecks()
{
    DEV_LOG("posecheck: arguments %u ok %u bad, bones %u ok %u bad, stances %u ok %u bad", modelOk[0].load(), modelBad[0].load(), modelOk[1].load(),
            modelBad[1].load(), modelOk[2].load(), modelBad[2].load());
}
#endif

namespace
{
bool SetWeaponSockets(void* request, void* itemTemplate, uint8_t slot, const weapon_pose::Hand& hand)
{
    const weapon_pose::Args& a = hand.args;
    const TypeGuid type = EquipmentType(itemTemplate);
    if (!type.lo && !type.hi)
        return false;
    originalSelectSockets(&type, a.drawn, a.offHand, a.oneHanded, a.alternative, slot, &Field<uint32_t>(request, 0x10), &Field<uint32_t>(request, 0x14));
    OverrideBone(hand, &Field<uint32_t>(request, 0x10));
    DEV_LOG("pose: look on empty slot %u %d%d%d%d bone %08x", slot, a.drawn, a.offHand, a.oneHanded, a.alternative, Field<uint32_t>(request, 0x10));
    return Field<uint32_t>(request, 0x10) != 0xFFFFFFFF;
}
}

// animation set for main + off hand. client and server HAVE to agree, the server times hits with it
using PickAnimationSet = void (*)(uint64_t* context, char a, char b, uint32_t* out, int c);
using ResolveFamilies = void (*)(void* context, uint64_t* main, uint64_t* off, uint32_t* outMain, uint32_t* outOff);
PickAnimationSet originalPickAnimationSet;
ResolveFamilies originalResolveFamilies;
thread_local uint64_t stanceCharacter = NullItem;
bool stancesReady = false;
thread_local bool askReal = false;       // use the real weapons' stance
thread_local bool looksAnswered = false; // last answer involved a look

void PickPaperdollAnimationSet(uint64_t* context, char a, char b, uint32_t* out, int c)
{
    const uint64_t previous = stanceCharacter;
    stanceCharacter = context ? context[0] : NullItem;
    originalPickAnimationSet(context, a, b, out, c);
    stanceCharacter = previous;
}

void ResolveFamiliesForPair(void* context, uint64_t* main, uint64_t* off, uint32_t* outMain, uint32_t* outOff)
{
    originalResolveFamilies(context, main, off, outMain, outOff);
    auto global = *Game<uint8_t**>(AddressId::ClientSingleton);
    void* clientWorld = global ? Field<void*>(global, 0x1a8) : nullptr;
    void* world = context ? Field<void*>(context, 0) : nullptr;
    if (!world || !cb.itemType)
        return;
    const bool server = world != clientWorld;
    if (askReal && server)
        return;
    if (server && !stancesReady)
        return;
    const bool mainReal = main && IsValid(*main), offReal = off && IsValid(*off);
    Pair pair;
    weapon_pose::View view = weapon_pose::View::World;
    if (!server && IsValid(stanceCharacter))
    {
        const int selected = cb.selectedWeaponSet ? cb.selectedWeaponSet(world, stanceCharacter) : -1;
        if (selected >= 0)
        {
            view = weapon_pose::View::Sheet;
            pair = SheetPair(world, stanceCharacter, selected == 1 ? 5 : 3, true, 1);
            // fill in whichever hand the game left out
            if (!mainReal && pair.main.kind == weapon_pose::Kind::Item)
                pair.main = {};
            if (!offReal && pair.off.kind == weapon_pose::Kind::Item)
                pair.off = {};
        }
    }
    if (mainReal)
        pair.main = server ? ServerPiece(world, *main) : ItemPiece(world, *main, true);
    if (offReal)
        pair.off = server ? ServerPiece(world, *off) : ItemPiece(world, *off, true);
#ifndef SLOTMOG_RELEASE
    if (GetEnvironmentVariableA("SLOTMOG_STACK", nullptr, 0) || GetFileAttributesA("slotmog_stack") != INVALID_FILE_ATTRIBUTES)
    {
        void* frames[12];
        const int n = RtlCaptureStackBackTrace(1, 12, frames, nullptr);
        auto base = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
        char line[300];
        int at = 0;
        for (int i = 0; i < n; ++i)
            at += snprintf(line + at, sizeof line - at, " %llx", (unsigned long long)(reinterpret_cast<uint8_t*>(frames[i]) - base + 0x140000000ull));
        DEV_LOG("stance stack:%s", line);
    }
#endif
    if (askReal)
    { // client items already have the look's type, so that answer was for the looks
        auto own = [&](weapon_pose::Piece& p, uint64_t item)
        { p.worn = false; p.type = p.realType; p.properties = cb.itemProperties(world, item); };
        if (mainReal)
            own(pair.main, *main);
        if (offReal)
            own(pair.off, *off);
    }
    const weapon_pose::Pose pose = weapon_pose::Decide(view, pair.main, pair.off, false, PlainBones());
    if (!askReal && !HasLooks(pair.main, pair.off))
    {
#ifndef SLOTMOG_RELEASE
        if ((mainReal || offReal) && (!mainReal || pair.main.type.known) && (!offReal || pair.off.type.known) &&
            !ModelCheck(2, (!mainReal || pose.mainFamily == *outMain) && (!offReal || pose.offFamily == *outOff)))
            DEV_LOG("pose: MODEL DIFFERS stance %08x %08x model %08x %08x", *outMain, *outOff, pose.mainFamily, pose.offFamily);
#endif
        return;
    }
    looksAnswered = true;
    auto assign = [](uint32_t* out, uint32_t family)
    {
        if (!out || family == weapon_pose::NoString || *out == family)
            return;
        Game<SetFixedString>(AddressId::AssignFixedString)(out, &family);
    };
    assign(outMain, pose.mainFamily);
    assign(outOff, pose.offFamily);
}

// staves have no Sneak Attack, so a dagger that looks like a staff just stood there. fall back to the real stance
using StanceKey = std::pair<void*, uint32_t>; // (ls::AnimationSetComponent, the look's stance)
std::mutex stanceMutex;
std::map<StanceKey, uint32_t> realStances; // -> real stance. both point into
                                           // the stance table, not refcounted here
std::atomic<int> realStanceCount{0};

using PickStance = uint32_t* (*)(uint32_t* out, void* context, uint64_t* character, int set);
using ThrownStance = void (*)(void* context, uint64_t* character, uint64_t* item, uint32_t* out);
PickStance originalPickStance;
ThrownStance originalThrownStance;

// NoString when it's the same as the shown one
void RememberStance(void* world, uint64_t character, uint32_t shown, uint32_t real)
{
    void* set = cb.animationSet(world, character);
    if (!set || shown == weapon_pose::NoString)
        return;
    DEV_LOG("stance: world %p character %016llx set %p shown %08x real %08x (component says %08x)", world, character, set, shown, real, Field<uint32_t>(set, 0x10));
    std::lock_guard<std::mutex> lock(stanceMutex);
    if (real == weapon_pose::NoString || real == shown)
        realStances.erase({set, shown});
    else
        realStances[{set, shown}] = real;
    realStanceCount = static_cast<int>(realStances.size());
}

template <class Ask>
void PickBoth(void* context, uint64_t* character, uint32_t* out, Ask ask)
{
    looksAnswered = false;
    ask(out);
    uint32_t real = weapon_pose::NoString;
    if (looksAnswered)
    {
        askReal = true;
        ask(&real);
        askReal = false;
    }
    void* world = Field<void*>(context, 0);
    RememberStance(world, *character, *out, real);
    const uint32_t none = weapon_pose::NoString;
    if (real != none)
        Game<SetFixedString>(AddressId::AssignFixedString)(&real, &none);
    cb.stancePicked(world, *character);
}

uint32_t* PickStanceForLooks(uint32_t* out, void* context, uint64_t* character, int set)
{
    PickBoth(context, character, out, [&](uint32_t* o)
             { originalPickStance(o, context, character, set); });
    return out;
}

void ThrownStanceForLooks(void* context, uint64_t* character, uint64_t* item, uint32_t* out)
{
    PickBoth(context, character, out, [&](uint32_t* o)
             { originalThrownStance(context, character, item, o); });
}

struct FoundAnimation
{
    void* set;
    void* animation;
    uint32_t stance;
}; // nothing found, no animation
using FindAnimation = FoundAnimation* (*)(FoundAnimation* out, void* sets, const uint32_t* name, const uint32_t* stance, const uint32_t* slot,
                                          bool fallback, bool anySlot);
FindAnimation originalFindAnimation;

// Idle/run/reaction anims only come from the look. If the stance doesn't have one then neither do we,
// same as a real weapon of that type.
constexpr const char* kPoseAnimations[] = {
#include "pose_table.inc"
};
bool IsPose(uint32_t name)
{
    const char* text = cb.stringText(name);
    return text && std::binary_search(std::begin(kPoseAnimations), std::end(kPoseAnimations), text,
                                      [](const char* a, const char* b)
                                      { return strcmp(a, b) < 0; });
}

FoundAnimation* FindAnimationForLook(FoundAnimation* out, void* sets, const uint32_t* name, const uint32_t* stance, const uint32_t* slot,
                                     bool fallback, bool anySlot)
{
    FoundAnimation* found = originalFindAnimation(out, sets, name, stance, slot, fallback, anySlot);
    if (found->animation || !sets || !stance || !realStanceCount)
        return found;
    uint32_t real = weapon_pose::NoString;
    {
        std::lock_guard<std::mutex> lock(stanceMutex);
        auto it = realStances.find({sets, *stance});
        if (it == realStances.end())
            return found;
        real = it->second;
    }
    if (IsPose(*name))
        return found;
    found = originalFindAnimation(out, sets, name, &real, slot, fallback, anySlot);
#ifndef SLOTMOG_RELEASE
    if (GetFileAttributesA("slotmog_anim") != INVALID_FILE_ATTRIBUTES)
    {
        void* frames[10];
        const int n = RtlCaptureStackBackTrace(1, 10, frames, nullptr);
        auto base = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
        char line[300];
        int at = 0;
        for (int i = 0; i < n; ++i)
            at += snprintf(line + at, sizeof line - at, " %llx", (unsigned long long)(reinterpret_cast<uint8_t*>(frames[i]) - base + 0x140000000ull));
        DEV_LOG("missing animation: set %p name %08x stance %08x real %08x %s fb%d any%d:%s", sets, *name, *stance, real, found->animation ? "FOUND" : "none", fallback, anySlot, line);
    }
#endif
    return found;
}

void ForgetStances()
{
    std::lock_guard<std::mutex> lock(stanceMutex);
    realStances.clear();
    realStanceCount = 0;
}

bool InstallStances()
{
    struct
    {
        AddressId address;
        void* hook;
        void** original;
    } hooks[] = {
        {AddressId::PickStance, (void*)&PickStanceForLooks, (void**)&originalPickStance},
        {AddressId::ThrownStance, (void*)&ThrownStanceForLooks, (void**)&originalThrownStance},
        {AddressId::FindAnimation, (void*)&FindAnimationForLook, (void**)&originalFindAnimation},
    };
    for (auto& h : hooks)
        if (!game_addresses::Address(h.address))
            return false;
    for (auto& h : hooks)
        stancesReady = MH_CreateHook(Game<void*>(h.address), h.hook, h.original) == MH_OK && (stancesReady || &h == hooks);
    if (!stancesReady)
        for (auto& h : hooks)
            MH_RemoveHook(Game<void*>(h.address));
    return stancesReady;
}

bool Install(const Callbacks& callbacks)
{
    cb = callbacks;
    return MH_CreateHook(Game<void*>(AddressId::SelectWeaponSockets), &SelectSocketsForPair,
                         reinterpret_cast<void**>(&originalSelectSockets)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::PaperdollWeaponAnimationSet), &PickPaperdollAnimationSet,
                         reinterpret_cast<void**>(&originalPickAnimationSet)) == MH_OK &&
           MH_CreateHook(Game<void*>(AddressId::WeaponAnimationFamilies), &ResolveFamiliesForPair,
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
uint32_t VisualOf(void* itemTemplate)
{
    const uint32_t visual = Field<uint32_t>(itemTemplate, 0x74);
    if (visual != 0xFFFFFFFF)
        return visual;
    void* root = RootTemplate(itemTemplate);
    return root ? Field<uint32_t>(root, 0x74) : visual;
}

void* RootOf(void* itemTemplate)
{
    return itemTemplate ? RootTemplate(itemTemplate) : nullptr;
}

SheetScope::SheetScope(void* params, bool raging) : previous(sheetContext)
{
    auto global = *Game<uint8_t**>(AddressId::ClientSingleton);
    void* world = global ? Field<void*>(global, 0x1a8) : nullptr;
    static_assert(sizeof(storage) >= sizeof(SheetContext));
    if (!world || !params)
        return;
    sheetContext = new (storage) SheetContext{world, Field<uint64_t>(params, 0x28), ((Field<uint8_t>(params, 0x20) >> 3) & 1) != 0, raging};
}
SheetScope::~SheetScope()
{
    sheetContext = static_cast<SheetContext*>(previous);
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
    const bool drawn = (flags >> 3) & 1;
    const Pair pair = SheetPair(world, character, MainSlot(slot), drawn, drawn);
    const weapon_pose::Pose pose = weapon_pose::Decide(weapon_pose::View::Sheet, pair.main, pair.off, sheetContext && sheetContext->raging, PlainBones());
    const weapon_pose::Hand& hand = IsOffHand(slot) ? pose.off : pose.main;
    if (!hand.shown || (IsOffHand(slot) ? pair.off : pair.main).kind != weapon_pose::Kind::Look)
        return;
    if (FillWeaponVisual(request, itemTemplate, slot) && SetWeaponSockets(request, itemTemplate, slot, hand) && lookModelsOwned)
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
