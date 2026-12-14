#include "picker.h"

namespace picker
{

// TODO not usable until equip, drag and the context menu are blocked during a session
bool Install(const Callbacks&)
{
    return false;
}
void Open(uint64_t, const char*, int) {}
bool Active()
{
    return false;
}

}

#ifndef SLOTMOG_RELEASE
#include "game_addresses.h"
#include "MinHook.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace picker
{
namespace
{

using game_addresses::Id;
using Getter = void* (*)(void*);
using UpdateWidgets = void (*)(uint8_t*);

struct Request
{
    uint64_t character;
    int slot;
    char uuid[37];
};

Logger log;
std::atomic<bool> installed;
std::atomic<bool> pending;
std::mutex requestMutex;
Request latest{};
#ifndef SLOTMOG_NOESIS_PROBE
UpdateWidgets updateOriginal;
#endif

const char* SlotProperty(int slot)
{
    switch (slot)
    {
    case 0:
        return "Helmet";
    case 1:
        return "Breast";
    case 2:
        return "Cloak";
    case 3:
        return "MeleeMainHand";
    case 4:
        return "MeleeOffHand";
    case 5:
        return "RangedMainHand";
    case 6:
        return "RangedOffHand";
    case 9:
        return "Boots";
    case 10:
        return "Gloves";
    case 17:
        return "VanityBody";
    case 18:
        return "VanityBoots";
    default:
        return nullptr;
    }
}

template <class T>
T At(Id id)
{
    return game_addresses::Get<T>(id);
}
template <class T>
T Virtual(void* object, unsigned slot)
{
    return (*static_cast<T**>(object))[slot];
}
template <class T>
T Read(void* object, unsigned offset)
{
    T value;
    std::memcpy(&value, static_cast<uint8_t*>(object) + offset, sizeof value);
    return value;
}

// Noesis stuff
void AddRef(void* c)
{
    if (c)
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(static_cast<uint8_t*>(c) + 8));
}
void Release(void* c)
{
    if (c && InterlockedDecrement(reinterpret_cast<volatile LONG*>(static_cast<uint8_t*>(c) + 8)) == 0)
        Virtual<void (*)(void*)>(c, 4)(c);
}

void* ClassOf(void* object)
{
    return object ? Virtual<Getter>(object, 2)(object) : nullptr;
}
const char* TypeName(void* object)
{
    void* type = ClassOf(object);
    return type ? At<const char* (*)(void*)>(Id::GetTypeName)(type) : nullptr;
}
bool IsType(void* object, const char* expected)
{
    const char* name = TypeName(object);
    return name && std::strcmp(name, expected) == 0;
}

// vtable 14 = GetVisualChildrenCount, 15 = GetVisualChild(i) (not retained), parent is +0xa8
uint32_t ChildCount(void* v)
{
    return Virtual<uint32_t (*)(void*)>(v, 14)(v);
}
void* Child(void* v, uint32_t i)
{
    return Virtual<void* (*)(void*, uint32_t)>(v, 15)(v, i);
}
void* Parent(void* v)
{
    return Read<void*>(v, 0xa8);
}
const char* ElementName(void* v)
{
    return At<const char* (*)(void*)>(Id::NoesisElementName)(v);
}

bool IsWithin(void* v, void* ancestor)
{
    for (int depth = 0; v && depth < 64; ++depth, v = Parent(v))
        if (v == ancestor)
            return true;
    return false;
}

void* FindNamed(void* v, const char* name, int depth = 0)
{
    if (!v || depth > 80)
        return nullptr;
    const char* n = ElementName(v);
    if (n && std::strcmp(n, name) == 0)
        return v;
    const uint32_t count = ChildCount(v);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
        if (void* r = FindNamed(Child(v, i), name, depth + 1))
            return r;
    return nullptr;
}

void FindTyped(void* v, const char* type, std::vector<void*>& out, int depth = 0)
{
    if (!v || depth > 40)
        return;
    if (IsType(v, type))
    {
        out.push_back(v);
        return;
    }
    const uint32_t count = ChildCount(v);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
        FindTyped(Child(v, i), type, out, depth + 1);
}

// Dependency properties. Set through the value manager (dp+0x18, vtable 17:
// SetValue(manager, object, dp, value*, priority, expression, metadata, destination)).
void* DP(Id staticId)
{
    auto p = At<void**>(staticId);
    return p ? *p : nullptr;
}
void* ValuePtr(void* object, Id dpId, uint32_t size)
{
    void* dp = DP(dpId);
    return dp ? getValueRaw(object, dp, size) : nullptr;
}
// We write to the animation layer so bindings and styles keep working underneath.
// destination 1 overwrites the base value and the layout never hears about it, needs to be 2
constexpr int Destination_Animation = 2; // 0 base value, 1 current value (written over the base), 2 animation (flag 8, value at +0x10)
void SetAnimated(void* object, Id dpId, const void* value)
{
    void* dp = DP(dpId);
    void* manager = dp ? Read<void*>(dp, 0x18) : nullptr;
    if (!manager)
        return;
    Virtual<void (*)(void*, void*, void*, const void*, uint8_t, void*, void*, int)>(manager, 17)(
        manager, object, dp, value, 0, nullptr, nullptr, Destination_Animation);
}
// 0 Visible, 1 Hidden, 2 Collapsed
void SetAnimatedVisibility(void* object, int visibility)
{
    SetAnimated(object, Id::NoesisVisibilityDP, &visibility);
}
void ClearAnimated(void* object, Id dpId)
{
    void* dp = DP(dpId);
    void* manager = dp ? Read<void*>(dp, 0x18) : nullptr;
    if (manager)
        Virtual<void (*)(void*, void*, void*)>(manager, 18)(manager, object, dp);
}

// Noesis::String: u32 size, u32 (capacity | inline flag in top byte), then 23 chars inline or a pointer
struct NsString
{
    uint32_t size;
    uint32_t capacityFlags;
    union
    {
        char inline_[24];
        const char* heap;
    };
};
std::string ReadString(const void* s)
{
    if (!s)
        return {};
    auto str = static_cast<const NsString*>(s);
    const bool isInline = (str->capacityFlags >> 24) & 1;
    const char* chars = isInline ? str->inline_ : str->heap;
    return chars ? std::string(chars, str->size) : std::string();
}
// max 23 chars
NsString InlineString(const char* text)
{
    NsString s{};
    s.size = static_cast<uint32_t>(strlen(text));
    s.capacityFlags = 0x01000017;
    std::memcpy(s.inline_, text, s.size + 1);
    return s;
}

// view model property by name (descriptor vtable 3), returns retained
class Component
{
public:
    Component() = default;
    Component(const Component&) = delete;
    Component& operator=(const Component&) = delete;
    ~Component() { Release(ptr); }
    void* ptr = nullptr;
};
void* Property(void* object, const char* name)
{
    if (!object)
        return nullptr;
    uint32_t symbol = At<uint32_t (*)(const char*)>(Id::NoesisSymbol)(name);
    for (void* type = ClassOf(object); type; type = Read<void*>(type, 0x28))
        if (auto prop = At<void* (*)(void*, uint32_t)>(Id::NoesisFindDeclaredProperty)(type, symbol))
            return prop;
    return nullptr;
}
void ReadComponent(void* object, const char* name, Component& value)
{
    if (void* prop = Property(object, name))
        Virtual<void** (*)(void*, void**, void*)>(prop, 3)(prop, &value.ptr, object);
}
// ls.Character / ls.VMItem EntityUUID
std::string Uuid(void* entityVm)
{
    void* prop = Property(entityVm, "EntityUUID");
    auto s = prop ? Virtual<void* (*)(void*, void*)>(prop, 1)(prop, entityVm) : nullptr;
    std::string u = ReadString(s);
    return u.size() == 36 ? u : std::string();
}
void* ICommand(void* command)
{
    auto type = *At<void**>(Id::NoesisICommandType);
    return type && command ? At<void* (*)(void*, void*)>(Id::NoesisCast)(type, command) : nullptr;
}
void ExecuteCommand(void* dc, const char* name, void* param)
{
    Component command;
    ReadComponent(dc, name, command);
    void* c = ICommand(command.ptr);
    if (c && Virtual<bool (*)(void*, void*)>(c, 7)(c, param))
        Virtual<void (*)(void*, void*)>(c, 8)(c, param);
    else
        log("picker: %s unavailable", name);
}

const char* SlotProperty(int slot)
{
    switch (slot)
    {
    case 0:
        return "Helmet";
    case 1:
        return "Breast";
    case 2:
        return "Cloak";
    case 3:
        return "MeleeMainHand";
    case 4:
        return "MeleeOffHand";
    case 5:
        return "RangedMainHand";
    case 6:
        return "RangedOffHand";
    case 9:
        return "Boots";
    case 10:
        return "Gloves";
    case 17:
        return "VanityBody";
    case 18:
        return "VanityBoots";
    default:
        return nullptr;
    }
}

}

