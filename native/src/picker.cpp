// Choose Appearance, done with the game's own equipment pop-out.
//
// Open() runs ShowAvailableEquipmentCommand for the slot, same as clicking it. Then on every widget update we
//   - swap the header text
//   - collapse cells that can't go on this slot
//   - preview whatever cell the mouse is on
// UseGameObject (clicking a cell) picks the look instead of equipping. Drag, right click and tooltips are off
// while it's open. Everything gets put back when it closes or moves to another slot/character.
// Don't hold on to Noesis pointers between updates unless they're retained in Session!!
//
// Controller (CharacterPanel_c) is its own mess: list = EquipmentSelectionView, needs the hidden toggle as well as
// the command (SetSelectorToggle), and there's no hover so we preview the focused cell. We track focus through
// ClearItemNewFlag because it runs with the cell's item whenever focus moves. A applies, B backs out.
#include "picker.h"

#include "game_addresses.h"
#include "MinHook.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <map>
#include <set>
#include <vector>
#include <windows.h>

namespace picker
{
namespace
{

using game_addresses::Id;
using Getter = void* (*)(void*);
using UpdateWidgets_t = void (*)(uint8_t*);
using Execute_t = void (*)(void* self, void* param);
using OpenToolTip_t = void (*)(void* controller);
using GetValueRaw_t = void* (*)(void* object, void* dp, uint32_t size);

Callbacks cb{};
Logger log = [](const char*, ...) {};
bool installed = false;
std::atomic<unsigned> sessionCount{0}; // bumped per session, read without the lock
std::recursive_mutex mx;               // mostly UI thread but Open() can come from anywhere

UpdateWidgets_t updateOriginal;
OpenToolTip_t openToolTipOriginal;
GetValueRaw_t getValueRaw;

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
// Couldn't get a unique pattern for ItemsSource so we read it out of GetItemsSource (mov rdx, [rip+static] at +13)
void** itemsSourceStatic = nullptr;
constexpr Id ItemsSourceDP = Id::GetItemsSource;
void* DP(Id staticId)
{
    if (staticId == ItemsSourceDP)
        return itemsSourceStatic ? *itemsSourceStatic : nullptr;
    auto p = At<void**>(staticId);
    return p ? *p : nullptr;
}
void* ValuePtr(void* object, Id dpId, uint32_t size)
{
    void* dp = DP(dpId);
    return dp ? getValueRaw(object, dp, size) : nullptr;
}
// Property on the sheet widget itself, name checked first. Not retained.
void* WidgetComponent(void* widget, Id dpId, const char* name)
{
    void* dp = game_addresses::Address(dpId) ? DP(dpId) : nullptr;
    if (!dp || Read<uint32_t>(dp, 0x10) != At<uint32_t (*)(const char*)>(Id::NoesisSymbol)(name))
        return nullptr;
    auto v = static_cast<void**>(getValueRaw(widget, dp, 8));
    return v ? *v : nullptr;
}
// We write to the animation layer so bindings and styles keep working underneath.
// ClearAnimation (vtable 18) takes it off again.

constexpr int Destination_Animation = 1; // 2 also shows up but then ClearAnimation can't remove it
void SetAnimated(void* object, Id dpId, const void* value)
{
    void* dp = DP(dpId);
    void* manager = dp ? Read<void*>(dp, 0x18) : nullptr;
    if (!manager)
        return;
    Virtual<void (*)(void*, void*, void*, const void*, uint8_t, void*, void*, int)>(manager, 17)(
        manager, object, dp, value, 0, nullptr, nullptr, Destination_Animation);
}
// NOT the WPF order! Collapsed 0, Hidden 1, Visible 2 in this build
enum Visibility : int
{
    Visibility_Collapsed = 0,
    Visibility_Hidden = 1,
    Visibility_Visible = 2
};
void SetAnimatedVisibility(void* object, Visibility visibility)
{
    int value = visibility;
    SetAnimated(object, Id::NoesisVisibilityDP, &value);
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
// EntityHandle is an ls.EntityRef and its Str is the handle in decimal. yes really
uint64_t ItemHandle(void* vmItem)
{
    Component ref;
    ReadComponent(vmItem, "EntityHandle", ref);
    void* prop = ref.ptr ? Property(ref.ptr, "Str") : nullptr;
    auto s = prop ? Virtual<void* (*)(void*, void*)>(prop, 1)(prop, ref.ptr) : nullptr;
    std::string v = ReadString(s);
    return v.empty() ? 0 : std::strtoull(v.c_str(), nullptr, 10);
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

struct Request
{
    bool pending = false;
    uint64_t chr = 0;
    int slot = -1;
    std::string uuid;
    int mode = ModeLook;
};
Request request;

struct Session
{
    bool active = false;
    uint64_t chr = 0;
    int slot = -1;
    int mode = ModeLook;
    std::string chrUuid;
    int frames = 0;
    bool shown = false; // we've actually seen it open on our slot
    bool closeRequested = false;
    void* slotVm = nullptr; // retained, ActiveEquipmentSlot while it's ours
    void* header = nullptr; // retained
    void* list = nullptr;   // retained
    bool headerSet = false;
    std::vector<void*> collapsed;       // retained, the ones we collapsed
    std::vector<std::string> cellUuids; // cells from this update
    std::string hovered;
    void* hoveredCell = nullptr;             // hovered or focused cell. NOT retained, only good for this update
    std::map<std::string, uint64_t> handles; // uuid -> handle
    void* useCommand = nullptr;              // not retained, just for comparing
    void* dragCommand = nullptr;
    void* menuCommand = nullptr;
    bool sourceBuilt = false;
    void* itemsSource = nullptr;    // retained, our own list
    bool controller = false;        // CharacterPanel_c
    void* focusCommand = nullptr;   // controller: ClearItemNewFlag
    std::string focused;            // controller: uuid of the focused item
    void* tooltipCommand = nullptr; // controller: ShowTooltipOnUIElementCommand
    void* selector = nullptr;       // controller: retained "EquipmentSelector"
    void* hint = nullptr;           // controller: retained "ItemActionButton", the A hint
    bool hintTried = false;
};
Session session;

uint64_t HandleOf(const std::string& uuid)
{
    auto it = session.handles.find(uuid);
    return it == session.handles.end() ? 0 : it->second;
}

void ReleaseElements()
{
    for (void* c : session.collapsed)
        Release(c);
    session.collapsed.clear();
    Release(session.header);
    Release(session.list);
    Release(session.selector);
    session.header = session.list = session.selector = nullptr;
}

void RestoreSEH(void* list, bool ownSource, void* const* cells, size_t count, void* header)
{
    __try
    {
        if (ownSource && list)
            ClearAnimated(list, ItemsSourceDP);
        for (size_t i = 0; i < count; ++i)
            ClearAnimated(cells[i], Id::NoesisVisibilityDP);
        if (header)
            ClearAnimated(header, Id::NoesisTextBlockTextDP);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        log("picker: crashed putting the popout back");
    }
}

// Controller: if we put the real items back while the list fades out the cells rebuild, focus gets lost and the
// game drops you on the helmet slot. So wait until focus has left the list.
struct Fade
{
    bool active = false;
    void* list = nullptr; // all retained
    void* header = nullptr;
    void* itemsSource = nullptr;
    std::vector<void*> collapsed;
    int frames = 0;
} fade;
void FlushFade()
{
    if (!fade.active)
        return;
    RestoreSEH(fade.list, fade.itemsSource != nullptr, fade.collapsed.data(), fade.collapsed.size(), fade.header);
    for (void* c : fade.collapsed)
        Release(c);
    Release(fade.list);
    Release(fade.header);
    Release(fade.itemsSource);
    fade = {};
}

// The A hint says "Equip" on gear cells, which is wrong here. It's the button's Tag, a boxed string, and the
// easiest way to get one is parsing a TextBlock.
void* hintSource[2] = {}; // retained
constexpr const char* kHintXaml[2] = {
    R"xaml(<TextBlock xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" Tag="Apply Appearance"/>)xaml",
    R"xaml(<TextBlock xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" Tag="Apply Dye"/>)xaml"};
void* HintText()
{
    if (!game_addresses::Address(Id::NoesisTagDP))
        return nullptr;
    void*& source = hintSource[session.mode == ModeDye ? 1 : 0];
    if (!source)
        At<void** (*)(void**, const char*)>(Id::ParseXaml)(&source, kHintXaml[session.mode == ModeDye ? 1 : 0]);
    auto v = source ? static_cast<void**>(ValuePtr(source, Id::NoesisTagDP, 8)) : nullptr;
    return v ? *v : nullptr;
}
void SetHint(void* widget)
{
    session.hintTried = true;
    void* button = FindNamed(widget, "ItemActionButton");
    void* text = button ? HintText() : nullptr;
    if (!text)
    {
        log("picker: no A hint to relabel");
        return;
    }
    SetAnimated(button, Id::NoesisTagDP, &text); // passed by address of the pointer
    session.hint = button;
    AddRef(button);
}
void RestoreHintSEH(void* button)
{
    __try
    {
        ClearAnimated(button, Id::NoesisTagDP);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        log("picker: crashed putting the A hint back");
    }
}

void End(const char* why)
{
    if (!session.active)
        return;
    if (session.hint)
    {
        RestoreHintSEH(session.hint);
        Release(session.hint);
    }
    if (!session.hovered.empty() && cb.preview)
        cb.preview(session.chr, session.slot, 0, nullptr);
    FlushFade();
    void* header = session.headerSet ? session.header : nullptr;
    if (session.controller && session.list && session.shown)
    { // put back after the fade
        fade.active = true;
        fade.list = session.list;
        AddRef(fade.list);
        fade.header = header;
        AddRef(fade.header);
        fade.itemsSource = session.itemsSource;
        AddRef(fade.itemsSource);
        fade.collapsed = session.collapsed;
        for (void* c : fade.collapsed)
            AddRef(c);
    }
    else
        RestoreSEH(session.list, session.itemsSource != nullptr, session.collapsed.data(), session.collapsed.size(), header);
    ReleaseElements();
    Release(session.itemsSource);
    Release(session.slotVm);
    log("picker: session ended (%s)", why);
    session = {};
}

void* ContentRoot(uint8_t* manager)
{
    auto layerOwner = Read<void*>(manager, 0xe0);
    auto windows = layerOwner ? Read<void*>(layerOwner, 0x60) : nullptr;
    return windows ? Read<void*>(windows, 0x2e8) : nullptr;
}

// "CharacterPanel" or "CharacterPanel_c", plus its DataContext type
bool SheetWidget(void* w, bool* controller = nullptr)
{
    const char* name = w && IsType(w, "ls.UIWidget") ? ElementName(w) : nullptr;
    if (!name)
        return false;
    const bool c = std::strcmp(name, "CharacterPanel_c") == 0;
    if (!c && std::strcmp(name, "CharacterPanel") != 0)
        return false;
    if (controller)
        *controller = c;
    return true;
}
bool SheetDataContext(void* dc, bool controller)
{
    return IsType(dc, controller ? "gui::DCCharacterPanels" : "gui::DCAlchemy");
}

// sheet widget showing this character
struct Panel
{
    void* widget = nullptr;
    void* dc = nullptr;
    bool controller = false;
    Component player, character, equipment;
};
bool FindPanel(uint8_t* manager, const std::string& uuid, Panel& out)
{
    void* root = ContentRoot(manager);
    if (!root || !IsType(root, "Grid"))
        return false;
    const uint32_t count = ChildCount(root);
    for (uint32_t i = 0; i < count && i < 256; ++i)
    {
        void* w = Child(root, i);
        bool controller = false;
        if (!SheetWidget(w, &controller))
            continue;
        void* dc = At<Getter>(Id::GetDataContext)(w);
        if (!SheetDataContext(dc, controller))
            continue;
        ReadComponent(dc, "CurrentPlayer", out.player);
        ReadComponent(out.player.ptr, "SelectedCharacter", out.character);
        if (!IsType(out.character.ptr, "ls.Character") || _stricmp(Uuid(out.character.ptr).c_str(), uuid.c_str()) != 0)
            return false;
        ReadComponent(out.character.ptr, "Equipment", out.equipment);
        if (!IsType(out.equipment.ptr, "ls.VMEquipment"))
            return false;
        out.widget = w;
        out.dc = dc;
        out.controller = controller;
        return true;
    }
    return false;
}

// Collections: interface at +0x10 has Get (retained out), Add (vtable 8) and Count
void* ListItem(void* list, int i)
{
    void* out = nullptr;
    At<void** (*)(void*, void**, int)>(Id::CollectionGet)(static_cast<uint8_t*>(list) + 0x10, &out, i);
    return out;
}
int ListSize(void* list)
{
    return list ? At<int (*)(void*)>(Id::CollectionCount)(static_cast<uint8_t*>(list) + 0x10) : 0;
}
int ListAdd(void* list, void* item)
{
    void* iface = static_cast<uint8_t*>(list) + 0x10;
    return Virtual<int (*)(void*, void*)>(iface, 8)(iface, item);
}
// Make an empty list of the same class. Copied from how the game does it.
void* NewListLike(void* model)
{
    auto p = At<uint8_t* (*)(size_t)>(Id::NoesisAlloc)(0x78);
    if (!p)
        return nullptr;
    std::memset(p, 0, 0x78);
    At<void (*)(void*)>(Id::NoesisCollectionCtor)(p); // refcount 1, ours
    for (unsigned offset : {0x0u, 0x10u, 0x28u, 0x30u})
        std::memcpy(p + offset, static_cast<uint8_t*>(model) + offset, 8);
    return p;
}

// Our own item list for the pop-out: all packs, bags and camp chests that fit the slot.
// The game's list is filtered by slot type and right after opening it can still have the whole inventory in it.
// Duplicates only show once, carried stuff first.
struct Seen
{
    std::set<std::string> items, looks;
    size_t copies = 0;
};
void AddInventories(void* owner, std::vector<void*>& out, Seen& seen, int depth = 0);
// bags in bags too, most camp chests are just bags
void AddSlots(void* inventory, std::vector<void*>& out, Seen& seen, int depth = 0)
{
    Component slots;
    if (inventory && IsType(inventory, "ls.VMInventory"))
        ReadComponent(inventory, "Slots", slots);
    for (int k = 0, n = ListSize(slots.ptr); k < n; ++k)
    {
        void* slot = ListItem(slots.ptr, k);
        Component item;
        if (slot && IsType(slot, "ls.VMInventorySlot"))
            ReadComponent(slot, "Object", item);
        std::string uuid = item.ptr && IsType(item.ptr, "ls.VMItem") ? Uuid(item.ptr) : std::string();
        if (!uuid.empty() && depth < 3)
            AddInventories(item.ptr, out, seen, depth + 1); // bag
        const uint64_t handle = uuid.empty() || seen.items.count(uuid) ? 0 : ItemHandle(item.ptr);
        if (handle && cb.allowed && cb.allowed(session.chr, session.slot, handle, uuid.c_str()))
        {
            session.handles[uuid] = handle;
            seen.items.insert(uuid);
            char look[128];
            if (!cb.itemLook || !cb.itemLook(session.chr, session.slot, handle, uuid.c_str(), look, sizeof look) || seen.looks.insert(look).second)
                out.push_back(slot);
            else
            {
                ++seen.copies;
                Release(slot);
            }
        }
        else
            Release(slot);
    }
}
// owner.Inventories
void AddInventories(void* owner, std::vector<void*>& out, Seen& seen, int depth)
{
    Component inventories;
    if (owner)
        ReadComponent(owner, "Inventories", inventories);
    for (int j = 0, m = ListSize(inventories.ptr); j < m; ++j)
    {
        void* inv = ListItem(inventories.ptr, j);
        AddSlots(inv, out, seen, depth);
        Release(inv);
    }
}

void BuildSourceList(Panel& p)
{
    auto source = static_cast<void**>(ValuePtr(session.list, ItemsSourceDP, 8));
    void* vanilla = source ? *source : nullptr; // just need its class
    if (!vanilla)
        return;
    session.sourceBuilt = true;
    std::vector<void*> slots; // retained
    Seen seen;
    Component party;
    ReadComponent(p.player.ptr, "PartyInventory", party);
    AddSlots(party.ptr, slots, seen);
    AddInventories(p.character.ptr, slots, seen);
    // everyone's packs including people sitting in camp. it's only a template so nothing gets moved
    const size_t own = slots.size();
    size_t people[2] = {}, found[2] = {};
    Component data;
    ReadComponent(p.dc, "Data", data);
    for (int g = 0; g < 2; ++g)
    {
        const char* group = g ? "CampNonPartyCharacters" : "PartyCharacters";
        Component chars;
        ReadComponent(data.ptr, group, chars);
        if (!chars.ptr && g)
            ReadComponent(p.player.ptr, group, chars);
        if (!chars.ptr)
            log("picker: no %s list", group);
        const size_t before = slots.size();
        for (int i = 0, n = ListSize(chars.ptr); i < n; ++i)
        {
            void* c = ListItem(chars.ptr, i);
            if (c && IsType(c, "ls.Character"))
            {
                AddInventories(c, slots, seen);
                ++people[g];
            }
            Release(c);
        }
        found[g] = slots.size() - before;
    }
    const size_t carried = slots.size();
    // host sees every chest, joining players only get their own (game never sends them the rest)
    Component uiData, chests;
    ReadComponent(p.player.ptr, "UIData", uiData);
    if (uiData.ptr)
        ReadComponent(uiData.ptr, "CampChests", chests);
    const int chestCount = ListSize(chests.ptr);
    for (int i = 0; i < chestCount; ++i)
    {
        void* chest = ListItem(chests.ptr, i);
        AddInventories(chest, slots, seen);
        Release(chest);
    }
    void* list = NewListLike(vanilla);
    bool ok = list != nullptr;
    for (void* slot : slots)
    {
        if (ok)
            ok = ListAdd(list, slot) >= 0;
        Release(slot);
    }
    if (!ok)
    {
        log("picker: couldn't add to our list, using the game's");
        Release(list);
        return;
    }
    SetAnimated(session.list, ItemsSourceDP, &list); // passed by address of the pointer
    session.itemsSource = list;
    log("picker: %zu looks (%zu carried: %zu in the party view, %zu more from %zu party and %zu from %zu camp characters; "
        "%zu in %d camp chests; %zu more copies left out)",
        slots.size(), carried, own, found[0], people[0], found[1], people[1], slots.size() - carried,
        chestCount, seen.copies);
}

void* CommandInterface(void* dc, const char* name)
{
    Component command;
    ReadComponent(dc, name, command);
    return ICommand(command.ptr); // DC keeps it alive
}

struct ExecHook
{
    void* target = nullptr;
    Execute_t original = nullptr;
};
ExecHook execHooks[8];

#ifndef SLOTMOG_RELEASE
bool devCmdLog = false;
#endif
// true = swallowed. can replace the parameter. needs mx
bool HandleExecute(void* self, void** paramInOut)
{
    void* param = *paramInOut;
#ifndef SLOTMOG_RELEASE
    if (devCmdLog)
        log("picker: cmd %p param %s", self, param ? TypeName(param) : "null");
#endif
    if (!session.active)
        return false;
    // Moving focus shows the item tooltip + compare window, which covers our label. Point the command at the panel
    // instead, it has no tooltip so everything closes.
    if (session.controller && self == session.tooltipCommand)
    {
        if (param && session.selector && param != session.selector && IsWithin(param, session.selector))
            *paramInOut = session.selector;
        return false;
    }
    if (session.controller && self == session.focusCommand)
    { // don't swallow this one
        if (param && IsType(param, "ls.VMItem"))
            session.focused = Uuid(param);
        return false;
    }
    if (!session.shown)
        return false;
    if (self == session.dragCommand || self == session.menuCommand)
    {
        // only block right click and drag on our cells, the rest of the sheet should still work
        auto over = session.list ? static_cast<bool*>(ValuePtr(session.list, Id::NoesisIsMouseOverDP, 1)) : nullptr;
        return over && *over;
    }
    if (self != session.useCommand || !param)
        return false;
    std::string uuid = IsType(param, "ls.VMItem") ? Uuid(param) : std::string();
    if (uuid.empty())
        return false;
    bool ours = false;
    for (auto& u : session.cellUuids)
        if (u == uuid)
        {
            ours = true;
            break;
        }
    if (!ours)
        return false; // normal inventory, not ours
    if (!session.hovered.empty() && cb.preview)
    {
        cb.preview(session.chr, session.slot, 0, nullptr);
        session.hovered.clear();
    }
    log("picker: choose %s for slot %d of %016llx", uuid.c_str(), session.slot, session.chr);
    if (cb.choose)
        cb.choose(session.chr, session.slot, HandleOf(uuid), uuid.c_str());
    session.closeRequested = true;
    return true;
}
// lock by hand here, SEH doesn't run destructors with /EHsc so a lock_guard would stay locked
bool HandleExecuteSEH(void* self, void** param)
{
    bool swallowed = false;
    mx.lock();
    __try
    {
        swallowed = HandleExecute(self, param);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        swallowed = false;
    }
    mx.unlock();
    return swallowed;
}
template <int N>
void ExecuteHook(void* self, void* param)
{
    if (HandleExecuteSEH(self, &param))
        return;
    execHooks[N].original(self, param);
}
const Execute_t execHookFns[8] = {&ExecuteHook<0>, &ExecuteHook<1>, &ExecuteHook<2>, &ExecuteHook<3>,
                                  &ExecuteHook<4>, &ExecuteHook<5>, &ExecuteHook<6>, &ExecuteHook<7>};

void HookExecute(void* commandInterface)
{
    if (!commandInterface)
        return;
    void* fn = Virtual<void*>(commandInterface, 8);
    for (auto& h : execHooks)
        if (h.target == fn)
            return;
    for (int i = 0; i < 8; ++i)
    {
        if (execHooks[i].target)
            continue;
        if (MH_CreateHook(fn, reinterpret_cast<void*>(execHookFns[i]), reinterpret_cast<void**>(&execHooks[i].original)) == MH_OK &&
            MH_EnableHook(fn) == MH_OK)
        {
            execHooks[i].target = fn;
            log("picker: command hook %d at %p", i, fn);
        }
        else
            log("picker: command hook failed at %p", fn);
        return;
    }
}

bool WithinSEH(void* controller, void* list)
{
    __try
    {
        return IsWithin(Read<void*>(controller, 0xa8), list);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void OnOpenToolTip(void* controller)
{
    {
        std::lock_guard<std::recursive_mutex> lk(mx);
        if (session.active && session.list && WithinSEH(controller, session.list))
            return; // we do the previews
    }
    openToolTipOriginal(controller);
}

// "EquipmentSelector" StackPanel animates to Visible/Collapsed with Equipment.ShowAvailableEquipment
bool SelectorShown(void* widget)
{
    void* selector = FindNamed(widget, "EquipmentSelector");
    auto v = selector ? static_cast<const int*>(ValuePtr(selector, Id::NoesisVisibilityDP, 4)) : nullptr;
    return v && *v == Visibility_Visible;
}
// controller list opens with a hidden toggle (ToggleEquipmentSelectorButton), False = open. base value so B still works
bool SetSelectorToggle(void* widget, bool open)
{
    void* button = FindNamed(widget, "ToggleEquipmentSelectorButton");
    void* dp = button && game_addresses::Address(Id::NoesisToggleIsCheckedDP) ? DP(Id::NoesisToggleIsCheckedDP) : nullptr;
    void* manager = dp ? Read<void*>(dp, 0x18) : nullptr;
    if (!manager)
    {
        log("picker: no selector toggle");
        return false;
    }
    const uint8_t value[2] = {1, static_cast<uint8_t>(open ? 0 : 1)};
    Virtual<void (*)(void*, void*, void*, const void*, uint8_t, void*, void*, int)>(manager, 17)(
        manager, button, dp, value, 0, nullptr, nullptr, 0);
    return true;
}

void StartRequested(uint8_t* manager, const Request& r)
{
    Panel p;
    if (!FindPanel(manager, r.uuid, p))
    {
        log("picker: no open character sheet for %016llx", r.chr);
        return;
    }
    const char* slotName = SlotProperty(r.slot);
    Component slotVm;
    if (slotName)
        ReadComponent(p.equipment.ptr, slotName, slotVm);
    if (!IsType(slotVm.ptr, "ls.VMEquipmentSlot"))
    {
        log("picker: slot %d has no pop-out", r.slot);
        return;
    }
    // Already open on this slot, running the command again would close it. On controller the active slot follows focus
    // even when the list is shut so check ShowAvailableEquipment.
    Component active, props;
    ReadComponent(p.character.ptr, "PlayerCharacterProperties", props);
    ReadComponent(props.ptr, "ActiveEquipmentSlot", active);
    const bool showing = active.ptr == slotVm.ptr && (!p.controller || SelectorShown(p.widget));
    if (!showing)
    {
        ExecuteCommand(p.dc, "ShowAvailableEquipmentCommand", slotVm.ptr);
        if (p.controller)
            SetSelectorToggle(p.widget, true);
    }
    session.active = true;
    ++sessionCount;
    session.chr = r.chr;
    session.slot = r.slot;
    session.chrUuid = r.uuid;
    session.mode = r.mode;
    session.slotVm = slotVm.ptr;
    AddRef(slotVm.ptr);
    session.useCommand = CommandInterface(p.dc, "UseGameObject");
    session.dragCommand = CommandInterface(p.dc, "DragInventoryCommand");
    session.menuCommand = CommandInterface(p.dc, "ContextActionMenuFill");
    session.controller = p.controller;
    if (p.controller)
    {
        session.focusCommand = CommandInterface(p.dc, "ClearItemNewFlag");
        session.tooltipCommand = ICommand(WidgetComponent(p.widget, Id::LsWidgetShowTooltipCommandDP, "ShowTooltipOnUIElementCommand"));
    }
    HookExecute(session.useCommand);
    HookExecute(session.dragCommand);
    HookExecute(session.menuCommand);
    HookExecute(session.focusCommand);
    HookExecute(session.tooltipCommand);
    log("picker: session for slot %d of %016llx (%s; use %p drag %p menu %p)", r.slot, r.chr,
        p.controller ? "controller" : "mouse", session.useCommand, session.dragCommand, session.menuCommand);
}

bool Attached(void* element, void* widget)
{
    return element && IsWithin(element, widget);
}

void FindElements(void* widget)
{
    ReleaseElements();
    if (session.controller)
    {
        // title = first TextBlock (no name), cells = the ItemsControl
        session.selector = FindNamed(widget, "EquipmentSelector");
        AddRef(session.selector);
        if (void* selector = session.selector)
        {
            const uint32_t count = ChildCount(selector);
            for (uint32_t i = 0; i < count && i < 64 && !session.header; ++i)
                if (void* c = Child(selector, i); c && IsType(c, "TextBlock"))
                    session.header = c;
        }
        session.list = FindNamed(widget, "EquipmentSelectionView");
    }
    else
    {
        session.header = FindNamed(widget, "EquipmentFilterHeader");
        session.list = FindNamed(widget, "PopOutInventoryHolder");
    }
    AddRef(session.header);
    AddRef(session.list);
}

struct NsPoint
{
    float x, y;
};
bool FromScreen(void* visual, NsPoint screen, NsPoint& local);
bool ToScreen(void* visual, NsPoint local, NsPoint& screen);
constexpr float kCellC = 124; // 120 + 2 each side

void Tick(uint8_t* manager)
{
    session.frames++;
    Panel p;
    if (!FindPanel(manager, session.chrUuid, p))
    {
        End("sheet closed or another character");
        return;
    }
    if (session.closeRequested)
    {
        if (!session.controller || !SetSelectorToggle(p.widget, false)) // storyboard runs the command for us
            ExecuteCommand(p.dc, "HideAvailableEquipmentCommand", p.equipment.ptr);
        End("look chosen");
        return;
    }
    const bool listOk = Attached(session.list, p.widget), headerOk = Attached(session.header, p.widget);
    if (!listOk || !headerOk)
    {
        // pop-out got rebuilt and took our values with it, look again
        if ((session.list && !listOk) || (session.header && !headerOk))
        {
            End("pop-out rebuilt");
            return;
        }
        FindElements(p.widget);
    }
    if (!session.list || !session.header)
    {
        if (session.frames > 60)
            End(session.list ? "pop-out header not found" : "pop-out list not found");
        return;
    }
    Component props, active;
    ReadComponent(p.character.ptr, "PlayerCharacterProperties", props);
    ReadComponent(props.ptr, "ActiveEquipmentSlot", active);
    // only our slot's VM while it's showing it, null when closed
    const bool showing = active.ptr == session.slotVm && (!session.controller || SelectorShown(p.widget));
    if (!showing)
    {
        if (session.shown || session.frames > 60)
            End(session.shown ? "pop-out closed" : "pop-out never showed");
        return;
    }
    session.shown = true;

    if (!session.headerSet)
    {
        NsString text = InlineString(session.mode == ModeDye ? "Choose Dye" : "Choose Appearance");
        SetAnimated(session.header, Id::NoesisTextBlockTextDP, &text);
        session.headerSet = true;
    }
    if (session.controller && !session.hintTried)
        SetHint(p.widget);
    if (!session.sourceBuilt)
        BuildSourceList(p);

    std::vector<void*> cells;
    FindTyped(session.list, session.controller ? "ContentPresenter" : "ListBoxItem", cells);
    session.cellUuids.clear();
    // Controller: focus starts on a placeholder on top of the first cell until you move. Treat the cell under it
    // as focused.
    void* parked = nullptr;
    NsPoint parkedAt{};
    if (session.controller)
    {
        void* fe = WidgetComponent(p.widget, Id::LsWidgetFocusedElementDP, "FocusedElement");
        const char* n = fe ? ElementName(fe) : nullptr;
        if (n && !std::strcmp(n, "WidgetNavigationPrimaryFakeElement") && IsWithin(fe, session.list) && ToScreen(fe, {10, 10}, parkedAt))
            parked = fe;
    }
    std::string hovered;
    void* hoveredCell = nullptr;
    for (void* cell : cells)
    {
        void* slotDc = At<Getter>(Id::GetDataContext)(cell);
        if (!slotDc || !IsType(slotDc, "ls.VMInventorySlot"))
            continue;
        Component item;
        ReadComponent(slotDc, "Object", item);
        if (!item.ptr || !IsType(item.ptr, "ls.VMItem"))
            continue;
        std::string uuid = Uuid(item.ptr);
        if (uuid.empty())
            continue;
        // cells get recycled, always check the current item
        auto hiddenAt = std::find(session.collapsed.begin(), session.collapsed.end(), cell);
        const bool hidden = hiddenAt != session.collapsed.end();
        uint64_t& handle = session.handles[uuid];
        if (!handle)
            handle = ItemHandle(item.ptr);
        const bool allowed = !cb.allowed || cb.allowed(session.chr, session.slot, handle, uuid.c_str());
        if (!allowed)
        {
            if (!hidden)
            {
                SetAnimatedVisibility(cell, Visibility_Collapsed);
                AddRef(cell);
                session.collapsed.push_back(cell);
            }
            continue;
        }
        if (hidden)
        {
            ClearAnimated(cell, Id::NoesisVisibilityDP);
            Release(cell);
            session.collapsed.erase(hiddenAt);
        }
        session.cellUuids.push_back(uuid);
        if (session.controller)
        {
            // check keyboard focus too, the focus command doesn't fire for the first cell
            auto within = static_cast<const bool*>(ValuePtr(cell, Id::NoesisKeyboardFocusWithinDP, 1));
            bool focused = within ? *within : uuid == session.focused;
            NsPoint local;
            if (parked && FromScreen(cell, parkedAt, local) && local.x >= 0 && local.y >= 0 && local.x < kCellC && local.y < kCellC)
                focused = true;
            if (focused)
            {
                hovered = uuid;
                hoveredCell = cell;
            }
            continue;
        }
        auto over = static_cast<bool*>(ValuePtr(cell, Id::NoesisIsMouseOverDP, 1));
        if (over && *over)
        {
            hovered = uuid;
            hoveredCell = cell;
        }
    }
    session.hoveredCell = hoveredCell;
    if (hovered != session.hovered)
    {
        log("picker: hover %s (%zu cells, %zu hidden)", hovered.empty() ? "(none)" : hovered.c_str(), session.cellUuids.size(), session.collapsed.size());
        session.hovered = hovered;
        if (cb.preview)
            cb.preview(session.chr, session.slot, hovered.empty() ? 0 : HandleOf(hovered), hovered.empty() ? nullptr : hovered.c_str());
    }
}

// Mirror badges.
// slots already have an unused "StatusIcon" image. on controller it's "InstrumentVisibility"
struct Badge
{
    void* icon = nullptr;
    int slot = -1;
    uint64_t chr = 0;
    int state = SlotNormal;
    void* overlay = nullptr;
    void* overlayParent = nullptr;
};
void* BadgeElement(const Badge& b)
{
    return b.overlay ? b.overlay : b.icon;
}
std::vector<Badge> badges;   // retained
void* mirrorImage = nullptr; // retained, "MarkerSpecialItemMagicMirror"
// Hidden = Sleep spell icon in gold. Icon is the opacity mask on a gradient square, with black copies 1.5 units
// each way behind it as an outline. No DrawingImage in this Noesis so it can't just be a Source.
// %g size, %g top and right margin
constexpr char kHiddenXaml[] = R"xaml(<Grid xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
  Width="%g" Height="%g" HorizontalAlignment="Right" VerticalAlignment="Top" Margin="0,%g,%g,0" IsHitTestVisible="False">
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="-1.5" Y="0"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="1.5" Y="0"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="0" Y="-1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="0" Y="1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="-1.5" Y="-1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="1.5" Y="-1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="-1.5" Y="1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle Fill="#E0000000"><Rectangle.RenderTransform><TranslateTransform X="1.5" Y="1.5"/></Rectangle.RenderTransform>
    <Rectangle.OpacityMask><ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/></Rectangle.OpacityMask></Rectangle>
  <Rectangle>
    <Rectangle.Fill>
      <LinearGradientBrush StartPoint="0,0" EndPoint="0,1">
        <GradientStop Color="#FFF6E2AE" Offset="0"/>
        <GradientStop Color="#FFD9B064" Offset="0.55"/>
        <GradientStop Color="#FFB07F38" Offset="1"/>
      </LinearGradientBrush>
    </Rectangle.Fill>
    <Rectangle.OpacityMask>
      <ImageBrush Stretch="Uniform" ImageSource="pack://application:,,,/Core;component/Assets/ControllerUIIcons/skills_png/Spell_Enchantment_Sleep.png"/>
    </Rectangle.OpacityMask>
  </Rectangle>
</Grid>)xaml";
int badgeFrame = 0;
int badgeFastFrames = 0;        // run every frame for a bit after opening
void* badgeWidget = nullptr;    // only compared
void* badgeCharacter = nullptr; // only compared
int badgeStage = 0;             // for the fault log

// StaticResource lookup: app dictionary, then theme (+0x10 is the dictionary, vtable 6 TryGetValue(key, Ptr* out))
void* FindResource(const char* key)
{
    for (Id id : {Id::NoesisAppResources, Id::NoesisThemeResources})
    {
        auto dict = At<uint8_t* (*)()>(id)();
        if (!dict)
            continue;
        void* iface = dict + 0x10;
        void* out = nullptr;
        if (Virtual<bool (*)(void*, const char*, void**)>(iface, 6)(iface, key, &out) && out)
            return out; // retained
        Release(out);
    }
    return nullptr;
}

// reusing the status marker, needs resizing
constexpr float kBadgeSize = 30.0f;             // slots are 88
constexpr float kBadgeMargin[4] = {0, 5, 5, 0}; // l t r b
// controller: it's bottom left of a 110 frame, margin pushes it top right
constexpr float kBadgeSizeC = 36.0f;
constexpr float kBadgeMarginC[4] = {110 - 36 - 6, 0, 0, 110 - 36 - 6};
constexpr int Stretch_Uniform = 2; // None 0, Fill 1, Uniform 2

void ClearBadge(Badge& b)
{
    if (b.overlay)
    {
        if (void* children = At<Getter>(Id::GetChildren)(b.overlayParent))
            At<void (*)(void*, void*)>(Id::CollectionRemove)(children, b.overlay);
        Release(b.overlay);
        Release(b.overlayParent);
    }
    else
    {
        for (Id id : {Id::NoesisVisibilityDP, Id::NoesisImageSourceDP, Id::NoesisWidthDP, Id::NoesisHeightDP,
                      Id::NoesisMarginDP, Id::NoesisImageStretchDP})
            ClearAnimated(b.icon, id);
    }
    Release(b.icon);
}

// goes on top in the Grid with the badge image
bool AddHiddenMark(Badge& b, bool controller)
{
    // mouse: StatusIcon's Grid. controller: one further up
    void* parent = Parent(b.icon);
    for (int up = 0; parent && up < 3 && !IsType(parent, "Grid"); ++up)
        parent = Parent(parent);
    void* children = parent && IsType(parent, "Grid") ? At<Getter>(Id::GetChildren)(parent) : nullptr;
    if (!children)
    {
        static bool logged[2] = {};
        if (!logged[controller])
        {
            logged[controller] = true;
            log("picker: hidden mark: no Grid above the badge image (%s)", Parent(b.icon) ? TypeName(Parent(b.icon)) : "null");
        }
        return false;
    }
    const float size = controller ? kBadgeSizeC : kBadgeSize, inset = controller ? 6.0f : 5.0f;
    char xaml[sizeof kHiddenXaml + 64]; // room for the %g digits
    std::snprintf(xaml, sizeof xaml, kHiddenXaml, size, size, inset, inset);
    void* mark = nullptr;
    At<void** (*)(void**, const char*)>(Id::ParseXaml)(&mark, xaml);
    if (!mark || !IsType(mark, "Grid"))
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            log("picker: hidden mark didn't parse (%s)", mark ? TypeName(mark) : "null");
        }
        Release(mark);
        return false;
    }
    At<int (*)(void*, void*)>(Id::CollectionAdd)(children, mark);
    b.overlay = mark; // ref from the parse is ours
    b.overlayParent = parent;
    AddRef(parent);
    return true;
}

void ClearBadges()
{
    for (auto& b : badges)
        ClearBadge(b);
    badges.clear();
}

// slot VM for this StatusIcon, null if it's some other one
void* SlotVmAbove(void* icon)
{
    void* v = Parent(icon);
    for (int depth = 0; v && depth < 6; ++depth, v = Parent(v))
    {
        void* dc = At<Getter>(Id::GetDataContext)(v);
        if (dc && IsType(dc, "ls.VMEquipmentSlot"))
            return dc;
    }
    return nullptr;
}

void FindAllNamed(void* v, const char* name, std::vector<void*>& out, int depth = 0)
{
    if (!v || depth > 80)
        return;
    const char* n = ElementName(v);
    if (n && std::strcmp(n, name) == 0)
    {
        out.push_back(v);
        return;
    }
    const uint32_t count = ChildCount(v);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
        FindAllNamed(Child(v, i), name, out, depth + 1);
}

constexpr bool kBadges = true;

void* CharacterPanelWidget(uint8_t* manager, bool* controller = nullptr)
{
    void* widget = nullptr;
    if (void* root = ContentRoot(manager); root && IsType(root, "Grid"))
    {
        const uint32_t count = ChildCount(root);
        for (uint32_t i = 0; i < count && i < 256 && !widget; ++i)
            if (void* w = Child(root, i); SheetWidget(w, controller))
                widget = w;
    }
    return widget;
}

// Badges show on the sheet and in the trade screen (same slot template). Picker only works on the sheet.
void* BadgeHost(uint8_t* manager, bool* controller, Component& character)
{
    Release(character.ptr);
    character.ptr = nullptr;
    if (void* sheet = CharacterPanelWidget(manager, controller))
    {
        void* dc = At<Getter>(Id::GetDataContext)(sheet);
        Component player;
        if (dc && SheetDataContext(dc, *controller))
            ReadComponent(dc, "CurrentPlayer", player);
        if (player.ptr)
            ReadComponent(player.ptr, "SelectedCharacter", character);
        return sheet;
    }
    void* root = ContentRoot(manager);
    if (!root || !IsType(root, "Grid"))
        return nullptr;
    const uint32_t count = ChildCount(root);
    for (uint32_t i = 0; i < count && i < 256; ++i)
    {
        void* w = Child(root, i);
        const char* name = w && IsType(w, "ls.UIWidget") ? ElementName(w) : nullptr;
        if (!name || std::strcmp(name, "Trade") != 0)
            continue;
        void* panel = FindNamed(w, "CharacterPanel");
        void* dc = panel ? At<Getter>(Id::GetDataContext)(panel) : nullptr;
        if (!dc || !IsType(dc, "ls.Character"))
            return nullptr;
        character.ptr = dc;
        AddRef(dc); // Component releases it
        *controller = false;
        return w;
    }
    return nullptr;
}

// who the sheet is showing. menus use it for Change/Dye
std::string sheetCharacter;

void UpdateBadges(uint8_t* manager)
{
    if (!kBadges)
        return;
    bool controller = false;
    Component character, equipment;
    void* widget = BadgeHost(manager, &controller, character);
    if (!widget)
    {
        badgeWidget = nullptr;
        ClearBadges();
        return;
    }
    // Walks the whole sheet so only a few times a second, except right after opening. Otherwise the badges pop in late.
    if (widget != badgeWidget || character.ptr != badgeCharacter)
    {
        badgeWidget = widget;
        badgeCharacter = character.ptr;
        badgeFastFrames = 90;
    }
    if (badgeFastFrames > 0)
        --badgeFastFrames;
    else if (++badgeFrame % 20)
        return;
    if (!mirrorImage)
    {
        mirrorImage = FindResource("MarkerSpecialItemMagicMirror");
        if (!mirrorImage || !IsType(mirrorImage, "BitmapImage"))
        {
            log("picker: no mirror icon (%s), no badges", mirrorImage ? TypeName(mirrorImage) : "not found");
            Release(mirrorImage);
            mirrorImage = reinterpret_cast<void*>(1); // give up
        }
        else
            log("picker: mirror marker %p", mirrorImage);
    }
    if (mirrorImage == reinterpret_cast<void*>(1))
        return;
    // slot VMs (VMEquipment.Helmet etc)
    if (character.ptr)
        ReadComponent(character.ptr, "Equipment", equipment);
    if (!equipment.ptr || !IsType(equipment.ptr, "ls.VMEquipment"))
    {
        ClearBadges();
        return;
    }
    struct SlotVm
    {
        void* vm;
        int slot;
    };
    std::vector<SlotVm> slotVms;
    for (int slot = 0; slot < 32; ++slot)
    {
        const char* name = SlotProperty(slot);
        if (!name)
            continue;
        Component vm;
        ReadComponent(equipment.ptr, name, vm);
        if (vm.ptr)
            slotVms.push_back({vm.ptr, slot}); // VM keeps them alive
    }
    badgeStage = 1;
    std::vector<void*> icons;
    FindAllNamed(widget, controller ? "InstrumentVisibility" : "StatusIcon", icons);
    badgeStage = 2;
    std::vector<Badge> want;
    for (void* icon : icons)
    {
        void* vm = SlotVmAbove(icon);
        if (!vm)
            continue;
        int slot = -1;
        for (auto& sv : slotVms)
            if (sv.vm == vm)
                slot = sv.slot;
        if (slot < 0)
            continue; // rings, amulet, instrument etc
        const uint64_t chr = Read<uint64_t>(vm, 0x120);
        int state = cb.slotState ? cb.slotState(chr, slot) : SlotNormal;
        if (state != SlotNormal)
            want.push_back({icon, slot, chr, state});
    }

    badgeStage = 3;
    // remove badges we don't need anymore
    for (size_t i = 0; i < badges.size();)
    {
        bool keep = false;
        for (auto& w : want)
            if (w.icon == badges[i].icon && w.slot == badges[i].slot && w.chr == badges[i].chr && w.state == badges[i].state)
            {
                keep = true;
                break;
            }
        if (keep)
        {
            ++i;
            continue;
        }
        ClearBadge(badges[i]);
        badges.erase(badges.begin() + i);
    }
    for (auto& w : want)
    {
        bool have = false;
        for (auto& b : badges)
            if (b.icon == w.icon)
            {
                have = true;
                break;
            }
        if (have)
            continue;
        badgeStage = 4;
        if (w.state == SlotHidden)
        {
            if (AddHiddenMark(w, controller))
            {
                AddRef(w.icon);
                badges.push_back(w);
            }
            continue;
        }
        void* image = mirrorImage;
        SetAnimated(w.icon, Id::NoesisImageSourceDP, &image); // address of the pointer again
        badgeStage = 5;
        const float* size = controller ? &kBadgeSizeC : &kBadgeSize;
        SetAnimated(w.icon, Id::NoesisWidthDP, size);
        SetAnimated(w.icon, Id::NoesisHeightDP, size);
        SetAnimated(w.icon, Id::NoesisMarginDP, controller ? kBadgeMarginC : kBadgeMargin);
        SetAnimated(w.icon, Id::NoesisImageStretchDP, &Stretch_Uniform);
        SetAnimatedVisibility(w.icon, Visibility_Visible);
        AddRef(w.icon);
        badges.push_back(w);
    }
}

// Badge hover label: "Slotmogged to <look>" or "Hidden".
// own canvas, the game only shows one tooltip and the item already has it
constexpr char kHoverXaml[] = R"xaml(<Canvas
  xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
  xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
  xmlns:ls="clr-namespace:ls;assembly=Code"
  x:Name="SlotmogHoverCanvas" IsHitTestVisible="False" Focusable="False" Panel.ZIndex="1000">
  <Grid x:Name="SlotmogHoverBox" Width="2000" Height="1000" Visibility="Collapsed">
    <Rectangle x:Name="SlotmogHoverBelow" Visibility="Collapsed" Width="0" Height="0"/>
    <Border HorizontalAlignment="Center">
      <Border.Style>
        <Style TargetType="Border">
          <Setter Property="VerticalAlignment" Value="Bottom"/>
          <Style.Triggers>
            <DataTrigger Binding="{Binding Visibility, ElementName=SlotmogHoverBelow}" Value="Visible">
              <Setter Property="VerticalAlignment" Value="Top"/>
            </DataTrigger>
          </Style.Triggers>
        </Style>
      </Border.Style>
      <Grid>
        <ls:LSNineSliceImage x:Name="SlotmogHoverImage" Style="{DynamicResource DefaultTooltip9Slice}" MinWidth="0" MinHeight="0"
          Width="{Binding ActualWidth, ElementName=SlotmogHoverFrame}" Height="{Binding ActualHeight, ElementName=SlotmogHoverFrame}"/>
        <Border x:Name="SlotmogHoverFrame" Margin="{Binding Margin, ElementName=SlotmogHoverImage}" Padding="86,66"
          HorizontalAlignment="Left" VerticalAlignment="Top">
        <StackPanel Orientation="Horizontal">
          <TextBlock x:Name="SlotmogHoverPrefix" Text="Slotmogged to " Foreground="{DynamicResource TooltipColor.Secondary}" FontSize="{DynamicResource SmallFontSize}" TextWrapping="NoWrap"/>
          <TextBlock x:Name="SlotmogHoverName" Foreground="{DynamicResource LS_tint100}" FontSize="{DynamicResource SmallFontSize}" TextWrapping="NoWrap"/>
        </StackPanel>
        </Border>
      </Grid>
    </Border>
  </Grid>
</Canvas>)xaml";
constexpr float kHoverBoxW = 2000, kHoverBoxH = 1000; // label sits at the bottom of this (top if
                                                      // SlotmogHoverBelow)
constexpr float kHoverGap = 6;                        // gap
constexpr ULONGLONG kHoverDwellMs = 300;

struct Hover
{
    void* widget = nullptr; // only compared
    void* canvas = nullptr; // retained
    void* box = nullptr;    // canvas owns the rest
    void* prefix = nullptr;
    void* name = nullptr;
    void* below = nullptr; // label goes under instead of over
    bool isBelow = false;
    void* icon = nullptr; // what we're hovering and since when. not retained
    std::string item;     // item uuid, cells get recycled
    std::string text;     // text can change while hovering (dye etc)
    ULONGLONG since = 0;
    int state = SlotNormal;
    bool shown = false;
    unsigned tries = 0;
} hover;

using PointFromScreen_t = NsPoint* (*)(void* visual, NsPoint* out, const NsPoint* in);
bool FromScreen(void* visual, NsPoint screen, NsPoint& local)
{
    auto fn = At<PointFromScreen_t>(Id::NoesisPointFromScreen);
    if (!fn || !visual)
        return false;
    fn(visual, &local, &screen);
    return local.x == local.x && local.y == local.y; // NaN = no transform yet
}

HWND GameWindow()
{
    static HWND hwnd = nullptr;
    if (hwnd && IsWindow(hwnd))
        return hwnd;
    struct Find
    {
        DWORD pid;
        HWND h;
    } f{GetCurrentProcessId(), nullptr};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL
                {
        auto& f = *reinterpret_cast<Find*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        wchar_t cls[32] = {};
        if (pid == f.pid && GetClassNameW(h, cls, 32) && !wcscmp(cls, L"SDL_app")) { f.h = h; return FALSE; }
        return TRUE; }, reinterpret_cast<LPARAM>(&f));
    return hwnd = f.h;
}

