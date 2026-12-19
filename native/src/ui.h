// imgui panel. game thread fills model and drains actions, render thread the other way around
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace ui {

struct Slot { int slot = -1; std::string item; std::string look; bool hasItem = false; bool hasLook = false; bool canHide = false; bool hidden = false; };
struct Candidate { int slot = -1; std::string guid; std::string name; bool weapon = false; uint32_t weaponFlags = 0; bool shield = false; };
struct Model {
    bool open = false;          // inventory open
    uint64_t chr = 0;
    std::string charName;
    std::vector<Slot> slots;
    std::vector<Candidate> cands;
};
// Preview/Choose: guid = item uuid, item = handle (0 = look it up)
struct Action { enum Kind { Set, Clear, Hide, Show, Preview, Choose, RemoveDye }; uint64_t chr = 0; int slot = -1; Kind kind = Set; std::string guid; std::string name; uint64_t item = 0; };

extern std::mutex mx;
extern std::vector<Action> actions;
// see ui.cpp
bool Fits(int slot, Candidate const& c, bool slotHasItem);
#ifndef SLOTMOG_RELEASE
extern Model model;
extern bool expanded;
struct PickRequest { uint64_t chr = 0; int slot = -1; };
extern PickRequest pickRequest;

using LogFn = void (*)(const char*, ...);
bool Install(LogFn log, std::wstring const& dir);   // MinHook first, caller enables
void Shutdown();                                     // hooks off first
#endif

}