void* ContentRoot(uint8_t* manager)
{
    auto layerOwner = Read<void*>(manager, 0xe0);
    auto windows = layerOwner ? Read<void*>(layerOwner, 0x60) : nullptr;
    return windows ? Read<void*>(windows, 0x2e8) : nullptr;
}

bool OpenFor(void* widget, const Request& request)
{
    if (!IsType(widget, "ls.UIWidget"))
        return false;
    const char* name = At<const char* (*)(void*)>(Id::NoesisElementName)(widget);
    if (!name || std::strcmp(name, "CharacterPanel") != 0)
        return false;
    void* dc = At<Getter>(Id::GetDataContext)(widget);
    if (!IsType(dc, "gui::DCAlchemy"))
        return false;

    Component player, character, equipment, slot, command;
    ReadComponent(dc, "CurrentPlayer", player);
    ReadComponent(player.ptr, "SelectedCharacter", character);
    const char* uuid = IsType(character.ptr, "ls.Character") ? UuidText(character.ptr) : nullptr;
    if (!uuid || _stricmp(request.uuid, uuid) != 0)
        return false;

    ReadComponent(character.ptr, "Equipment", equipment);
    const char* slotName = SlotProperty(request.slot);
    if (IsType(equipment.ptr, "ls.VMEquipment"))
        ReadComponent(equipment.ptr, slotName, slot);
    ReadComponent(dc, "ShowAvailableEquipmentCommand", command);
    auto commandType = *At<void**>(Id::NoesisICommandType);
    auto callable = commandType && command.ptr
                        ? At<void* (*)(void*, void*)>(Id::NoesisCast)(commandType, command.ptr)
                        : nullptr;
    if (!IsType(slot.ptr, "ls.VMEquipmentSlot") ||
        Read<uint8_t>(slot.ptr, 0x48) != request.slot ||
        Read<uint64_t>(slot.ptr, 0x120) != request.character || !callable ||
        !Virtual<bool (*)(void*, void*)>(callable, 7)(callable, slot.ptr))
    {
        log("stockprobe: missing something (%s)", slotName);
        return true;
    }

    Virtual<void (*)(void*, void*)>(callable, 8)(callable, slot.ptr);
    log("stockprobe: opened %s for %016llx", slotName, request.character);
    return true;
}