// String with our own buffer. Noesis copies it so it never frees ours
NsString StringOf(const std::string& text)
{
    if (text.size() <= 23)
        return InlineString(text.c_str());
    NsString s{};
    s.size = static_cast<uint32_t>(text.size());
    s.capacityFlags = s.size + 1;
    s.heap = text.c_str();
    return s;
}

// visible all the way up to top
bool ShownOnScreen(void* v, void* top)
{
    for (int depth = 0; v && depth < 64; ++depth, v = Parent(v))
    {
        auto vis = static_cast<const int*>(ValuePtr(v, Id::NoesisVisibilityDP, 4));
        if (vis && *vis != Visibility_Visible)
            return false;
        if (v == top)
            return true;
    }
    return false;
}

void* mutedTooltip = nullptr; // retained, see MuteTooltip
void ForgetHover()
{
    hover = {};
    mutedTooltip = nullptr;
} // something crashed, don't touch the pointers

// Hide the slot's tooltip while on a badge. It still opens and follows the mouse, just invisible, so it's right there
// when you move off.

void* SlotTooltip(void* icon)
{
    static int known = 0; // make sure it's the right property
    if (!known)
    {
        void* dp = game_addresses::Address(Id::NoesisToolTipDP) ? DP(Id::NoesisToolTipDP) : nullptr;
        known = dp && Read<uint32_t>(dp, 0x10) == At<uint32_t (*)(const char*)>(Id::NoesisSymbol)("ToolTip") ? 1 : -1;
        if (known < 0)
            log("picker: no tooltip property");
    }
    if (known < 0)
        return nullptr;
    void* v = Parent(icon);
    for (int depth = 0; v && depth < 6; ++depth, v = Parent(v))
    {
        auto tip = static_cast<void**>(ValuePtr(v, Id::NoesisToolTipDP, 8));
        if (tip && *tip)
            return IsType(*tip, "ls.LSTooltip") ? *tip : nullptr;
    }
    return nullptr;
}
void MuteTooltip(void* tip)
{
    if (tip == mutedTooltip)
        return;
    if (mutedTooltip)
    {
        ClearAnimated(mutedTooltip, Id::NoesisVisibilityDP);
        Release(mutedTooltip);
    }
    mutedTooltip = tip;
    if (tip)
    {
        AddRef(tip);
        SetAnimatedVisibility(tip, Visibility_Hidden);
    }
}

