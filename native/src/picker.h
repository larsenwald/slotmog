#pragma once
// Choose Appearance in the game's equipment pop-out. Hover previews, click applies (doesn't equip),
// Esc or clicking away cancels. All UI thread.

#include <cstdint>

namespace picker
{

struct Callbacks
{
    // UI thread. nullptr preview = clear
    void (*preview)(uint64_t characterHandle, int slot, const char* itemUuid);
    void (*choose)(uint64_t characterHandle, int slot, const char* itemUuid);
    bool (*allowed)(uint64_t characterHandle, int slot, const char* itemUuid);
    bool (*hasLook)(uint64_t characterHandle, int slot);
};

using Logger = void (*)(const char*, ...);
bool Install(const Callbacks&, Logger);                                   // MinHook has to be initialised, caller enables hooks. false = feature off
void Open(uint64_t characterHandle, const char* characterUuid, int slot); // any thread
bool Active();
bool Usable();                                   // installed and the property check didn't fail
void DevVisibility(const char* name, int value); // dev, -1 clears
void DevReadProperty(uintptr_t dpStaticVa, const char* name, int size);
void Update(uint8_t* widgetManager); // probe build calls this too

}
