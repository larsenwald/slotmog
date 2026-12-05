// looks per save. every <name>.lsv gets a <name>.lsv.slotmog next to it
#include <windows.h>
#include <intrin.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>
#include "MinHook.h"
#include "save_looks.h"

namespace save_looks {
namespace {
namespace fs = std::filesystem;

constexpr uintptr_t RVA_WritePackage = 0x2a3d1c0;   // void(job*), on a worker thread
constexpr uintptr_t RVA_MoveFile = 0x416ae10;       // bool(from, to, flags). the .lsv is written somewhere else and then moved
constexpr uintptr_t RVA_MoveReturn = 0x2a3ceca;     // the one move that puts it in the save folder
constexpr uintptr_t RVA_PrepareLoad = 0x2a397a0;    // (manager, error, name)
constexpr uintptr_t RVA_LoadReturn = 0x2f9de72;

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
WritePackage_t o_WritePackage = nullptr;
MoveFile_t o_MoveFile = nullptr;
PrepareLoad_t o_PrepareLoad = nullptr;
thread_local fs::path* t_written = nullptr;   // set while saving, gets the path of the .lsv

// "<uuid> <slot> <hidden> <guid> <name>" per line
void WriteLooks(fs::path const& lsv, Records const& looks) {
    fs::path path = lsv;
    path += L".slotmog";
    std::ofstream f(path, std::ios::binary);
    for (auto& r : looks)
        f << std::hex << r.uuid[0] << ' ' << r.uuid[1] << std::dec << ' ' << r.slot << ' ' << r.hidden << ' ' << std::quoted(r.templateId) << ' ' << std::quoted(r.name) << '\n';
    g_log("per-save: wrote %zu records for %ls", looks.size(), lsv.filename().c_str());
}

Records ReadLooks(fs::path const& lsv) {
    fs::path path = lsv;
    path += L".slotmog";
    std::ifstream f(path, std::ios::binary);
    Records looks; Record r{};
    while (f >> std::hex >> r.uuid[0] >> r.uuid[1] >> std::dec >> r.slot >> r.hidden >> std::quoted(r.templateId) >> std::quoted(r.name)) looks.push_back(r);
    return looks;
}

void __fastcall hk_WritePackage(void* job) {   // not the game thread
    Records looks = g_snapshot();
    fs::path lsv;
    t_written = &lsv;
    o_WritePackage(job);
    t_written = nullptr;
    auto out = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(job) + 0x10);
    if (out && out[0x120] && !lsv.empty()) WriteLooks(lsv, looks);   // 0x120 = it worked
}

bool __fastcall hk_MoveFile(GameStr const* from, GameStr const* to, bool flags) {
    bool r = o_MoveFile(from, to, flags);
    if (r && t_written && reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_base + RVA_MoveReturn) *t_written = Utf8(Str(to));
    return r;
}

void* __fastcall hk_PrepareLoad(uint8_t* manager, uint8_t* error, GameStr const* name) {
    void* r = o_PrepareLoad(manager, error, name);
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) != g_base + RVA_LoadReturn || error[4]) return r;
    if (auto desc = *reinterpret_cast<uint8_t**>(manager + 0x108)) {
        Records looks = ReadLooks(Utf8(Str(reinterpret_cast<GameStr*>(desc + 0x88))));
        g_log("per-save: %zu records from the save", looks.size());
        if (!looks.empty()) g_restore(looks);
    }
    return r;
}

}

bool Install(uintptr_t base, Snapshot snapshot, Restore restore, Log log) {
    g_base = base; g_snapshot = snapshot; g_restore = restore; g_log = log;
    return MH_CreateHook((void*)(base + RVA_WritePackage), (void*)&hk_WritePackage, (void**)&o_WritePackage) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_MoveFile), (void*)&hk_MoveFile, (void**)&o_MoveFile) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_PrepareLoad), (void*)&hk_PrepareLoad, (void**)&o_PrepareLoad) == MH_OK;
}

}