void HideHover()
{
    if (hover.shown && hover.box)
        ClearAnimated(hover.box, Id::NoesisVisibilityDP);
    hover.shown = false;
    hover.icon = nullptr;
}

void DropHover()
{
    MuteTooltip(nullptr);
    HideHover();
    if (hover.below && hover.isBelow)
        ClearAnimated(hover.below, Id::NoesisVisibilityDP);
    Release(hover.canvas);
    hover = {};
}

bool BuildHover(void* widget)
{
    void* grid = widget; // first Grid down ("bgFade" on mouse)
    for (int depth = 0; grid && depth < 4 && (grid == widget || !IsType(grid, "Grid")); ++depth)
        grid = ChildCount(grid) ? Child(grid, 0) : nullptr;
    if (!grid || !IsType(grid, "Grid"))
        return false;
    void* canvas = FindNamed(grid, "SlotmogHoverCanvas");
    if (canvas)
        AddRef(canvas); // left from last time
    else
    {
        void* children = At<Getter>(Id::GetChildren)(grid);
        if (!children)
            return false;
        At<void** (*)(void**, const char*)>(Id::ParseXaml)(&canvas, kHoverXaml);
        if (!canvas || !IsType(canvas, "Canvas"))
        {
            log("picker: hover label did not parse");
            Release(canvas);
            return false;
        }
        At<int (*)(void*, void*)>(Id::CollectionAdd)(children, canvas);
    }
    auto find = At<void* (*)(void*, const char*)>(Id::FindName);
    hover.canvas = canvas;
    hover.box = find(canvas, "SlotmogHoverBox");
    hover.prefix = find(canvas, "SlotmogHoverPrefix");
    hover.name = find(canvas, "SlotmogHoverName");
    hover.below = find(canvas, "SlotmogHoverBelow");
    if (!hover.box || !hover.prefix || !hover.name || !hover.below)
    {
        log("picker: hover label parts missing");
        Release(hover.canvas);
        hover.canvas = hover.box = hover.prefix = hover.name = hover.below = nullptr;
        return false;
    }
    return true;
}

