// slotmog
//
// a look is per (character, slot), whatever item is in the slot gets drawn as the look.
// client visuals only, real template/stats/tooltip don't change
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <unordered_map>
#include <mutex>
#include <vector>

namespace {

// addresses for 4.1.1.7854485
constexpr uintptr_t RVA_GetItemComponent = 0x0793890;  // ecl::Item*(world, handle)
constexpr uintptr_t RVA_FS_Create        = 0x4195070;  // MainTable::CreateFromString(main, uint32* out, LSStringView*)
constexpr uintptr_t RVA_FS_IncRef        = 0x4170d20;  // void(uint32 index)
constexpr uintptr_t RVA_gGlobalStringTable = 0x604c320; // GlobalStringTable*
constexpr uintptr_t RVA_gGlobalTemplateManager = 0x6048940; // GlobalTemplateManager*
// ECS. same as what GetComponent<GameObjectVisual> does (0x140b26ef0)
constexpr uintptr_t RVA_StorageIndexForHandle = 0x4009d30; // u16*(storageContainer+0x50, handle)
constexpr uintptr_t RVA_ComponentFromStorage  = 0x4006ad0; // void**(world, void** out, handle, StorageRef*, u16 type, size_t size)
// component type indexes
constexpr uintptr_t TID_GameObjectVisual = 0x607e094;   // { FixedString RootTemplateId; ... }    size 0x14
constexpr uintptr_t TID_Wielding         = 0x607e39c;   // { EntityHandle Owner }               size 8
constexpr uintptr_t TID_InventoryMember  = 0x607e3bc;   // { EntityHandle Inventory; i16 Slot }  size 0x10
constexpr uintptr_t TID_Uuid             = 0x60514ec;   // { Guid }                             size 0x10
constexpr uintptr_t RVA_gTranslatedStringRepository = 0x604c2c0;
constexpr size_t OFF_ItemTemplate = 0x40;               // ecl::Item -> ItemTemplate*
constexpr size_t OFF_StringTableMain = 0xC600;          // GlobalStringTable -> Main
constexpr uint64_t NullHandle = 0xffc0000000000000ull;

uintptr_t g_base = 0;
FILE* g_log = nullptr;
std::recursive_mutex g_mx;      // for everything below
void* volatile g_world = nullptr;  // client EntityWorld (set on the game thread each frame)

// keyed by character uuid since that survives save/load. handles don't, drop them when the world changes
// guid = template guid
struct Look { std::string guid; std::string name; uint32_t id = 0xFFFFFFFF; void* tmpl = nullptr; bool resolved = false; };
using Guid = std::pair<uint64_t, uint64_t>;             // raw
using SlotKey = std::pair<uint64_t, int>;               // character handle, slot
using LookKey = std::pair<Guid, int>;                   // character uuid, slot
std::map<LookKey, Look> g_slots;                        // assigned looks
struct Applied { SlotKey key; uint32_t origId; uint32_t lookId; };
std::unordered_map<uint64_t, Applied> g_applied;        // items we touched
std::map<SlotKey, uint64_t> g_seen;                     // last item per (character, slot)

void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

template <class T> T At(uintptr_t rva) { return reinterpret_cast<T>(g_base + rva); }

struct LSStringView { const char* data; uint32_t size; };
using SlotMaskCallback_t = void(__fastcall*)(void* ctx, uint8_t slot, uint64_t* item);
using GetComponent_t = void*(__fastcall*)(void* world, uint64_t handle);
using FSCreate_t = uint32_t*(__fastcall*)(void* main, uint32_t* out, LSStringView* sv);
using FSIncRef_t = void(__fastcall*)(uint32_t);
using CharVisualBuild_t = void*(__fastcall*)(void*, void*, void*, void*, void*, void*);
SlotMaskCallback_t o_SlotMaskCallback = nullptr;
CharVisualBuild_t o_CharVisualBuild = nullptr;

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

// returns nullptr if it doesn't have the component. the game's one asserts
void* GetComponentRaw(void* world, uint64_t h, uintptr_t tidRva, size_t size) {
    if (!world || (h >> 54) > 0x40 || h == NullHandle) return nullptr;
    auto sc = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(world) + 0x210);
    if (!sc) return nullptr;
    uint16_t* si = At<StorageIndex_t>(RVA_StorageIndexForHandle)(sc + 0x50, h);
    if (!si) return nullptr;
    auto storage = (*reinterpret_cast<uint8_t***>(sc))[*si];
    int nb = *reinterpret_cast<int*>(storage + 0x1c8);
    if (!nb) return nullptr;
    int i = reinterpret_cast<int*>(*reinterpret_cast<uint8_t**>(storage + 0x1c0))[h % (uint64_t)nb];
    auto keys = *reinterpret_cast<uint64_t**>(storage + 0x1e0);
    auto next = *reinterpret_cast<int**>(storage + 0x1d0);
    while (i >= 0 && keys[i] != h) i = next[i];
    if (i < 0) return nullptr;
    StorageRef ref{ storage, reinterpret_cast<uint32_t*>(*reinterpret_cast<uint8_t**>(storage + 0x1f0))[i] };
    uint16_t type = *At<uint16_t*>(tidRva) & 0x7fff;
    alignas(16) void* out[4] = {};   // writes 16 bytes!
    void** r = At<ComponentFromStorage_t>(RVA_ComponentFromStorage)(world, out, h, &ref, type, size);
    return r ? *r : nullptr;
}