void RunStockProbe(uint8_t* manager, const Request& request)
{
    auto root = ContentRoot(manager);
    auto children = IsType(root, "Grid") ? At<Getter>(Id::GetChildren)(root) : nullptr;
    if (children)
    {
        auto list = static_cast<uint8_t*>(children) + 0x10;
        int count = At<int (*)(void*)>(Id::CollectionCount)(list);
        for (int i = 0; i < count; ++i)
        {
            Component widget;
            At<void** (*)(void*, void**, int)>(Id::CollectionGet)(list, &widget.ptr, i);
            if (OpenFor(widget.ptr, request))
                return;
        }
    }
    log("stockprobe: sheet not open");
}

void RunStockProbeGuarded(uint8_t* manager, const Request& request)
{
    __try
    {
        RunStockProbe(manager, request);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        installed.store(false);
        log("stockprobe: crashed, off");
    }
}

#ifndef SLOTMOG_NOESIS_PROBE
void OnUpdateWidgets(uint8_t* manager)
{
    updateOriginal(manager);
    UpdateStockProbe(manager);
}
#endif

}

bool InstallStockProbe(Logger logger)
{
    log = logger;
    constexpr Id required[] = {
        Id::UpdateWidgets, Id::GetChildren, Id::CollectionCount, Id::CollectionGet,
        Id::GetDataContext, Id::GetTypeName, Id::NoesisElementName, Id::NoesisSymbol,
        Id::NoesisFindDeclaredProperty, Id::NoesisICommandType, Id::NoesisCast};
    for (Id id : required)
    {
        if (!game_addresses::Address(id))
        {
            log("stockprobe: signature missing");
            return false;
        }
    }
#ifndef SLOTMOG_NOESIS_PROBE
    const MH_STATUS status = MH_CreateHook(At<void*>(Id::UpdateWidgets),
                                           reinterpret_cast<void*>(&OnUpdateWidgets), reinterpret_cast<void**>(&updateOriginal));
    if (status != MH_OK)
    {
        log("stockprobe: hook failed (%d)", static_cast<int>(status));
        return false;
    }
#endif
    installed.store(true);
    return true;
}

void RequestStockProbe(uint64_t character, const char* uuid, int slot)
{
    if (!installed.load() || !character || !uuid || std::strlen(uuid) != 36 || !SlotProperty(slot))
    {
        log("stockprobe: bad uuid or slot");
        return;
    }
    std::lock_guard<std::mutex> lock(requestMutex);
    latest.character = character;
    latest.slot = slot;
    std::memcpy(latest.uuid, uuid, sizeof latest.uuid);
    pending.store(true);
}

void UpdateStockProbe(uint8_t* manager)
{
    if (!pending.load())
        return;
    Request request;
    {
        std::lock_guard<std::mutex> lock(requestMutex);
        if (!pending.exchange(false))
            return;
        request = latest;
    }
    if (installed.load())
        RunStockProbeGuarded(manager, request);
}
}
#endif
