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
#include <atomic>
#include <cstring>
#include <mutex>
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

void* ClassOf(void* object)
{
    return object ? Virtual<Getter>(object, 2)(object) : nullptr;
}

bool IsType(void* object, const char* expected)
{
    void* type = ClassOf(object);
    const char* name = type ? At<const char* (*)(void*)>(Id::GetTypeName)(type) : nullptr;
    return name && std::strcmp(name, expected) == 0;
}

// these all return retained
class Component
{
public:
    Component() = default;
    Component(const Component&) = delete;
    Component& operator=(const Component&) = delete;
    ~Component()
    {
        if (!ptr)
            return;
        auto* count = reinterpret_cast<volatile LONG*>(static_cast<uint8_t*>(ptr) + 8);
        if (InterlockedDecrement(count) == 0)
            Virtual<void (*)(void*)>(ptr, 4)(ptr);
    }
    void* ptr = nullptr;
};

void* Property(void* object, const char* name)
{
    if (!object)
        return nullptr;
    uint32_t symbol = At<uint32_t (*)(const char*)>(Id::NoesisSymbol)(name);
    for (void* type = ClassOf(object); type; type = Read<void*>(type, 0x28))
    {
        auto prop = At<void* (*)(void*, uint32_t)>(Id::NoesisFindDeclaredProperty)(type, symbol);
        if (prop)
            return prop;
    }
    return nullptr;
}

void ReadComponent(void* object, const char* name, Component& value)
{
    if (void* prop = Property(object, name))
        Virtual<void** (*)(void*, void**, void*)>(prop, 3)(prop, &value.ptr, object);
}

const char* UuidText(void* character)
{
    void* prop = Property(character, "EntityUUID");
    auto string = prop ? Virtual<void* (*)(void*, void*)>(prop, 1)(prop, character) : nullptr;
    if (!string || Read<uint32_t>(string, 0) != 36)
        return nullptr;
    return Read<uint8_t>(string, 7) ? static_cast<const char*>(string) + 8 : Read<const char*>(string, 8);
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
