#pragma once

#include <cstdint>
#include <string>
#include "save_looks.h"

// co-op. host's list wins, everyone with the mod mirrors it. no mod = you just see normal gear.
namespace net_sync
{

struct Callbacks {
	save_looks::Records (*snapshot)();
	void (*applyFull)(save_looks::Records const &); // peer: overwrite ours
	void (*log)(const char *, ...);
};

bool Install(uintptr_t base, Callbacks const &cb); // call before MH_EnableHook
void Shutdown();                                   // dev unload only

// every frame on the game thread. rev = bump when the list changes, worldChanged = loaded a save or a new level
void Tick(uint32_t rev, bool worldChanged);

bool IsRemoteClient(); // joined a host that has the mod

}