// local -> screen by inverting PointFromScreen with two samples
bool ToScreen(void* visual, NsPoint local, NsPoint& screen)
{
    NsPoint a, b;
    if (!FromScreen(visual, {0, 0}, a) || !FromScreen(visual, {1000, 1000}, b))
        return false;
    const float sx = (b.x - a.x) / 1000, sy = (b.y - a.y) / 1000;
    if (sx == 0 || sy == 0)
        return false;
    screen = {(local.x - a.x) / sx, (local.y - a.y) / sy};
    return true;
}

// cursor is in window pixels, noesis in render pixels (1080p on a 4k screen)
NsPoint ClientToView(HWND hwnd, void* widget, NsPoint client)
{
    static bool checked = false, usable = false;
    if (!checked)
    {
        checked = true;
        auto named = [](Id id, const char* name)
        {
            void* dp = game_addresses::Address(id) ? DP(id) : nullptr;
            return dp && Read<uint32_t>(dp, 0x10) == At<uint32_t (*)(const char*)>(Id::NoesisSymbol)(name);
        };
        usable = named(Id::NoesisActualWidthDP, "ActualWidth") && named(Id::NoesisActualHeightDP, "ActualHeight");
        if (!usable)
            log("picker: no render size, using the window's");
    }
    RECT rc;
    if (!usable || !GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0)
        return client;
    // RootVisual isn't a FrameworkElement and gives 0 so take the one below
    void* top = nullptr;
    float w = 0, h = 0;
    void* v = widget;
    for (int depth = 0; v && depth < 64; ++depth, v = Parent(v))
    {
        auto pw = static_cast<const float*>(ValuePtr(v, Id::NoesisActualWidthDP, 4));
        auto ph = static_cast<const float*>(ValuePtr(v, Id::NoesisActualHeightDP, 4));
        if (pw && ph && *pw > 0 && *ph > 0)
        {
            top = v;
            w = *pw;
            h = *ph;
        }
    }
    NsPoint a, b;
    if (!top || !ToScreen(top, {0, 0}, a) || !ToScreen(top, {w, h}, b))
        return client;
    const float vw = b.x - a.x, vh = b.y - a.y;
    if (!(vw > 0) || !(vh > 0))
        return client;
    static long lastW = 0, lastH = 0, lastCw = 0, lastCh = 0;
    if (lroundf(vw) != lastW || lroundf(vh) != lastH || rc.right != lastCw || rc.bottom != lastCh)
    {
        lastW = lroundf(vw);
        lastH = lroundf(vh);
        lastCw = rc.right;
        lastCh = rc.bottom;
        log("picker: UI renders at %ldx%ld, window client area %ldx%ld", lastW, lastH, lastCw, lastCh);
    }
    return {client.x * vw / rc.right, client.y * vh / rc.bottom};
}

