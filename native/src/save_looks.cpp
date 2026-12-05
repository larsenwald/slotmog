// looks per save. every <name>.lsv gets a <name>.lsv.slotmog next to it
#include <windows.h>
#include <intrin.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include "MinHook.h"
#include "save_looks.h"
extern "C" {
#include "../third_party/minhook/src/buffer.h"
}

namespace save_looks {
namespace {
namespace fs = std::filesystem;

constexpr uintptr_t RVA_WritePackage = 0x2a3d1c0;   // void(job*), on a worker thread
constexpr uintptr_t RVA_MoveFile = 0x416ae10;       // bool(from, to, flags). the .lsv is written somewhere else and then moved
constexpr uintptr_t RVA_MoveReturn = 0x2a3ceca;     // the one move that puts it in the save folder
constexpr uintptr_t RVA_PrepareLoad = 0x2a397a0;    // (manager, error, name)
constexpr uintptr_t RVA_LoadReturn = 0x2f9de72;
constexpr uintptr_t RVA_NotifyState = 0x188432c;    // void(listener, u32 states[2]), every state change goes through it
constexpr uintptr_t RVA_NotifyCall = 0x17ef173;     // the client's call to it

uintptr_t g_base = 0;
Snapshot g_snapshot = nullptr;
Restore g_restore = nullptr;
Log g_log = nullptr;

struct GameStr { union { char buf[16]; const char* ptr; }; uint32_t size, cap; };
std::string Str(GameStr const* s) {
    if (!s || !s->size || s->size > 32767 || s->size > s->cap) return {};
    return std::string(s->cap > 15 ? s->ptr : s->buf, s->size);
}
fs::path Utf8(std::string const& s) { return fs::path(std::u8string(s.begin(), s.end())); }

using WritePackage_t = void(__fastcall*)(void* job);
using MoveFile_t = bool(__fastcall*)(GameStr const* from, GameStr const* to, bool flags);
using PrepareLoad_t = void*(__fastcall*)(uint8_t* manager, uint8_t* error, GameStr const* name);
using NotifyState_t = void(__fastcall*)(void* listener, uint32_t const* states);
WritePackage_t o_WritePackage = nullptr;
MoveFile_t o_MoveFile = nullptr;
PrepareLoad_t o_PrepareLoad = nullptr;
NotifyState_t o_NotifyState = nullptr;

thread_local fs::path* t_written = nullptr;   // set while saving, gets the path of the .lsv

std::mutex g_loadMx;
Records g_loaded;          // the host prepares the load before the client unloads, so keep them until it's running
bool g_loading = false;

// size, write time and header. an old .slotmog from before the save was overwritten shouldn't match
std::string Stamp(fs::path const& lsv) {
    HANDLE f = CreateFileW(lsv.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION fi{}; unsigned char hdr[40]; DWORD got = 0;
    bool ok = GetFileInformationByHandle(f, &fi) && ReadFile(f, hdr, sizeof hdr, &got, nullptr) && got == sizeof hdr;
    CloseHandle(f);
    if (!ok || memcmp(hdr, "LSPK", 4)) return {};
    char s[160];
    int n = snprintf(s, sizeof s, "%lx:%lx:%lx:%lx:", fi.nFileSizeHigh, fi.nFileSizeLow, fi.ftLastWriteTime.dwHighDateTime, fi.ftLastWriteTime.dwLowDateTime);
    for (auto b : hdr) n += snprintf(s + n, sizeof s - n, "%02x", b);
    return s;
}

// "Slotmog 1 <stamp>", then "<uuid> <slot> <hidden> <guid> <name>" per line
void WriteLooks(fs::path const& lsv, Records const& looks) {
    std::string stamp = Stamp(lsv);
    if (stamp.empty()) { g_log("per-save: can't read %ls", lsv.filename().c_str()); return; }
    fs::path path = lsv, tmp;
    path += L".slotmog";
    tmp = path; tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        f << "Slotmog 1 " << stamp << '\n';
        for (auto& r : looks) {
            std::string name = r.name;
            for (auto& c : name) if (c == '\r' || c == '\n') c = ' ';
            f << std::hex << r.uuid[0] << ' ' << r.uuid[1] << std::dec << ' ' << r.slot << ' ' << r.hidden << ' ' << std::quoted(r.templateId) << ' ' << std::quoted(name) << '\n';
        }
        f.close();
        if (!f) { DeleteFileW(tmp.c_str()); g_log("per-save: could not write %ls", tmp.filename().c_str()); return; }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileW(tmp.c_str()); g_log("per-save: could not replace %ls", path.filename().c_str()); return; }
    g_log("per-save: wrote %zu records for %ls", looks.size(), lsv.filename().c_str());
}

bool IsGuid(std::string const& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return false; }
        else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

// all or nothing, half an outfit is worse than none
Records ReadLooks(fs::path const& lsv) {
    if (lsv.empty()) return {};
    fs::path path = lsv;
    path += L".slotmog";
    std::error_code ec;
    if (fs::file_size(path, ec) > 1024 * 1024 || ec) return {};
    std::ifstream f(path, std::ios::binary);
    std::string line, stamp = Stamp(lsv);
    std::getline(f, line);
    if (stamp.empty() || line != "Slotmog 1 " + stamp) { g_log("per-save: %ls belongs to an older save, ignored", path.filename().c_str()); return {}; }
    Records looks;
    while (std::getline(f, line)) {
        if (f.eof()) return {};   // no newline = cut off
        Record r{};
        std::istringstream row(line);
        row >> std::hex >> r.uuid[0] >> r.uuid[1] >> std::dec >> r.slot >> r.hidden >> std::quoted(r.templateId) >> std::quoted(r.name);
        if (!row || !(row >> std::ws).eof() || r.slot < 0 || r.slot >= 19 || (r.hidden ? !r.templateId.empty() : !IsGuid(r.templateId))) return {};
        looks.push_back(std::move(r));
    }
    return looks;
}

// only ...\Savegames\Story\<name>\<name>.lsv
fs::path StorySave(GameStr const* s) {
    fs::path p = Utf8(Str(s)).lexically_normal();
    if (!p.is_absolute() || _wcsicmp(p.extension().c_str(), L".lsv")) return {};
    fs::path story = p.parent_path().parent_path();
    if (_wcsicmp(story.filename().c_str(), L"Story") || _wcsicmp(story.parent_path().filename().c_str(), L"Savegames")) return {};
    return p;
}

void __fastcall hk_WritePackage(void* job) {   // not the game thread
    Records looks; bool have = false;
    try { looks = g_snapshot(); have = true; } catch (...) {}
    fs::path lsv;
    t_written = &lsv;
    o_WritePackage(job);
    t_written = nullptr;
    auto out = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(job) + 0x10);
    if (!have || !out || !out[0x120]) return;   // 0x120 = it worked
    try {
        if (lsv.empty()) g_log("per-save: that wasn't a story save");
        else WriteLooks(lsv, looks);
    } catch (...) { g_log("per-save: writing the looks failed"); }
}

bool __fastcall hk_MoveFile(GameStr const* from, GameStr const* to, bool flags) {
    bool r = o_MoveFile(from, to, flags);
    if (r && t_written && reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_base + RVA_MoveReturn) try { *t_written = StorySave(to); } catch (...) {}
    return r;
}

void* __fastcall hk_PrepareLoad(uint8_t* manager, uint8_t* error, GameStr const* name) {
    void* r = o_PrepareLoad(manager, error, name);
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) != g_base + RVA_LoadReturn || error[4]) return r;
    Records looks;
    try {
        if (auto desc = *reinterpret_cast<uint8_t**>(manager + 0x108)) {
            fs::path lsv = StorySave(reinterpret_cast<GameStr*>(desc + 0x88));
            looks = ReadLooks(lsv);
        }
    } catch (...) { looks.clear(); g_log("per-save: reading the looks failed"); }
    try {
        std::lock_guard<std::mutex> lk(g_loadMx);
        g_loaded = std::move(looks); g_loading = true;
        g_restore(g_loaded, false);
        g_log("per-save: %zu records from the save", g_loaded.size());
    } catch (...) { g_log("per-save: could not restore the looks"); }
    return r;
}

