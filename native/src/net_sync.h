#pragma once

#include <cstdint>
#include <string>
#include "save_looks.h"

// co-op. host's list wins, everyone with the mod mirrors it. no mod = you just see normal gear.
namespace net_sync
{

struct Callbacks {
	void (*log)(const char *, ...);
};

bool Install(uintptr_t base, Callbacks const &cb); // call before MH_EnableHook
void Shutdown();                                   // dev unload only

}
