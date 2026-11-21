// slotmog
//
// a look is per (character, slot), whatever item is in the slot gets drawn as the look.
// client visuals only, real template/stats/tooltip don't change
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

// addresses for 4.1.1.7854485
constexpr uintptr_t RVA_FS_Create        = 0x4195070;  // MainTable::CreateFromString(main, uint32* out, LSStringView*)
constexpr uintptr_t RVA_gGlobalStringTable = 0x604c320; // GlobalStringTable*
constexpr uintptr_t RVA_gGlobalTemplateManager = 0x6048940; // GlobalTemplateManager*
constexpr size_t OFF_StringTableMain = 0xC600;          // GlobalStringTable -> Main
constexpr uint64_t NullHandle = 0xffc0000000000000ull;

uintptr_t g_base = 0;
FILE* g_log = nullptr;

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

}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
