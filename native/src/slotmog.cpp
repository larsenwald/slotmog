// slotmog
//
// a look is per (character, slot), whatever item is in the slot gets drawn as the look.
//   world: write the look's template id to GameObjectVisual.RootTemplateId before the visual builder reads it,
//          put it back when the item leaves the slot
//   paperdoll + body mask: swap the item's template pointer for the duration of the call
// client visuals only, real template/stats/tooltip don't change
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <tuple>
#include <unordered_map>
#include <mutex>
#include <vector>
#include <unordered_set>
#include <set>
#include <utility>
#include <intrin.h>
#include <tlhelp32.h>
#include "MinHook.h"
#include "game_addresses.h"
#include "empty_slots.h"
#include "save_looks.h"
#include "net_sync.h"
#include "picker.h"
#include "ui.h"
#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
#include "noesis_probe.h"
#endif

namespace {
using AddressId = game_addresses::Id;

#define SLOTMOG_VERSION "0.9.1-beta"
#define SLOTMOG_WIDEN2(x) L##x
#define SLOTMOG_WIDEN(x) SLOTMOG_WIDEN2(x)
#define SLOTMOG_VERSION_W SLOTMOG_WIDEN(SLOTMOG_VERSION)
#ifdef SLOTMOG_RELEASE
#define SLOTMOG_FLAVOR "release"
#else
#define SLOTMOG_FLAVOR "dev"
#endif
constexpr auto RVA_SlotMaskCallback = AddressId::SlotMaskCallback;  // void(ctx*, uint8 slot, uint64* itemHandle)
constexpr auto RVA_GetItemComponent = AddressId::GetItemComponent;  // ecl::Item*(world, handle)
constexpr auto RVA_FS_Create = AddressId::FS_Create;  // MainTable::CreateFromString(main, uint32* out, LSStringView*)
constexpr auto RVA_gGlobalStringTable = AddressId::gGlobalStringTable; // GlobalStringTable*
constexpr auto RVA_gGlobalTemplateManager = AddressId::gGlobalTemplateManager; // GlobalTemplateManager*
constexpr auto RVA_EquipVisualBuild = AddressId::EquipVisualBuild;  // EquipmentVisualRequest*(out, uint8 slot, {handle, world}*, params*, char)  (paperdoll)
constexpr auto RVA_CharVisualBuild = AddressId::CharVisualBuild;  // (out, World**, {HashMap<u8 slot,{item,flags}>}*, ...) world character visuals
constexpr auto RVA_ItemVisualKind = AddressId::ItemVisualKind;     // u8(World** , EntityHandle* item): 3 = no drawable item
constexpr auto RVA_MenuRowCreate = AddressId::MenuRowCreate;     // VMTargetAction**(out, int actionId, action record* (0x80), bool enabled)
constexpr auto RVA_MenuRowAdd = AddressId::MenuRowAdd;        // void(TargetActions collection*, VMTargetAction*)
constexpr auto RVA_MenuPopulate = AddressId::MenuPopulate;      // gui::CreateVMTargetActionsSystem: fills menus for queued requests
constexpr auto RVA_ContextMenuOpening = AddressId::ContextMenuOpening; // ls::ContextMenuFillBehavior's opening delegate
constexpr auto RVA_ActionSelected = AddressId::ActionSelected;    // handles the "target action selected" event (event+0x10 = ActionId)
constexpr auto RVA_ActionSelectedEventType = AddressId::ActionSelectedEventType; // type token of that event: f(0)
constexpr auto RVA_PaperdollSlotUpdate = AddressId::PaperdollSlotUpdate; // void(paperdoll*, x*, u8 slot)
constexpr auto RVA_PaperdollSlotChanged = AddressId::PaperdollSlotChanged; // void(paperdoll**, {character, u8 slot}*): slot rebuild + body mask
constexpr auto RVA_ReloadVisualsProc = AddressId::ReloadVisualsProc; // void(ecl::VisualSystem*, World** worldRef) per frame, game thread
constexpr auto RVA_GetCharComponent = AddressId::GetCharComponent;  // ecl::Character*(world, handle)
constexpr auto RVA_CharReloadA = AddressId::CharReloadA;       // void(ecl::Character*, bool)
constexpr auto RVA_CharReloadB = AddressId::CharReloadB;       // void(ecl::Character*)
constexpr auto RVA_CharReloadC = AddressId::CharReloadC;       // void(ecl::Character*)
// ECS. same as what GetComponent<GameObjectVisual> does (0x140b26ef0)
constexpr auto RVA_StorageIndexForHandle = AddressId::StorageIndexForHandle; // u16*(storageContainer+0x50, handle)
constexpr auto RVA_ComponentFromStorage = AddressId::ComponentFromStorage; // void**(world, void** out, handle, StorageRef*, u16 type, size_t size)
// type index globals (ecs::ComponentTypeIdContext)
constexpr auto TID_GameObjectVisual = AddressId::TID_GameObjectVisual;   // { FixedString RootTemplateId; ... }    size 0x14
constexpr auto TID_Wielding = AddressId::TID_Wielding;   // { EntityHandle Owner }               size 8
constexpr auto TID_InventoryMember = AddressId::TID_InventoryMember;   // { EntityHandle Inventory; i16 Slot }  size 0x10
constexpr auto TID_Uuid = AddressId::TID_Uuid;   // { Guid }                             size 0x10
constexpr auto TID_Weapon = AddressId::TID_Weapon;   // eoc::WeaponComponent; u32 WeaponProperties @0x30
constexpr auto TID_Equipable = AddressId::TID_Equipable;   // { Guid EquipmentType; u8 Slot @0x10 }  size 0x18
constexpr auto TID_DisplayName = AddressId::TID_DisplayName;   // { TranslatedString Name; Title }    size 0x20
constexpr auto TID_InventoryOwner = AddressId::TID_InventoryOwner;   // { Array<Entity> Inventories; Entity Primary } size 0x18
constexpr auto TID_InventoryContainer = AddressId::TID_InventoryContainer; // { HashMap<u16, {Entity item; u32}> Items } size 0x40
constexpr auto RVA_gTranslatedStringRepository = AddressId::gTranslatedStringRepository;
constexpr auto TID_Paperdoll = AddressId::TID_Paperdoll;   // ecl::PaperdollComponent { Entity; bool Combat } size 0x10
constexpr size_t OFF_ItemTemplate = 0x40;               // ecl::Item -> ItemTemplate*
constexpr size_t OFF_TemplateEquipmentType = 0x578;     // ItemTemplate: OverrideableProperty<Guid> EquipmentTypeID (loader 0x140f42150)
constexpr size_t OFF_StringTableMain = 0xC600;          // GlobalStringTable -> Main
constexpr uint64_t NullHandle = 0xffc0000000000000ull;

uintptr_t g_base = 0;
std::wstring g_dir;
FILE* g_log = nullptr;
std::recursive_mutex g_mx;      // for everything below
std::atomic<void*> g_world{ nullptr };  // game thread sets it
volatile bool g_quit = false;
HANDLE g_cmdThread = nullptr;

// keyed by character uuid since that survives save/load. handles don't, drop them when the world changes
// guid = template guid, + "+<32 hex>" if the item was dyed
struct Look { std::string guid; std::string name; uint32_t id = 0xFFFFFFFF; void* tmpl = nullptr; bool resolved = false;
              empty_slots::Dye dye{}; bool dyed = false; };
std::string TemplatePart(std::string const& look) { return look.substr(0, look.find('+')); }
using Guid = std::pair<uint64_t, uint64_t>;             // raw
using SlotKey = std::pair<uint64_t, int>;               // character handle, slot
using LookKey = std::pair<Guid, int>;                   // character uuid, slot
std::map<LookKey, Look> g_slots;
// hover preview from the picker. beats the assigned look and hidden, never saved or synced
struct Preview { bool active = false; LookKey key{}; Look look; };
Preview g_preview;
bool NoLooks() { return g_slots.empty() && !g_preview.active; }
bool PreviewAt(LookKey const& key) { return g_preview.active && g_preview.key == key; }
std::set<LookKey> g_hidden;
// same model but new colours: draw the slot empty for one rebuild, then draw it again. otherwise the old dye's
// colours stick, the game only writes the ones it's given
std::set<LookKey> g_blank;
struct Drawn { uint32_t id; bool dyed; empty_slots::Dye dye; };
std::map<LookKey, Drawn> g_drawn;                       // last drawn
bool Blank(LookKey const& key) { return !g_blank.empty() && g_blank.count(key); }
std::atomic<uint32_t> g_rev{ 0 };                       // bump when g_slots or g_hidden change (co-op)
bool g_netWorldChanged = false;
std::unordered_map<std::string, uint32_t> g_templateIds; // one FixedString per guid, kept
struct MenuTarget { uint64_t chr = 0; int slot = -1; };
MenuTarget g_menuTarget, g_emptyMenuTarget;
bool g_pickerInstalled;
// EquipmentTypeID decides where the weapon hangs and the animation set. client only
struct Applied { SlotKey key; uint32_t origId; uint32_t lookId; Guid origType{}; Guid lookType{}; };
std::unordered_map<uint64_t, Applied> g_applied;        // items we touched
std::map<SlotKey, uint64_t> g_seen;                     // last item per (character, slot)

struct Cmd { std::string op; uint64_t h; std::string args; };
std::vector<Cmd> g_queue;                  // command reader fills, game thread drains
std::unordered_set<uint64_t> g_reload;     // full rebuild this frame
std::map<uint64_t, std::vector<uint8_t>> g_pdSlots;  // paperdoll slots to rebuild

void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

template <class T> T At(AddressId id) { return game_addresses::Get<T>(id); }

struct LSStringView { const char* data; uint32_t size; };
using SlotMaskCallback_t = void(__fastcall*)(void* ctx, uint8_t slot, uint64_t* item);
using GetComponent_t = void*(__fastcall*)(void* world, uint64_t handle);
using FSCreate_t = uint32_t*(__fastcall*)(void* main, uint32_t* out, LSStringView* sv);
using ReloadProc_t = void(__fastcall*)(uint8_t* system, void** worldRef);
using CharReloadA_t = void(__fastcall*)(void* chr, bool);
using CharReloadB_t = void(__fastcall*)(void* chr);
using EquipVisualBuild_t = void*(__fastcall*)(void* out, uint8_t slot, uint64_t* itemRef, void* params, char flag);
using CharVisualBuild_t = void*(__fastcall*)(void*, void*, void*, void*, void*, void*);
ReloadProc_t o_ReloadProc = nullptr;
using PaperdollSlotUpdate_t = void(__fastcall*)(void* pd, uint64_t* ownerRef, uint8_t slot);
PaperdollSlotUpdate_t o_PaperdollSlotUpdate = nullptr;
// paperdoll only exists while the panel is open. pd+8 = entity, pd+0x10 = owner. keep the last one we saw
void* g_pd = nullptr;
uint64_t g_pdEntity = 0, g_pdOwner = 0;
void __fastcall hk_PaperdollSlotUpdate(void* pd, uint64_t* ownerRef, uint8_t slot) {
    auto p = reinterpret_cast<uint64_t*>(pd);
    if (pd != g_pd || p[1] != g_pdEntity || p[2] != g_pdOwner) {   // new panel or switched character
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        g_pd = pd; g_pdEntity = p[1]; g_pdOwner = p[2];
    }
    o_PaperdollSlotUpdate(pd, ownerRef, slot);
}
SlotMaskCallback_t o_SlotMaskCallback = nullptr;
EquipVisualBuild_t o_EquipVisualBuild = nullptr;
CharVisualBuild_t o_CharVisualBuild = nullptr;

// context menu hooks, the actual code is further down
using RowCreate_t = void**(__fastcall*)(void** out, int actionId, uint8_t* src, char enabled);
using RowAdd_t = void(__fastcall*)(void* coll, void* row);
using MenuPopulate_t = void(__fastcall*)(void* system, void* ctx);
using ContextMenuOpening_t = void(*)(uint8_t* behavior, void* sender, uint8_t* args);
using ActionSelected_t = void*(__fastcall*)(void* self, void* out, uint64_t* evt);
RowCreate_t o_RowCreate = nullptr;
RowAdd_t o_RowAdd = nullptr;
MenuPopulate_t o_MenuPopulate = nullptr;
ContextMenuOpening_t o_ContextMenuOpening = nullptr;
ActionSelected_t o_ActionSelected = nullptr;

// strings/templates
uint32_t MakeFixedString(const char* s) {
    auto table = *At<uint8_t**>(RVA_gGlobalStringTable);
    if (!table) return 0xFFFFFFFF;
    LSStringView sv{ s, (uint32_t)strlen(s) };
    uint32_t id = 0xFFFFFFFF;
    At<FSCreate_t>(RVA_FS_Create)(table + OFF_StringTableMain, &id, &sv);
    return id;
}

// LegacyMap<FixedString, T*> { u32 HashSize; Node** Table; u32 Count }, Node { Next*; u32 Key; T* Value @0x10 }, hash = index
void* FindInMap(uint8_t* map, uint32_t id) {
    uint32_t hashSize = *reinterpret_cast<uint32_t*>(map + 0x00);
    auto table = *reinterpret_cast<uint8_t***>(map + 0x08);
    if (!hashSize || !table) return nullptr;
    for (uint8_t* n = table[id % hashSize]; n; n = *reinterpret_cast<uint8_t**>(n))
        if (*reinterpret_cast<uint32_t*>(n + 8) == id) return *reinterpret_cast<void**>(n + 0x10);
    return nullptr;
}

// GlobalTemplateManager { VMT; LegacyMap Templates; GlobalTemplateBank* Banks[2] @0x20 }, bank { VMT; LegacyMap Templates }
void* FindTemplate(uint32_t id) {
    auto gtm = *At<uint8_t**>(RVA_gGlobalTemplateManager);
    if (!gtm) return nullptr;
    if (void* t = FindInMap(gtm + 0x08, id)) return t;
    for (int i = 0; i < 2; i++)
        if (auto bank = *reinterpret_cast<uint8_t**>(gtm + 0x20 + 8 * i))
            if (void* t = FindInMap(bank + 0x08, id)) return t;
    return nullptr;
}

// FixedString index -> text. 11 sub tables of 0x1200, entry = 0x18 header + chars
const char* FsString(uint32_t id, uint32_t* hash = nullptr) {
    if (id == 0xFFFFFFFF) return nullptr;
    auto gst = *At<uint8_t**>(RVA_gGlobalStringTable);
    if (!gst || (id & 0xF) >= 11) return nullptr;
    uint8_t* sub = gst + (id & 0xF) * 0x1200;
    uint32_t bucket = (id >> 4) & 0xffff, entry = id >> 20;
    if (bucket >= *reinterpret_cast<uint32_t*>(sub + 0x10C0) || entry >= *reinterpret_cast<uint32_t*>(sub + 0x1090)) return nullptr;
    uint8_t* e = (*reinterpret_cast<uint8_t***>(sub + 0x1140))[bucket] + entry * *reinterpret_cast<uint64_t*>(sub + 0x1088);
    if (hash) *hash = *reinterpret_cast<uint32_t*>(e);
    return reinterpret_cast<const char*>(e + 0x18);
}

bool ReadsSEH(uint32_t id, const char* text) {
    __try { const char* t = FsString(id); return t && !std::strcmp(t, text); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// string table gets rebuilt when the mod list changes, so old ids can point at garbage. check the text
uint32_t KeptString(uint32_t& id, const char* text) {
    if (!id || id == 0xFFFFFFFF || !ReadsSEH(id, text)) id = MakeFixedString(text);
    return id;
}

#ifndef SLOTMOG_RELEASE
// refcount from the entry header. id gets reused at 0
int RefsSEH(uint32_t id) {
    __try { const char* t = FsString(id); return t ? *reinterpret_cast<const int*>(t - 0x14) : -1; } __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}
void TextSEH(uint32_t id, char (&out)[64]) {
    __try { const char* t = FsString(id); strncpy_s(out, t ? t : "(none)", _TRUNCATE); } __except (EXCEPTION_EXECUTE_HANDLER) { strcpy_s(out, "(unreadable)"); }
}
void RefsDump(const char* guid) {   // "refs 0 0 <guid>" for a single one
    if (guid[0]) KeptString(g_templateIds[guid], guid);
    for (auto const& [text, id] : g_templateIds) {
        char now[64]; TextSEH(id, now);
        Log("refs %s id %08x count %d%s%s", text.c_str(), id, RefsSEH(id), text == now ? "" : " NOW READS ", text == now ? "" : now);
    }
    Log("refs end");
}
// is every template's id still a live guid?
void TemplateCheckSEH() {
    int total = 0, bad = 0;
    __try {
        auto gtm = *At<uint8_t**>(RVA_gGlobalTemplateManager);
        for (int m = 0; m < 3; m++) {
            auto map = gtm + 8;
            if (m) { auto bank = *reinterpret_cast<uint8_t**>(gtm + 0x18 + 8 * m); if (!bank) continue; map = bank + 8; }
            const uint32_t size = *reinterpret_cast<uint32_t*>(map);
            auto table = *reinterpret_cast<uint8_t***>(map + 8);
            for (uint32_t b = 0; table && b < size; b++)
                for (uint8_t* n = table[b]; n; n = *reinterpret_cast<uint8_t**>(n)) {
                    const uint32_t id = *reinterpret_cast<uint32_t*>(n + 8);
                    const uint32_t own = *reinterpret_cast<uint32_t*>(*reinterpret_cast<uint8_t**>(n + 0x10) + 0x10);
                    const char* t = FsString(id);
                    const int count = t ? *reinterpret_cast<const int*>(t - 0x14) : -1;
                    total++;
                    if (count > 0 && strlen(t) == 36 && t[8] == '-') continue;
                    if (bad++ < 60) Log("templates: map %d id %08x (own %08x) count %d reads %s", m, id, own, count, t ? t : "(none)");
                }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("templates: exception"); }
    Log("templates: %d filed, %d under a dead or foreign id", total, bad);
}
void StringDumpSEH(FILE* f, long& n) {
    auto gst = *At<uint8_t**>(RVA_gGlobalStringTable);
    for (uint32_t sub = 0; sub < 11; sub++) {
        uint8_t* s = gst + sub * 0x1200;
        const uint32_t buckets = *reinterpret_cast<uint32_t*>(s + 0x10C0), entries = *reinterpret_cast<uint32_t*>(s + 0x1090);
        const uint64_t size = *reinterpret_cast<uint64_t*>(s + 0x1088);
        for (uint32_t b = 0; b < buckets; b++) {
            __try {
                uint8_t* base = (*reinterpret_cast<uint8_t***>(s + 0x1140))[b];
                if (!base) continue;
                for (uint32_t e = 0; e < entries; e++) {
                    uint8_t* h = base + e * size;
                    const int count = *reinterpret_cast<int*>(h + 4);
                    const uint32_t len = *reinterpret_cast<uint32_t*>(h + 8);
                    if (count <= 0 || count > 0x1000000 || len > size - 0x18) continue;
                    fprintf(f, "%08x\t%d\t%.*s\n", sub | b << 4 | e << 20, count, (int)(len < 200 ? len : 200), reinterpret_cast<char*>(h + 0x18));
                    n++;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
}
void StringDump(const char* name) {
    char path[512]; snprintf(path, sizeof path, "%s\\Slotmog\\strings_%s.tsv", getenv("LOCALAPPDATA"), name);
    FILE* f = fopen(path, "wb"); long n = 0;
    if (f) { StringDumpSEH(f, n); fclose(f); }
    Log("strings: %ld written (%s)", n, name);
}
#endif

// TranslatedString -> text, current language then fallback
std::string Translate(uint32_t handle) {
    uint32_t hash;
    if (!FsString(handle, &hash)) return {};
    auto repo = *At<uint8_t**>(RVA_gTranslatedStringRepository);
    if (!repo) return {};
    uint8_t* pools[3] = { *reinterpret_cast<uint8_t**>(repo + 0x08), *reinterpret_cast<uint8_t**>(repo + 0x58), *reinterpret_cast<uint8_t**>(repo + 0x50) };
    for (uint8_t* pool : pools) {
        if (!pool) continue;
        uint8_t* m = pool + 0x10;   // HashMap<RuntimeStringHandle, LSStringView>
        uint32_t nb = *reinterpret_cast<uint32_t*>(m + 8);
        if (!nb) continue;
        auto buckets = *reinterpret_cast<int32_t**>(m);
        auto next = *reinterpret_cast<int32_t**>(m + 0x10);
        auto keys = *reinterpret_cast<uint8_t**>(m + 0x20);
        auto vals = *reinterpret_cast<uint8_t**>(m + 0x30);
        for (int i = buckets[hash % nb]; i >= 0; i = next[i]) {
            if (*reinterpret_cast<uint32_t*>(keys + 8 * i) == handle) {
                auto data = *reinterpret_cast<const char**>(vals + 0x10 * i);
                auto size = *reinterpret_cast<uint32_t*>(vals + 0x10 * i + 8);
                return data ? std::string(data, size) : std::string();
            }
        }
    }
    return {};
}

struct StorageRef { void* storage; uint32_t entry; };
using StorageIndex_t = uint16_t*(__fastcall*)(void* map, uint64_t handle);
using ComponentFromStorage_t = void**(__fastcall*)(void* world, void** out, uint64_t handle, StorageRef* ref, uint16_t type, uint64_t size);

// storage + {page, entry}. false if not stored
bool StorageRefOf(void* world, uint64_t h, StorageRef& ref) {
    if (!world || (h >> 54) > 0x40 || h == NullHandle) return false;
    auto sc = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(world) + 0x210);
    if (!sc) return false;
    uint16_t* si = At<StorageIndex_t>(RVA_StorageIndexForHandle)(sc + 0x50, h);
    if (!si) return false;
    auto storage = (*reinterpret_cast<uint8_t***>(sc))[*si];
    int nb = *reinterpret_cast<int*>(storage + 0x1c8);
    if (!nb) return false;
    int i = reinterpret_cast<int*>(*reinterpret_cast<uint8_t**>(storage + 0x1c0))[h % (uint64_t)nb];
    auto keys = *reinterpret_cast<uint64_t**>(storage + 0x1e0);
    auto next = *reinterpret_cast<int**>(storage + 0x1d0);
    while (i >= 0 && keys[i] != h) i = next[i];
    if (i < 0) return false;
    ref = { storage, reinterpret_cast<uint32_t*>(*reinterpret_cast<uint8_t**>(storage + 0x1f0))[i] };
    return true;
}

// returns nullptr if it doesn't have the component. the game's one asserts
void* GetComponentByTid(void* world, uint64_t h, uint16_t const* typeIdGlobal, size_t size) {
    StorageRef ref;
    if (!typeIdGlobal || !StorageRefOf(world, h, ref)) return nullptr;
    uint16_t type = *typeIdGlobal & 0x7fff;
    alignas(16) void* out[4] = {};   // writes 16 bytes!
    void** r = At<ComponentFromStorage_t>(RVA_ComponentFromStorage)(world, out, h, &ref, type, size);
    return r ? *r : nullptr;
}

// mark a component dirty. write lookup gives back the page's changed bits, then set ours
bool MarkComponentChanged(void* world, uint64_t h, uint16_t const* typeIdGlobal, size_t size) {
    StorageRef ref;
    if (!typeIdGlobal || !StorageRefOf(world, h, ref) || !GetComponentByTid(world, h, typeIdGlobal, size)) return false;
    alignas(16) void* out[4] = {};   // component, changed bits (null if untracked)
    void** r = At<ComponentFromStorage_t>(AddressId::ComponentForWrite)(world, out, h, &ref, *typeIdGlobal & 0x7fff, size);
    if (!r || !r[1]) return false;
    const uint16_t entry = static_cast<uint16_t>(ref.entry >> 16);
    auto bits = static_cast<volatile long long*>(r[1]) + (entry >> 6);
    const long long bit = 1ll << (entry & 63);
    if (!(*bits & bit)) _InterlockedOr64(bits, bit);
    return true;
}

// characters to refresh through the game's equipment visual system. only swaps the slots that changed.
// flagged at the start of its update so it lands the same frame. needs g_mx
std::set<uint64_t> g_outfitRefresh;
uint16_t* g_tidVisibility = nullptr;   // ecl::equipment::VisualsVisibilityStateComponent (size 0x48)

// refresh after a look change, needs g_mx. goes through the game's update if possible, full reload if not
// (the reload makes the character light flicker)
//
// stance is separate, it only gets picked again on draw/sheathe/switch. use the same request unsheathe does:
// ecl::unsheath::RefreshAnimationSubSetRequestOneFrameComponent
std::set<uint64_t> g_stanceRefresh;   // g_mx
void RefreshOutfit(uint64_t chr, int slot) {
    if (slot >= 3 && slot <= 6) g_stanceRefresh.insert(chr);
    if (g_tidVisibility) g_outfitRefresh.insert(chr);
    else g_reload.insert(chr);
}
using EquipVisualsUpdate_t = void(__fastcall*)(void* system, void** ctx);
EquipVisualsUpdate_t o_EquipVisualsUpdate = nullptr;
void __fastcall hk_EquipVisualsUpdate(void* system, void** ctx) {
    std::set<uint64_t> todo, stances;
    { std::lock_guard<std::recursive_mutex> lk(g_mx); todo.swap(g_outfitRefresh); stances.swap(g_stanceRefresh); }
    for (uint64_t h : todo)
        if (!MarkComponentChanged(ctx ? *ctx : nullptr, h, g_tidVisibility, 0x48))
            Log("outfit refresh: %016llx could not be flagged", h);
#ifndef SLOTMOG_RELEASE
        else Log("outfit refresh: %016llx flagged (world %p, g_world %p)", h, ctx ? *ctx : nullptr, (void*)g_world);
#endif
    if (auto request = At<void*(__fastcall*)(void**, uint64_t const*)>(AddressId::RequestStanceRefresh); request && ctx)
        for (uint64_t h : stances)
            if (StorageRef ref; StorageRefOf(*ctx, h, ref)) request(ctx, &h);
    o_EquipVisualsUpdate(system, ctx);
}

void* GetComponentRaw(void* world, uint64_t h, AddressId typeId, size_t size) {
    return GetComponentByTid(world, h, At<uint16_t*>(typeId), size);
}

uint32_t* GovTemplateId(uint64_t item) { return reinterpret_cast<uint32_t*>(GetComponentRaw(g_world, item, TID_GameObjectVisual, 0x14)); }

// {0,-1} if not equipped
SlotKey EquippedAt(uint64_t item, void* world) {
    auto w = reinterpret_cast<uint64_t*>(GetComponentRaw(world, item, TID_Wielding, 8));
    auto m = reinterpret_cast<uint8_t*>(GetComponentRaw(world, item, TID_InventoryMember, 0x10));
    if (!w || !m || w[0] == NullHandle) return { 0, -1 };
    return { w[0], *reinterpret_cast<int16_t*>(m + 8) };
}
SlotKey EquippedAt(uint64_t item) { return EquippedAt(item, g_world); }

// everything they carry incl. bags
struct CarriedItem {
    uint64_t item;
    int slot, wornIn;
    uint32_t templateId;
    std::string name;
    bool weapon = false;
    uint32_t weaponFlags = 0;
    bool shield = false;
    empty_slots::Dye dye{};
    bool dyed = false;
};
uint16_t* g_tidDye = nullptr;   // eoc::item::DyeComponent
uint16_t* g_tidData = nullptr;  // eoc::DataComponent { i32 Weight; FixedString StatsId; u32 StepsType } size 0xC

// vanilla dyes, stats name -> preset. from tools/gen_dyes.py, no modded ones
struct DyeEntry { const char* stats; const char* preset; };
constexpr DyeEntry kDyes[] = {
#include "dye_table.inc"
};
// guid string -> how the game keeps it in memory. same as SE's Guid::Parse
bool ParseGameGuid(const char* s, empty_slots::Dye& out) {
    unsigned b[16];
    if (strlen(s) != 36 || sscanf(s, "%2x%2x%2x%2x-%2x%2x-%2x%2x-%2x%2x-%2x%2x%2x%2x%2x%2x", &b[0], &b[1], &b[2], &b[3], &b[4],
                                  &b[5], &b[6], &b[7], &b[8], &b[9], &b[10], &b[11], &b[12], &b[13], &b[14], &b[15]) != 16)
        return false;
    const uint64_t d1 = b[3] | b[2] << 8 | b[1] << 16 | (uint64_t)b[0] << 24, d2 = b[5] | b[4] << 8, d3 = b[7] | b[6] << 8;
    const uint64_t d4 = b[9] | b[8] << 8;
    const uint64_t d5 = b[11] | b[10] << 8 | b[13] << 16 | (uint64_t)b[12] << 24 | (uint64_t)b[15] << 32 | (uint64_t)b[14] << 40;
    out = { d1 | d2 << 32 | d3 << 48, d4 | d5 << 16 };
    return true;
}
bool DyeOfItem(uint64_t item, empty_slots::Dye& dye);
bool DyeOfItemSEH(uint64_t item, empty_slots::Dye& dye) {
    __try { return DyeOfItem(item, dye); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// dye recipes straight from the game so modded dyes work. layouts from Script Extender:
// gRPGStats->ItemCombinationManager = vtable, Array<ItemCombination*> { buf, u32 capacity, u32 size }
// ItemCombination { FixedString Name; Array<Ingredient{ FixedString Object; u32; u32; u8 }> @0x08;
// Array<Result> @0x18; u8 AlchemyCombineType @0x28; Guid DyeColorPresetResource @0x30 }
// has a preset = dye, first ingredient = dye item
struct DyeRecipe { uint32_t stats; empty_slots::Dye dye; };
// -1 if this isn't the manager. SEH only, VirtualQuery on every pointer took seconds
int ReadDyeRecipesSEH(const uint8_t* m, DyeRecipe* out, int max) {
    __try {
        if (!m || reinterpret_cast<uintptr_t>(m) < 0x10000 || (reinterpret_cast<uintptr_t>(m) & 7)) return -1;
        auto items = *reinterpret_cast<uint8_t* const* const*>(m + 8);
        const uint32_t capacity = *reinterpret_cast<const uint32_t*>(m + 0x10), size = *reinterpret_cast<const uint32_t*>(m + 0x14);
        if (size < 16 || size > capacity || size > 20000 || !items || (reinterpret_cast<uintptr_t>(items) & 7)) return -1;
        for (uint32_t i = 0; i < 8; ++i) {   // do the first few look like recipes
            const uint8_t* e = items[i];
            if (!e || (reinterpret_cast<uintptr_t>(e) & 7)) return -1;
            const uint32_t count = *reinterpret_cast<const uint32_t*>(e + 0x14);
            auto ingredients = *reinterpret_cast<const uint8_t* const*>(e + 8);
            if (count > 16 || !FsString(*reinterpret_cast<const uint32_t*>(e))) return -1;
            if (count && (!ingredients || !FsString(*reinterpret_cast<const uint32_t*>(ingredients)))) return -1;
        }
        int found = 0;
        for (uint32_t i = 0; i < size; ++i) {
            const uint8_t* e = items[i];
            if (!e) continue;
            auto ingredients = *reinterpret_cast<const uint8_t* const*>(e + 8);
            const uint32_t count = *reinterpret_cast<const uint32_t*>(e + 0x14);
            const uint64_t lo = *reinterpret_cast<const uint64_t*>(e + 0x30), hi = *reinterpret_cast<const uint64_t*>(e + 0x38);
            if (!count || count > 16 || !ingredients || !(lo || hi)) continue;
            if (found < max) out[found++] = { *reinterpret_cast<const uint32_t*>(ingredients), { lo, hi } };
        }
        return found;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
bool ReadU32SEH(const void* p, uint32_t& v) { __try { v = *static_cast<const uint32_t*>(p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool ReadPtrSEH(const void* p, const uint8_t*& v) { __try { v = *static_cast<const uint8_t* const*>(p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }

std::unordered_map<uint32_t, empty_slots::Dye> g_gameDyes;   // dye item -> preset
const uint8_t* g_comboManager = nullptr;
uint32_t g_comboCount = 0;
ULONGLONG g_comboSearch = 0;
void LoadGameDyes() {   // needs g_mx. cheap if nothing changed
    static bool told = false;
    const uint8_t* stats = nullptr;
    if (!game_addresses::Address(AddressId::RPGStatsPtr) || !ReadPtrSEH(At<uint8_t**>(AddressId::RPGStatsPtr), stats) || !stats) {
        if (!told) { told = true; Log("dyes: no recipes, base game only"); }
        return;
    }
    uint32_t count = 0;
    if (g_comboManager && ReadU32SEH(g_comboManager + 0x14, count) && count == g_comboCount) return;
    // don't redo a failed search for every single cell
    const ULONGLONG now = GetTickCount64();
    if (g_comboSearch && now - g_comboSearch < 5000) return;
    g_comboSearch = now;
    static DyeRecipe recipes[4096];
    LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0);
    for (size_t off = 0x100; off < 0x800; off += 8) {
        const uint8_t* m = nullptr;
        if (!ReadPtrSEH(stats + off, m)) break;
        const int n = ReadDyeRecipesSEH(m, recipes, 4096);
        if (n <= 0) continue;
        g_gameDyes.clear();
        for (int i = 0; i < n; ++i) g_gameDyes[recipes[i].stats] = recipes[i].dye;
        g_comboManager = m;
        ReadU32SEH(m + 0x14, g_comboCount);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        Log("dyes: %d (+0x%zx, %u recipes, %.1f ms)", n, off, g_comboCount,
            1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart);
        return;
    }
    if (!told) { told = true; Log("dyes: can't read the recipes, base game only"); }
}

// false if it's not a dye. game's recipes first, then the vanilla table
bool DyeOfItem(uint64_t item, empty_slots::Dye& dye) {
    static std::unordered_map<std::string, empty_slots::Dye> table = [] {
        std::unordered_map<std::string, empty_slots::Dye> t;
        for (auto& d : kDyes) { empty_slots::Dye v; if (ParseGameGuid(d.preset, v)) t.emplace(d.stats, v); }
        return t;
    }();
    auto data = g_tidData ? static_cast<uint32_t*>(GetComponentByTid(g_world, item, g_tidData, 0xC)) : nullptr;
    if (!data) return false;
    LoadGameDyes();
    if (auto it = g_gameDyes.find(data[1]); it != g_gameDyes.end()) { dye = it->second; return true; }
    if (!g_gameDyes.empty()) return false;   // if we could read the recipes, trust them
    const char* stats = FsString(data[1]);
    auto it = stats ? table.find(stats) : table.end();
    if (it == table.end()) return false;
    dye = it->second;
    return true;
}
std::unordered_map<uint64_t, std::string> g_names;   // name cache

uint32_t RealTemplateId(uint64_t item);
uint32_t GlobalTemplateId(uint64_t item, uint32_t id);
void FillCarried(CarriedItem& c);

void CollectInventory(uint64_t holder, std::vector<CarriedItem>& out, int depth) {
    auto owner = reinterpret_cast<uint8_t*>(GetComponentRaw(g_world, holder, TID_InventoryOwner, 0x18));
    if (!owner || depth > 3) return;
    auto invs = *reinterpret_cast<uint64_t**>(owner);
    uint32_t ninv = *reinterpret_cast<uint32_t*>(owner + 0xc);
    for (uint32_t k = 0; invs && k < ninv && k < 16; k++) {
        auto cont = reinterpret_cast<uint8_t*>(GetComponentRaw(g_world, invs[k], TID_InventoryContainer, 0x40));
        if (!cont) continue;
        uint32_t n = *reinterpret_cast<uint32_t*>(cont + 0x2c);
        auto vals = *reinterpret_cast<uint8_t**>(cont + 0x30);
        for (uint32_t i = 0; vals && i < n && i < 2048; i++) {
            uint64_t item = *reinterpret_cast<uint64_t*>(vals + 0x10 * i);
            CarriedItem c{ item, -1, -1, 0xFFFFFFFF, {} };
            FillCarried(c);
            if (c.slot >= 0) out.push_back(std::move(c));
            CollectInventory(item, out, depth + 1);
        }
    }
}

void FillCarried(CarriedItem& c) {
    const uint64_t item = c.item;
    {
        {
            if (auto eq = reinterpret_cast<uint8_t*>(GetComponentRaw(g_world, item, TID_Equipable, 0x18))) c.slot = eq[0x10];
            if (auto weapon = static_cast<uint8_t*>(GetComponentRaw(g_world, item, TID_Weapon, 0x50))) {
                c.weapon = true;
                c.weaponFlags = *reinterpret_cast<uint32_t*>(weapon + 0x30);
            }
            SlotKey at = EquippedAt(item);
            if (at.second >= 0) c.wornIn = at.second;
            auto nm = g_names.find(item);
            if (nm != g_names.end()) c.name = nm->second;
            else if (c.slot >= 0) {
                if (auto dn = reinterpret_cast<uint32_t*>(GetComponentRaw(g_world, item, TID_DisplayName, 0x20))) c.name = Translate(dn[0]);
                g_names[item] = c.name;
            }
            c.templateId = GlobalTemplateId(item, RealTemplateId(item));
            c.shield = c.slot == 4 || (c.slot == 3 && empty_slots::ShieldTemplate(FindTemplate(c.templateId)));   // only shields are off hand only
            if (auto dye = static_cast<uint64_t*>(GetComponentByTid(g_world, item, g_tidDye, 0x10)); dye && (dye[0] || dye[1])) {
                c.dye = { dye[0], dye[1] };
                c.dyed = true;
            }
        }
    }
}

// hand placed items (Rosymorn weapons) have their own level template which isn't in the global bank. use the
// parent, name is at ItemTemplate +0x14
uint32_t GlobalTemplateId(uint64_t item, uint32_t id) {
    if (id == 0xFFFFFFFF || FindTemplate(id)) return id;
    auto ecl = reinterpret_cast<uint8_t*>(At<GetComponent_t>(RVA_GetItemComponent)(g_world, item));
    auto tmpl = ecl ? *reinterpret_cast<uint8_t**>(ecl + 0x40) : nullptr;
    if (!tmpl) return id;
    const uint32_t parent = *reinterpret_cast<uint32_t*>(tmpl + 0x14);
    return parent != 0xFFFFFFFF && FindTemplate(parent) ? parent : id;
}

// don't cache, handles get reused after a load
bool UuidOf(uint64_t chr, Guid& g, void* world) {
    auto u = reinterpret_cast<uint64_t*>(GetComponentRaw(world, chr, TID_Uuid, 0x10));
    if (!u) return false;
    g = { u[0], u[1] };
    return true;
}

bool UuidOf(uint64_t chr, Guid& g) { return UuidOf(chr, g, g_world); }

bool PickerCharacterUuid(uint64_t chr, char (&text)[37]) {
    std::lock_guard<std::recursive_mutex> lock(g_mx);
    Guid guid;
    if (!UuidOf(chr, guid)) return false;
    // yes the byte order is weird, this is how bg3 prints them
    std::snprintf(text, sizeof text, "%08x-%04x-%04x-%04x-%04x%04x%04x",
        static_cast<unsigned>(guid.first & 0xffffffffu),
        static_cast<unsigned>((guid.first >> 32) & 0xffffu),
        static_cast<unsigned>(guid.first >> 48),
        static_cast<unsigned>(guid.second & 0xffffu),
        static_cast<unsigned>((guid.second >> 16) & 0xffffu),
        static_cast<unsigned>((guid.second >> 32) & 0xffffu),
        static_cast<unsigned>(guid.second >> 48));
    return true;
}

// picker callbacks are further down, see PickerPreview
void PickerPreview(uint64_t chr, int slot, uint64_t item, const char* uuid);
void PickerChoose(uint64_t chr, int slot, uint64_t item, const char* uuid);
bool PickerAllowed(uint64_t chr, int slot, uint64_t item, const char* uuid);
int PickerSlotState(uint64_t chr, int slot);
bool PickerLookName(uint64_t chr, int slot, char* out, size_t size);
bool PickerItemName(uint64_t item, const char* uuid, char* out, size_t size);
bool PickerItemLook(uint64_t chr, int slot, uint64_t item, const char* uuid, char* out, size_t size);
void PickerPreviewCb(uint64_t chr, int slot, uint64_t item, const char* uuid) { PickerPreview(chr, slot, item, uuid); }
void PickerChooseCb(uint64_t chr, int slot, uint64_t item, const char* uuid) { PickerChoose(chr, slot, item, uuid); }
bool PickerAllowedCb(uint64_t chr, int slot, uint64_t item, const char* uuid) { return PickerAllowed(chr, slot, item, uuid); }

bool ResolveLookSEH(Look& l);

Look* LookByUuid(LookKey const& key) {
    if (PreviewAt(key)) return g_preview.look.tmpl ? &g_preview.look : nullptr;
    auto it = g_slots.find(key);
    if (it == g_slots.end()) return nullptr;
    Look& l = it->second;
    if (!l.resolved) {
        l.resolved = true;
        if (!ResolveLookSEH(l)) Log("look %s: template not found, slot left alone", l.guid.c_str());
    }
    return l.tmpl ? &l : nullptr;
}

// resolves the template first time. needs g_mx
Look* LookAt(SlotKey key) {
    if (NoLooks() || key.second < 0) return nullptr;
    Guid g;
    if (!UuidOf(key.first, g)) return nullptr;
    return LookByUuid({ g, key.second });
}

bool FindEmptySlotLooks(void* world, uint64_t chr, empty_slots::Looks& looks) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (NoLooks()) return false;
    Guid g;
    if (!UuidOf(chr, g, world)) return false;
    bool found = false;
    auto take = [&](int slot, Look const& l) {
        const uint32_t id = l.id;
        if (id == UINT32_MAX) return;
        looks.templates[slot] = FindTemplate(id);
        looks.dyes[slot] = l.dye;
        looks.dyed[slot] = l.dyed;
        found |= looks.templates[slot] != nullptr;
#ifndef SLOTMOG_RELEASE
        if (looks.templates[slot] && world == g_world) g_seen.try_emplace({ chr, slot }, NullHandle);
#endif
    };
    for (auto it = g_slots.lower_bound({ g, 0 }); it != g_slots.end() && it->first.first == g; ++it) {
        int slot = it->first.second;
        if (slot >= empty_slots::SlotCount || g_hidden.count(it->first) || PreviewAt(it->first) || Blank(it->first)) continue;
        if (!it->second.resolved) LookByUuid(it->first);
        take(slot, it->second);
    }
    if (g_preview.active && g_preview.key.first == g && g_preview.key.second < empty_slots::SlotCount && !Blank(g_preview.key))
        take(g_preview.key.second, g_preview.look);
    return found;
}

Guid TypeGuid(const char* text) {   // string -> raw uuid
    auto hex = [&](int at, int n) { uint64_t v = 0; for (int i = 0; i < n; ++i) { char c = text[at + i];
        v = v * 16 + (c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10); } return v; };
    const uint64_t lo = hex(0, 8) | hex(9, 4) << 32 | hex(14, 4) << 48;
    const uint64_t hi = hex(19, 4) | hex(24, 4) << 16 | hex(28, 4) << 32 | hex(32, 4) << 48;
    return { lo, hi };
}

#ifndef SLOTMOG_RELEASE
// dev: dump equipment types from etypes.txt (one guid per line) for pose_check
void DumpTypes() {
    FILE* f = _wfopen((g_dir + L"\\etypes.txt").c_str(), L"r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        if (strlen(line) < 36) continue;
        const Guid g = TypeGuid(line);
        const uint64_t type[2] = { g.first, g.second };
        auto r = At<const uint8_t*(__fastcall*)(const void*)>(AddressId::EquipmentTypeById)(type);
        if (!r) { Log("etype %.36s none", line); continue; }
        std::string out;
        for (int off = 0x1c; off <= 0x38; off += 4) {
            const uint32_t id = *reinterpret_cast<const uint32_t*>(r + off);
            auto t = id == 0xFFFFFFFF ? nullptr : FsString(id);
            out += std::string(" ") + (t && *t ? t : "-");
        }
        Log("etype %.36s%s", line, out.c_str());
    }
    fclose(f);
}
#endif

bool ItemType(void* world, uint64_t item, uint64_t type[2]) {
    auto t = static_cast<Guid*>(GetComponentRaw(world, item, TID_Equipable, 0x18));
    if (!t) return false;
    type[0] = t->first; type[1] = t->second;
    return true;
}

Guid* EquipmentTypeOf(uint64_t item);
uint32_t ItemProperties(void* world, uint64_t item) {
    auto weapon = static_cast<uint8_t*>(GetComponentRaw(world, item, TID_Weapon, 0x50));
    return weapon ? *reinterpret_cast<uint32_t*>(weapon + 0x30) : 0;
}

// ForceMainhandAlternativeEquipBones, barbarian rage thing
uint16_t* g_tidAttributeFlags = nullptr;
bool AlternativeGrip(void* world, uint64_t chr) {
    auto flags = static_cast<uint32_t*>(g_tidAttributeFlags ? GetComponentByTid(world, chr, g_tidAttributeFlags, 4) : nullptr);
    return flags && (*flags & 0x200000);
}

int SelectedWeaponSet(void* world, uint64_t chr) {   // 0 melee, 1 ranged
    auto set = static_cast<uint8_t*>(GetComponentRaw(world, chr, AddressId::TID_WeaponSet, 1));
    return set && *set <= 1 ? *set : -1;
}

uint8_t GetCampMode(void* world, uint64_t chr) {
    constexpr auto TID_ArmorSetState = AddressId::TID_ArmorSetState;
    auto mode = static_cast<uint8_t*>(GetComponentRaw(world, chr, TID_ArmorSetState, 1));
    return mode ? *mode : 0;
}

// needs g_mx
bool HiddenItem(uint64_t item) {
    if ((g_hidden.empty() && g_blank.empty()) || item == NullHandle) return false;
    SlotKey k = EquippedAt(item);
    Guid g;
    if (k.second < 0 || !UuidOf(k.first, g)) return false;
    const LookKey key{ g, k.second };
    return Blank(key) || (g_hidden.count(key) && !PreviewAt(key));
}

Look const* LookForItem(uint64_t item) {
    if (NoLooks() || item == NullHandle) return nullptr;
    return LookAt(EquippedAt(item));
}

Guid* EquipmentTypeOf(uint64_t item) { return reinterpret_cast<Guid*>(GetComponentRaw(g_world, item, TID_Equipable, 0x18)); }

// weapons + instrument, their type changes how they're held
bool TypeFollowsLook(int slot) { return (slot >= 3 && slot <= 6) || slot == 16; }

Guid LookEquipmentType(Look const& look) {
    if (!look.tmpl) return {};
    return *reinterpret_cast<Guid*>(static_cast<uint8_t*>(look.tmpl) + OFF_TemplateEquipmentType);
}

// strings are refcounted and the component drops a ref when the item unloads, so use the game's assign.
// plain write = one lost ref per unload until the id turns into some other string. that was a fun one
void SetTemplateId(uint32_t* field, uint32_t id) {
    At<void (*)(uint32_t*, const uint32_t*)>(AddressId::AssignFixedString)(field, &id);
}

// keep a ref on the item's own template id. never released, one per template
uint32_t HoldTemplateId(uint32_t id) {
    const char* text = FsString(id);
    if (!text) return id;
    const std::string own = text;
    return KeptString(g_templateIds[own], own.c_str());
}

void RestoreItem(uint64_t item, Applied const& a) {
    if (uint32_t* rt = GovTemplateId(item)) { if (*rt == a.lookId) SetTemplateId(rt, a.origId); }
    if (a.lookType != Guid{}) if (Guid* t = EquipmentTypeOf(item)) { if (*t == a.lookType) *t = a.origType; }
    Log("item %016llx: own look restored (slot %d of %016llx)", item, a.key.second, a.key.first);
}

void ApplyItem(uint64_t item, Look const& look, SlotKey key) {
    uint32_t* rt = GovTemplateId(item);
    if (!rt) return;
    auto it = g_applied.find(item);
    uint32_t orig = it != g_applied.end() ? it->second.origId : HoldTemplateId(*rt);
    SetTemplateId(rt, look.id);
    Applied a{ key, orig, look.id };
    if (it != g_applied.end()) a.origType = it->second.origType;
    Guid* type = EquipmentTypeOf(item);
    if (type && it == g_applied.end()) a.origType = *type;
    Guid want = TypeFollowsLook(key.second) ? LookEquipmentType(look) : Guid{};
    if (type && want != Guid{} && a.origType != Guid{}) { a.lookType = want; *type = want; }
    else if (type && it != g_applied.end() && it->second.lookType != Guid{} && *type == it->second.lookType) *type = a.origType;
    g_applied[item] = a;
    Log("item %016llx: shows %s (slot %d of %016llx)", item, look.guid.c_str(), key.second, key.first);
}

// what it was before we touched it. needs g_mx
uint32_t RealTemplateId(uint64_t item) {
    auto ap = g_applied.find(item);
    if (ap != g_applied.end()) return ap->second.origId;
    uint32_t* rt = GovTemplateId(item);
    return rt ? *rt : 0xFFFFFFFF;
}

// needs g_mx
void SyncItem(uint64_t item) {
    if (item == NullHandle) return;
    SlotKey key = EquippedAt(item);
    if (key.second >= 0) g_seen[key] = item;
    Look const* look = LookAt(key);
    auto ap = g_applied.find(item);
    if (look) {
        if (ap == g_applied.end() || ap->second.lookId != look->id || ap->second.key != key) ApplyItem(item, *look, key);
        else if (ap->second.lookType != Guid{}) {
            // server resends this whenever the item changes so set it every build
            Guid* t = EquipmentTypeOf(item);
            if (t && *t != ap->second.lookType) { ap->second.origType = *t; *t = ap->second.lookType; }
        }
    } else if (ap != g_applied.end()) {
        RestoreItem(item, ap->second);
        g_applied.erase(ap);
    }
}

// items that moved out of their slot. needs g_mx
void SyncApplied() {
    std::vector<uint64_t> items;
    for (auto& [h, a] : g_applied) items.push_back(h);
    for (auto h : items) SyncItem(h);
}

// slot -1 = all. looks at what's actually equipped, not bags
void SyncWorn(uint64_t chr, int slot) {
    std::vector<CarriedItem> worn;
    CollectInventory(chr, worn, 3);
    for (auto& c : worn) if (c.wornIn >= 0 && (slot < 0 || c.wornIn == slot)) SyncItem(c.item);
}

bool SyncLockedSEH(void* slotMap) {
    __try {
        SyncApplied();
        // slotMap: HashMap<u8 slot, {EntityHandle item; flags}> {buckets @0, nbuckets @8, next @0x10, keys @0x20, values @0x30}
        auto m = *reinterpret_cast<uint64_t**>(slotMap);
        int nb = (int)m[1];
        uint64_t chr = 0;
        for (int slot = 0; nb && slot < 0x13; slot++) {
            for (int idx = reinterpret_cast<int*>(m[0])[slot % nb]; idx >= 0; idx = reinterpret_cast<int*>(m[2])[idx]) {
                if (reinterpret_cast<uint8_t*>(m[4])[idx] == slot) {
                    uint64_t item = *reinterpret_cast<uint64_t*>(m[6] + 0x10 * idx);
                    if (!chr) chr = EquippedAt(item).first;
                    SyncItem(item);
                    break;
                }
            }
        }
        // shields and weapons are often missing from the map so do everything equipped as well
        if (chr) SyncWorn(chr, -1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("sync slots: crashed"); return false; }
}

void SyncSlots(void* world, void* slotMap) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (!world) return;
    if (!g_world) g_world = world;
    if (g_world != world) return;
    // don't early out when there are no looks! this also fills g_seen, and a peer builds its party before the
    // host's list arrives
    SyncLockedSEH(slotMap);
}

// fix up GameObjectVisual before the builder reads it
thread_local bool t_inCharBuild = false;
void* __fastcall hk_CharVisualBuild(void* a, void* b, void* c, void* d, void* e, void* f) {
    SyncSlots(*static_cast<void**>(b), c);
    const bool wasBuilding = t_inCharBuild;
    t_inCharBuild = true;
    void* r = empty_slots::BuildWorld(a, static_cast<void**>(b), c, d, e, f, o_CharVisualBuild);
    t_inCharBuild = wasBuilding;
    return r;
}

// hidden slot = say "no drawable item" (3), only while in the visual build
using ItemVisualKind_t = uint8_t(__fastcall*)(void* worldRef, uint64_t* item);
ItemVisualKind_t o_ItemVisualKind = nullptr;
bool HiddenItemSEH(uint64_t item) {
    __try { return HiddenItem(item); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool HiddenItemLocked(uint64_t item) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return HiddenItemSEH(item);
}
uint8_t __fastcall hk_ItemVisualKind(void* worldRef, uint64_t* item) {
    if (t_inCharBuild && g_world && item && HiddenItemLocked(*item)) return 3;
#ifndef SLOTMOG_RELEASE
    if (!t_inCharBuild && g_world && item && HiddenItemLocked(*item))
        Log("TRACE hidden item %016llx kind asked outside the builder, from %p", *item, (void*)((uintptr_t)_ReturnAddress() - g_base + 0x140000000));
#endif
    return o_ItemVisualKind(worldRef, item);
}

// effects
//
// weapon effects (Cacophony sparks etc) are permanent statuses from the template's StatusList. every model gets
// registered with the item's status machine, which plays them. with a look on we skip drawing the item's own ones
// and play the look's instead. anything from a dip/spell/bond is left alone
constexpr size_t OFF_TemplateStatusList = 0x398;        // ItemTemplate: OverrideableProperty<Array<FixedString>> StatusList
constexpr size_t OFF_MachineOwner = 0x118, OFF_MachineStatuses = 0x1e0;
struct StatusArray { void** data; int capacity; int size; };
using CollectStatusEffects_t = void(__fastcall*)(uint8_t* status, StatusArray* out);
using AddEntityStatusEffects_t = void(__fastcall*)(StatusArray* statuses, void** call);
CollectStatusEffects_t o_CollectStatusEffects = nullptr;
AddEntityStatusEffects_t o_AddEntityStatusEffects = nullptr;
// real status objects made for the look so the game does the setup. not in any machine. never freed, effects
// point at them
std::map<std::tuple<uint64_t, void*, uint32_t>, uint8_t*> g_lookStatuses;   // owner, look template, status id

struct TagList { Guid* tags; uint32_t capacity, size; };   // eoc::TagComponent
TagList const* TemplateTags(void* tmpl) {   // +8 own tags, @0x50 with parents
    auto tags = tmpl ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(tmpl) + 8) : nullptr;
    return tags ? reinterpret_cast<TagList*>(tags + 0x50) : nullptr;
}

bool ListsStatus(void* tmpl, uint32_t status) {
    auto list = reinterpret_cast<StatusArray*>(static_cast<uint8_t*>(tmpl) + OFF_TemplateStatusList);
    auto ids = reinterpret_cast<uint32_t*>(list->data);
    for (int i = 0; ids && i < list->size; ++i) if (ids[i] == status) return true;
    return false;
}

bool SilencedStatusLockedSEH(uint64_t item, uint32_t status) {
    __try {
        if (!LookForItem(item)) return false;
        void* real = FindTemplate(RealTemplateId(item));
        return real && ListsStatus(real, status);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

thread_local bool t_lookStatus = false;
void __fastcall hk_CollectStatusEffects(uint8_t* status, StatusArray* out) {
    if (!t_lookStatus) {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (!NoLooks() && SilencedStatusLockedSEH(*reinterpret_cast<uint64_t*>(status + 0x20), *reinterpret_cast<uint32_t*>(status + 0x50))) return;
    }
    o_CollectStatusEffects(status, out);
}

// effects have parts per weapon tag (axe flames, dagger flames...). give it the look's tags
uint8_t* LookStatus(uint64_t owner, void* look, uint32_t id) {
    auto& status = g_lookStatuses[{ owner, look, id }];
    if (status) return status;
    TagList const* tags = TemplateTags(look);
    const uint32_t count = tags && tags->tags ? tags->size : 0;
    constexpr size_t Size = 0x400;   // game's is 0x2c8, tags go after
    status = static_cast<uint8_t*>(_aligned_malloc(Size + count * sizeof(Guid), 16));
    if (!status) return nullptr;
    memset(status, 0, Size);
    At<void*(__fastcall*)(void*)>(AddressId::NewBoostStatus)(status);
    *reinterpret_cast<uint64_t*>(status + 0x20) = owner;
    *reinterpret_cast<uint64_t*>(status + 0x28) = NullHandle;        // no real status has this
    *reinterpret_cast<uint32_t*>(status + 0x50) = id;
    (*reinterpret_cast<void(__fastcall***)(void*)>(status))[3](status);   // loads effect, material etc from stats
    auto own = reinterpret_cast<Guid*>(status + Size);
    if (count) memcpy(own, tags->tags, count * sizeof(Guid));
    for (size_t offset : { size_t(0xb8), size_t(0xd0) }) *reinterpret_cast<TagList*>(status + offset) = { own, count, count };
    return status;
}

// call = { bool*, EntityHandle* entity, target*, bool* active, EntityStatusData* }, effect array comes first in the data
void AddLookEffects(uint64_t item, void** call) {
    Look const* look = LookForItem(item);
    if (!look || !look->tmpl) return;
    auto list = reinterpret_cast<StatusArray*>(static_cast<uint8_t*>(look->tmpl) + OFF_TemplateStatusList);
    auto ids = reinterpret_cast<uint32_t*>(list->data);
    auto effects = static_cast<StatusArray*>(call[4]);
    for (int i = 0; ids && i < list->size; ++i) {
        uint8_t* status = LookStatus(item, look->tmpl, ids[i]);
        if (!status) continue;
        const int first = effects->size;
        t_lookStatus = true;
        o_CollectStatusEffects(status, effects);
        t_lookStatus = false;
        for (int e = first; e < effects->size; ++e)
            (*reinterpret_cast<void(__fastcall***)(void*, void*, bool)>(effects->data[e]))[2](effects->data[e], call[2], *static_cast<bool*>(call[3]));
#ifndef SLOTMOG_RELEASE
        const char* name = FsString(ids[i]);
        Log("effects: item %016llx entity %016llx plays the look's %s (%d)", item, *static_cast<uint64_t*>(call[1]), name ? name : "?", effects->size - first);
#endif
    }
}
void AddLookEffectsSEH(uint64_t item, void** call) {
    __try { AddLookEffects(item, call); } __except (EXCEPTION_EXECUTE_HANDLER) { t_lookStatus = false; Log("effects: crashed (add)"); }
}

void __fastcall hk_AddEntityStatusEffects(StatusArray* statuses, void** call) {
    o_AddEntityStatusEffects(statuses, call);
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (NoLooks() || !g_world) return;
    AddLookEffectsSEH(*reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(statuses) - OFF_MachineStatuses + OFF_MachineOwner), call);
}

// effects for empty slots
//
// models get to the status machine through a queue: { op (0 add, 1 remove, 2 reapply), owner, model, two flags }.
// ours name the character as owner (lookModelsOwned) so take them out here, otherwise your sword burns
// whenever you do. then attach just the look's effects
struct ModelQueueEntry { uint8_t op; uint8_t pad0[7]; uint64_t owner, model; uint8_t flag, active; uint8_t pad1[6]; };
static_assert(sizeof(ModelQueueEntry) == 0x20);
struct EffectTarget { uint64_t entity; void* world; uint8_t data[0x60]; bool valid; uint8_t pad[7]; };   // the game's (0x78)
static_assert(offsetof(EffectTarget, valid) == 0x70);
struct ModelEffects { uint64_t character = 0; uint8_t slot = 0; bool active = false; StatusArray effects{}; };
constexpr size_t OFF_MachineModels = 0x148;   // model handles, effect arrays after
constexpr size_t OFF_ModelQueue = 0x148, OFF_ModelQueueSize = 0x154, OFF_SystemWorld = 8;
constexpr uint8_t ModelTaken = 3;   // unknown op, game skips it
std::map<uint64_t, ModelEffects> g_modelEffects;   // by model, g_mx
std::vector<StatusArray> g_spareEffectArrays;      // reuse these
uint16_t* g_tidEquipmentVisuals = nullptr;          // ecl::EquipmentVisualsComponent (size 0x48)
uint16_t* g_tidHasDummy = nullptr;                  // ecl::dummy::HasDummyComponent { EntityHandle copy }
using StatusModelQueue_t = void(__fastcall*)(uint8_t* system, void* context);
StatusModelQueue_t o_StatusModelQueue = nullptr;

// copies of a character (paperdoll, mirror, dialogue) have their own EquipmentVisuals and models. all of them come
// through the queue. dialogue ones are noted in NoteLookCopy. photo mode copies the running effects instead,
// see hk_CopyStatusEffects
std::map<uint64_t, uint64_t> g_lookDummies;   // copy -> character, g_mx

// which empty slot is this model a look for? holder = character or copy
// { HashMap<u8 slot, EquipmentVisualSlot> at +8: keys +0x28 (count +0x34), values +0x38;
// slot (0x88): item +0, models { data +8, size +0x14 } }
bool LookModelSlotIn(void* world, uint64_t holder, uint64_t character, uint64_t model, uint8_t& slot) {
    auto visuals = static_cast<uint8_t*>(GetComponentByTid(world, holder, g_tidEquipmentVisuals, 0x48));
    if (!visuals) return false;
    auto keys = *reinterpret_cast<uint8_t**>(visuals + 0x28);
    auto values = *reinterpret_cast<uint8_t**>(visuals + 0x38);
    const int count = *reinterpret_cast<int*>(visuals + 0x34);
    for (int i = 0; keys && values && i < count && i < 64; ++i) {
        uint8_t* entry = values + i * 0x88;
        if (*reinterpret_cast<uint64_t*>(entry) != character) continue;
        auto models = *reinterpret_cast<uint64_t**>(entry + 8);
        for (int m = 0; models && m < *reinterpret_cast<int*>(entry + 0x14) && m < 16; ++m)
            if (models[m] == model) { slot = keys[i]; return true; }
    }
    return false;
}
bool LookModelSlot(void* world, uint64_t character, uint64_t model, uint8_t& slot) {
    if (LookModelSlotIn(world, character, character, model, slot)) return true;
    for (auto const& [copy, of] : g_lookDummies)
        if (of == character && LookModelSlotIn(world, copy, character, model, slot)) return true;
    return false;
}

bool EntityAliveIn(void* world, uint64_t entity) {
    uint64_t ref[2]{ entity, reinterpret_cast<uint64_t>(world) };
    void* entities = *reinterpret_cast<void**>(static_cast<uint8_t*>(world) + 0x208);
    return At<bool(__fastcall*)(void*, uint64_t*)>(AddressId::EntityAlive)(entities, ref);
}
void NoteLookCopy(uint64_t copy, uint64_t character) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    void* world = g_world;
    if (!world || !empty_slots::lookModelsOwned || copy == character) return;
    std::erase_if(g_lookDummies, [&](auto const& entry) { return !EntityAliveIn(world, entry.first); });   // dead copies
    g_lookDummies[copy] = character;
}

void BuildEffectTarget(void* world, uint64_t model, EffectTarget& target) {
    memset(&target, 0, sizeof target);
    target.entity = model;
    target.world = world;
    *reinterpret_cast<uint32_t*>(target.data + 0x50) = 0xFFFFFFFF;
    if (!EntityAliveIn(world, model)) return;   // gone, only detach
    alignas(16) uint8_t built[0x80]{};
    uint64_t handle = model;
    auto data = At<uint8_t*(__fastcall*)(void*, void*, uint64_t*)>(AddressId::StatusEffectTarget)(world, built, &handle);
    memcpy(target.data, data, 0x54);
    target.valid = true;
}

void DetachModelEffects(void* world, uint64_t model, ModelEffects& record) {
    if (record.effects.size <= 0) return;
    EffectTarget target;
    BuildEffectTarget(world, model, target);
    for (int e = 0; e < record.effects.size; ++e) {
        void* effect = record.effects.data[e];
        (*reinterpret_cast<void(__fastcall***)(void*, void*, bool)>(effect))[3](effect, &target, true);
        (*reinterpret_cast<void(__fastcall***)(void*, int)>(effect))[0](effect, 1);
    }
    record.effects.size = 0;
}

void AttachModelEffects(void* world, uint64_t model, ModelEffects& record) {
    empty_slots::Looks looks;
    if (!FindEmptySlotLooks(world, record.character, looks) || record.slot >= empty_slots::SlotCount) return;
    void* look = looks.templates[record.slot];
    if (!look) return;
    auto list = reinterpret_cast<StatusArray*>(static_cast<uint8_t*>(look) + OFF_TemplateStatusList);
    auto ids = reinterpret_cast<uint32_t*>(list->data);
    if (!ids || list->size <= 0) return;
    EffectTarget target;
    BuildEffectTarget(world, model, target);
    for (int i = 0; i < list->size; ++i) {
        uint8_t* status = LookStatus(record.character, look, ids[i]);
        if (!status) continue;
        const int first = record.effects.size;
        t_lookStatus = true;
        o_CollectStatusEffects(status, &record.effects);
        t_lookStatus = false;
        for (int e = first; e < record.effects.size; ++e)
            (*reinterpret_cast<void(__fastcall***)(void*, void*, bool)>(record.effects.data[e]))[2](record.effects.data[e], &target, record.active);
#ifndef SLOTMOG_RELEASE
        const char* name = FsString(ids[i]);
        Log("effects: empty slot %u of %016llx, model %016llx plays the look's %s (%d)", record.slot, record.character, model, name ? name : "?", record.effects.size - first);
#endif
    }
}

void TakeLookModels(uint8_t* system) {
    auto entries = *reinterpret_cast<ModelQueueEntry**>(system + OFF_ModelQueue);
    const int count = *reinterpret_cast<int*>(system + OFF_ModelQueueSize);
    void* world = *reinterpret_cast<void**>(system + OFF_SystemWorld);
    for (int i = 0; entries && world && i < count; ++i) {
        ModelQueueEntry& entry = entries[i];
        if (entry.op > 2 || entry.owner == entry.model || entry.owner == NullHandle) continue;
        // if the visual is the same the game keeps the model when it goes from item to look, and the add comes BEFORE the
        // remove. so check the entry names our character
        if (GetComponentByTid(world, entry.model, g_tidEquipmentVisuals, 0x48)) {   // copy, not ours
            if (entry.op == 1) g_lookDummies.erase(entry.model);
            else g_lookDummies[entry.model] = entry.owner;
            continue;
        }
        auto found = g_modelEffects.find(entry.model);
        if (found != g_modelEffects.end() && found->second.character != entry.owner) continue;
        uint8_t slot = 0;
        if (found == g_modelEffects.end()) {
            if (entry.op == 1) continue;
            if (auto copy = static_cast<uint64_t*>(GetComponentByTid(world, entry.owner, g_tidHasDummy, 8));
                copy && LookModelSlotIn(world, *copy, entry.owner, entry.model, slot)) {   // photo mode copy
                entry.op = ModelTaken;
                continue;
            }
            if (!LookModelSlot(world, entry.owner, entry.model, slot)) continue;
            ModelEffects record;
            record.character = entry.owner;
            record.slot = slot;
            if (!g_spareEffectArrays.empty()) { record.effects = g_spareEffectArrays.back(); g_spareEffectArrays.pop_back(); }
            found = g_modelEffects.emplace(entry.model, record).first;
        }
        ModelEffects& record = found->second;
        DetachModelEffects(world, entry.model, record);
        if (entry.op == 1) {
            g_spareEffectArrays.push_back(record.effects);
            g_modelEffects.erase(found);
        } else {
            if (entry.op == 0) record.active = entry.active;
            AttachModelEffects(world, entry.model, record);
        }
        entry.op = ModelTaken;
    }
}
void TakeLookModelsSEH(uint8_t* system) {
    __try { TakeLookModels(system); }
    __except (EXCEPTION_EXECUTE_HANDLER) { t_lookStatus = false; Log("effects: crashed (empty slot)"); }
}

void __fastcall hk_StatusModelQueue(uint8_t* system, void* context) {
    if (*reinterpret_cast<int*>(system + OFF_ModelQueueSize) > 0) {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        TakeLookModelsSEH(system);
    }
    o_StatusModelQueue(system, context);
}

// photo mode freezes the world so new effects would never move. the game copies the running ones over from the
// machines, ours aren't in one, so fake a machine with just this model
using CopyStatusEffects_t = void(__fastcall*)(void* source, void** context, uint64_t* character, void* out);
CopyStatusEffects_t o_CopyStatusEffects = nullptr;
void CopyModelEffectsSEH(void* world, uint64_t character, void* out) {
    __try {
        for (auto& [model, record] : g_modelEffects) {
            uint8_t slot = 0;
            if (record.character != character || record.effects.size <= 0 || !LookModelSlotIn(world, character, character, model, slot)) continue;
            // HashMap<EntityHandle model, Array<effect>> at +0x128. one bucket, one entry
            int32_t bucket = 0, next = -1;
            uint64_t entity = model, holder = character;
            alignas(16) uint8_t machine[0x400]{};
            *reinterpret_cast<int32_t**>(machine + 0x128) = &bucket;
            *reinterpret_cast<int32_t*>(machine + 0x130) = 1;
            *reinterpret_cast<int32_t**>(machine + 0x138) = &next;
            *reinterpret_cast<uint64_t**>(machine + OFF_MachineModels) = &entity;
            *reinterpret_cast<int32_t*>(machine + OFF_MachineModels + 8) = 1;
            *reinterpret_cast<int32_t*>(machine + OFF_MachineModels + 0xc) = 1;
            *reinterpret_cast<StatusArray**>(machine + OFF_MachineModels + 0x10) = &record.effects;
            At<void(__fastcall*)(void**, void*, uint64_t*, uint64_t*)>(AddressId::CopyModelEffects)(&out, machine, &holder, &entity);
#ifndef SLOTMOG_RELEASE
            Log("effects: slot %u of %016llx, %d carried over to its copy", record.slot, character, record.effects.size);
#endif
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("effects: crashed (copy)"); }
}
void __fastcall hk_CopyStatusEffects(void* source, void** context, uint64_t* character, void* out) {
    o_CopyStatusEffects(source, context, character, out);
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (!g_modelEffects.empty() && *context == g_world) CopyModelEffectsSEH(*context, *character, out);
}

// some effects only start on update because the model wasn't loaded yet. run ours along with the character's machine
using StatusMachineUpdate_t = void(__fastcall*)(uint8_t* machine, void* time);
StatusMachineUpdate_t o_StatusMachineUpdate = nullptr;
void UpdateModelEffectsSEH(uint64_t character, void* time) {
    __try {
        for (auto& [model, record] : g_modelEffects) {
            if (record.character != character) continue;
            uint64_t entity = model;
            for (int e = 0; e < record.effects.size; ++e)
                (*reinterpret_cast<void(__fastcall***)(void*, uint64_t*, void*)>(record.effects.data[e]))[1](record.effects.data[e], &entity, time);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("effects: crashed (update)"); }
}
void __fastcall hk_StatusMachineUpdate(uint8_t* machine, void* time) {
    o_StatusMachineUpdate(machine, time);
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (!g_modelEffects.empty()) UpdateModelEffectsSEH(*reinterpret_cast<uint64_t*>(machine + OFF_MachineOwner), time);
}

// sounds
//
// weapon sounds are picked by type, attack type, weight class and material. type comes from the look already, weight
// from the real item, and not every combo exists. heavy crossbow as a bow = "heavy bow" = silent.
// two places read these: the character's weapon weight, and the labels stored on the item
constexpr size_t OFF_TemplateStats = 0x290;             // ItemTemplate: OverrideableProperty<FixedString> Stats
constexpr size_t OFF_StatsObjects = 0xc0;               // stats entries by name
constexpr size_t OFF_TypeSoundAttack = 0x4c, OFF_TypeSoundEquipment = 0x50;   // EquipmentType
constexpr int LabelMaterial = 0, LabelType = 2, LabelWeight = 4, LabelAttack = 5, LabelCount = 16;   // label component, u32s
using WeaponWeightClassOf_t = const uint32_t*(__fastcall*)(void** world, uint64_t* item);
using SoundLabelsOf_t = const uint32_t*(__fastcall*)(void* world, uint64_t item);
WeaponWeightClassOf_t o_WeaponWeightClassOf = nullptr;
SoundLabelsOf_t o_SoundLabelsOf = nullptr;
struct ItemLabels { uint32_t v[LabelCount]; };
std::unordered_map<uint64_t, ItemLabels> g_lookLabels;  // has to outlive the call

// "Weapon_Heavy" etc. needs g_mx
const uint32_t* LookWeightClass(Look const& look) {
    auto stats = *At<uint8_t**>(AddressId::RPGStatsPtr);
    auto manager = stats + OFF_StatsObjects;
    using ByName = void*(__fastcall*)(void*, const void*);
    void* object = (*reinterpret_cast<ByName**>(manager))[5](manager, static_cast<uint8_t*>(look.tmpl) + OFF_TemplateStats);
    if (!object) return nullptr;
    static uint32_t name = 0;
    KeptString(name, "Weight");
    const float kg = At<float(__fastcall*)(void*, const uint32_t*)>(AddressId::ReadStatFloat)(object, &name);
    const int grams = static_cast<int>(kg * 1000 + 0.5f);
    return grams > 0 ? At<const uint32_t*(__fastcall*)(const int*, void*)>(AddressId::WeightClass)(&grams, stats) : nullptr;
}

// "Wood", "Metal"... first sound material on the look's model. null if we don't have the functions
const uint32_t* LookMaterial(Look const& look) {
    auto typeOf = At<uint8_t(__fastcall*)(void*)>(AddressId::VisualMaterialType);
    auto nameOf = At<const uint32_t*(__fastcall*)(uint8_t)>(AddressId::MaterialTypeName);
    if (!typeOf || !nameOf || !At<void*>(AddressId::ResourceManagerPtr)) return nullptr;
    const uint32_t id = empty_slots::VisualOf(look.tmpl);
    void* visual = id == 0xFFFFFFFF ? nullptr : empty_slots::GameResource(0, id);
    return nameOf(visual ? typeOf(visual) : 0);
}

Look const* WeaponLook(uint64_t item) {   // needs g_mx
    if (NoLooks()) return nullptr;
    Look const* look = LookForItem(item);
    if (!look || !look->tmpl) return nullptr;
    const int slot = EquippedAt(item).second;
    return slot >= 3 && slot <= 6 ? look : nullptr;
}

const uint32_t* LookWeightSEH(uint64_t item) {
    __try {
        Look const* look = WeaponLook(item);
        return look ? LookWeightClass(*look) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

const uint32_t* LookLabelsSEH(uint64_t item, const uint32_t* own) {
    __try {
        Look const* look = WeaponLook(item);
        if (!look) return nullptr;
        auto type = At<const uint8_t*(__fastcall*)(const void*)>(AddressId::EquipmentTypeById)(static_cast<uint8_t*>(look->tmpl) + OFF_TemplateEquipmentType);
        const uint32_t* weight = LookWeightClass(*look);
        if (!type || !weight) return nullptr;
        ItemLabels& l = g_lookLabels[item];
        memcpy(l.v, own, sizeof l.v);
        l.v[LabelType] = *reinterpret_cast<const uint32_t*>(type + OFF_TypeSoundEquipment);
        l.v[LabelAttack] = *reinterpret_cast<const uint32_t*>(type + OFF_TypeSoundAttack);
        l.v[LabelWeight] = *weight;
        if (const uint32_t* material = LookMaterial(*look)) l.v[LabelMaterial] = *material;
        return l.v;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

const uint32_t* __fastcall hk_WeaponWeightClassOf(void** world, uint64_t* item) {
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (const uint32_t* w = LookWeightSEH(*item)) return w;
    }
    return o_WeaponWeightClassOf(world, item);
}

const uint32_t* __fastcall hk_SoundLabelsOf(void* world, uint64_t item) {
    const uint32_t* own = o_SoundLabelsOf(world, item);
    if (!own) return own;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    const uint32_t* look = LookLabelsSEH(item, own);
    return look ? look : own;
}

// grip
//
// 2H if Two-Handed, or Versatile with a free off hand. the game checks the real item, so a javelin look on a
// quarterstaff got held like a spear. use the look's own stats entry instead.
// same lookup as ReadStatFloat (ModifierListIndex -> attribute by name -> pool index)
constexpr uint32_t WeaponTwoHanded = 0x400, WeaponVersatile = 0x800, WeaponGrip = WeaponTwoHanded | WeaponVersatile;
constexpr uint32_t UnknownFlags = 0xFFFFFFFF;
struct StatsLayout { size_t lists = 0, listIndex = 0, int64s = 0; bool ok = false; };
StatsLayout g_statsLayout;
bool g_statsLayoutChecked = false;

bool StatInt64(void* object, uint32_t name, int64_t& out) {
    StatsLayout const& l = g_statsLayout;
    auto stats = *At<uint8_t**>(AddressId::RPGStatsPtr);
    if (!stats || !object) return false;
    using ByIndex = void*(__fastcall*)(void*, uint32_t);
    using IndexOf = int(__fastcall*)(void*, const uint32_t*);
    void* lists = stats + l.lists;
    void* list = (*reinterpret_cast<ByIndex**>(lists))[3](lists, *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(object) + l.listIndex));
    if (!list) return false;
    const int attribute = (*reinterpret_cast<IndexOf**>(list))[4](list, &name);
    if (attribute < 0 || !(*reinterpret_cast<ByIndex**>(list))[3](list, static_cast<uint32_t>(attribute))) return false;
    const int pooled = (*reinterpret_cast<int32_t**>(static_cast<uint8_t*>(object) + 8))[attribute];
    auto pool = stats + l.int64s;
    auto values = *reinterpret_cast<int64_t***>(pool);
    if (pooled <= 0 || static_cast<uint32_t>(pooled) >= *reinterpret_cast<uint32_t*>(pool + 0xc) || !values[pooled]) return false;
    out = *values[pooled];
    return true;
}

void* StatsEntry(uint32_t const* name) {
    auto stats = *At<uint8_t**>(AddressId::RPGStatsPtr);
    if (!stats) return nullptr;
    auto manager = stats + OFF_StatsObjects;
    using ByName = void*(__fastcall*)(void*, const void*);
    return (*reinterpret_cast<ByName**>(manager))[5](manager, name);
}

uint32_t EntryWeaponFlags(void* object) {
    static uint32_t name = 0;
    int64_t flags = 0;
    return object && StatInt64(object, KeptString(name, "Weapon Properties"), flags) ? static_cast<uint32_t>(flags) : UnknownFlags;
}

// offsets are read out of ReadStatFloat. checked with a greatsword and a quarterstaff, if those are wrong leave grips alone
void CheckStatsLayoutSEH() {
    __try {
        auto code = At<const uint8_t*>(AddressId::ReadStatFloat);
        StatsLayout l;
        bool lists = false, index = false, floats = false;
        for (int i = 0; code && i < 0xC0; ++i) {
            if (!lists && code[i] == 0x48 && code[i + 1] == 0x83 && code[i + 2] == 0xC1) { l.lists = code[i + 3]; lists = true; }
            if (!index && code[i] == 0x8B && code[i + 1] == 0x97) { l.listIndex = *reinterpret_cast<const uint32_t*>(code + i + 2); index = true; }
            if (!floats && code[i] == 0x48 && code[i + 1] == 0x8B && code[i + 2] == 0x80 && !memcmp(code + i + 7, "\xF3\x0F\x10\x04\x90", 5)) {
                l.int64s = *reinterpret_cast<const uint32_t*>(code + i + 3) - 0x20; floats = true;
            }
        }
        if (!lists || !index || !floats || l.listIndex > 0x400 || l.int64s > 0x1000) { Log("grip: stats not found"); return; }
        g_statsLayout = l;
        g_statsLayout.ok = true;
        static uint32_t great = 0, staff = 0;
        KeptString(great, "WPN_Greatsword");
        KeptString(staff, "WPN_Quarterstaff");
        const uint32_t g = EntryWeaponFlags(StatsEntry(&great));
        const uint32_t s = EntryWeaponFlags(StatsEntry(&staff));
        g_statsLayout.ok = g != UnknownFlags && s != UnknownFlags && (g & WeaponGrip) == WeaponTwoHanded && (s & WeaponGrip) == WeaponVersatile;
        if (!g_statsLayout.ok) Log("grip: weapon properties look wrong (%08x %08x)", g, s);
#ifndef SLOTMOG_RELEASE
        else Log("grip: stats layout lists +%zx index +%zx int64s +%zx (greatsword %08x, quarterstaff %08x)", l.lists, l.listIndex, l.int64s, g, s);
#endif
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_statsLayout.ok = false; Log("grip: crashed reading stats"); }
}

// own stats entry or the root's. needs g_mx
uint32_t TemplateWeaponFlagsSEH(void* tmpl) {
    __try {
        if (!g_statsLayoutChecked) { g_statsLayoutChecked = true; if (At<void*>(AddressId::ReadStatFloat) && At<void*>(AddressId::RPGStatsPtr)) CheckStatsLayoutSEH(); }
        if (!g_statsLayout.ok || !tmpl) return UnknownFlags;
        void* entry = StatsEntry(reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(tmpl) + OFF_TemplateStats));
        if (!entry) if (void* root = empty_slots::RootOf(tmpl)) entry = StatsEntry(reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(root) + OFF_TemplateStats));
        return EntryWeaponFlags(entry);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return UnknownFlags; }
}

uint32_t TemplateWeaponFlags(void* tmpl) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return TemplateWeaponFlagsSEH(tmpl);
}

// look on an equipped weapon
bool LookGripLockedSEH(uint64_t item, uint64_t type[2], uint32_t* flags) {
    __try {
        Look const* look = WeaponLook(item);
        if (!look) return false;
        const Guid t = LookEquipmentType(*look);
        const uint32_t f = TemplateWeaponFlagsSEH(look->tmpl);
        if (t == Guid{} || f == UnknownFlags) return false;
        type[0] = t.first; type[1] = t.second; *flags = f;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool LookGrip(uint64_t item, uint64_t type[2], uint32_t* flags) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_world && LookGripLockedSEH(item, type, flags);
}

// attack effects
//
// spell effects have parts per weapon tag ("longbow", "heavy crossbow"). swap in the look's tags but ONLY while the
// game checks those, rules read tags too and they need the real weapon. tags added during play stay
struct LookTags { TagList list; Guid tags[64]; };
thread_local int t_effectCheck = 0;
thread_local LookTags t_lookTags;

bool HasTag(TagList const* list, Guid const& tag) {
    for (uint32_t i = 0; list && list->tags && i < list->size; i++) if (list->tags[i] == tag) return true;
    return false;
}

bool LookTagsLockedSEH(uint64_t item, TagList const* real, LookTags& out) {
    __try {
        Look const* look = LookForItem(item);
        if (!look || !look->tmpl || !TypeFollowsLook(EquippedAt(item).second)) return false;
        TagList const* shown = TemplateTags(look->tmpl);
        void* ownTemplate = FindTemplate(RealTemplateId(item));
        if (!shown || !ownTemplate) return false;
        TagList const* own = TemplateTags(ownTemplate);
        uint32_t n = 0;
        for (uint32_t i = 0; shown->tags && i < shown->size; i++) {
            if (n == _countof(out.tags)) return false;
            out.tags[n++] = shown->tags[i];
        }
        for (uint32_t i = 0; real && real->tags && i < real->size; i++) {
            if (HasTag(own, real->tags[i]) || HasTag(shown, real->tags[i])) continue;
            if (n == _countof(out.tags)) return false;
            out.tags[n++] = real->tags[i];
        }
        out.list = { out.tags, n, n };
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// one side of one part
using EffectPartMatches_t = bool(__fastcall*)(void* self, void* part, void* info, void* conditions, uint64_t* object);
EffectPartMatches_t o_EffectPartMatches = nullptr;
bool __fastcall hk_EffectPartMatches(void* self, void* part, void* info, void* conditions, uint64_t* object) {
    t_effectCheck++;
    const bool matches = o_EffectPartMatches(self, part, info, conditions, object);
    t_effectCheck--;
    return matches;
}

// { TagComponent*, ... }
using TagsOf_t = TagList const**(__fastcall*)(void* world, TagList const** out, uint64_t* entity);
TagsOf_t o_TagsOf = nullptr;
TagList const** __fastcall hk_TagsOf(void* world, TagList const** out, uint64_t* entity) {
    const uint64_t item = *entity;
    TagList const** found = o_TagsOf(world, out, entity);
    if (!t_effectCheck || !found) return found;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_world && world == g_world && LookTagsLockedSEH(item, *found, t_lookTags)) {
#ifndef SLOTMOG_RELEASE
        static std::map<uint64_t, uint32_t> told;
        Look const* look = LookForItem(item);
        if (look && told[item] != look->id) { told[item] = look->id; Log("effects: item %016llx has its look's tags (%u, its own %u)", item, t_lookTags.list.size, *found ? (*found)->size : 0); }
#endif
        *found = &t_lookTags.list;   // read before the next call
    }
    return found;
}

// server stances
//
// host also runs the server in this process, own thread, own characters. it times attacks from animations so it needs
// the looks too. can't touch g_slots from there, client frame hands over what it needs
std::mutex g_stanceMx;   // for the four below. ok to take with g_mx held, NOT the other way round
std::map<LookKey, empty_slots::StanceLook> g_stanceLooks;
std::map<Guid, uint64_t> g_serverCharacters;
std::map<Guid, int> g_serverStale;             // repick stance -> tries left
uint64_t g_stanceRev = UINT64_MAX;             // rev we built this from

// wait for the first character (g_seen). frames still run between unloading and loading, and we'd grab a template
// that's about to be freed
void PublishStanceLooks() {   // game thread, needs g_mx
    if (g_stanceRev == g_rev || g_seen.empty()) return;
    g_stanceRev = g_rev;
    std::map<LookKey, empty_slots::StanceLook> now;
    for (auto& [key, look] : g_slots) {
        if (key.second < 3 || key.second > 6) continue;
        if (!look.resolved) { look.resolved = true; if (!ResolveLookSEH(look)) Log("look %s: template not found, slot left alone", look.guid.c_str()); }
        if (!look.tmpl) continue;
        empty_slots::StanceLook& l = now[key];
        const Guid type = LookEquipmentType(look);
        const uint32_t flags = TemplateWeaponFlagsSEH(look.tmpl);
        l.hasType = type != Guid{};
        l.type[0] = type.first; l.type[1] = type.second;
        l.hasFlags = flags != UnknownFlags;
        l.weaponFlags = l.hasFlags ? flags : 0;
    }
    std::lock_guard<std::mutex> lk(g_stanceMx);
    auto changed = [](auto const& a, auto const& b) {
        for (auto const& [key, look] : a) { auto it = b.find(key); if (it == b.end() || !(it->second == look)) g_serverStale[key.first] = 3600; }
    };
    changed(now, g_stanceLooks);
    changed(g_stanceLooks, now);
    g_stanceLooks.swap(now);
}

void ForgetServerCharacters() {
    { std::lock_guard<std::mutex> lk(g_stanceMx); g_serverCharacters.clear(); g_serverStale.clear(); }
    empty_slots::ForgetStances();
}

bool ServerLook(void* world, uint64_t item, empty_slots::StanceLook& look) {   // server thread
    const SlotKey at = EquippedAt(item, world);
    Guid g;
    if (at.second < 3 || at.second > 6 || !UuidOf(at.first, g, world)) return false;
    std::lock_guard<std::mutex> lk(g_stanceMx);
    auto it = g_stanceLooks.find({ g, at.second });
    if (it == g_stanceLooks.end()) return false;
    look = it->second;
    return true;
}

uint16_t* g_tidAnimationSet = nullptr;   // ls::AnimationSetComponent { entries; FixedString stance @0x10 }
void* AnimationSetOf(void* world, uint64_t chr) {   // class component, storage has pointers
    auto p = static_cast<void**>(GetComponentByTid(world, chr, g_tidAnimationSet, 8));
    return p ? *p : nullptr;
}

using ServerStanceUpdate_t = void(__fastcall*)(void* system, void** ctx);
ServerStanceUpdate_t o_ServerStanceUpdate = nullptr;
thread_local bool t_serverStances = false;
void StancePicked(void* world, uint64_t chr) {
    Guid g;
    if (!t_serverStances || !UuidOf(chr, g, world)) return;
    std::lock_guard<std::mutex> lk(g_stanceMx);
    g_serverCharacters[g] = chr;
    g_serverStale.erase(g);
}

// stance only gets picked on draw/sheathe/switch, so request it like RefreshOutfit does. ignored during an attack,
// keep retrying
void __fastcall hk_ServerStanceUpdate(void* system, void** ctx) {
    std::vector<std::pair<Guid, uint64_t>> ask;
    {
        std::lock_guard<std::mutex> lk(g_stanceMx);
        for (auto it = g_serverStale.begin(); it != g_serverStale.end();) {
            auto chr = g_serverCharacters.find(it->first);
            if (chr == g_serverCharacters.end() || --it->second < 0) { it = g_serverStale.erase(it); continue; }   // never drawn, will get picked then
            ask.push_back({ it->first, chr->second });
            ++it;
        }
    }
    for (auto& [uuid, chr] : ask) {
        Guid now;
        uint64_t h = chr;
        if (ctx && UuidOf(h, now, *ctx) && now == uuid)
            At<void*(__fastcall*)(void**, uint64_t const*)>(AddressId::RequestServerStanceRefresh)(ctx, &h);
        else { std::lock_guard<std::mutex> lk(g_stanceMx); g_serverCharacters.erase(uuid); }
    }
    t_serverStances = true;
    o_ServerStanceUpdate(system, ctx);
    t_serverStances = false;
}

// item standing in for an empty slot on a dummy, see DummySlot
struct DonorLook { uint64_t item = NullHandle; void* tmpl = nullptr; bool dyed = false; empty_slots::Dye dye{}; };
thread_local DonorLook t_donor;
bool IsDonor(uint64_t item) { return t_donor.tmpl && item == t_donor.item; }
void* ItemTemplatesLockedSEH(uint64_t item, void** real) {
    __try {
        *real = FindTemplate(RealTemplateId(item));
        if (*real && IsDonor(item)) return t_donor.tmpl;
        if (!*real || HiddenItem(item)) return nullptr;
        Look const* look = LookForItem(item);
        return look && look->tmpl ? look->tmpl : *real;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// template shown + own one. nullptr if hidden
void* ItemTemplates(uint64_t item, void** real) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    *real = nullptr;
    return g_world ? ItemTemplatesLockedSEH(item, real) : nullptr;
}

void* LookTemplateForLockedSEH(uint64_t item) {
    __try { auto l = LookForItem(item); return l ? l->tmpl : nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void* LookTemplateForSEH(uint64_t item) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (NoLooks()) return nullptr;
    return LookTemplateForLockedSEH(item);
}

// call (ctx, slot, &item) with the item's template swapped for the look's
using SlotItemCallback_t = void(__fastcall*)(void* ctx, uint8_t slot, uint64_t* item);
bool CallWithTemplate(SlotItemCallback_t fn, void* ctx, uint8_t slot, uint64_t* item, void* look) {
    __try {
        auto* real = reinterpret_cast<uint8_t*>(At<GetComponent_t>(RVA_GetItemComponent)(g_world, *item));
        if (!real) return false;
        void** t = reinterpret_cast<void**>(real + OFF_ItemTemplate);
        void* saved = *t;
        *t = look;
        fn(ctx, slot, item);
        *t = saved;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("exception in slot callback (slot %u)", slot); return false; }
}

void __fastcall hk_SlotMaskCallback(void* ctx, uint8_t slot, uint64_t* item) {
    if (g_world && HiddenItemLocked(*item)) return;   // hidden, show the body
    void* look = g_world ? LookTemplateForSEH(*item) : nullptr;
    if (look && CallWithTemplate(o_SlotMaskCallback, ctx, slot, item, look)) return;
    o_SlotMaskCallback(ctx, slot, item);
}

// level up and magic mirror
// respec dummies. they wear the real items and build from the template through two
// callbacks per slot (same shape as the mask one). hidden = build nothing
SlotItemCallback_t o_DummySlotVisual = nullptr;
SlotItemCallback_t o_DummySlotMask = nullptr;
thread_local int t_inDummy = 0;   // see hk_ItemHasDye
void DummySlot(SlotItemCallback_t original, void* ctx, uint8_t slot, uint64_t* item) {
    struct In { In() { ++t_inDummy; } ~In() { --t_inDummy; } } in;
    if (item && IsDonor(*item)) {
        if (!CallWithTemplate(original, ctx, slot, item, t_donor.tmpl)) Log("dummy: empty slot %u look not drawn", slot);
        return;
    }
    if (item && g_world && HiddenItemLocked(*item)) return;
    void* look = (item && g_world) ? LookTemplateForSEH(*item) : nullptr;
    if (look && CallWithTemplate(original, ctx, slot, item, look)) return;
    original(ctx, slot, item);
}
void __fastcall hk_DummySlotVisual(void* ctx, uint8_t slot, uint64_t* item) { DummySlot(o_DummySlotVisual, ctx, slot, item); }
void __fastcall hk_DummySlotMask(void* ctx, uint8_t slot, uint64_t* item) { DummySlot(o_DummySlotMask, ctx, slot, item); }

// dummy callbacks don't run for empty slots. so after the walk run them again with some other item of the
// character's (donor) dressed up as the look
void* g_dummyVisualCall = nullptr;   // goes through a thunk
void* g_dummyMaskCall = nullptr;

bool DummyCallbackSEH(void** functor, void*& call) {
    __try { call = functor && functor[0] ? *static_cast<void**>(functor[0]) : nullptr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

uint64_t EquippedItemIn(void* world, uint64_t chr, uint8_t slot) {
    uint64_t item = NullHandle;
    At<uint64_t* (*)(uint64_t*, void*, uint64_t*, uint8_t, bool)>(AddressId::FindEquippedItem)(&item, world, &chr, slot, false);
    return item;
}

void DummyEmptySlotsSEH(void* world, uint64_t chr, void** functor, SlotItemCallback_t call) {
    __try {
        empty_slots::Looks looks;
        if (!FindEmptySlotLooks(world, chr, looks)) return;
        uint64_t donor = NullHandle;
        for (uint8_t slot : { 8, 1, 9, 10, 2, 0, 11, 7, 12, 17, 18 })
            if ((donor = EquippedItemIn(world, chr, slot)) != NullHandle) break;
        if (donor == NullHandle) return;
        for (uint8_t slot = 0; slot < empty_slots::SlotCount; ++slot) {
            if (!looks.templates[slot] || (slot >= 3 && slot <= 6) || slot == 16) continue;   // weapons stay stowed
            if (EquippedItemIn(world, chr, slot) != NullHandle) continue;
            t_donor = { donor, looks.templates[slot], looks.dyed[slot], looks.dyes[slot] };
            uint64_t ref = donor;
            call(reinterpret_cast<uint8_t*>(functor) + 8, slot, &ref);
            t_donor = {};
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { t_donor = {}; Log("dummy: crashed"); }
}

void AfterEquipmentWalk(void** world, uint64_t* chr, void** functor) {
    if (!world || !chr || !g_world || *world != g_world || (!g_dummyVisualCall && !g_dummyMaskCall)) return;
    void* call = nullptr;
    if (!DummyCallbackSEH(functor, call) || !call || (call != g_dummyVisualCall && call != g_dummyMaskCall)) return;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (NoLooks()) return;
    DummyEmptySlotsSEH(*world, *chr, functor, reinterpret_cast<SlotItemCallback_t>(call));
}

// thunk (mov rcx, [rcx+18h]; jmp callback) sits right before the mask one
void* DummyVisualThunk() {
    auto visual = reinterpret_cast<uint8_t*>(game_addresses::Address(AddressId::DummySlotVisual));
    auto mask = reinterpret_cast<uint8_t*>(game_addresses::Address(AddressId::DummySlotMask));
    if (!visual || !mask) return nullptr;
    uint8_t* thunk = mask - 0x10;
    static const uint8_t code[] = { 0x48, 0x8B, 0x49, 0x18, 0xE9 };
    if (memcmp(thunk, code, sizeof code) != 0) return nullptr;
    return thunk + 9 + *reinterpret_cast<int32_t*>(thunk + 5) == visual ? thunk : nullptr;
}

bool EquipBuildSwapped(void*& ret, void* out, uint8_t slot, uint64_t* ref, void* params, char flag, void* look) {
    __try {
        auto* item = reinterpret_cast<uint8_t*>(At<GetComponent_t>(RVA_GetItemComponent)(reinterpret_cast<void*>(ref[1]), ref[0]));
        if (!item) return false;
        void** t = reinterpret_cast<void**>(item + OFF_ItemTemplate);
        void* saved = *t;
        *t = look;
        ret = o_EquipVisualBuild(out, slot, ref, params, flag);
        *t = saved;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("exception in equip visual hook"); return false; }
}

// cutscene copies. scenes that undress people ask per slot if the item shows but skip empty slots, so our looks stayed
// on. ask for those too
using BuildVisualParams_t = void*(__fastcall*)(void* out, uint64_t* entity, void* context, uint8_t slot, uint64_t* item);
using StandInSlotBuild_t = void*(__fastcall*)(uint64_t* standIn, void* params, uint8_t slot, uint64_t* item, char flag);
using StandInSlotHidden_t = bool(__fastcall*)(uint64_t* standIn, void* context, uint8_t slot, bool flag);
BuildVisualParams_t o_BuildVisualParams = nullptr;
StandInSlotBuild_t o_StandInSlotBuild = nullptr;
thread_local struct { void* params = nullptr; void* context = nullptr; } t_visualParams;   // last ones built here
thread_local struct { uint64_t* standIn = nullptr; void* params = nullptr; } t_standInSlot;  // in a stand-in's slot build

void* __fastcall hk_BuildVisualParams(void* out, uint64_t* entity, void* context, uint8_t slot, uint64_t* item) {
    void* ret = o_BuildVisualParams(out, entity, context, slot, item);
    t_visualParams = { out, context };
    return ret;
}

void* __fastcall hk_StandInSlotBuild(uint64_t* standIn, void* params, uint8_t slot, uint64_t* item, char flag) {
    auto saved = t_standInSlot;
    t_standInSlot = { standIn, params };
    void* ret = o_StandInSlotBuild(standIn, params, slot, item, flag);
    t_standInSlot = saved;
    return ret;
}

bool StandInSlotHiddenSEH(StandInSlotHidden_t hidden, uint64_t* standIn, void* context, uint8_t slot, bool flag) {
    __try { return hidden(standIn, context, slot, flag); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("stand-in: crashed (slot %u)", slot); return false; }
}

bool StandInHidesSlot(uint8_t slot, void* params) {
    if (!params || !t_standInSlot.standIn || t_standInSlot.params != params || t_visualParams.params != params) return false;
    auto hidden = reinterpret_cast<StandInSlotHidden_t>(game_addresses::Address(AddressId::StandInSlotHidden));
    if (!hidden) return false;
    const bool flag = (*(static_cast<uint8_t*>(params) + 0x20) >> 3) & 1;
    return StandInSlotHiddenSEH(hidden, t_standInSlot.standIn, t_visualParams.context, slot, flag);
}

void* __fastcall hk_EquipVisualBuild(void* out, uint8_t slot, uint64_t* ref, void* params, char flag) {
    empty_slots::SheetScope sheet(params, flag != 0);
    if (ref && ref[0] == NullHandle) {
        void* result = o_EquipVisualBuild(out, slot, ref, params, flag);
        if (!StandInHidesSlot(slot, params)) {
            if (params && t_standInSlot.standIn && t_standInSlot.params == params)   // starts with its entity
                NoteLookCopy(t_standInSlot.standIn[0], *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(params) + 0x28));
            empty_slots::AddPaperdollLook(out, slot, params);
        }
        return result;
    }
    if (ref && g_world && HiddenItemLocked(ref[0])) {   // hidden, build as empty
        uint64_t empty[2] = { NullHandle, ref[1] };
        return o_EquipVisualBuild(out, slot, empty, params, flag);
    }
    void* look = (ref && g_world) ? LookTemplateForSEH(ref[0]) : nullptr;
    void* ret = nullptr;
    if (look && EquipBuildSwapped(ret, out, slot, ref, params, flag, look)) return ret;
    return o_EquipVisualBuild(out, slot, ref, params, flag);
}

// look's dye or the look template's colours, never the item's own dye
using ResolveItemDye_t = bool(__fastcall*)(void*, void*, void*, uint64_t*, void*, void*);
ResolveItemDye_t o_ResolveItemDye = nullptr;
bool LookDyeLockedSEH(uint64_t item, bool& looked, empty_slots::Dye& dye) {
    __try {
        Look const* look = LookForItem(item);
        looked = look && look->tmpl;
        if (looked && look->dyed) { dye = look->dye; return true; }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) { looked = false; return false; }
}
bool __fastcall hk_ResolveItemDye(void* ctx, void* a, void* b, uint64_t* item, void* fallback, void* out) {
    if (item && IsDonor(*item)) {   // donor, see above
        if (!t_donor.dyed) return false;
        empty_slots::DyeScope scope(&t_donor.dye);
        return o_ResolveItemDye(ctx, a, b, item, fallback, out);
    }
    bool looked = false, dyed = false;
    empty_slots::Dye dye{};
    if (item && g_world && *item != NullHandle) {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (!NoLooks()) dyed = LookDyeLockedSEH(*item, looked, dye);
    }
    if (!looked) return o_ResolveItemDye(ctx, a, b, item, fallback, out);
    if (!dyed) return false;   // fallback to template colours
    empty_slots::DyeScope scope(&dye);
    return o_ResolveItemDye(ctx, a, b, item, fallback, out);
}

// the dummy builder checks if the item HAS a dye before reading it, so answer that for looks too. only inside a
// dummy slot, someone else reads the component right after a yes
using ItemHasDye_t = bool(__fastcall*)(void*, uint64_t*);
ItemHasDye_t o_ItemHasDye = nullptr;
bool __fastcall hk_ItemHasDye(void* world, uint64_t* item) {
    if (t_inDummy && item) {
        if (IsDonor(*item)) return t_donor.dyed;
        bool looked = false, dyed = false;
        empty_slots::Dye dye{};
        if (g_world && *item != NullHandle) {
            std::lock_guard<std::recursive_mutex> lk(g_mx);
            if (!NoLooks()) dyed = LookDyeLockedSEH(*item, looked, dye);
        }
        if (looked) return dyed;
    }
    return o_ItemHasDye(world, item);
}

bool FindLookTemplateSEH(Look& l) {
    __try { l.tmpl = FindTemplate(l.id); return l.tmpl != nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool ResolveLookSEH(Look& l) {
    const std::string tmpl = TemplatePart(l.guid);
    unsigned long long lo = 0, hi = 0;
    l.dyed = tmpl.size() < l.guid.size() && sscanf(l.guid.c_str() + tmpl.size() + 1, "%16llx%16llx", &lo, &hi) == 2 && (lo || hi);
    l.dye = { lo, hi };
    l.id = KeptString(g_templateIds[tmpl], tmpl.c_str());
    if (l.id == 0xFFFFFFFF) return false;
    return FindLookTemplateSEH(l);
}

save_looks::Records CaptureLooks() {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    save_looks::Records records;
    records.reserve(g_slots.size() + g_hidden.size());
    for (auto const& [k, l] : g_slots)
        records.push_back({ {k.first.first, k.first.second}, k.second, false, l.guid, l.name });
    for (auto const& k : g_hidden)
        records.push_back({ {k.first.first, k.first.second}, k.second, true, {}, {} });
    return records;
}

void RestoreLooks(save_looks::Records const& records, bool unloading) {
    if (!unloading && net_sync::IsRemoteClient()) { Log("per-save: not our game, using the host's looks"); return; }
    std::map<LookKey, Look> slots;
    std::set<LookKey> hidden;
    for (auto const& record : records) {
        const LookKey key{ {record.uuid[0], record.uuid[1]}, record.slot };
        if (record.hidden) hidden.insert(key);
        else slots.insert_or_assign(key, Look{record.templateId, record.name});
    }
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_slots.swap(slots);
    g_hidden.swap(hidden);
    g_rev++;
    if (unloading) {
        ForgetServerCharacters();
        g_world = nullptr;
        g_applied.clear();
    }
    g_seen.clear();
    g_names.clear();
    g_reload.clear();
    g_outfitRefresh.clear();
    g_pdSlots.clear();
    g_blank.clear();
    g_drawn.clear();
    g_pd = nullptr;
    g_queue.clear();
    g_menuTarget = {}; g_emptyMenuTarget = {};
    std::lock_guard<std::mutex> uiLock(ui::mx);
#ifndef SLOTMOG_RELEASE
    ui::pickRequest = {};
#endif
    ui::actions.clear();
}

// do it now so everything rebuilt this frame matches
void SyncSlotNowSEH(uint64_t chr, int slot) {
    __try {
        auto it = g_seen.find({ chr, slot });
        if (it != g_seen.end()) SyncItem(it->second);
        else SyncWorn(chr, slot);
        SyncApplied();
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("sync slot: exception"); }
}

void SetSlotLook(uint64_t chr, int slot, std::string const& guid, std::string const& name = {}) {
    Look l; l.guid = guid; l.name = name; l.resolved = true;
    Guid g;
    if (!UuidOf(chr, g)) { Log("slot %d of %016llx: not a character with a uuid", slot, chr); return; }
    if (!ResolveLookSEH(l)) { Log("slot %d of %016llx: template %s not found", slot, chr, guid.c_str()); return; }
    g_slots[{ g, slot }] = l;
    g_rev++;
    if (net_sync::IsRemoteClient()) net_sync::SendOp({ { g.first, g.second }, slot, net_sync::Op::Set, guid, name });
    Log("slot %d of %016llx: look %s", slot, chr, guid.c_str());
    SyncSlotNowSEH(chr, slot);
    RefreshOutfit(chr, slot);
    g_pdSlots[chr].push_back((uint8_t)slot);
}

void ClearSlotLook(uint64_t chr, int slot) {
    Guid g;
    if (UuidOf(chr, g) && g_slots.erase({ g, slot })) {
        g_rev++;
        Log("slot %d of %016llx: look removed", slot, chr);
        if (net_sync::IsRemoteClient()) net_sync::SendOp({ { g.first, g.second }, slot, net_sync::Op::Clear, {}, {} });
    }
    SyncSlotNowSEH(chr, slot);
    RefreshOutfit(chr, slot);
    g_pdSlots[chr].push_back((uint8_t)slot);
}

void SetSlotHidden(uint64_t chr, int slot, bool hide) {
    Guid g;
    if (!UuidOf(chr, g)) return;
    bool changed = hide ? g_hidden.insert({ g, slot }).second : g_hidden.erase({ g, slot }) > 0;
    if (!changed) return;
    g_rev++;
    if (net_sync::IsRemoteClient()) net_sync::SendOp({ { g.first, g.second }, slot, hide ? net_sync::Op::Hide : net_sync::Op::Show, {}, {} });
    Log("slot %d of %016llx: %s", slot, chr, hide ? "hidden" : "shown");
    RefreshOutfit(chr, slot);
    g_pdSlots[chr].push_back((uint8_t)slot);
}

// template, + "+<32 hex>" if dyed
std::string LookIdOf(CarriedItem const& c) {
    const char* guid = FsString(c.templateId);
    if (!guid) return {};
    std::string look = guid;
    if (c.dyed) {
        char hex[40];
        snprintf(hex, sizeof hex, "+%016llx%016llx", (unsigned long long)c.dye.lo, (unsigned long long)c.dye.hi);
        look += hex;
    }
    return look;
}

std::map<Guid, uint64_t> LiveCharacters();
bool CollectInventorySEH(uint64_t chr, std::vector<CarriedItem>& items) {
    __try { CollectInventory(chr, items, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("inventory read: exception"); return false; }
}
bool MayEdit(uint64_t chr);

// by handle, otherwise by uuid in anyone's inventory we can dress
bool PickedItem(uint64_t handle, const char* uuid, CarriedItem& out) {
    if (handle && handle != NullHandle) { out = { handle, -1, -1, 0xFFFFFFFF, {} }; FillCarried(out); return out.slot >= 0; }
    if (!uuid || strlen(uuid) < 36) return false;
    const Guid want = TypeGuid(uuid);
    for (auto& [g, chr] : LiveCharacters()) {
        if (!MayEdit(chr)) continue;
        std::vector<CarriedItem> items;
        CollectInventory(chr, items, 0);
        for (auto& c : items) { Guid ig; if (UuidOf(c.item, ig) && ig == want) { out = c; return true; } }
    }
    return false;
}

bool PickedItemSEH(uint64_t handle, const char* uuid, CarriedItem& out) {
    __try { return PickedItem(handle, uuid, out); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("picker: item read exception"); return false; }
}

bool SlotWorn(uint64_t chr, int slot) {
    std::vector<CarriedItem> items;
    CollectInventorySEH(chr, items);
    for (auto& c : items) if (c.wornIn == slot) return true;
    return false;
}

void RefreshSlot(uint64_t chr, int slot) {
    SyncSlotNowSEH(chr, slot);
    RefreshOutfit(chr, slot);
    g_pdSlots[chr].push_back((uint8_t)slot);
}

// mode of whatever is open
std::atomic<int> g_pickMode{ picker::ModeLook };

std::string UndyedName(std::string name) {
    static const std::string suffix = " (dyed)";
    if (name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
        name.resize(name.size() - suffix.size());
    return name;
}
// swap the dye, null = none. needs g_mx
bool RedyedLook(uint64_t chr, int slot, empty_slots::Dye const* dye, Look& out) {
    Guid g;
    if (!UuidOf(chr, g)) return false;
    auto it = g_slots.find({ g, slot });
    if (it == g_slots.end()) return false;
    out = {};
    out.guid = TemplatePart(it->second.guid);
    if (dye) {
        char hex[40];
        snprintf(hex, sizeof hex, "+%016llx%016llx", (unsigned long long)dye->lo, (unsigned long long)dye->hi);
        out.guid += hex;
    }
    out.name = UndyedName(it->second.name) + (dye ? " (dyed)" : "");
    out.resolved = true;
    return true;
}
// Remove Dye. back to template colours. game thread
void RemoveSlotDye(uint64_t chr, int slot) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    Look l;
    if (RedyedLook(chr, slot, nullptr, l)) SetSlotLook(chr, slot, l.guid, l.name);
}

// no item = stop. game thread, needs g_mx
void SetPreview(uint64_t chr, int slot, uint64_t itemHandle, std::string const& itemUuid) {
    if (g_preview.active) {
        g_preview.active = false;
        auto live = LiveCharacters();
        auto old = live.find(g_preview.key.first);
        RefreshSlot(old != live.end() ? old->second : chr, g_preview.key.second);
    }
    if (!itemHandle && itemUuid.empty()) return;
    Guid g;
    CarriedItem c;
    Look l;
    if (g_pickMode == picker::ModeDye) {   // current look + hovered dye
        empty_slots::Dye dye;
        if (!UuidOf(chr, g) || !DyeOfItem(itemHandle, dye) || !RedyedLook(chr, slot, &dye, l)) { Log("preview: no dye look for %s", itemUuid.c_str()); return; }
    } else {
        if (!UuidOf(chr, g) || !PickedItemSEH(itemHandle, itemUuid.c_str(), c)) { Log("preview: item %s not found", itemUuid.c_str()); return; }
        l.guid = LookIdOf(c); l.name = c.name; l.resolved = true;
    }
    if (l.guid.empty() || !ResolveLookSEH(l)) { Log("preview: no look for %s", itemUuid.c_str()); return; }
    g_preview.active = true; g_preview.key = { g, slot }; g_preview.look = l;
#ifndef SLOTMOG_RELEASE
    Log("preview: slot %d look %s", slot, l.guid.c_str());
#endif
    RefreshSlot(chr, slot);
}

void ChooseItem(uint64_t chr, int slot, uint64_t itemHandle, std::string const& itemUuid) {
    SetPreview(chr, slot, 0, {});
    if (g_pickMode == picker::ModeDye) {   // doesn't use up the dye
        empty_slots::Dye dye;
        Look l;
        if (!DyeOfItem(itemHandle, dye) || !RedyedLook(chr, slot, &dye, l)) { Log("choose: no dye look for %s", itemUuid.c_str()); return; }
        SetSlotLook(chr, slot, l.guid, l.name);
        return;
    }
    CarriedItem c;
    if (!PickedItemSEH(itemHandle, itemUuid.c_str(), c)) { Log("choose: item %s not found", itemUuid.c_str()); return; }
    std::string look = LookIdOf(c);
    if (look.empty()) return;
    SetSlotLook(chr, slot, look, c.dyed ? c.name + " (dyed)" : c.name);
}

// picker callbacks, UI thread. preview/choose go through the queue. allowed gets asked for every cell so it's cached
// per session. empty string = not allowed
struct PickCache { uint64_t chr = 0; int slot = -1; int mode = 0; unsigned session = 0; bool worn = false; std::map<std::string, std::string> items; };
PickCache g_pickCache;

void PickerPreview(uint64_t chr, int slot, uint64_t item, const char* uuid) {
    std::lock_guard<std::mutex> lk(ui::mx);
    ui::Action a; a.chr = chr; a.slot = slot; a.kind = ui::Action::Preview; a.item = item; a.guid = uuid ? uuid : "";
    ui::actions.push_back(std::move(a));
}

void PickerChoose(uint64_t chr, int slot, uint64_t item, const char* uuid) {
    std::lock_guard<std::mutex> lk(ui::mx);
    ui::Action a; a.chr = chr; a.slot = slot; a.kind = ui::Action::Choose; a.item = item; a.guid = uuid ? uuid : "";
    ui::actions.push_back(std::move(a));
}

int PickerSlotState(uint64_t chr, int slot) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    Guid g;
    if (!UuidOf(chr, g)) return picker::SlotNormal;
    if (g_hidden.count({ g, slot })) return picker::SlotHidden;   // hidden wins
    return g_slots.count({ g, slot }) ? picker::SlotLook : picker::SlotNormal;
}

bool PickerLookName(uint64_t chr, int slot, char* out, size_t size) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    Guid g;
    if (!size || !UuidOf(chr, g)) return false;
    auto it = g_slots.find({ g, slot });
    if (it == g_slots.end() || it->second.name.empty()) return false;
    snprintf(out, size, "%s", it->second.name.c_str());
    return true;
}

bool PickerItemName(uint64_t item, const char* uuid, char* out, size_t size) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_pickMode == picker::ModeDye) {
        auto dn = item && g_world ? reinterpret_cast<uint32_t*>(GetComponentRaw(g_world, item, TID_DisplayName, 0x20)) : nullptr;
        std::string name = dn ? Translate(dn[0]) : std::string();
        if (!size || name.empty()) return false;
        snprintf(out, size, "%s", name.c_str());
        return true;
    }
    CarriedItem c;
    if (!size || !g_world || !PickedItemSEH(item, uuid, c) || c.name.empty()) return false;
    snprintf(out, size, "%s", (c.dyed ? c.name + " (dyed)" : c.name).c_str());
    return true;
}

std::string PickedLook(uint64_t chr, int slot, uint64_t item, const char* uuid) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (!g_world) return {};
    const int mode = g_pickMode;
    // new session, clear it. might have a real item in the slot now
    const unsigned session = picker::SessionCount();
    if (g_pickCache.chr != chr || g_pickCache.slot != slot || g_pickCache.mode != mode || g_pickCache.session != session) {
        g_pickCache = {};
        g_pickCache.chr = chr; g_pickCache.slot = slot; g_pickCache.mode = mode; g_pickCache.session = session; g_pickCache.worn = SlotWorn(chr, slot);
    }
    char key[64];
    snprintf(key, sizeof key, "%016llx", (unsigned long long)item);
    std::string k = item ? std::string(key) : std::string(uuid ? uuid : "");
    if (auto it = g_pickCache.items.find(k); it != g_pickCache.items.end()) return it->second;
    CarriedItem c;
    empty_slots::Dye dye;
    std::string look;
    if (mode == picker::ModeDye) {
        if (item && DyeOfItemSEH(item, dye)) {
            char hex[40];
            snprintf(hex, sizeof hex, "+%016llx%016llx", (unsigned long long)dye.lo, (unsigned long long)dye.hi);
            look = hex;
        }
    } else if (PickedItemSEH(item, uuid, c) && ui::Fits(slot, { c.slot, {}, c.name, c.weapon, c.weaponFlags, c.shield }, g_pickCache.worn)) look = LookIdOf(c);
#ifndef SLOTMOG_RELEASE
    if (c.shield || slot == 4) Log("TRACE pick slot %d: %s shield=%d weapon=%d fits=%d asWeaponShield=%d", slot, c.name.c_str(), c.shield, c.weapon, ui::Fits(slot, { c.slot, {}, c.name, c.weapon, c.weaponFlags, c.shield }, g_pickCache.worn),
        ui::Fits(slot, { 3, {}, c.name, true, c.weaponFlags, empty_slots::ShieldTemplate(FindTemplate(c.templateId)) }, g_pickCache.worn));
#endif
    return g_pickCache.items[k] = look;
}
bool PickerAllowed(uint64_t chr, int slot, uint64_t item, const char* uuid) { return !PickedLook(chr, slot, item, uuid).empty(); }
bool PickerItemLook(uint64_t chr, int slot, uint64_t item, const char* uuid, char* out, size_t size) {
    const std::string look = PickedLook(chr, slot, item, uuid);
    if (!size || look.empty()) return false;
    snprintf(out, size, "%s", look.c_str());
    return true;
}

// by uuid, only ones we've seen this session
std::map<Guid, uint64_t> LiveCharacters() {
    std::map<Guid, uint64_t> out;
    for (auto& [k, item] : g_seen) { Guid g; if (UuidOf(k.first, g)) out[g] = k.first; }
    return out;
}

// co-op permissions
//
// you can dress your own tav + companions assigned to you. ReservedForComponent.UserID on the HOST's client:
// 1 or 65537 = host, (peerId << 16) | 1 = peer. peers can't tell (they see the host's companions as their own) so the
// host refuses bad edits and sends "M" lines with who's theirs
uint16_t* g_tidReservedFor = nullptr;
std::set<Guid> g_ourCharacters;          // peer: who we can dress
bool g_ourCharactersKnown = false;

int ReservedUserSEH(uint64_t chr) {
    __try {
        auto u = static_cast<int*>(GetComponentByTid(g_world, chr, g_tidReservedFor, 4));
        return u ? *u : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// 1 = host, n = peer n, -1 = nobody
int OwnerPeer(uint64_t chr) {
    if (!g_tidReservedFor) return -1;
    const int user = ReservedUserSEH(chr);
    if (user < 0) return -1;
    return (user >> 16) <= 1 ? 1 : user >> 16;
}

// connection id -> player number. usually the same, but if someone leaves and rejoins you get connection 3 = player 4.
// both go up in join order so match them by rank. exact match only if the counts differ. needs g_mx
int PlayerOfPeer(int peer) {
    std::vector<int> joined = net_sync::JoinedPeers();
    std::set<int> players;
    for (auto& [k, item] : g_seen) { const int o = OwnerPeer(k.first); if (o > 1) players.insert(o); }
    auto at = std::find(joined.begin(), joined.end(), peer);
    if (at != joined.end() && joined.size() == players.size()) return *std::next(players.begin(), at - joined.begin());
    return peer;
}

// needs g_mx
bool MayEdit(uint64_t chr) {
    if (net_sync::IsRemoteClient()) {
        if (!g_ourCharactersKnown) return true;   // old host without M lines
        Guid g;
        return UuidOf(chr, g) && g_ourCharacters.count(g) > 0;
    }
    if (!g_tidReservedFor) return true;          // no idea, allow it
    const int owner = OwnerPeer(chr);
    return owner == 1 || owner == -1;            // solo or host's party
}

net_sync::Uuids EditableBy(int peer) {
    net_sync::Uuids out;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    const int player = PlayerOfPeer(peer);
    for (auto& [k, item] : g_seen) {
        Guid g;
        if (OwnerPeer(k.first) == player && UuidOf(k.first, g) &&
            std::find_if(out.begin(), out.end(), [&](auto const& u) { return u[0] == g.first && u[1] == g.second; }) == out.end())
            out.push_back({ g.first, g.second });
    }
    return out;
}

void ApplyEditable(net_sync::Uuids const& uuids) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_ourCharacters.clear();
    for (auto const& u : uuids) g_ourCharacters.insert({ u[0], u[1] });
    g_ourCharactersKnown = true;
}

// host: hash of who owns who, resend when it changes
uint64_t OwnershipFingerprint() {
    uint64_t h = 1469598103934665603ull;
    for (auto& [k, item] : g_seen) { h = (h ^ k.first) * 1099511628211ull; h = (h ^ (uint64_t)(int64_t)OwnerPeer(k.first)) * 1099511628211ull; }
    for (int p : net_sync::JoinedPeers()) h = (h ^ (uint64_t)p) * 1099511628211ull;   // rejoin changes this
    return h;
}

// for the log
void LogOwners() {
    std::string line;
    std::set<uint64_t> done;
    for (auto& [k, item] : g_seen) {
        if (!done.insert(k.first).second) continue;
        char part[64];
        std::snprintf(part, sizeof part, " %llx=%d", (unsigned long long)(k.first & 0xFFFFFFFFull), ReservedUserSEH(k.first));
        line += part;
        if (line.size() > 400) { line += " ..."; break; }
    }
    Log("owners (%s):%s", net_sync::IsRemoteClient() ? "peer" : "host", line.empty() ? " none seen" : line.c_str());
    if (!net_sync::IsRemoteClient())
        for (int p : net_sync::JoinedPeers()) Log("players: connection %d is player %d", p, PlayerOfPeer(p));
}

// refresh whatever's different between the two lists
void RefreshChanged(std::map<LookKey, Look> const& oldSlots, std::set<LookKey> const& oldHidden) {
    std::set<LookKey> changed;
    for (auto& [k, l] : oldSlots) { auto it = g_slots.find(k); if (it == g_slots.end() || it->second.guid != l.guid) changed.insert(k); }
    for (auto& [k, l] : g_slots) if (!oldSlots.count(k)) changed.insert(k);
    for (auto& k : oldHidden) if (!g_hidden.count(k)) changed.insert(k);
    for (auto& k : g_hidden) if (!oldHidden.count(k)) changed.insert(k);
    if (changed.empty()) return;
    auto live = LiveCharacters();
    for (auto& k : changed) {
        auto it = live.find(k.first);
        if (it == live.end()) continue;   // not on screen, will be picked up when it's built
        SyncSlotNowSEH(it->second, k.second);
        RefreshOutfit(it->second, k.second);
        g_pdSlots[it->second].push_back((uint8_t)k.second);
    }
}

// peer: take the host's list
void ApplyHostList(save_looks::Records const& records) {
    std::map<LookKey, Look> slots;
    std::set<LookKey> hidden;
    for (auto const& r : records) {
        const LookKey key{ { r.uuid[0], r.uuid[1] }, r.slot };
        if (r.hidden) hidden.insert(key);
        else slots.insert_or_assign(key, Look{ r.templateId, r.name });
    }
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto oldSlots = std::move(g_slots); auto oldHidden = std::move(g_hidden);
    g_slots = std::move(slots); g_hidden = std::move(hidden);
    g_rev++;
    RefreshChanged(oldSlots, oldHidden);
}

// host: edit from a peer
bool ApplyPeerOp(net_sync::Op const& op, int peer) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    const LookKey key{ { op.uuid[0], op.uuid[1] }, op.slot };
    if (g_tidReservedFor) {
        auto live = LiveCharacters();
        auto it = live.find(key.first);
        if (it == live.end() || OwnerPeer(it->second) != PlayerOfPeer(peer)) {
            Log("net: peer %d can't edit %016llx%016llx", peer, op.uuid[0], op.uuid[1]);
            return false;
        }
    }
    auto oldSlots = g_slots; auto oldHidden = g_hidden;
    switch (op.kind) {
    case net_sync::Op::Set: {
        Look l; l.guid = op.templateId; l.name = op.name; l.resolved = true;
        if (!ResolveLookSEH(l)) { Log("net: peer %d: template %s not found", peer, op.templateId.c_str()); return false; }
        g_slots[key] = l;
        break;
    }
    case net_sync::Op::Clear: g_slots.erase(key); break;
    case net_sync::Op::Hide: g_hidden.insert(key); break;
    case net_sync::Op::Show: g_hidden.erase(key); break;
    }
    Log("net: peer %d: slot %d %s", peer, op.slot, op.kind == net_sync::Op::Set ? op.templateId.c_str() : op.kind == net_sync::Op::Clear ? "cleared" : op.kind == net_sync::Op::Hide ? "hidden" : "shown");
    g_rev++;
    RefreshChanged(oldSlots, oldHidden);
    return true;
}

bool RestoreAllLockedSEH() {
    __try {
        for (auto& [h, a] : g_applied) RestoreItem(h, a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void RestoreAll() {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    RestoreAllLockedSEH();
    g_applied.clear();
}

// same as ReloadVisuals. game thread only
void ReloadCharacterSEH(uint8_t* system, void** worldRef, uint64_t* h) {
    __try {
        void* chr = At<GetComponent_t>(RVA_GetCharComponent)(*worldRef, *h);
        if (!chr) { Log("reload: %016llx is not a character", *h); return; }
        At<CharReloadA_t>(RVA_CharReloadA)(chr, true);
        At<CharReloadB_t>(RVA_CharReloadB)(chr);
        At<CharReloadB_t>(RVA_CharReloadC)(chr);
        auto entries = *reinterpret_cast<uint64_t**>(system + 0x18);  // notify listeners
        int n = *reinterpret_cast<int*>(system + 0x24);
        for (int i = 0; entries && i < n; i++) {
            uint64_t* e = entries + 9 * i;
            using Listener_t = void(__fastcall*)(void*, uint64_t*);
            (*reinterpret_cast<Listener_t*>(e[0]))(e + 1, h);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("reload: exception"); }
}

#ifndef SLOTMOG_RELEASE
void InvDump(uint64_t chr) {
    std::vector<CarriedItem> items;
    CollectInventorySEH(chr, items);
    Log("inventory of %016llx: %zu equipable items", chr, items.size());
    for (auto& c : items) { auto t = FsString(c.templateId); Log("  %016llx slot %2d worn %2d wpn %d props %05x tmpl %s  %s", c.item, c.slot, c.wornIn, c.weapon, c.weaponFlags, t ? t : "?", c.name.c_str()); }
}

// dev: dump EquipmentVisuals
void EquipmentVisualsSEH(uint64_t chr) {
    __try {
        auto visuals = static_cast<uint8_t*>(g_tidEquipmentVisuals ? GetComponentByTid(g_world, chr, g_tidEquipmentVisuals, 0x48) : nullptr);
        if (!visuals) { Log("eqv %016llx: none", chr); return; }
        auto keys = *reinterpret_cast<uint8_t**>(visuals + 0x28);
        auto values = *reinterpret_cast<uint8_t**>(visuals + 0x38);
        for (int i = 0; i < *reinterpret_cast<int*>(visuals + 0x34) && i < 64; ++i) {
            uint8_t* e = values + i * 0x88;
            auto models = *reinterpret_cast<uint64_t**>(e + 8);
            const int n = *reinterpret_cast<int*>(e + 0x14);
            Log("eqv %016llx: slot %u item %016llx models %d: %016llx %016llx", chr, keys[i], *reinterpret_cast<uint64_t*>(e), n, n > 0 ? models[0] : 0, n > 1 ? models[1] : 0);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("eqv: exception"); }
}

void MemSEH(uint64_t addr, int n) {
    __try {
        auto q = reinterpret_cast<uint64_t*>(addr);
        for (int i = 0; i < n; i += 4) Log("  +%03x: %016llx %016llx %016llx %016llx", i * 8, q[i], q[i + 1], q[i + 2], q[i + 3]);
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("mem: bad address"); }
}

const char* FsStringSEH(uint32_t id) {
    __try { const char* t = FsString(id); if (!t) return nullptr; for (int i = 0; i < 64; ++i) { if (!t[i]) return i ? t : nullptr; if (t[i] < 32 || t[i] > 126) return nullptr; } return t; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// dev: LookMaterial should match the game's own label on an item with no look
void LabelCheck(uint64_t item) {
    const uint32_t* own = o_SoundLabelsOf ? o_SoundLabelsOf(g_world, item) : nullptr;
    Look look; look.tmpl = FindTemplate(RealTemplateId(item));
    const uint32_t* ours = look.tmpl ? LookMaterial(look) : nullptr;
    if (!own || !ours) { Log("labelcheck %016llx: none (own %p ours %p)", item, own, ours); return; }
    Log("labelcheck %016llx %s: %s game %s ours %s", item, FsString(RealTemplateId(item)), own[LabelMaterial] == *ours ? "ok" : "BAD", FsString(own[LabelMaterial]), FsString(*ours));
}
void LabelCheckSEH(uint64_t item) { __try { LabelCheck(item); } __except (EXCEPTION_EXECUTE_HANDLER) { Log("labelcheck %016llx: exception", item); } }

void ResDumpSEH(uint32_t type, uint32_t id) {
    __try {
        void* r = empty_slots::GameResource(type, id);
        Log("res type %u id %08x (%s): %p", type, id, FsString(id) ? FsString(id) : "?", r);
        if (!r) return;
        auto q = reinterpret_cast<uint64_t*>(r);
        for (int i = 0; i < 0x40; i += 4) {
            char extra[200] = {};
            int n = 0;
            for (int k = 0; k < 4; ++k) {   // low + high half
                for (uint32_t half : { (uint32_t)q[i + k], (uint32_t)(q[i + k] >> 32) }) {
                    const char* t = half && half != 0xFFFFFFFF ? FsStringSEH(half) : nullptr;
                    if (t && n < 180) n += snprintf(extra + n, sizeof extra - n, " [%x:%.30s]", i * 8 + k * 8, t);
                }
            }
            Log("  +%03x: %016llx %016llx %016llx %016llx%s", i * 8, q[i], q[i + 1], q[i + 2], q[i + 3], extra);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("res: exception"); }
}

void CompsSEH(uint64_t h) {
    __try {
        auto k = EquippedAt(h);
        auto u = reinterpret_cast<uint64_t*>(GetComponentRaw(g_world, h, TID_Uuid, 0x10));
        Log("comps %016llx: eclItem %p", h, At<GetComponent_t>(RVA_GetItemComponent)(g_world, h));
        Log("comps %016llx: gov %p owner %016llx slot %d uuid %016llx%016llx", h, GovTemplateId(h), k.first, k.second, u ? u[0] : 0, u ? u[1] : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("comps: exception"); }
}

// dev: "sndlog". vtable 19 SetSwitch(group, state, object), 75 PostEventById(object, id, ...),
// 76 PostEventByName(object, name, ...)
bool g_sndLog = false;
using SndSwitch_t = bool(__fastcall*)(void*, const char*, const char*, uint64_t);
using SndPost_t = bool(__fastcall*)(void*, uint64_t, uint64_t, float, bool, void*);
SndSwitch_t o_SndSwitch = nullptr;
SndPost_t o_SndPostId = nullptr, o_SndPostName = nullptr;
const char* CallerText(void* ret) { static thread_local char t[32]; snprintf(t, sizeof t, "%llx", (unsigned long long)((uintptr_t)ret - g_base + 0x140000000)); return t; }
bool __fastcall hk_SndSwitch(void* m, const char* group, const char* state, uint64_t obj) {
    bool r = o_SndSwitch(m, group, state, obj);
    if (g_sndLog && group && !strcmp(group, "Weapon_Type")) {
        void* st[16]; const int n = RtlCaptureStackBackTrace(1, 16, st, nullptr); std::string t;
        for (int i = 0; i < n; ++i) { t += ' '; t += CallerText(st[i]); }
        Log("SND stack%s", t.c_str());
    }
    if (g_sndLog) Log("SND switch %llx %s = %s (%d) from %s", obj, group ? group : "?", state ? state : "?", r, CallerText(_ReturnAddress()));
    return r;
}
bool __fastcall hk_SndPostId(void* m, uint64_t obj, uint64_t id, float seek, bool e, void* cbk) {
    bool r = o_SndPostId(m, obj, id, seek, e, cbk);
    if (g_sndLog) Log("SND post  %llx id %u (%d) from %s", obj, (uint32_t)id, r, CallerText(_ReturnAddress()));
    return r;
}
bool __fastcall hk_SndPostName(void* m, uint64_t obj, uint64_t name, float seek, bool e, void* cbk) {
    bool r = o_SndPostName(m, obj, name, seek, e, cbk);
    if (g_sndLog) Log("SND post  %llx %s (%d) from %s", obj, name ? (const char*)name : "?", r, CallerText(_ReturnAddress()));
    return r;
}
// PostEvent(id, object, ...). hardcoded, dev only
using SndCore_t = uint32_t(__fastcall*)(uint32_t, uint64_t, uint32_t, void*, void*, void*, uint32_t);
SndCore_t o_SndCore = nullptr;
uint32_t __fastcall hk_SndCore(uint32_t id, uint64_t obj, uint32_t flags, void* a, void* b, void* c, uint32_t d) {
    uint32_t r = o_SndCore(id, obj, flags, a, b, c, d);
    if (g_sndLog) Log("SND event %llx id %u -> %u", obj, id, r);
    return r;
}
void SndLogSEH() {
    __try {
        if (!o_SndSwitch) {
            auto mgr = *At<uint8_t**>(AddressId::ResourceManagerPtr);
            auto vt = **reinterpret_cast<void****>(mgr + 0x88);
            Log("SND vtable %p", (void*)((uintptr_t)vt - g_base + 0x140000000));
            MH_CreateHook(vt[19], (void*)&hk_SndSwitch, (void**)&o_SndSwitch);
            MH_CreateHook((void*)(g_base + 0x442bbc0), (void*)&hk_SndCore, (void**)&o_SndCore);
            MH_CreateHook(vt[75], (void*)&hk_SndPostId, (void**)&o_SndPostId);
            MH_CreateHook(vt[76], (void*)&hk_SndPostName, (void**)&o_SndPostName);
            MH_EnableHook(MH_ALL_HOOKS);
        }
        g_sndLog = !g_sndLog;
        Log("SND log %s", g_sndLog ? "on" : "off");
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("sndlog: exception"); }
}

// dev: load a save by folder name, same thing -loadSaveGame does. hardcoded for 4.1.1.7854485
// doesn't check the mod list so no Mod Verification popup
bool __fastcall hk_SaveModsMatch(void*, uint16_t) { return true; }
void LoadSaveSEH(const char* name) {
    __try {
        auto mgr = *reinterpret_cast<uint8_t**>(g_base + 0x6008878);
        if (!mgr) { Log("loadsave: no save manager"); return; }
        auto cs = reinterpret_cast<CRITICAL_SECTION*>(mgr + 0x90);
        struct { const char* text; uint64_t unused; uint32_t size, capacity; } str{ name, 0, (uint32_t)strlen(name), 0x7f };
        void* key = &str;
        EnterCriticalSection(cs);
        const int index = reinterpret_cast<int (*)(void*, void**)>(g_base + 0x17d97c0)(mgr + 0x70, &key);
        LeaveCriticalSection(cs);
        if (index == -1 || (index & 0xffff) == 0xffff) { Log("loadsave: %s not listed", name); return; }
        struct { uint32_t error; uint16_t state; uint16_t pad; } out{};
        alignas(16) uint64_t callback[2]{};
        reinterpret_cast<void (*)(void*, void*, uint16_t, uint64_t, uint64_t, void*, uint8_t)>(g_base + 0x17d6fe0)(
            mgr, &out, (uint16_t)index, 0, 0, callback, 0);
        Log("loadsave: %s is %d, error %u state %u", name, index, out.error, out.state);
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("loadsave: exception"); }
}

// dev commands, %LOCALAPPDATA%\Slotmog\dev_cmd.txt, deleted after reading
//   slot <char> <slot> <templateGuid>   unslot <char> <slot>   clearall   reload <char>   comps <entity>
//   picker <char> <slot>
DWORD WINAPI CmdThread(LPVOID) {
    std::wstring path = g_dir + L"\\dev_cmd.txt";
    while (!g_quit) {
        Sleep(50);
        FILE* f = _wfopen(path.c_str(), L"r");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char cmd[32] = {}, rest[256] = {};
            unsigned long long h = 0;
            if (sscanf(line, "%31s %llx %255[^\r\n]", cmd, &h, rest) < 1) continue;
            std::lock_guard<std::recursive_mutex> lk(g_mx);
            g_queue.push_back({ cmd, h, rest });
        }
        fclose(f);
        DeleteFileW(path.c_str());
    }
    return 0;
}
#endif

// if it's open. game thread
bool PaperdollAliveSEH(void* pd, uint64_t ent, void* world) {
    __try { return GetComponentRaw(world, ent, TID_Paperdoll, 0x10) && reinterpret_cast<uint64_t*>(pd)[1] == ent; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// game's own handler, rebuilds slot + body mask
using PaperdollSlotChanged_t = void(__fastcall*)(void** pdRef, uint64_t* evt);   // evt: {character, u8 slot}
void PaperdollUpdateSEH(void* pd, uint64_t chr, uint8_t const* slots, size_t n) {
    __try {
        for (size_t i = 0; i < n; i++) {
            uint64_t evt[2] = { chr, slots[i] };
            At<PaperdollSlotChanged_t>(RVA_PaperdollSlotChanged)(&pd, evt);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("paperdoll refresh: exception"); }
}

void RefreshPaperdoll(uint64_t chr, void* world, std::vector<uint8_t> const& slots) {
    void* pd; uint64_t ent, owner;
    { std::lock_guard<std::recursive_mutex> lk(g_mx); pd = g_pd; ent = g_pdEntity; owner = g_pdOwner; }
    if (!pd || owner != chr) return;
    if (!PaperdollAliveSEH(pd, ent, world)) { std::lock_guard<std::recursive_mutex> lk(g_mx); if (g_pd == pd) g_pd = nullptr; return; }
    PaperdollUpdateSEH(pd, chr, slots.data(), slots.size());
}

// menu rows
//
// remember the collection and item while the game fills the menu, then add our rows with its row builder.
// ids start at kMenuBase. when one is clicked the game gets -1 and just closes the menu
constexpr int kMenuBase = 1000;
enum MenuAction {
    MA_Change = kMenuBase, MA_Remove, MA_Hide, MA_Show,
    MA_EmptyChange, MA_EmptyRemove, MA_EmptyHide, MA_EmptyShow,
    MA_Dye, MA_RemoveDye, MA_EmptyDye, MA_EmptyRemoveDye,
    MA_Header,                       // greyed out heading
    MA_Last = MA_Header
};
bool EmptySlotAction(int id) { return (id >= MA_EmptyChange && id <= MA_EmptyShow) || id == MA_EmptyDye || id == MA_EmptyRemoveDye; }
bool LookDyed(Look const& l) { return l.guid.find('+') != std::string::npos; }
// game only dyes armour (DyableArmor) so no dye on weapons
bool DyeableSlot(int slot) { return slot != 3 && slot != 4 && slot != 5 && slot != 6; }
struct MenuBuild { void* coll = nullptr; uint64_t item = NullHandle; uint8_t src[0x80]; bool haveSrc = false; };
thread_local MenuBuild t_menu;

void** __fastcall hk_RowCreate(void** out, int actionId, uint8_t* src, char enabled) {
    if (src) { t_menu.item = *reinterpret_cast<uint64_t*>(src + 0x18); memcpy(t_menu.src, src, 0x80); t_menu.haveSrc = true; }
    return o_RowCreate(out, actionId, src, enabled);
}

void __fastcall hk_RowAdd(void* coll, void* row) {
    t_menu.coll = coll;
    o_RowAdd(coll, row);
}

void SetRowHeader(uint8_t* row, const char* text) {   // ls::STDString at +0x48: u32 size, u24 cap + inline flag @+0x4f, data @+0x50
    size_t n = strlen(text);
    auto& size = *reinterpret_cast<uint32_t*>(row + 0x48);
    uint32_t cap = *reinterpret_cast<uint32_t*>(row + 0x4c) & 0xffffff;
    bool inl = row[0x4f] != 0;
    char* buf = inl ? reinterpret_cast<char*>(row + 0x50) : *reinterpret_cast<char**>(row + 0x50);
    if (!buf || n > cap) return;
    memcpy(buf, text, n + 1);
    size = (uint32_t)n;
}

// {vtable, owner, u32 id, value}. IsTitle = heading, IsIndented = indented, like "Send To"
enum RowStyle { RowPlain, RowTitle, RowIndented };
constexpr size_t kRowIsIndented = 0x98, kRowIsTitle = 0xc8;
bool AddRowSEH(void* coll, uint8_t* src, int id, const char* text, RowStyle style = RowPlain) {
    __try {
        void* row = nullptr;
        o_RowCreate(&row, id, src, style == RowTitle ? 0 : 1);
        if (!row) return false;
        SetRowHeader(reinterpret_cast<uint8_t*>(row), text);
        if (style == RowTitle) reinterpret_cast<uint8_t*>(row)[kRowIsTitle] = 1;
        if (style == RowIndented) reinterpret_cast<uint8_t*>(row)[kRowIsIndented] = 1;
        o_RowAdd(coll, row);
        auto rc = reinterpret_cast<uint8_t*>(row) + 0x10;       // collection has its own ref
        (*reinterpret_cast<void(__fastcall**)(void*)>(*reinterpret_cast<uint8_t**>(rc) + 0x20))(rc);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("menu: could not add a row"); return false; }
}

bool IsPanelSlot(int slot);

// Change/Dye need the picker, and that only exists on the character sheet. trade screen/hotbar just get Remove and
// Hide. DON'T hold g_mx here, this takes the picker lock
bool CanChangeAppearance(uint64_t chr) {
    char uuid[37];
    const bool sheet = g_pickerInstalled && picker::Usable() && PickerCharacterUuid(chr, uuid) && picker::SheetShows(uuid);
#ifdef SLOTMOG_RELEASE
    return sheet;
#else
    return sheet || !(g_pickerInstalled && picker::Usable());   // dev: old imgui picker
#endif
}

void AppendSlotRows(MenuBuild const& mb) {
    SlotKey at; bool hasLook = false, hidden = false, dyed = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        at = EquippedAt(mb.item);
        if (at.second < 0 || !IsPanelSlot(at.second) || !MayEdit(at.first)) return;
        Guid g;
        if (UuidOf(at.first, g)) {
            auto look = g_slots.find({ g, at.second });
            hasLook = look != g_slots.end();
            dyed = hasLook && LookDyed(look->second);
            hidden = g_hidden.count({ g, at.second }) > 0;
        }
        g_menuTarget = { at.first, at.second };
    }
    uint8_t src[0x80];
    memcpy(src, mb.src, sizeof src);
    // same layout as "Send To"
    const bool change = CanChangeAppearance(at.first), canHide = at.second != 0 && at.second != 16;
    if (!change && !hasLook && !canHide) return;
    AddRowSEH(mb.coll, src, MA_Header, "Appearance", RowTitle);
    if (change) AddRowSEH(mb.coll, src, MA_Change, "Change", RowIndented);
    if (hasLook) AddRowSEH(mb.coll, src, MA_Remove, "Remove", RowIndented);
    if (hasLook && change && DyeableSlot(at.second)) AddRowSEH(mb.coll, src, MA_Dye, "Dye", RowIndented);
    if (dyed) AddRowSEH(mb.coll, src, MA_RemoveDye, "Remove Dye", RowIndented);
    if (canHide) AddRowSEH(mb.coll, src, hidden ? MA_Show : MA_Hide, hidden ? "Unhide" : "Hide", RowIndented);
}

void __fastcall hk_MenuPopulate(void* system, void* ctx) {
    t_menu = MenuBuild{};
    o_MenuPopulate(system, ctx);
    MenuBuild mb = t_menu;
    t_menu = MenuBuild{};
    if (mb.coll && mb.haveSrc && mb.item != NullHandle && g_world) AppendSlotRows(mb);
}

// slot VM is the grid's DataContext, even with no TargetObject
void* BehaviorProperty(void* behavior, AddressId property) {
    void* token = *At<void**>(property);
    if (!token) return nullptr;
    return At<void** (*)(void*, void*, unsigned)>(AddressId::GetDependencyProperty)(behavior, token, 8);
}

#ifndef SLOTMOG_RELEASE
#define EMPTY_FAIL(n) do { Log("TRACE empty menu: no (%d)", n); return false; } while (0)
#else
#define EMPTY_FAIL(n) return false
#endif
bool FillEmptySlotMenu(int slot, uint64_t character, uint8_t* player, void* popup);
bool OpenEmptySlotMenuImpl(uint8_t* behavior, void* sender, uint8_t* args) {
    if (!g_world || !sender || !args || args[0x10]) EMPTY_FAIL(1);
    auto grid = *reinterpret_cast<void**>(behavior + 0xe0);
    if (!grid) EMPTY_FAIL(2);
    using Getter = void* (*)(void*);
    void* data = At<Getter>(AddressId::GetDataContext)(grid);
    auto slotVm = static_cast<uint8_t*>(At<Getter>(AddressId::CastEquipmentSlotVm)(data)); // cast to ls.VMEquipmentSlot
    if (!slotVm) EMPTY_FAIL(3);
    const int slot = slotVm[0x48];
    const uint64_t character = *reinterpret_cast<uint64_t*>(slotVm + 0x120);
    if (!IsPanelSlot(slot)) EMPTY_FAIL(4);
    auto target = static_cast<void**>(BehaviorProperty(behavior, AddressId::ContextMenuTargetProperty)); // TargetObject
    const int equippedType = *reinterpret_cast<int*>(slotVm + 0x90);
    const bool empty = equippedType == 0 && target && !*target;
    const bool twoHandedPlaceholder = equippedType == 2 && (slot == 4 || slot == 6);
    if (!empty && !twoHandedPlaceholder) EMPTY_FAIL(5);

    auto player = static_cast<uint8_t**>(BehaviorProperty(behavior, AddressId::ContextMenuPlayerProperty)); // Player
    void* popupType = *At<void**>(AddressId::ContextMenuType);                                   // ls.ContextMenu
    if (!player || !*player || !popupType) EMPTY_FAIL(7);
    void* popup = At<void* (*)(void*, void*)>(AddressId::NoesisCast)(popupType, sender);
    if (!popup) EMPTY_FAIL(8);
    return FillEmptySlotMenu(slot, character, *player, popup);
}

// rows for an empty slot, player VM +0x310
bool FillEmptySlotMenu(int slot, uint64_t character, uint8_t* player, void* popup) {
    bool hasLook, hidden, dyed;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        Guid guid;
        if (!UuidOf(character, guid)) EMPTY_FAIL(6);
        if (!MayEdit(character)) EMPTY_FAIL(11);
        auto look = g_slots.find({ guid, slot });
        hasLook = look != g_slots.end();
        dyed = hasLook && LookDyed(look->second);
        hidden = g_hidden.count({ guid, slot }) != 0;
    }
    const bool canToggle = (hasLook || hidden) && slot != 0 && slot != 16;
    const bool change = CanChangeAppearance(character);
    if (!change && !hasLook && !canToggle) return false;

    void* collection = player + 0x310;
    void* items = At<void* (*)(void*)>(AddressId::GetTargetActions)(collection);
    auto emptyTranslation = *At<const uint8_t**>(AddressId::EmptyTranslationHandle);
    if (!items || !emptyTranslation) EMPTY_FAIL(9);

    // RowCreate only looks at the string, icon and flags
    alignas(8) uint8_t src[0x80]{};
    memcpy(src, emptyTranslation, 8);
    memcpy(src + 8, emptyTranslation, 8);
    *reinterpret_cast<uint64_t*>(src + 0x18) = NullHandle;
    src[0x7a] = 1;   // enabled
    src[0x7b] = 1;   // 0 = red like stealing
    At<void (*)(void*)>(AddressId::ClearTargetActions)(collection);
    if (change && !AddRowSEH(collection, src, MA_EmptyChange, "Change Appearance")) EMPTY_FAIL(10);
    if (hasLook) AddRowSEH(collection, src, MA_EmptyRemove, "Remove Appearance");
    if (hasLook && change && DyeableSlot(slot)) AddRowSEH(collection, src, MA_EmptyDye, "Dye Appearance");
    if (dyed) AddRowSEH(collection, src, MA_EmptyRemoveDye, "Remove Dye");
    // no point hiding nothing. Show always has to be there though, you can end up hidden with no look if you
    // hide an item and then take it off
    if (canToggle)
        AddRowSEH(collection, src, hidden ? MA_EmptyShow : MA_EmptyHide, hidden ? "Unhide" : "Hide");
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        g_emptyMenuTarget = { character, slot };
    }
    At<void (*)(void*, void*)>(AddressId::SetItemsSource)(popup, items);  // ItemsSource
    At<void (*)(void*, bool)>(AddressId::SetGeneratedData)(popup, true);   // IsGeneratedData
    return true; // let it open
}

bool OpenEmptySlotMenu(uint8_t* behavior, void* sender, uint8_t* args) {
    __try { return OpenEmptySlotMenuImpl(behavior, sender, args); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("empty slot menu: exception"); return false; }
}

void hk_ContextMenuOpening(uint8_t* behavior, void* sender, uint8_t* args) {
    if (!OpenEmptySlotMenu(behavior, sender, args)) o_ContextMenuOpening(behavior, sender, args);
}

// controller menu. X -> ShowContextMenu -> ContextMenuOpening on the slot's LSEntityObject. widget's handler attaches
// its shared menu (+0x340, created on first use) and fills it, but only if there's an item. so do that for empty
// slots ourselves. command reads args +0x18
using WidgetMenuOpening_t = void (*)(uint8_t* widget, uint8_t* args);
WidgetMenuOpening_t o_WidgetMenuOpening = nullptr;

bool ControllerEmptySlotMenuImpl(uint8_t* widget, uint8_t* args) {
    if (!g_world || !widget || !args || (widget[0x392] & 2)) return false;
    void* source = *reinterpret_cast<void**>(args);
    void* slotVmPtr = nullptr; void* playerPtr = nullptr;
    if (!picker::ControllerEmptySlot(widget, source, &slotVmPtr, &playerPtr)) return false;
    auto slotVm = static_cast<uint8_t*>(slotVmPtr);
    const int slot = slotVm[0x48];
    const uint64_t character = *reinterpret_cast<uint64_t*>(slotVm + 0x120);
    if (!IsPanelSlot(slot) || *reinterpret_cast<int*>(slotVm + 0x90) != 0) EMPTY_FAIL(20);
    auto& menu = *reinterpret_cast<void**>(widget + 0x340);
    if (!menu) {   // 0x300 byte ls.ContextMenu, same as the widget makes
        void* memory = At<void* (*)(size_t)>(AddressId::NoesisObjectAlloc)(0x300);
        if (!memory) EMPTY_FAIL(21);
        menu = At<void* (*)(void*)>(AddressId::LSContextMenuCtor)(memory);
        if (!menu) EMPTY_FAIL(22);
    }
    if (!FillEmptySlotMenu(slot, character, static_cast<uint8_t*>(playerPtr), menu)) EMPTY_FAIL(23);
    // let the widget's handler open it, it opens anything that has items. when we opened it ourselves it never closed again
    At<void (*)(void*, void*)>(AddressId::SetContextMenu)(source, menu);
    Log("menu: controller empty slot %d of %016llx", slot, character);
    return true;
}

bool ControllerEmptySlotMenu(uint8_t* widget, uint8_t* args) {
    __try { return ControllerEmptySlotMenuImpl(widget, args); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("controller empty slot menu: exception"); return false; }
}

void hk_WidgetMenuOpening(uint8_t* widget, uint8_t* args) {
    const bool ours = ControllerEmptySlotMenu(widget, args);   // empty slot first
    o_WidgetMenuOpening(widget, args);
    if (ours && args && !*reinterpret_cast<void**>(args + 0x18)) Log("menu: controller menu didn't open");
}

void OnMenuAction(int id);

void* __fastcall hk_ActionSelected(void* self, void* out, uint64_t* evt) {
    int* idp = nullptr;
    __try {
        if (evt) {
            using TypeOf_t = void*(__fastcall*)(void*);
            void* type = (*reinterpret_cast<TypeOf_t*>(*reinterpret_cast<uint8_t**>(evt) + 0x10))(evt);
            if (type == At<void*(__fastcall*)(int)>(RVA_ActionSelectedEventType)(0)) {
                int id = reinterpret_cast<int*>(evt + 2)[0];
                if (id >= MA_Change && id <= MA_Last) idp = reinterpret_cast<int*>(evt + 2);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { idp = nullptr; }
    if (!idp) return o_ActionSelected(self, out, evt);
    int id = *idp;
    *idp = -1;                       // no such action
    void* r = o_ActionSelected(self, out, evt);
    *idp = id;
    OnMenuAction(id);
    return r;
}

const int kPanelSlots[] = { 0, 2, 1, 10, 9, 17, 18, 3, 4, 5, 6 };
bool IsPanelSlot(int slot) { for (int s : kPanelSlots) if (s == slot) return true; return false; }

void RequestPicker(MenuTarget target, int mode = picker::ModeLook) {
    if (g_pickerInstalled && picker::Usable()) {
        char uuid[37];
        g_pickMode = mode;
        if (PickerCharacterUuid(target.chr, uuid)) picker::Open(target.chr, uuid, target.slot, mode);
        else Log("picker: no UUID for character %016llx", target.chr);
        return;
    }
#ifndef SLOTMOG_RELEASE
    std::lock_guard<std::mutex> lock(ui::mx);
    ui::pickRequest = { target.chr, target.slot };
#endif
}

// runs next frame on the game thread
void OnMenuAction(int id) {
    MenuTarget t;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        t = EmptySlotAction(id) ? g_emptyMenuTarget : g_menuTarget;
    }
    if (t.slot < 0) return;
    Log("menu: action %d on slot %d of %016llx", id, t.slot, t.chr);
    if (id == MA_EmptyChange || id == MA_Change) {
        RequestPicker(t);
        return;
    }
    if (id == MA_EmptyDye || id == MA_Dye) {
        if (g_pickerInstalled && picker::Usable()) RequestPicker(t, picker::ModeDye);
        return;
    }
    std::lock_guard<std::mutex> lk(ui::mx);
    switch (id) {
    case MA_EmptyRemove:
    case MA_Remove: ui::actions.push_back({ t.chr, t.slot, ui::Action::Clear }); break;
    case MA_EmptyHide:
    case MA_Hide: ui::actions.push_back({ t.chr, t.slot, ui::Action::Hide }); break;
    case MA_EmptyShow:
    case MA_Show: ui::actions.push_back({ t.chr, t.slot, ui::Action::Show }); break;
    case MA_EmptyRemoveDye:
    case MA_RemoveDye: ui::actions.push_back({ t.chr, t.slot, ui::Action::RemoveDye }); break;
    }
}

#ifndef SLOTMOG_RELEASE
std::string CharName(uint64_t chr) {
    auto dn = reinterpret_cast<uint32_t*>(GetComponentRaw(g_world, chr, TID_DisplayName, 0x20));
    return dn ? Translate(dn[0]) : std::string();
}

void BuildModel(uint64_t chr, ui::Model& m) {   // needs g_mx
    m.open = true; m.chr = chr; m.charName = CharName(chr);
    std::vector<CarriedItem> items;
    CollectInventorySEH(chr, items);
    Guid g{};
    bool hasUuid = UuidOf(chr, g);
    for (int slot : kPanelSlots) {
        ui::Slot s; s.slot = slot;
        s.canHide = slot != 0 && slot != 16;   // these two have a vanilla toggle
        s.hidden = hasUuid && g_hidden.count({ g, slot });
        for (auto& c : items) if (c.wornIn == slot) { s.hasItem = true; s.item = c.name; break; }
        if (hasUuid) {
            auto it = g_slots.find({ g, slot });
            if (it != g_slots.end()) {
                s.hasLook = true; s.look = it->second.name;
                if (s.look.empty())   // no name, borrow one from a matching item
                    for (auto& c : items) { auto t = FsString(c.templateId); if (t && TemplatePart(it->second.guid) == t) { s.look = c.name; break; } }
                if (s.look.empty()) s.look = "Custom look";
            }
        }
        m.slots.push_back(std::move(s));
    }
    std::unordered_set<std::string> seenLook;   // one per template + dye
    for (auto& c : items) {
        std::string look = LookIdOf(c);
        if (look.empty() || !seenLook.insert(look).second) continue;
        m.cands.push_back({ c.slot, look, c.dyed ? c.name + " (dyed)" : c.name, c.weapon, c.weaponFlags, c.shield });
    }
}

// character creation etc uses a dummy, no uuid and no bags. ignore those
bool IsRealCharacterSEH(uint64_t chr) {
    __try {
        if (!GetComponentRaw(g_world, chr, TID_Uuid, 0x10)) return false;
        auto owner = reinterpret_cast<uint8_t*>(GetComponentRaw(g_world, chr, TID_InventoryOwner, 0x18));
        return owner && *reinterpret_cast<uint32_t*>(owner + 0xc) > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool PanelOpenFor(uint64_t& chr) {
    void* pd; uint64_t ent;
    { std::lock_guard<std::recursive_mutex> lk(g_mx); pd = g_pd; ent = g_pdEntity; chr = g_pdOwner; }
    return pd && PaperdollAliveSEH(pd, ent, g_world) && IsRealCharacterSEH(chr);
}
#endif

void UpdatePanel() {
    std::vector<ui::Action> acts;
#ifndef SLOTMOG_RELEASE
    bool expanded;
    { std::lock_guard<std::mutex> lk(ui::mx); acts.swap(ui::actions); expanded = ui::expanded; }
    uint64_t chr = 0;
    bool open = PanelOpenFor(chr);
    if (open) { std::lock_guard<std::recursive_mutex> lk(g_mx); open = MayEdit(chr); }   // someone else's character
    ui::Model m;
#else
    { std::lock_guard<std::mutex> lk(ui::mx); acts.swap(ui::actions); }
    if (acts.empty()) return;
#endif
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        for (auto& a : acts) {
            if (!MayEdit(a.chr)) { Log("not ours: %016llx", a.chr); continue; }
            switch (a.kind) {
            case ui::Action::Clear: ClearSlotLook(a.chr, a.slot); break;
            case ui::Action::Set: SetSlotLook(a.chr, a.slot, a.guid, a.name); break;
            case ui::Action::Hide: SetSlotHidden(a.chr, a.slot, true); break;
            case ui::Action::Show: SetSlotHidden(a.chr, a.slot, false); break;
            case ui::Action::RemoveDye: RemoveSlotDye(a.chr, a.slot); break;
            case ui::Action::Preview: SetPreview(a.chr, a.slot, a.item, a.guid); break;
            case ui::Action::Choose: ChooseItem(a.chr, a.slot, a.item, a.guid); g_pickCache = {}; break;
            }
        }
#ifndef SLOTMOG_RELEASE
        if (open && expanded) BuildModel(chr, m);
        else m.open = open, m.chr = chr;
#endif
    }
#ifndef SLOTMOG_RELEASE
    std::lock_guard<std::mutex> lk(ui::mx);
    if (!open || ui::pickRequest.chr != chr) ui::pickRequest = {};
    if (open && expanded) ui::model = std::move(m);
    else { ui::model.open = open; ui::model.chr = chr; }   // closed, skip
#endif
}

// if the server resends EquipableComponent we lose the look's type. check a few times a second
void KeepLookTypesSEH() {
    __try {
        for (auto& [item, a] : g_applied) {
            if (a.lookType == Guid{}) continue;
            Guid* t = EquipmentTypeOf(item);
            if (!t || *t == a.lookType) continue;
            a.origType = *t;
            *t = a.lookType;
            g_reload.insert(a.key.first);
            Log("item %016llx: look's weapon type put back", item);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("weapon types: crashed"); }
}

// empty if hidden or no look. needs g_mx
bool DrawnLook(LookKey const& key, Drawn& out) {
    Look* l = nullptr;
    if (PreviewAt(key)) l = &g_preview.look;
    else if (!g_hidden.count(key)) { auto it = g_slots.find(key); if (it != g_slots.end()) { if (!it->second.resolved) LookByUuid(key); l = &it->second; } }
    if (!l || l->id == UINT32_MAX) return false;
    out = { l->id, l->dyed, l->dye };
    return true;
}

// slots that only change colour, empty for this rebuild. needs g_mx
std::vector<std::pair<LookKey, uint64_t>> BlankRecoloured() {
    std::vector<std::pair<LookKey, uint64_t>> blanked;
    for (auto& [h, slots] : g_pdSlots) {
        Guid g;
        if (!g_reload.count(h) || !UuidOf(h, g)) continue;
        for (uint8_t slot : slots) {
            const LookKey key{ g, slot };
            Drawn now;
            if (!DrawnLook(key, now)) { g_drawn.erase(key); continue; }
            auto was = g_drawn.find(key);
            const bool recoloured = was == g_drawn.end() || (was->second.id == now.id &&
                (was->second.dyed != now.dyed || (now.dyed && (was->second.dye.lo != now.dye.lo || was->second.dye.hi != now.dye.hi))));
            g_drawn[key] = now;
            if (recoloured && g_blank.insert(key).second) blanked.push_back({ key, h });
        }
    }
    return blanked;
}

void __fastcall hk_ReloadProc(uint8_t* system, void** worldRef) {
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (g_world != *worldRef) {   // new world, all handles are dead
            Log("client world %p", *worldRef);
            g_world = *worldRef;
            g_netWorldChanged = true;
            g_applied.clear(); g_seen.clear(); g_names.clear(); g_lookStatuses.clear(); g_lookLabels.clear();
            g_modelEffects.clear(); g_spareEffectArrays.clear(); g_lookDummies.clear();   // belonged to the old world
            g_comboManager = nullptr; g_comboSearch = 0;   // mod list might be different
            g_preview = {}; g_pickCache = {};
            g_menuTarget = {}; g_emptyMenuTarget = {};
            g_reload.clear(); g_outfitRefresh.clear(); g_pdSlots.clear(); g_blank.clear(); g_drawn.clear();
            std::lock_guard<std::mutex> uiLock(ui::mx);
#ifndef SLOTMOG_RELEASE
            ui::pickRequest = {};
#endif
            ui::actions.clear();
        }
    }
    { std::lock_guard<std::recursive_mutex> lk(g_mx); if (g_world) PublishStanceLooks(); }
    o_ReloadProc(system, worldRef);
    if (*worldRef && g_world == *worldRef) {
        UpdatePanel();
        bool wc = std::exchange(g_netWorldChanged, false);
        static unsigned ownerFrame = 0;
        static uint64_t ownerPrint = 0;
        if (++ownerFrame % 30 == 0) {   // resend when the party gets reassigned
            std::lock_guard<std::recursive_mutex> lk(g_mx);
            const uint64_t print = OwnershipFingerprint();
            if (print != ownerPrint) {
                ownerPrint = print;
                if (!net_sync::IsRemoteClient()) g_rev++;
                LogOwners();
            }
        }
        net_sync::Tick(g_rev, wc);
        static unsigned frame = 0;
        if (++frame % 10 == 0) { std::lock_guard<std::recursive_mutex> lk(g_mx); if (!g_applied.empty()) KeepLookTypesSEH(); }
    }
    std::vector<uint64_t> rl;
    std::map<uint64_t, std::vector<uint8_t>> pds;
    std::vector<std::pair<LookKey, uint64_t>> blanked;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        if (g_queue.empty() && g_reload.empty() && g_pdSlots.empty()) return;
#ifndef SLOTMOG_RELEASE
        std::vector<Cmd> q;
        q.swap(g_queue);
        for (auto& c : q) {
            int slot = -1; char guid[128] = {};
            sscanf(c.args.c_str(), "%d %127s", &slot, guid);
            if (c.op == "slot" && slot >= 0 && guid[0]) SetSlotLook(c.h, slot, guid);
            else if (c.op == "unslot" && slot >= 0) ClearSlotLook(c.h, slot);
            else if (c.op == "clearall") {
                std::vector<SlotKey> live;
                for (auto& [k, item] : g_seen) live.push_back(k);
                g_slots.clear();
                g_rev++;
                for (auto& k : live) { SyncSlotNowSEH(k.first, k.second); g_reload.insert(k.first); g_pdSlots[k.first].push_back((uint8_t)k.second); }
            }
            else if (c.op == "reload") g_reload.insert(c.h);
            else if (c.op == "touch") { g_outfitRefresh.insert(c.h); Log("touch %016llx: queued", c.h); }   // dev
            else if (c.op == "looks") {
                for (auto& [k, l] : g_slots) Log("look %016llx%016llx slot %d: %s (%s)", k.first.first, k.first.second, k.second, l.guid.c_str(), l.name.c_str());
                Guid g; if (c.h && UuidOf(c.h, g)) Log("looks: %016llx is %016llx%016llx", c.h, g.first, g.second);
            }
            else if (c.op == "refs") RefsDump(guid);
            else if (c.op == "templates") TemplateCheckSEH();
            else if (c.op == "labelcheck") LabelCheckSEH(c.h);
            else if (c.op == "strings" && guid[0]) StringDump(guid);
            else if (c.op == "idtext") { const uint32_t id = (uint32_t)strtoul(guid, nullptr, 16); char now[64]; TextSEH(id, now); Log("idtext %08x count %d reads %s template %p", id, RefsSEH(id), now, FindTemplate(id)); }
            else if (c.op == "comps") CompsSEH(c.h);
            else if (c.op == "resn") ResDumpSEH(slot >= 0 ? (uint32_t)slot : 0, MakeFixedString(guid));
            else if (c.op == "res") ResDumpSEH(slot >= 0 ? (uint32_t)slot : 0, guid[0] ? (uint32_t)strtoul(guid, nullptr, 16) : empty_slots::devLastVisual);
            else if (c.op == "inv") InvDump(c.h);
            else if (c.op == "sndlog") SndLogSEH();
            else if (c.op == "etypes") DumpTypes();
            else if (c.op == "posecheck") empty_slots::LogModelChecks();
            else if (c.op == "eqv") EquipmentVisualsSEH(c.h);
            else if (c.op == "loadsave" && guid[0]) LoadSaveSEH(guid);
            else if (c.op == "picker") {
                char uuid[37];
                if (!IsPanelSlot(slot) || !MayEdit(c.h) || !PickerCharacterUuid(c.h, uuid))
                    Log("picker: bad character or slot");
                else picker::Open(c.h, uuid, slot);
            }
#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
            else if (c.op == "noesisprobe") noesis_probe::Arm();
            else if (c.op == "noesisvisible") noesis_probe::RequestVisible(true);
            else if (c.op == "noesishide") noesis_probe::RequestVisible(false);
#endif
            else if (c.op == "vis" && guid[0]) picker::DevVisibility(guid, slot);
            else if (c.op == "dp" && guid[0]) picker::DevReadProperty((uintptr_t)c.h, guid, slot);
            else if (c.op == "cmdlog") picker::DevCmdLog();
            else if (c.op == "uitree") picker::DevTree(guid, slot);
            else if (c.op == "mem") { Log("mem %016llx (base %p):", c.h, (void*)g_base); MemSEH(c.h, slot > 0 ? slot : 0x24); }
            else if (c.op == "preview" && slot >= 0) SetPreview(c.h, slot, 0, guid[0] == '-' ? std::string() : std::string(guid));
            else if (c.op == "choose" && slot >= 0 && guid[0]) ChooseItem(c.h, slot, 0, guid);
            else if (c.op == "hide" && slot >= 0) SetSlotHidden(c.h, slot, true);
            else if (c.op == "show" && slot >= 0) SetSlotHidden(c.h, slot, false);
            else Log("unknown cmd %s", c.op.c_str());
        }
#endif
        if (!empty_slots::MaterialDefaultsReady()) blanked = BlankRecoloured();   // recolour in place
        for (auto& [k, h] : blanked) SyncSlotNowSEH(h, k.second);
        rl.assign(g_reload.begin(), g_reload.end());
        g_reload.clear();
        pds.swap(g_pdSlots);
    }
    for (auto h : rl) ReloadCharacterSEH(system, worldRef, &h);
    for (auto& [h, slots] : pds) RefreshPaperdoll(h, *worldRef, slots);
    if (!blanked.empty()) {   // draw it again next frame
        std::lock_guard<std::recursive_mutex> lk(g_mx);
        for (auto& [k, h] : blanked) {
            g_blank.erase(k);
            SyncSlotNowSEH(h, k.second);
            g_reload.insert(h);
            g_pdSlots[h].push_back((uint8_t)k.second);
        }
    }
}

// don't install too early. on a slow start we hooked while the game was still in its static init and it crashed in
// the pool allocator. wait for the window (SDL_app)
bool GameWindowUp() {
    struct Find { DWORD pid; bool found; } f{ GetCurrentProcessId(), false };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto& f = *reinterpret_cast<Find*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        wchar_t cls[32] = {};
        if (pid == f.pid && GetClassNameW(h, cls, 32) && !wcscmp(cls, L"SDL_app")) { f.found = true; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.found;
}

void WaitForGameStartup() {
    const ULONGLONG start = GetTickCount64();
    while (!GameWindowUp() && GetTickCount64() - start < 180000) Sleep(100);
    Log("game started (%.1f s)", (GetTickCount64() - start) / 1000.0);
}

#ifndef SLOTMOG_RELEASE
void LoadReloadState();
#endif

// for bug reports: game build and other mods' dlls
void LogSurroundings() {
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    std::wstring bin(exe);
    const size_t cut = bin.find_last_of(L'\\');
    Log("game: %ls, build %08lx", bin.c_str() + (cut == std::wstring::npos ? 0 : cut + 1), nt->FileHeader.TimeDateStamp);
    if (cut == std::wstring::npos) return;
    bin.resize(cut + 1);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W m{ sizeof m };
    std::string others;
    for (BOOL ok = Module32FirstW(snap, &m); ok; ok = Module32NextW(snap, &m)) {
        if (_wcsnicmp(m.szExePath, bin.c_str(), bin.size()) || !_wcsicmp(m.szExePath, exe)) continue;
        char name[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, m.szExePath + bin.size(), -1, name, sizeof name - 1, nullptr, nullptr);
        others += others.empty() ? "" : ", ";
        others += name;
    }
    CloseHandle(snap);
    Log("DLLs from the game's folder: %s", others.empty() ? "none" : others.c_str());
}

bool Start() {   // false = stay off
    wchar_t buf[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    g_dir = std::wstring(buf) + L"\\Slotmog";
    CreateDirectoryW(g_dir.c_str(), nullptr);
    g_log = _wfopen((g_dir + L"\\slotmog.log").c_str(), 
#ifdef SLOTMOG_RELEASE
        L"w");   // new log every launch
#else
        L"a");   // dev appends
#endif
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    Log("---- Slotmog %s (%s) loaded, base %p", SLOTMOG_VERSION, SLOTMOG_FLAVOR, (void*)g_base);
#ifdef SLOTMOG_TEST_NOTICE
    if (true) {   // to test the "not supported" path
#else
    if (!game_addresses::Resolve(g_base, &Log)) {
#endif
        Log("missing addresses, not starting");
        WaitForGameStartup();
        LogSurroundings();
        return false;
    }
    g_tidReservedFor = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("eoc::user::ReservedForComponent", &Log));
    if (g_tidReservedFor) Log("party ownership: found (%p)", (void*)((uintptr_t)g_tidReservedFor - g_base));
    else Log("party ownership: not found!! anyone can edit anyone");
    g_tidDye = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("eoc::item::DyeComponent", &Log));
    g_tidData = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("eoc::DataComponent", &Log));
    g_tidAttributeFlags = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("eoc::AttributeFlagsComponent", &Log));
    g_tidVisibility = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("ecl::equipment::VisualsVisibilityStateComponent", &Log));
    Log("outfit refresh: %s", g_tidVisibility ? "found" : "not found, using the full reload");
    Log("dye items: %s", g_tidData ? "found" : "not found");
    Log("dyes: %s", g_tidDye ? "found" : "not found");
    WaitForGameStartup();
    LogSurroundings();
    if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return false; }
    struct { AddressId address; void* hk; void** orig; const char* name; } hooks[] = {
        { RVA_SlotMaskCallback, (void*)&hk_SlotMaskCallback, (void**)&o_SlotMaskCallback, "slot mask callback" },
        { RVA_EquipVisualBuild, (void*)&hk_EquipVisualBuild, (void**)&o_EquipVisualBuild, "paperdoll equipment visual builder" },
        { RVA_CharVisualBuild, (void*)&hk_CharVisualBuild, (void**)&o_CharVisualBuild, "character visual builder" },
        { RVA_ReloadVisualsProc, (void*)&hk_ReloadProc, (void**)&o_ReloadProc, "visual system reload" },
        { AddressId::EquipVisualsUpdate, (void*)&hk_EquipVisualsUpdate, (void**)&o_EquipVisualsUpdate, "equipment visual update" },
        { RVA_MenuRowCreate, (void*)&hk_RowCreate, (void**)&o_RowCreate, "menu row create" },
        { RVA_MenuRowAdd, (void*)&hk_RowAdd, (void**)&o_RowAdd, "menu row add" },
        { RVA_MenuPopulate, (void*)&hk_MenuPopulate, (void**)&o_MenuPopulate, "menu populate" },
        { RVA_ContextMenuOpening, (void*)&hk_ContextMenuOpening, (void**)&o_ContextMenuOpening, "empty slot menu opening" },
        { AddressId::WidgetContextMenuOpening, (void*)&hk_WidgetMenuOpening, (void**)&o_WidgetMenuOpening, "controller slot menu opening" },
        { RVA_ActionSelected, (void*)&hk_ActionSelected, (void**)&o_ActionSelected, "menu action selected" },
        { RVA_ItemVisualKind, (void*)&hk_ItemVisualKind, (void**)&o_ItemVisualKind, "item visual kind" },
        { RVA_PaperdollSlotUpdate, (void*)&hk_PaperdollSlotUpdate, (void**)&o_PaperdollSlotUpdate, "paperdoll slot update" },
        { AddressId::ResolveItemDye, (void*)&hk_ResolveItemDye, (void**)&o_ResolveItemDye, "item dye" },
    };
    for (auto& m : hooks) {
        void* tgt = At<void*>(m.address);
        if (MH_CreateHook(tgt, m.hk, m.orig) != MH_OK) { Log("%s: hook failed", m.name); MH_RemoveHook(MH_ALL_HOOKS); return false; }
    }
    // optional, level up and magic mirror just show the real items
    struct { AddressId address; void* hk; void** orig; const char* name; } dummyHooks[] = {
        { AddressId::DummySlotVisual, (void*)&hk_DummySlotVisual, (void**)&o_DummySlotVisual, "dummy slot visual" },
        { AddressId::DummySlotMask, (void*)&hk_DummySlotMask, (void**)&o_DummySlotMask, "dummy slot mask" },
        { AddressId::ItemHasDye, (void*)&hk_ItemHasDye, (void**)&o_ItemHasDye, "dummy item dye check" },
    };
    for (auto& m : dummyHooks) {
        void* tgt = reinterpret_cast<void*>(game_addresses::Address(m.address));
        if (!tgt || MH_CreateHook(tgt, m.hk, m.orig) != MH_OK) Log("%s: not hooked", m.name);
    }
    // optional (needs both), looks stay on in the undressing scenes without it
    {
        void* params = reinterpret_cast<void*>(game_addresses::Address(AddressId::BuildVisualParams));
        void* standIn = reinterpret_cast<void*>(game_addresses::Address(AddressId::StandInSlotBuild));
        if (!params || !standIn || !game_addresses::Address(AddressId::StandInSlotHidden)
            || MH_CreateHook(params, (void*)&hk_BuildVisualParams, (void**)&o_BuildVisualParams) != MH_OK
            || MH_CreateHook(standIn, (void*)&hk_StandInSlotBuild, (void**)&o_StandInSlotBuild) != MH_OK) {
            if (o_BuildVisualParams) MH_RemoveHook(params);
            o_BuildVisualParams = nullptr; o_StandInSlotBuild = nullptr;
            Log("stand-ins: not hooked");
        }
    }
    if (o_DummySlotVisual && o_DummySlotMask) {
        g_dummyVisualCall = DummyVisualThunk();
        g_dummyMaskCall = reinterpret_cast<void*>(game_addresses::Address(AddressId::DummySlotMask));
        if (!g_dummyVisualCall) Log("dummy: thunk not found");
    }
    // optional, ranged sounds can be off without these
    struct { AddressId address; void* hk; void** orig; } soundHooks[] = {
        { AddressId::WeaponWeightClassOf, (void*)&hk_WeaponWeightClassOf, (void**)&o_WeaponWeightClassOf },
        { AddressId::SoundLabelsOf, (void*)&hk_SoundLabelsOf, (void**)&o_SoundLabelsOf },
    };
    bool sounds = At<void*>(AddressId::ReadStatFloat) && At<void*>(AddressId::RPGStatsPtr) && At<void*>(AddressId::WeightClass) && At<void*>(AddressId::EquipmentTypeById);
    for (auto& m : soundHooks) sounds = sounds && At<void*>(m.address);
    for (auto& m : soundHooks) sounds = sounds && MH_CreateHook(At<void*>(m.address), m.hk, m.orig) == MH_OK;
    if (!sounds) {
        for (auto& m : soundHooks) if (At<void*>(m.address)) MH_RemoveHook(At<void*>(m.address));
        Log("sounds: not hooked");
    }
    // optional, effects stay the real item's
    struct { AddressId address; void* hk; void** orig; } effectHooks[] = {
        { AddressId::CollectStatusEffects, (void*)&hk_CollectStatusEffects, (void**)&o_CollectStatusEffects },
        { AddressId::AddEntityStatusEffects, (void*)&hk_AddEntityStatusEffects, (void**)&o_AddEntityStatusEffects },
    };
    bool effects = At<void*>(AddressId::NewBoostStatus) != nullptr;
    for (auto& m : effectHooks) effects = effects && At<void*>(m.address);
    for (auto& m : effectHooks) effects = effects && MH_CreateHook(At<void*>(m.address), m.hk, m.orig) == MH_OK;
    if (!effects) {
        for (auto& m : effectHooks) if (At<void*>(m.address)) MH_RemoveHook(At<void*>(m.address));
        Log("effects: not hooked");
    }
    // optional, no effects on empty slots without it
    g_tidEquipmentVisuals = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("class ecl::EquipmentVisualsComponent", &Log));
    g_tidHasDummy = reinterpret_cast<uint16_t*>(game_addresses::ComponentTypeId("ecl::dummy::HasDummyComponent", &Log));
    empty_slots::lookModelsOwned = effects && g_tidEquipmentVisuals && g_tidHasDummy && At<void*>(AddressId::EntityAlive) &&
        At<void*>(AddressId::StatusEffectTarget) && At<void*>(AddressId::StatusModelQueue) &&
        At<void*>(AddressId::StatusMachineUpdate) && At<void*>(AddressId::CopyStatusEffects) && At<void*>(AddressId::CopyModelEffects);
    struct { AddressId address; void* hk; void** orig; } modelHooks[] = {
        { AddressId::StatusModelQueue, (void*)&hk_StatusModelQueue, (void**)&o_StatusModelQueue },
        { AddressId::StatusMachineUpdate, (void*)&hk_StatusMachineUpdate, (void**)&o_StatusMachineUpdate },
        { AddressId::CopyStatusEffects, (void*)&hk_CopyStatusEffects, (void**)&o_CopyStatusEffects },
    };
    if (empty_slots::lookModelsOwned) {
        for (auto& m : modelHooks) empty_slots::lookModelsOwned = empty_slots::lookModelsOwned && MH_CreateHook(At<void*>(m.address), m.hk, m.orig) == MH_OK;
        if (!empty_slots::lookModelsOwned) for (auto& m : modelHooks) MH_RemoveHook(At<void*>(m.address));
    }
    if (!empty_slots::lookModelsOwned) Log("effects: none on empty slots");
#ifndef SLOTMOG_RELEASE
    empty_slots::SetLog(&Log);
    if (!memcmp(reinterpret_cast<void*>(g_base + 0x17d7a50), "\x48\x89\x5C\x24\x10\x48\x89\x74\x24\x18\x48\x89\x7C\x24\x20\x55\x41\x54", 18))
        MH_CreateHook(reinterpret_cast<void*>(g_base + 0x17d7a50), (void*)&hk_SaveModsMatch, nullptr);
#endif
    if (!empty_slots::InstallDyes()) { Log("dyes: hook setup failed"); MH_RemoveHook(MH_ALL_HOOKS); return false; }
    // optional, attack effects
    void* partMatches = At<void*>(AddressId::EffectPartMatches);
    void* tagsOf = At<void*>(AddressId::TagsOf);
    if (!partMatches || !tagsOf || MH_CreateHook(partMatches, (void*)&hk_EffectPartMatches, (void**)&o_EffectPartMatches) != MH_OK ||
        MH_CreateHook(tagsOf, (void*)&hk_TagsOf, (void**)&o_TagsOf) != MH_OK) {
        if (partMatches) MH_RemoveHook(partMatches);
        Log("attack effects: not hooked");
    }
    // optional, attack timing
    g_tidAnimationSet = At<uint16_t*>(AddressId::TID_AnimationSet);
    bool stances = g_tidAnimationSet && At<void*>(AddressId::RequestServerStanceRefresh) && At<void*>(AddressId::ServerStanceUpdate) &&
        MH_CreateHook(At<void*>(AddressId::ServerStanceUpdate), (void*)&hk_ServerStanceUpdate, (void**)&o_ServerStanceUpdate) == MH_OK;
    if (stances && !empty_slots::InstallStances()) { stances = false; MH_RemoveHook(At<void*>(AddressId::ServerStanceUpdate)); }
    if (!stances) Log("stances: not hooked");
    if (!empty_slots::Install({ &FindEmptySlotLooks, &GetCampMode, &SelectedWeaponSet, &KeptString, &ItemTemplates, &ItemType, &ItemProperties, &AlternativeGrip, &AfterEquipmentWalk, &LookGrip, &TemplateWeaponFlags,
                                &ServerLook, &AnimationSetOf, &StancePicked, [](uint32_t id) { return FsString(id); } })) {
        Log("empty slots: hook setup failed");
        MH_RemoveHook(MH_ALL_HOOKS);
        return false;
    }
    if (!save_looks::Install(&CaptureLooks, &RestoreLooks, &Log)) {
        Log("per-save: hook setup failed");
        MH_RemoveHook(MH_ALL_HOOKS);
        return false;
    }
    if (!net_sync::Install({ &CaptureLooks, &ApplyHostList, &ApplyPeerOp, &EditableBy, &ApplyEditable, &Log }, g_dir))
        Log("net: co-op sync unavailable");
    g_pickerInstalled = picker::Install({ &PickerPreviewCb, &PickerChooseCb, &PickerAllowedCb, &PickerSlotState, &PickerLookName, &PickerItemName, &PickerItemLook }, &Log);
    // old imgui panel, not installed anymore
#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
    noesis_probe::Install(&Log);
#endif
    Log("enabling hooks");
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {   // some might be on already, undo
        MH_DisableHook(MH_ALL_HOOKS);
        save_looks::DisableSessionHook();
        net_sync::Shutdown();
        Log("enable hooks failed");
        return false;
    }
    Log("hooks enabled");
#ifndef SLOTMOG_RELEASE
    LoadReloadState();
    g_cmdThread = CreateThread(nullptr, 0, CmdThread, nullptr, 0, nullptr);
#endif
    return true;
}

// tell people once per game build if a patch broke us. own thread so the game keeps going
void Notice(const wchar_t* text) {
    wchar_t exe[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH) || !GetFileAttributesExW(exe, GetFileExInfoStandard, &a)) return;
    char stamp[64];
    snprintf(stamp, sizeof stamp, "%08lx%08lx %08lx", a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime, a.nFileSizeLow);
    const std::wstring path = g_dir + L"\\notice.txt";
    char seen[64] = {};
    if (FILE* f = _wfopen(path.c_str(), L"r")) { fgets(seen, sizeof seen, f); fclose(f); }
    if (!strcmp(seen, stamp)) return;   // told them already
    if (FILE* f = _wfopen(path.c_str(), L"w")) { fputs(stamp, f); fclose(f); }
    WaitForGameStartup();
    static std::wstring message;
    message = text;
    if (HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            MessageBoxW(nullptr, message.c_str(), L"Slotmog", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
            return 0;
        }, nullptr, 0, nullptr)) CloseHandle(t);
}

DWORD WINAPI Init(LPVOID) {
    // doesn't have to be a patch, could just be a build we've never seen. point at the log
    const bool started = Start();   // sets g_dir
    const std::wstring report = L"post your log on the Nexus page:\n" + g_dir + L"\\slotmog.log\n\n"
                                L"(Slotmog " SLOTMOG_VERSION_W L")";
    if (!started) {
        if (!g_dir.empty())
            Notice((L"Slotmog couldn't start, it doesn't know this version of the game. Your game "
                    L"and saves are fine and your looks come back when it works again.\n\n"
                    L"Usually this means there was a patch. "
                    L"If there's no new Slotmog yet, " + report).c_str());
    } else if (!g_pickerInstalled)
        Notice((L"Slotmog: Change Appearance isn't available in this copy of Baldur's Gate 3. The looks you already set "
                L"still show.\n\n"
                L"Usually this means there was a patch. "
                L"If there's no new Slotmog yet, " + report).c_str());
    return 0;
}

#ifndef SLOTMOG_RELEASE
// dev hot reload: write the looks to a file for the next copy. uuid0 uuid1 slot hidden templateId|name
std::wstring ReloadStatePath() { return g_dir + L"\\reload_state.txt"; }
void SaveReloadState() {
    FILE* f = _wfopen(ReloadStatePath().c_str(), L"w");
    if (!f) return;
    for (auto const& r : CaptureLooks())
        fprintf(f, "%016llx %016llx %d %d %s|%s\n", (unsigned long long)r.uuid[0], (unsigned long long)r.uuid[1], r.slot, r.hidden ? 1 : 0,
                r.templateId.c_str(), r.name.c_str());
    fclose(f);
}
void LoadReloadState() {
    FILE* f = _wfopen(ReloadStatePath().c_str(), L"r");
    if (!f) return;
    save_looks::Records records;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        save_looks::Record r{};
        unsigned long long a = 0, b = 0; int slot = 0, hidden = 0, used = 0;
        if (sscanf(line, "%llx %llx %d %d %n", &a, &b, &slot, &hidden, &used) < 4) continue;
        std::string rest(line + used);
        while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r')) rest.pop_back();
        const size_t bar = rest.find('|');
        r.uuid[0] = a; r.uuid[1] = b; r.slot = slot; r.hidden = hidden != 0;
        r.templateId = rest.substr(0, bar);
        r.name = bar == std::string::npos ? std::string() : rest.substr(bar + 1);
        records.push_back(std::move(r));
    }
    fclose(f);
    _wremove(ReloadStatePath().c_str());
    RestoreLooks(records, false);
    Log("hot reload: %zu looks", records.size());
}
#endif

}

#ifndef SLOTMOG_RELEASE
// dev loader calls this before FreeLibrary
extern "C" __declspec(dllexport) DWORD WINAPI SlotmogShutdown(LPVOID) {
    if (!save_looks::DisableSessionHook()) {
        Log("per-save: session hook is stuck");
        return 0;
    }
    if (!picker::Shutdown(2000)) Log("picker: UI cleanup timed out");
    SaveReloadState();
    net_sync::Shutdown();
    g_quit = true;
    if (g_cmdThread) { WaitForSingleObject(g_cmdThread, 2000); CloseHandle(g_cmdThread); g_cmdThread = nullptr; }
    MH_DisableHook(MH_ALL_HOOKS);
    Sleep(200);  // let hooks finish
    ui::Shutdown();
    RestoreAll();
    MH_Uninitialize();
    Log("---- shutdown complete");
    return 1;
}
#endif

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        HANDLE t = CreateThread(nullptr, 0, Init, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        Log("---- unloaded");
        if (g_log) fclose(g_log);
    }
    return TRUE;
}
