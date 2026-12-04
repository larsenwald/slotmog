// find out when the game saves and loads
#include <windows.h>
#include <cstdint>
#include <string>
#include "MinHook.h"
#include "save_looks.h"

namespace save_looks {
namespace {

constexpr uintptr_t RVA_WritePackage = 0x2a3d1c0;   // void(job*), on a worker thread
constexpr uintptr_t RVA_MoveFile = 0x416ae10;       // bool(from, to, flags). the .lsv is written somewhere else and then moved
constexpr uintptr_t RVA_PrepareLoad = 0x2a397a0;    // (manager, error, name)

uintptr_t g_base = 0;
Log g_log = nullptr;

struct GameStr { union { char buf[16]; const char* ptr; }; uint32_t size, cap; };
std::string Str(GameStr const* s) {
    if (!s || !s->size || s->size > 32767 || s->size > s->cap) return {};
    return std::string(s->cap > 15 ? s->ptr : s->buf, s->size);
}

using WritePackage_t = void(__fastcall*)(void* job);
using MoveFile_t = bool(__fastcall*)(GameStr const* from, GameStr const* to, bool flags);
using PrepareLoad_t = void*(__fastcall*)(uint8_t* manager, uint8_t* error, GameStr const* name);
WritePackage_t o_WritePackage = nullptr;
MoveFile_t o_MoveFile = nullptr;
PrepareLoad_t o_PrepareLoad = nullptr;
thread_local bool t_saving = false;

void __fastcall hk_WritePackage(void* job) {
    t_saving = true;
    o_WritePackage(job);
    t_saving = false;
    auto out = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(job) + 0x10);
    g_log("save: done, ok %d", out ? out[0x120] : -1);
}

bool __fastcall hk_MoveFile(GameStr const* from, GameStr const* to, bool flags) {
    bool r = o_MoveFile(from, to, flags);
    if (t_saving) g_log("save: %s -> %s", Str(from).c_str(), Str(to).c_str());
    return r;
}

void* __fastcall hk_PrepareLoad(uint8_t* manager, uint8_t* error, GameStr const* name) {
    void* r = o_PrepareLoad(manager, error, name);
    g_log("load: %s, error %d", Str(name).c_str(), error[4]);
    return r;
}

}

bool Install(uintptr_t base, Log log) {
    g_base = base; g_log = log;
    return MH_CreateHook((void*)(base + RVA_WritePackage), (void*)&hk_WritePackage, (void**)&o_WritePackage) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_MoveFile), (void*)&hk_MoveFile, (void**)&o_MoveFile) == MH_OK &&
           MH_CreateHook((void*)(base + RVA_PrepareLoad), (void*)&hk_PrepareLoad, (void**)&o_PrepareLoad) == MH_OK;
}

}