// controller: badge on the focused slot
const Badge* FocusedBadge(void* widget)
{
    for (auto& b : badges)
    {
        void* vm = SlotVmAbove(b.icon);
        bool focused = false;
        bool inSlot = false; // start above the icon's parent
        for (void* v = Parent(b.icon); v && v != widget && !focused; v = Parent(v))
        {
            const bool slotElement = At<Getter>(Id::GetDataContext)(v) == vm;
            if (!slotElement)
            {
                if (inSlot)
                    break;
                continue;
            }
            inSlot = true;
            auto within = static_cast<const bool*>(ValuePtr(v, Id::NoesisKeyboardFocusWithinDP, 1));
            focused = within && *within;
        }
        if (focused && ShownOnScreen(BadgeElement(b), widget))
            return &b;
    }
    return nullptr;
}

// mouse is over the pop-out
bool MouseOverPopOut()
{
    if (!session.list || !session.header)
        return false;
    void* a = Parent(session.list);
    for (int depth = 0; a && depth < 16 && !IsWithin(session.header, a); ++depth)
        a = Parent(a);
    auto over = a ? static_cast<const bool*>(ValuePtr(a, Id::NoesisIsMouseOverDP, 1)) : nullptr;
    return over && *over;
}

void UpdateHover(uint8_t* manager)
{
    bool controller = false;
    Component character;
    void* widget = BadgeHost(manager, &controller, character);
    if (widget != hover.widget)
    {
        DropHover();
        hover.widget = widget;
    }
    if (!widget)
        return;
    // tree takes a few frames to build, keep trying
    if (!hover.canvas && (++hover.tries % 10 != 1 || !BuildHover(widget)))
        return;

    // cell first, then badge. mouse label follows the cursor, controller one sits above
    void* key = nullptr; // only compared
    int state = SlotNormal;
    const Badge* badge = nullptr;
    std::string cellUuid;
    NsPoint anchor{};
    NsPoint cursor{};
    bool haveCursor = false;
    bool below = false; // top row, put it under so it doesn't cover the title
    if (!controller)
    {
        POINT p;
        HWND hwnd = GameWindow();
        if (hwnd && GetCursorPos(&p) && WindowFromPoint(p) == hwnd && ScreenToClient(hwnd, &p))
        {
            cursor = ClientToView(hwnd, widget, {static_cast<float>(p.x), static_cast<float>(p.y)});
            haveCursor = true;
        }
    }
    const bool pickerUp = session.active && session.shown;
    if (pickerUp)
    {
        if (session.hoveredCell && !session.hovered.empty())
        {
            key = session.hoveredCell;
            cellUuid = session.hovered;
            // 120 + 2 each side again (PreloadedCharacterPanel_c)
            if (controller)
            {
                NsPoint inList;
                if (!ToScreen(key, {62, 0}, anchor))
                    key = nullptr;
                else if (FromScreen(session.list, anchor, inList) && inList.y < kCellC / 2)
                {
                    below = true;
                    if (!ToScreen(key, {62, kCellC}, anchor))
                        key = nullptr;
                }
            }
            else if (haveCursor)
                anchor = cursor;
            else
                key = nullptr;
        }
    }
    if (controller)
    {
        if (!pickerUp)
        {
            badge = FocusedBadge(widget);
            if (badge && !ToScreen(BadgeElement(*badge), {kBadgeSizeC / 2, 0}, anchor))
                badge = nullptr;
        }
    }
    else if (!key && haveCursor && !(pickerUp && MouseOverPopOut()))
    { // badges still work with the picker open
        anchor = cursor;
        for (auto& b : badges)
        {
            NsPoint local;
            if (FromScreen(BadgeElement(b), anchor, local) && local.x >= 0 && local.y >= 0 && local.x < kBadgeSize && local.y < kBadgeSize &&
                ShownOnScreen(BadgeElement(b), widget))
            {
                badge = &b;
                break;
            }
        }
    }
    MuteTooltip(badge && !controller ? SlotTooltip(badge->icon) : nullptr);
    if (badge)
    {
        key = badge->icon;
        state = badge->state;
    }
    if (!key)
    {
        HideHover();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (key != hover.icon || state != hover.state || cellUuid != hover.item)
    {
        HideHover();
        hover.icon = key;
        hover.state = state;
        hover.item = cellUuid;
        hover.since = now;
    }
    if (!(badge && !controller) && now - hover.since < kHoverDwellMs)
        return; // no delay for badges

    if (hover.shown && badge && badge->state != SlotHidden && cb.lookName)
    {
        char name[256] = {};
        if (cb.lookName(badge->chr, badge->slot, name, sizeof name) && hover.text != name)
            hover.shown = false;
    }
    if (!hover.shown)
    {
        char name[256] = {};
        bool prefix = false;
        if (badge && badge->state == SlotHidden)
            std::snprintf(name, sizeof name, "Hidden");
        else if (badge)
        {
            if (!(cb.lookName && cb.lookName(badge->chr, badge->slot, name, sizeof name)))
                return;
            prefix = true;
        }
        else if (!(cb.itemName && cb.itemName(HandleOf(cellUuid), cellUuid.c_str(), name, sizeof name)))
            return;
        hover.text = name;
        NsString s = StringOf(hover.text);
        SetAnimated(hover.name, Id::NoesisTextBlockTextDP, &s);
        SetAnimatedVisibility(hover.prefix, prefix ? Visibility_Visible : Visibility_Collapsed);
        SetAnimatedVisibility(hover.box, Visibility_Visible);
        hover.shown = true;
    }
    if (below != hover.isBelow)
    {
        SetAnimatedVisibility(hover.below, below ? Visibility_Visible : Visibility_Collapsed);
        hover.isBelow = below;
    }
    NsPoint at;
    if (!FromScreen(hover.canvas, anchor, at))
        return;
    const float margin[4] = {at.x - kHoverBoxW / 2, below ? at.y + kHoverGap : at.y - kHoverBoxH - kHoverGap, 0, 0};
    SetAnimated(hover.box, Id::NoesisMarginDP, margin);
}

#ifndef SLOTMOG_RELEASE
bool devCmdLogRequest = false;
void DevCmdLogNow(uint8_t* manager)
{
    devCmdLogRequest = false;
    void* root = ContentRoot(manager);
    const uint32_t count = root ? ChildCount(root) : 0;
    for (uint32_t i = 0; i < count && i < 256; ++i)
    {
        void* w = Child(root, i);
        const char* name = w && IsType(w, "ls.UIWidget") ? ElementName(w) : nullptr;
        if (!name || std::strncmp(name, "CharacterPanel", 14) != 0)
            continue;
        void* dc = At<Getter>(Id::GetDataContext)(w);
        log("picker: cmdlog widget %s dc %s", name, dc ? TypeName(dc) : "null");
        if (!dc)
            continue;
        for (const char* n : {"UseGameObject", "EquipItemCommand", "UnequipItemCommand", "ShowAvailableEquipmentCommand",
                              "ShowAvailableEquipmentDelayedCommand", "HideAvailableEquipmentCommand", "ContextActionMenuFill",
                              "ContextActionPressed", "DragInventoryCommand", "LaunchDefaultActionCommand", "ClearItemNewFlag",
                              "UpdateEquipmentSlotNewFlagCommand", "ExamineCommand", "DropEquipmentSlotCommand"})
        {
            void* c = CommandInterface(dc, n);
            log("picker: cmdlog   %s = %p", n, c);
            if (c)
                HookExecute(c);
        }
    }
    devCmdLog = true;
}
// dev: "uitree" lists widgets, "uitree <name> [depth]" dumps one
struct DevTree
{
    bool pending = false;
    std::string name;
    int depth = 6;
} devTree;
void DevTreeWalk(void* v, int depth, int max, int& lines, void* parentDc)
{
    if (!v || depth > max || lines > 900)
        return;
    const char* n = ElementName(v);
    void* dc = At<Getter>(Id::GetDataContext)(v);
    auto vis = static_cast<int*>(ValuePtr(v, Id::NoesisVisibilityDP, 4));
    if ((n && *n) || dc != parentDc)
    {
        log("picker: tree %*s%s '%s' dc %s vis %d", depth * 2, "", TypeName(v), n ? n : "", dc ? (dc != parentDc ? TypeName(dc) : "=") : "-", vis ? *vis : -1);
        ++lines;
    }
    const uint32_t count = ChildCount(v);
    for (uint32_t i = 0; i < count && i < 512; ++i)
        DevTreeWalk(Child(v, i), depth + 1, max, lines, dc);
}
void DevTreeNow(uint8_t* manager)
{
    devTree.pending = false;
    void* root = ContentRoot(manager);
    const uint32_t count = root ? ChildCount(root) : 0;
    for (uint32_t i = 0; i < count && i < 256; ++i)
    {
        void* w = Child(root, i);
        const char* name = w ? ElementName(w) : nullptr;
        if (devTree.name.empty())
        {
            void* dc = w ? At<Getter>(Id::GetDataContext)(w) : nullptr;
            auto vis = w ? static_cast<int*>(ValuePtr(w, Id::NoesisVisibilityDP, 4)) : nullptr;
            log("picker: widget %u %s '%s' dc %s vis %d", i, w ? TypeName(w) : "-", name ? name : "", dc ? TypeName(dc) : "-", vis ? *vis : -1);
        }
        else if (name && devTree.name == name)
        {
            int lines = 0;
            DevTreeWalk(w, 0, devTree.depth, lines, nullptr);
        }
    }
}
struct DevVis
{
    bool pending = false;
    std::string name;
    int value = 0;
    uintptr_t dpStatic = 0;
} devVis;

void DevVisibilityNow(uint8_t* manager)
{
    devVis.pending = false;
    void* widget = CharacterPanelWidget(manager);
    if (!widget)
    {
        log("picker: vis: no CharacterPanel");
        return;
    }
    std::vector<void*> found;
    FindAllNamed(widget, devVis.name.c_str(), found);
    if (devVis.dpStatic)
    { // dev: hexdump
        void* dp = *reinterpret_cast<void**>(devVis.dpStatic - 0x140000000 + (uintptr_t)GetModuleHandleW(nullptr));
        if (!found.empty() && dp)
        {
            auto b = static_cast<uint8_t*>(getValueRaw(found[0], dp, devVis.value));
            char hex[200] = {};
            for (int i = 0; b && i < devVis.value && i < 32; ++i)
                sprintf(hex + i * 3, "%02x ", b[i]);
            log("picker: dp %s (name sym %u) on %s: %s", devVis.name.c_str(), Read<uint32_t>(dp, 0x10), TypeName(found[0]), hex);
        }
        devVis.dpStatic = 0;
        return;
    }
    for (void* e : found)
    {
        if (devVis.value < 0)
            ClearAnimated(e, Id::NoesisVisibilityDP);
        else
            SetAnimatedVisibility(e, static_cast<Visibility>(devVis.value));
        auto v = static_cast<int*>(ValuePtr(e, Id::NoesisVisibilityDP, 4));
        log("picker: vis %s %p (%s) -> %d, reads %d", devVis.name.c_str(), e, TypeName(e), devVis.value, v ? *v : -99);
    }
    log("picker: vis %s: %zu found", devVis.name.c_str(), found.size());
}

#endif

std::atomic<int> shutdownState{0}; // 1 requested, 2 done
void ReleaseImage(void*& image)
{
    if (image && image != reinterpret_cast<void*>(1))
        Release(image);
    image = nullptr;
}
// UI thread, needs mx
void ShutdownNow()
{
    End("unloading");
    FlushFade();
    ClearBadges();
    DropHover();
    ReleaseImage(mirrorImage);
    for (void*& h : hintSource)
    {
        Release(h);
        h = nullptr;
    }
}

// needs mx
void UpdateInner(uint8_t* manager)
{
    if (shutdownState == 1)
    {
        ShutdownNow();
        shutdownState = 2;
    }
    if (shutdownState)
        return;
#ifndef SLOTMOG_RELEASE
    if (devVis.pending)
        DevVisibilityNow(manager);
    if (devCmdLogRequest)
        DevCmdLogNow(manager);
    if (devTree.pending)
        DevTreeNow(manager);
#endif
    if (request.pending)
    {
        Request r = request;
        request.pending = false;
        End("another slot");
        FlushFade();
        StartRequested(manager, r);
    }
    if (session.active)
        Tick(manager);
    if (fade.active)
    {
        bool controller = false;
        void* widget = CharacterPanelWidget(manager, &controller);
        // wait for focus to leave. visibility is no good, it says collapsed for a frame at the start
        void* focused = widget && controller ? WidgetComponent(widget, Id::LsWidgetFocusedElementDP, "FocusedElement") : nullptr;
        if (!widget || !controller || (focused && !IsWithin(focused, fade.list)) || ++fade.frames > 300)
            FlushFade();
    }
    {
        bool controller = false;
        Panel p;
        std::string shown;
        if (void* w = CharacterPanelWidget(manager, &controller))
        {
            void* dc = At<Getter>(Id::GetDataContext)(w);
            if (dc && SheetDataContext(dc, controller))
            {
                ReadComponent(dc, "CurrentPlayer", p.player);
                if (p.player.ptr)
                    ReadComponent(p.player.ptr, "SelectedCharacter", p.character);
                if (IsType(p.character.ptr, "ls.Character"))
                    shown = Uuid(p.character.ptr);
            }
        }
        sheetCharacter = shown;
    }
    UpdateBadges(manager);
    UpdateHover(manager);
}

// check the property names before writing to them. has to wait for the first update, they're registered in static init
bool VerifyProperties()
{
    struct
    {
        Id id;
        const char* name;
    } dps[] = {
        {Id::NoesisIsMouseOverDP, "IsMouseOver"}, {Id::NoesisTextBlockTextDP, "Text"}, {Id::NoesisVisibilityDP, "Visibility"}, {Id::NoesisImageSourceDP, "Source"}, {Id::NoesisWidthDP, "Width"}, {Id::NoesisHeightDP, "Height"}, {Id::NoesisMarginDP, "Margin"}, {Id::NoesisImageStretchDP, "Stretch"}, {ItemsSourceDP, "ItemsSource"}, {Id::NoesisControlTemplateDP, "Template"}, {Id::NoesisKeyboardFocusWithinDP, "IsKeyboardFocusWithin"}};
    for (auto& d : dps)
    {
        void* dp = DP(d.id);
        if (!dp || Read<uint32_t>(dp, 0x10) != At<uint32_t (*)(const char*)>(Id::NoesisSymbol)(d.name))
        {
            log("picker: %s isn't where it should be, picker off", d.name);
            return false;
        }
    }
    return true;
}

int verified = 0; // 0 dunno, 1 good, -1 bad
uintptr_t faultAddress = 0, faultTarget = 0;

void UpdateGuarded(uint8_t* manager)
{
    if (verified == 0)
    {
        __try
        {
            verified = VerifyProperties() ? 1 : -1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            verified = -1;
        }
    }
    if (verified < 0)
        return;
    mx.lock();
    __try
    {
        badgeStage = 0;
        UpdateInner(manager);
    }
    __except (faultAddress = (uintptr_t)GetExceptionInformation()->ExceptionRecord->ExceptionAddress,
              faultTarget = GetExceptionInformation()->ExceptionRecord->NumberParameters > 1 ? GetExceptionInformation()->ExceptionRecord->ExceptionInformation[1] : 0,
              EXCEPTION_EXECUTE_HANDLER)
    {
        log("picker: CRASH badge stage %d at %p (rva %llx) address %p", badgeStage,
            (void*)faultAddress, (unsigned long long)(faultAddress - (uintptr_t)GetModuleHandleW(nullptr)), (void*)faultTarget);
        session.active = false; // leak them, safer
        badges.clear();
        ForgetHover();
    }
    mx.unlock();
}

#ifndef SLOTMOG_NOESIS_PROBE
void OnUpdateWidgets(uint8_t* manager)
{
    static bool first = true;
    if (first)
    {
        first = false;
        log("first UI frame");
    }
    updateOriginal(manager);
    Update(manager);
}
#endif

}