uint32_t* GovTemplateId(uint64_t item) { return reinterpret_cast<uint32_t*>(GetComponentRaw(g_world, item, TID_GameObjectVisual, 0x14)); }

// {0,-1} if not equipped
SlotKey EquippedAt(uint64_t item) {
    auto w = reinterpret_cast<uint64_t*>(GetComponentRaw(g_world, item, TID_Wielding, 8));
    auto m = reinterpret_cast<uint8_t*>(GetComponentRaw(g_world, item, TID_InventoryMember, 0x10));
    if (!w || !m || w[0] == NullHandle) return { 0, -1 };
    return { w[0], *reinterpret_cast<int16_t*>(m + 8) };
}

// don't cache, handles get reused after a load
bool UuidOf(uint64_t chr, Guid& g) {
    auto u = reinterpret_cast<uint64_t*>(GetComponentRaw(g_world, chr, TID_Uuid, 0x10));
    if (!u) return false;
    g = { u[0], u[1] };
    return true;
}

bool ResolveLookSEH(Look& l);

// resolves the template first time. needs g_mx
Look* LookAt(SlotKey key) {
    if (g_slots.empty() || key.second < 0) return nullptr;
    Guid g;
    if (!UuidOf(key.first, g)) return nullptr;
    auto it = g_slots.find({ g, key.second });
    if (it == g_slots.end()) return nullptr;
    Look& l = it->second;
    if (!l.resolved) {
        l.resolved = true;
        if (!ResolveLookSEH(l)) Log("look %s: template not found, slot left alone", l.guid.c_str());
    }
    return l.tmpl ? &l : nullptr;
}

Look const* LookForItem(uint64_t item) {
    if (g_slots.empty() || item == NullHandle) return nullptr;
    return LookAt(EquippedAt(item));
}

void RestoreItem(uint64_t item, Applied const& a) {
    if (uint32_t* rt = GovTemplateId(item)) { if (*rt == a.lookId) *rt = a.origId; }
    Log("item %016llx: own look restored (slot %d of %016llx)", item, a.key.second, a.key.first);
}

void ApplyItem(uint64_t item, Look const& look, SlotKey key) {
    uint32_t* rt = GovTemplateId(item);
    if (!rt) return;
    auto it = g_applied.find(item);
    uint32_t orig = it != g_applied.end() ? it->second.origId : *rt;
    *rt = look.id;
    g_applied[item] = { key, orig, look.id };
    Log("item %016llx: shows %s (slot %d of %016llx)", item, look.guid.c_str(), key.second, key.first);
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

bool SyncLockedSEH(void* slotMap) {
    __try {
        SyncApplied();
        // slotMap: HashMap<u8 slot, {EntityHandle item; flags}> {buckets @0, nbuckets @8, next @0x10, keys @0x20, values @0x30}
        auto m = *reinterpret_cast<uint64_t**>(slotMap);
        int nb = (int)m[1];
        for (int slot = 0; nb && slot < 0x13; slot++) {
            for (int idx = reinterpret_cast<int*>(m[0])[slot % nb]; idx >= 0; idx = reinterpret_cast<int*>(m[2])[idx]) {
                if (reinterpret_cast<uint8_t*>(m[4])[idx] == slot) { SyncItem(*reinterpret_cast<uint64_t*>(m[6] + 0x10 * idx)); break; }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("sync slots: crashed"); return false; }
}

void SyncSlots(void* slotMap) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_slots.empty() && g_applied.empty()) return;
    SyncLockedSEH(slotMap);
}

// fix up GameObjectVisual before the builder reads it
void* __fastcall hk_CharVisualBuild(void* a, void* b, void* c, void* d, void* e, void* f) {
    if (g_world) SyncSlots(c);
    return o_CharVisualBuild(a, b, c, d, e, f);
}

void* LookTemplateForLockedSEH(uint64_t item) {
    __try { auto l = LookForItem(item); return l ? l->tmpl : nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void* LookTemplateForSEH(uint64_t item) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_slots.empty()) return nullptr;
    return LookTemplateForLockedSEH(item);
}

bool MaskSwapped(void* ctx, uint8_t slot, uint64_t* item, void* look) {
    __try {
        auto* real = reinterpret_cast<uint8_t*>(At<GetComponent_t>(RVA_GetItemComponent)(g_world, *item));
        if (!real) return false;
        void** t = reinterpret_cast<void**>(real + OFF_ItemTemplate);
        void* saved = *t;
        *t = look;
        o_SlotMaskCallback(ctx, slot, item);
        *t = saved;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("exception in mask hook (slot %u)", slot); return false; }
}

void __fastcall hk_SlotMaskCallback(void* ctx, uint8_t slot, uint64_t* item) {
    void* look = g_world ? LookTemplateForSEH(*item) : nullptr;
    if (look && MaskSwapped(ctx, slot, item, look)) return;
    o_SlotMaskCallback(ctx, slot, item);
}

bool ResolveLookSEH(Look& l) {
    __try {
        l.id = MakeFixedString(l.guid.c_str());
        if (l.id == 0xFFFFFFFF) return false;
        l.tmpl = FindTemplate(l.id);
        if (!l.tmpl) return false;
        At<FSIncRef_t>(RVA_FS_IncRef)(l.id);  // keep the string alive while assigned
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
