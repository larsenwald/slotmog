// imgui panel. game thread fills model and drains actions, render thread the other way around
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace ui {

struct Slot { int slot = -1; std::string item; std::string look; bool hasItem = false; bool hasLook = false; bool canHide = false; bool hidden = false; };
struct Candidate { int slot = -1; std::string guid; std::string name; bool weapon = false; uint32_t props = 0; };   // props: WeaponFlags
struct Model {
    bool open = false;          // inventory open
    uint64_t chr = 0;
    std::string charName;
    std::vector<Slot> slots;
    std::vector<Candidate> cands;
};
struct Action { enum Kind { Set, Clear, Hide, Show }; uint64_t chr = 0; int slot = -1; Kind kind = Set; std::string guid; std::string name; };

extern std::mutex mx;            // guards model, actions, expanded
extern Model model;
extern std::vector<Action> actions;
extern bool expanded;
extern int pickRequest;           // slot whose appearance list should open (from the context menu), -1 none

using LogFn = void (*)(const char*, ...);
bool Install(LogFn log, std::wstring const& dir);   // MinHook first, caller enables
void Shutdown();                                     // hooks off first

}
