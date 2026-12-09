#pragma once

#include <cstdint>
#include <string>
#include "save_looks.h"

// co-op. host's list wins, everyone with the mod mirrors it. no mod = you just see normal gear.
// peers send edits to the host and the host sends the list back out
namespace net_sync
{

struct Op {
	enum Kind : uint8_t { Clear = 0,
	                      Set = 1,
	                      Hide = 2,
	                      Show = 3 };
	uint64_t uuid[2];
	int slot;
	Kind kind;
	std::string templateId;
	std::string name;
};

struct Callbacks {
	save_looks::Records (*snapshot)();
	void (*applyFull)(save_looks::Records const &); // peer: overwrite ours
	void (*applyOp)(Op const &, int fromPeer);      // host: a peer's edit
	void (*log)(const char *, ...);
};

bool Install(uintptr_t base, Callbacks const &cb, std::wstring const &dir); // call before MH_EnableHook
void Shutdown();                                                            // dev unload only

// every frame on the game thread. rev = bump when the list changes, worldChanged = loaded a save or a new level
void Tick(uint32_t rev, bool worldChanged);

bool IsRemoteClient(); // joined a host that has the mod
void SendOp(Op const &op);

}
