// slotmog
//
// a look is per (character, slot), whatever item is in the slot gets drawn as the look.
// client visuals only, real template/stats/tooltip don't change
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

// addresses for 4.1.1.7854485
constexpr uintptr_t RVA_FS_Create        = 0x4195070;  // MainTable::CreateFromString(main, uint32* out, LSStringView*)
constexpr uintptr_t RVA_gGlobalStringTable = 0x604c320; // GlobalStringTable*
constexpr uintptr_t RVA_gGlobalTemplateManager = 0x6048940; // GlobalTemplateManager*
// ECS. same as what GetComponent<GameObjectVisual> does (0x140b26ef0)
constexpr uintptr_t RVA_StorageIndexForHandle = 0x4009d30; // u16*(storageContainer+0x50, handle)
constexpr uintptr_t RVA_ComponentFromStorage  = 0x4006ad0; // void**(world, void** out, handle, StorageRef*, u16 type, size_t size)
// component type indexes
constexpr uintptr_t TID_GameObjectVisual = 0x607e094;   // { FixedString RootTemplateId; ... }    size 0x14
constexpr uintptr_t TID_Wielding         = 0x607e39c;   // { EntityHandle Owner }               size 8
constexpr uintptr_t TID_InventoryMember  = 0x607e3bc;   // { EntityHandle Inventory; i16 Slot }  size 0x10
constexpr uintptr_t RVA_gTranslatedStringRepository = 0x604c2c0;
constexpr size_t OFF_StringTableMain = 0xC600;          // GlobalStringTable -> Main
constexpr uint64_t NullHandle = 0xffc0000000000000ull;

uintptr_t g_base = 0;
FILE* g_log = nullptr;
void* volatile g_world = nullptr;  // client EntityWorld (set on the game thread each frame)

using SlotKey = std::pair<uint64_t, int>;               // character handle, slot

void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

template <class T> T At(uintptr_t rva) { return reinterpret_cast<T>(g_base + rva); }

struct LSStringView { const char* data; uint32_t size; };
using FSCreate_t = uint32_t*(__fastcall*)(void* main, uint32_t* out, LSStringView* sv);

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

}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
