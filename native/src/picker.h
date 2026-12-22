#pragma once
// Choose Appearance in the game's equipment pop-out. Hover previews, click applies (doesn't equip),
// Esc or clicking away cancels. All UI thread.

#include <cstdint>

namespace picker
{

enum SlotState
{
    SlotNormal = 0,
    SlotLook = 1,
    SlotHidden = 2
};
// gear, or dyes for the current look ("Choose Dye"). Callbacks use the mode it was opened with
enum Mode
{
    ModeLook = 0,
    ModeDye = 1
};

struct Callbacks
{
    // Called from the UI thread with handle (0 if unknown) and uuid. nullptr preview = clear.
    // Prefer the handle, camp chest items aren't in the party.
    void (*preview)(uint64_t characterHandle, int slot, uint64_t itemHandle, const char* itemUuid);
    void (*choose)(uint64_t characterHandle, int slot, uint64_t itemHandle, const char* itemUuid);
    bool (*allowed)(uint64_t characterHandle, int slot, uint64_t itemHandle, const char* itemUuid);
    // SlotNormal = none, SlotLook = mirror, SlotHidden = closed eye
    int (*slotState)(uint64_t characterHandle, int slot);
    // name for the badge label. false = no look
    bool (*lookName)(uint64_t characterHandle, int slot, char* out, size_t size);
    // name for the cell label
    bool (*itemName)(uint64_t itemHandle, const char* itemUuid, char* out, size_t size);
    // what you'd get from picking this. same result = only shown once
    bool (*itemLook)(uint64_t characterHandle, int slot, uint64_t itemHandle, const char* itemUuid, char* out, size_t size);
};

using Logger = void (*)(const char*, ...);
bool Install(const Callbacks&, Logger);                                                        // MinHook has to be initialised, caller enables hooks. false = feature off
void Open(uint64_t characterHandle, const char* characterUuid, int slot, int mode = ModeLook); // any thread
bool Active();
unsigned SessionCount();                         // changes when a new one opens
bool Usable();                                   // installed and the property check didn't fail
bool SheetShows(const char* characterUuid);      // sheet open on this character
void DevVisibility(const char* name, int value); // dev, -1 clears
void DevReadProperty(uintptr_t dpStaticVa, const char* name, int size);
void DevTree(const char* name, int depth); // dev
void DevCmdLog();                          // dev, logs every command
void Update(uint8_t* widgetManager);
// dev hot reload: take all our stuff out of the UI. waits up to timeoutMs, true if done
bool Shutdown(unsigned timeoutMs); // probe build calls this too
// controller: slot VM + player VM when the menu opens on an empty slot. UI thread
bool ControllerEmptySlot(void* widget, void* source, void** slotVm, void** player);

}
