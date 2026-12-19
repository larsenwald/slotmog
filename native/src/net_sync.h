#pragma once

#include <cstdint>
#include <array>
#include <string>
#include <vector>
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

using Uuids = std::vector<std::array<uint64_t, 2>>;

struct Callbacks {
	save_looks::Records (*snapshot)();
	void (*applyFull)(save_looks::Records const &); // peer: overwrite ours
	bool (*applyOp)(Op const &, int fromPeer);      // host: edit from a peer. false = refused, peer gets the list again
	Uuids (*editableBy)(int peer);                  // host: who this peer can dress
	void (*applyEditable)(Uuids const &);           // peer: who we can dress
	void (*log)(const char *, ...);
};

bool Install(Callbacks const &cb, std::wstring const &dir); // call before MH_EnableHook
void Shutdown();                                            // dev unload or failed start

// every frame on the game thread. rev = bump when the list changes, worldChanged = loaded a save or a new level
void Tick(uint32_t rev, bool worldChanged);

bool IsRemoteClient();
std::vector<int> JoinedPeers(); // host: other active players in join order
void SendOp(Op const &op);

}