void __fastcall hk_NotifyState(void* listener, uint32_t const* states) {
    const uint32_t to = states[1];   // 7 = menu, 15 = unload, 18 = running
    if (to == 7 || to == 15 || to == 18) {
        try {
            std::lock_guard<std::mutex> lk(g_loadMx);
            if (to == 7) g_loading = false;
            if (to != 18) g_restore(g_loading ? g_loaded : Records{}, true);
            else { g_loading = false; g_loaded.clear(); }
        } catch (...) { g_log("per-save: could not reset the looks"); }
    }
    o_NotifyState(listener, states);
}

// NotifyState is two instructions, too short for minhook. other listeners use it too, so only change the one call
// that's for the client state. the offset in that call is 4 byte aligned, so it can be swapped while the game runs
LONG g_callOriginal = 0, g_callOurs = 0;
bool g_callPatched = false;

bool SwapCall(LONG from, LONG to) {
    auto call = reinterpret_cast<uint8_t*>(g_base + RVA_NotifyCall);
    DWORD old;
    if (*call != 0xe8 || !VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    LONG was = InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(call + 1), to, from);
    VirtualProtect(call + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    return was == from;
}

bool PatchNotifyCall() {
    auto call = reinterpret_cast<uint8_t*>(g_base + RVA_NotifyCall);
    auto jmp = static_cast<uint8_t*>(AllocateBuffer(call));   // minhook's allocator, has to be within 2 GB
    if (!jmp) return false;
    void* target = (void*)&hk_NotifyState;
    memcpy(jmp, "\xff\x25\0\0\0\0", 6);   // jmp [rip+0]
    memcpy(jmp + 6, &target, 8);
    FlushInstructionCache(GetCurrentProcess(), jmp, 14);
    o_NotifyState = reinterpret_cast<NotifyState_t>(g_base + RVA_NotifyState);
    g_callOriginal = (LONG)(reinterpret_cast<uint8_t*>(o_NotifyState) - (call + 5));
    g_callOurs = (LONG)(jmp - (call + 5));
    g_callPatched = SwapCall(g_callOriginal, g_callOurs);
    if (!g_callPatched) FreeBuffer(jmp);
    return g_callPatched;
}

}

bool Install(uintptr_t base, Snapshot snapshot, Restore restore, Log log) {
    g_base = base; g_snapshot = snapshot; g_restore = restore; g_log = log;
    return MH_CreateHook((void*)(base + RVA_WritePackage), (void*)&hk_WritePackage, (void**)&o_WritePackage) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_MoveFile), (void*)&hk_MoveFile, (void**)&o_MoveFile) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_PrepareLoad), (void*)&hk_PrepareLoad, (void**)&o_PrepareLoad) == MH_OK &&
           PatchNotifyCall();
}

bool DisableSessionHook() {
    if (g_callPatched && !SwapCall(g_callOurs, g_callOriginal)) return false;
    g_callPatched = false;
    return true;
}

}