bool Install(const Callbacks& callbacks, Logger logger)
{
    cb = callbacks;
    if (logger)
        log = logger;
    constexpr Id required[] = {
        Id::UpdateWidgets, Id::GetChildren, Id::CollectionCount, Id::CollectionGet, Id::GetDataContext, Id::GetTypeName,
        Id::NoesisElementName, Id::NoesisSymbol, Id::NoesisFindDeclaredProperty, Id::NoesisICommandType, Id::NoesisCast,
        Id::NoesisIsMouseOverDP, Id::NoesisTextBlockTextDP, Id::NoesisVisibilityDP, Id::NoesisOpenToolTip,
        Id::NoesisImageSourceDP, Id::NoesisAppResources, Id::NoesisThemeResources, Id::NoesisWidthDP, Id::NoesisHeightDP,
        Id::NoesisMarginDP, Id::NoesisImageStretchDP, Id::NoesisAlloc, Id::NoesisCollectionCtor, ItemsSourceDP,
        Id::NoesisControlTemplateDP, Id::ParseXaml, Id::CollectionAdd, Id::FindName, Id::NoesisPointFromScreen, Id::NoesisKeyboardFocusWithinDP};
    for (Id id : required)
        if (!game_addresses::Address(id))
        {
            log("picker: signature missing");
            return false;
        }
    // raw value getter, it's the call in FrameworkElement::GetDataContext
    auto dcGetter = At<uint8_t*>(Id::GetDataContext);
    if (dcGetter[0x18] != 0xE8)
    {
        log("picker: unexpected GetDataContext body");
        return false;
    }
    int32_t rel;
    std::memcpy(&rel, dcGetter + 0x19, sizeof rel);
    getValueRaw = reinterpret_cast<GetValueRaw_t>(dcGetter + 0x1d + rel);
    auto isGetter = At<uint8_t*>(Id::GetItemsSource);
    if (isGetter[13] != 0x48 || isGetter[14] != 0x8B || isGetter[15] != 0x15)
    {
        log("picker: unexpected GetItemsSource body");
        return false;
    }
    std::memcpy(&rel, isGetter + 16, sizeof rel);
    itemsSourceStatic = reinterpret_cast<void**>(isGetter + 20 + rel);
    if (MH_CreateHook(At<void*>(Id::NoesisOpenToolTip), reinterpret_cast<void*>(&OnOpenToolTip),
                      reinterpret_cast<void**>(&openToolTipOriginal)) != MH_OK)
    {
        log("picker: tooltip hook failed");
        return false;
    }
#ifndef SLOTMOG_NOESIS_PROBE
    if (MH_CreateHook(At<void*>(Id::UpdateWidgets), reinterpret_cast<void*>(&OnUpdateWidgets),
                      reinterpret_cast<void**>(&updateOriginal)) != MH_OK)
    {
        log("picker: widget update hook failed");
        return false;
    }
#endif
    installed = true;
    log("picker: installed");
    return true;
}

bool Shutdown(unsigned timeoutMs)
{
    if (!installed || verified < 0)
        return true;
    shutdownState = 1;
    for (unsigned waited = 0; shutdownState != 2 && waited < timeoutMs; waited += 10)
        Sleep(10);
    return shutdownState == 2;
}

void Open(uint64_t chr, const char* uuid, int slot, int mode)
{
    if (!installed || !uuid || std::strlen(uuid) != 36 || !SlotProperty(slot))
    {
        log("picker: can't open slot %d", slot);
        return;
    }
    std::lock_guard<std::recursive_mutex> lk(mx);
    request.pending = true;
    request.chr = chr;
    request.slot = slot;
    request.uuid = uuid;
    request.mode = mode;
}

unsigned SessionCount()
{
    return sessionCount.load();
}
bool Active()
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    return session.active;
}

namespace
{
bool ControllerEmptySlotSEH(void* widget, void* source, void** slotVm, void** player)
{
    __try
    {
        bool controller = false;
        if (!SheetWidget(widget, &controller) || !controller)
            return false;
        // LSEntityObject, no DataContext if the slot is empty
        if (!source || !IsType(source, "ls.LSEntityObject") || At<Getter>(Id::GetDataContext)(source))
            return false;
        void* vm = nullptr;
        void* v = Parent(source);
        for (int depth = 0; v && depth < 4 && !vm; ++depth, v = Parent(v))
        {
            void* dc = At<Getter>(Id::GetDataContext)(v);
            if (dc && IsType(dc, "ls.VMEquipmentSlot"))
                vm = dc;
        }
        void* dc = At<Getter>(Id::GetDataContext)(widget);
        if (!vm || !SheetDataContext(dc, true))
            return false;
        void* current = nullptr; // DC keeps it alive
        if (void* prop = Property(dc, "CurrentPlayer"))
            Virtual<void** (*)(void*, void**, void*)>(prop, 3)(prop, &current, dc);
        if (!current)
            return false;
        Release(current);
        *slotVm = vm;
        *player = current;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
}

bool ControllerEmptySlot(void* widget, void* source, void** slotVm, void** player)
{
    if (!installed || verified < 0)
        return false;
    std::lock_guard<std::recursive_mutex> lk(mx);
    return ControllerEmptySlotSEH(widget, source, slotVm, player);
}
bool Usable()
{
    return installed && verified >= 0;
}
bool SheetShows(const char* uuid)
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    return uuid && !sheetCharacter.empty() && _stricmp(sheetCharacter.c_str(), uuid) == 0;
}

void Update(uint8_t* manager)
{
    if (installed)
        UpdateGuarded(manager);
}

#ifndef SLOTMOG_RELEASE
void DevVisibility(const char* name, int value)
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    devVis.pending = true;
    devVis.name = name;
    devVis.value = value;
    devVis.dpStatic = 0;
}
void DevCmdLog()
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    devCmdLogRequest = true;
}
void DevTree(const char* name, int depth)
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    devTree.pending = true;
    devTree.name = name ? name : "";
    devTree.depth = depth > 0 ? depth : 6;
}
void DevReadProperty(uintptr_t dpStatic, const char* name, int size)
{
    std::lock_guard<std::recursive_mutex> lk(mx);
    devVis.pending = true;
    devVis.name = name;
    devVis.value = size;
    devVis.dpStatic = dpStatic;
}
#endif

}
