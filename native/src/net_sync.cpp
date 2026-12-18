// co-op sync. works like Script Extender does it: extra message type + extra protocol on each peer, and a marker
// in the join message so we know who has the mod.
//
// IMPORTANT: a game without slotmog crashes if it gets our message. never send to a peer that hasn't shown the
// marker, and peers wait for the host's hello.
#include <windows.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "MinHook.h"
#include "net_sync.h"
#include <map>
#include "game_addresses.h"

namespace net_sync
{
namespace
{

// offsets for 4.1.1.7854485
using game_addresses::Address;
using game_addresses::Get;
using AddressId = game_addresses::Id;
constexpr size_t OFF_Factory = 0x238;     // AbstractPeer: Registry*
constexpr size_t OFF_Protocols = 0x330;   // AbstractPeer: list of Handler* { data, u32 cap, u32 count }
constexpr size_t OFF_HostPeerId = 0x418;  // host's peer id
constexpr size_t OFF_ConnectBuild = 0x40; // ClientConnectMessage: STDString Build
constexpr size_t OFF_ActivePeers = 0x6d8; // ActivePeerIds, only filled once the join is done
constexpr int VT_SendSingle = 24;         // AbstractPeer::SendMessageSinglePeer(peerId, msg)
constexpr uint32_t MsgId = 399;           // vanilla stops at 325, SE uses 400
constexpr uint32_t MsgClientConnect = 6;
constexpr uint32_t Magic = 0x31474d53; // "SMG1"
constexpr uint32_t MaxPayload = 1u << 20;
constexpr char Marker[] = " Slotmog_1_";

Callbacks g_cb{};
char g_suffix[32]; // marker + nonce, so we can spot our own local connection

void *GAlloc(size_t n)
{
	auto get = Get<void *(*)()>(AddressId::NetGetAllocator);
	auto alloc = Get<void *(*)(void *, size_t, int, int, uint64_t)>(AddressId::NetAlloc);
	return alloc(get(), n, 2, 0, 8);
}
void GFree(void *p)
{
	auto get = Get<void *(*)()>(AddressId::NetGetAllocator);
	Get<void (*)(void *, void *)>(AddressId::NetFree)(get(), p);
}

struct GameStr {
	union {
		char buf[16];
		char *ptr;
	};
	uint32_t size;
	uint32_t cap;
};
const char *strData(GameStr const &s)
{
	return s.cap > 15 ? s.ptr : s.buf;
}

// pool take 0x40399c0, pool return 0x4039a80
struct GameList {
	void **data;
	uint32_t cap, count;
};

void enlarge(GameList &list, uint32_t cap)
{
	const auto data = static_cast<void **>(GAlloc(cap * sizeof(void *)));
	memset(data, 0, cap * sizeof(void *));
	if (list.count) memcpy(data, list.data, list.count * sizeof(void *));
	void **old = list.data;
	list.data = data;
	list.cap = cap;
	if (old) GFree(old);
}

// +8 set = writing. slot 1 writes bytes, slot 2 reads
bool isWriting(void *stream)
{
	return *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(stream) + 8) != 0;
}
void transfer(void *stream, void *data, uint64_t size)
{
	using Transfer_t = void(__fastcall *)(void *stream, void *data, uint64_t size);
	(*static_cast<Transfer_t **>(stream))[isWriting(stream) ? 1 : 2](stream, data, size);
}

// 0x20 bytes of game stuff first, then our text
struct TextMessage {
	void *const *table;
	uint32_t id;
	uint32_t delivery[2]; // copied from the join message (reliable, ordered)
	uint32_t channel;
	uint64_t received[2]; // game fills this in
	std::string payload;
	bool valid;
};
static_assert(offsetof(TextMessage, payload) == 0x28, "game reads this");
uint32_t idOf(void *msg)
{
	return static_cast<TextMessage *>(msg)->id;
}

TextMessage *newText();

void *__fastcall textDelete(TextMessage *m, uint32_t flags)
{
	if (flags & 1)
		delete m;
	else
		m->~TextMessage();
	return m;
}
// Magic, length, text
void __fastcall textTransfer(TextMessage *m, void *stream)
{
	const bool writing = isWriting(stream);
	uint32_t magic = Magic, length = writing ? (uint32_t)m->payload.size() : 0;
	if (!writing) {
		magic = 0;
		m->valid = false;
	}
	transfer(stream, &magic, sizeof magic);
	transfer(stream, &length, sizeof length);
	if (!writing) {
		if (magic != Magic || length > MaxPayload) {
			m->payload.clear();
			return;
		}
		m->payload.resize(length);
	}
	if (length) transfer(stream, m->payload.data(), length);
	if (!writing) m->valid = true;
}
void __fastcall textIdle(TextMessage *) {}
TextMessage *__fastcall TextAnother(TextMessage *)
{
	return newText();
}
void __fastcall textRecycle(TextMessage *m)
{
	m->payload.clear();
	m->valid = false;
}

void *const kTextTable[] = {(void *)&textDelete, (void *)&textTransfer, (void *)&textIdle, (void *)&TextAnother, (void *)&textRecycle};
TextMessage *newText()
{
	return new TextMessage{kTextTable, MsgId, {4, 1}, 0, {}, {}, false};
}

// pool for one message id. ring of idle ones (first = next, -1 = empty) plus the ones in use
struct Pool {
	TextMessage *model; // cloned when we run out
	uint64_t growBy;
	GameList idle;
	int32_t first, next;
	GameList used;
};
static_assert(offsetof(Pool, first) == 0x20 && offsetof(Pool, used) == 0x28 && sizeof(Pool) == 0x38, "pool layout");

struct Registry {
	void *table;
	GameList pools;
	uint64_t unused;
	CRITICAL_SECTION lock;
};
static_assert(offsetof(Registry, lock) == 0x20, "registry layout");
Pool *poolOf(Registry *r, uint32_t id)
{
	return id < r->pools.count && r->pools.data ? static_cast<Pool *>(r->pools.data[id]) : nullptr;
}

struct Packet {
	bool toServerSide;
	int peer;
	std::string bytes;
}; // toServerSide = sent by our server peer
std::mutex g_mx;
std::vector<Packet> g_outbox;    // network thread drains
std::vector<Packet> g_inbox;     // game thread drains
std::set<int> g_peers;           // host: who has slotmog
std::vector<int> g_joined;       // host: last ActivePeerIds minus our own connection
int g_localPeer = -1;            // host: our own connection
std::set<int> g_wantFull;        // host: who needs the full list
bool g_hostReady = false;        // peer: host has slotmog
uint32_t g_sentRev = 0xffffffff; // host: last rev we sent
std::atomic<bool> g_disabled{false};
std::set<void *> g_hookedPeers;
void **g_ccSlot = nullptr;
void *o_CCSerialize = nullptr;

int peerOf(void *context)
{
	return *reinterpret_cast<int32_t *>(context) >> 16;
}

void receive(bool server, int peer, std::string const &bytes)
{
	if (bytes.empty()) return;
	std::lock_guard<std::mutex> lk(g_mx);
	if (server) {
		if (!g_peers.count(peer)) {
			g_cb.log("net: peer %d never said hello", peer);
			return;
		}
		if (bytes[0] == 'R') {
			g_wantFull.insert(peer);
			return;
		}
	} else if (bytes[0] == 'H') {
		if (!g_hostReady) g_cb.log("net: host has mod");
		g_hostReady = true;
		g_outbox.push_back({false, 0, "R"});
		return;
	}
	g_inbox.push_back({server, peer, bytes});
}

void onClientConnect(int peer, void *msg)
{
	auto &build = *reinterpret_cast<GameStr *>(reinterpret_cast<uint8_t *>(msg) + OFF_ConnectBuild);
	std::string b(strData(build), build.size);
	std::lock_guard<std::mutex> lk(g_mx);
	g_peers.erase(peer);
	g_wantFull.erase(peer);
	std::erase_if(g_outbox, [&](Packet const &p) { return p.toServerSide && p.peer == peer; });
	auto at = b.find(Marker);
	if (at == std::string::npos) {
		g_cb.log("net: peer %d joined, no mod", peer);
		return;
	}
	if (b.find(g_suffix) != std::string::npos) {
		g_localPeer = peer;
		return;
	} // that's us
	g_peers.insert(peer);
	g_outbox.push_back({true, peer, "H"});
	g_cb.log("net: peer %d joined, has mod", peer);
}

// handlers see every message on the peer, so one per connection
struct Handler {
	void *const *table;
	void *peer;
	bool server;
};

void *__fastcall handlerDelete(Handler *h, uint32_t flags)
{
	if (flags & 1) delete h;
	return h;
}
int __fastcall handlerMessage(Handler *h, void *, void *context, void *msg)
{
	if (idOf(msg) == MsgId) {
		auto text = static_cast<TextMessage *>(msg);
		if (text->valid) receive(h->server, h->server ? peerOf(context) : 0, text->payload);
		return 1; // ours
	}
	if (h->server && idOf(msg) == MsgClientConnect) onClientConnect(peerOf(context), msg);
	return 0; // pass everything else on
}
int __fastcall handlerUpdate(Handler *, void *)
{
	return 1;
}
void __fastcall handlerIdle(Handler *) {}

void *const kHandlerTable[] = {
    (void *)&handlerDelete, (void *)&handlerMessage,
    (void *)&handlerUpdate, (void *)&handlerUpdate,                  // pre/post update
    (void *)&handlerIdle, (void *)&handlerIdle, (void *)&handlerIdle // add, remove, reset
};

// network thread, has to be done before the peer runs its protocols
bool registerMessage(Registry *r)
{
	bool ours = true;
	EnterCriticalSection(&r->lock);
	if (r->pools.cap <= MsgId) enlarge(r->pools, MsgId + 1);
	while (r->pools.count <= MsgId) r->pools.data[r->pools.count++] = nullptr; // count ends at 400, SE adds 400 after us
	if (Pool *pool = poolOf(r, MsgId)) {
		if (pool->model->table != kTextTable) {
#ifdef SLOTMOG_RELEASE
			ours = false; // some other mod has this id
#else
			pool->model = newText(); // leftover from an unloaded dev build
			pool->idle.count = pool->used.count = 0;
			pool->first = -1;
			pool->next = 0;
#endif
		}
	} else {
		pool = static_cast<Pool *>(GAlloc(sizeof(Pool)));
		*pool = {};
		pool->model = newText();
		pool->growBy = 1;
		pool->first = -1;
		r->pools.data[MsgId] = pool;
	}
	LeaveCriticalSection(&r->lock);
	return ours;
}

int ourProtocolIndex(uint8_t *peer)
{
	auto buf = *reinterpret_cast<Handler ***>(peer + OFF_Protocols);
	uint32_t size = *reinterpret_cast<uint32_t *>(peer + OFF_Protocols + 12);
	for (uint32_t i = 0; i < size; i++)
		if (buf[i] && buf[i]->table == kHandlerTable) return (int)i;
	return -1;
}
bool hasOurProtocol(uint8_t *peer)
{
	return ourProtocolIndex(peer) >= 0;
}

// We need to be first or SE eats the join message. Last one to insert wins and the release dll loads before SE,
// so keep taking the front back.
void keepProtocolFirst(uint8_t *peer)
{
	int at = ourProtocolIndex(peer);
	if (at <= 0) return;
	auto buf = *reinterpret_cast<Handler ***>(peer + OFF_Protocols);
	Handler *ours = buf[at];
	memmove(buf + 1, buf, at * sizeof(void *));
	buf[0] = ours;
	static int logged = 0; // don't spam the log if another mod is fighting us for it
	if (logged < 8 && ++logged) g_cb.log("net: moved ahead of %d other protocol%s", at, at == 1 ? "" : "s");
}

void addProtocol(uint8_t *peer, bool server)
{
	auto &buf = *reinterpret_cast<Handler ***>(peer + OFF_Protocols);
	auto &cap = *reinterpret_cast<uint32_t *>(peer + OFF_Protocols + 8);
	auto &size = *reinterpret_cast<uint32_t *>(peer + OFF_Protocols + 12);
	if (size == cap) {
		uint32_t ncap = cap ? cap * 2 : 8;
		auto nb = static_cast<Handler **>(GAlloc(ncap * sizeof(void *)));
		memcpy(nb, buf, size * sizeof(void *));
		auto old = buf;
		buf = nb;
		cap = ncap;
		if (old) GFree(old);
	}
	auto p = new Handler{kHandlerTable, peer, server};
	memmove(buf + 1, buf, size * sizeof(void *)); // front, need to see joins
	buf[0] = p;
	size++;
}

void removeProtocolSEH(uint8_t *peer)
{
	__try {
		auto vt = *reinterpret_cast<uintptr_t *>(peer);
		if (vt != Address(AddressId::NetGameClientVTable) && vt != Address(AddressId::NetGameServerVTable)) return;
		auto buf = *reinterpret_cast<Handler ***>(peer + OFF_Protocols);
		auto &size = *reinterpret_cast<uint32_t *>(peer + OFF_Protocols + 12);
		for (uint32_t i = 0; i < size; i++)
			if (buf[i] && buf[i]->table == kHandlerTable) {
				memmove(buf + i, buf + i + 1, (size - i - 1) * sizeof(void *));
				size--;
				i--;
			}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

// grab one from the pool. game returns it after sending
TextMessage *takeText(Registry *r)
{
	TextMessage *m = nullptr;
	EnterCriticalSection(&r->lock);
	if (Pool *pool = poolOf(r, MsgId)) {
		if (pool->idle.count) {
			m = static_cast<TextMessage *>(pool->idle.data[pool->first]);
			pool->first = (pool->first + 1) % (int32_t)pool->idle.cap;
			if (--pool->idle.count == 0) {
				pool->first = -1;
				pool->next = 0;
			}
		} else {
			m = newText();
		}
		if (pool->used.count == pool->used.cap) enlarge(pool->used, pool->used.cap ? pool->used.cap * 2 : 4);
		pool->used.data[pool->used.count++] = m;
	}
	LeaveCriticalSection(&r->lock);
	return m;
}

void send(uint8_t *peer, int to, std::string const &bytes)
{
	auto f = *reinterpret_cast<Registry **>(peer + OFF_Factory);
	TextMessage *m = takeText(f);
	if (!m) {
		g_cb.log("net: no message to send");
		return;
	}
	m->payload = bytes;
	m->valid = true;
	using Send_t = void(__fastcall *)(void *peer, int peerId, void *msg);
	(*reinterpret_cast<Send_t **>(peer))[VT_SendSingle](peer, to, m);
}

// Array<int32> { buf, u32 cap, u32 size }
bool hasPeer(uint8_t *arr, int id)
{
	auto buf = *reinterpret_cast<int32_t **>(arr);
	uint32_t size = *reinterpret_cast<uint32_t *>(arr + 12);
	for (uint32_t i = 0; i < size && buf; i++)
		if (buf[i] == id) return true;
	return false;
}

void peerWork(uint8_t *peer)
{
	auto vt = *reinterpret_cast<uintptr_t *>(peer);
	bool server = vt == Address(AddressId::NetGameServerVTable);
	if (!server && vt != Address(AddressId::NetGameClientVTable)) return;
	auto f = *reinterpret_cast<Registry **>(peer + OFF_Factory);
	if (!f || f->pools.count <= MsgClientConnect) return;       // not ready
	if (server && *reinterpret_cast<uint8_t *>(peer + 0x2a2)) { // our server is up so we're the host
		std::lock_guard<std::mutex> lk(g_mx);
		if (g_hostReady) {
			g_cb.log("net: hosting our own game now");
			g_hostReady = false;
		}
	}
	if (!poolOf(f, MsgId) || !hasOurProtocol(peer)) {
		if (!registerMessage(f)) {
			g_disabled = true;
			g_cb.log("net: message id %u already used, sync off", MsgId);
			return;
		}
		if (!hasOurProtocol(peer)) addProtocol(peer, server);
		{
			std::lock_guard<std::mutex> lk(g_mx);
			g_hookedPeers.insert(peer);
		}
		g_cb.log("net: ready on the %s connection", server ? "host" : "player");
	}
	keepProtocolFirst(peer);
	if (server) {
		auto arr = peer + OFF_ActivePeers;
		auto buf = *reinterpret_cast<int32_t **>(arr);
		uint32_t size = *reinterpret_cast<uint32_t *>(arr + 12);
		std::vector<int> joined;
		for (uint32_t i = 0; i < size && i < 64 && buf; i++)
			if (buf[i] != g_localPeer && buf[i] > 1) joined.push_back(buf[i]); // 1 = host's own
		std::sort(joined.begin(), joined.end());
		std::lock_guard<std::mutex> lk(g_mx);
		g_joined.swap(joined);
	}
	std::vector<Packet> out;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		if (g_outbox.empty()) return;
		std::vector<Packet> keep;
		for (auto &p : g_outbox) {
			if (p.toServerSide != server) {
				keep.push_back(std::move(p));
				continue;
			}
			if (server) {
				// Only send to active peers. Joining ones have to wait, ones that left never come back as active.
				// If an id gets reused we see the join message first and clear the old entry there.
				if (!g_peers.count(p.peer)) continue;
				if (!hasPeer(peer + OFF_ActivePeers, p.peer)) {
					keep.push_back(std::move(p));
					continue;
				}
			}
			out.push_back(std::move(p));
		}
		g_outbox.swap(keep);
	}
	int host = server ? 0 : *reinterpret_cast<int32_t *>(peer + OFF_HostPeerId);
	for (auto &p : out) send(peer, server ? p.peer : host, p.bytes);
}

bool peerWorkSEH(uint8_t *peer)
{
	__try {
		peerWork(peer);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

using PeerPreUpdate_t = void(__fastcall *)(uint8_t *peer, void *time);
PeerPreUpdate_t o_PeerPreUpdate = nullptr;
void __fastcall hk_PeerPreUpdate(uint8_t *peer, void *time)
{
	if (!g_disabled && !peerWorkSEH(peer)) {
		g_disabled = true;
		g_cb.log("net: crashed, sync off");
	}
	o_PeerPreUpdate(peer, time);
}

// tack our marker onto the build string when joining
using CCSerialize_t = void(__fastcall *)(void *msg, void *stream);
void appendMarker(GameStr &s)
{
	if (strstr(strData(s), Marker)) return;
	size_t add = strlen(g_suffix), need = s.size + add;
	if (need <= s.cap) {
		memcpy(const_cast<char *>(strData(s)) + s.size, g_suffix, add + 1);
	} else {
		auto nb = static_cast<char *>(GAlloc(need + 1));
		memcpy(nb, strData(s), s.size);
		memcpy(nb + s.size, g_suffix, add + 1);
		if (s.cap > 15) GFree(s.ptr);
		s.ptr = nb;
		s.cap = (uint32_t)need;
	}
	s.size = (uint32_t)need;
}
bool appendMarkerSEH(void *msg)
{
	__try {
		appendMarker(*reinterpret_cast<GameStr *>(reinterpret_cast<uint8_t *>(msg) + OFF_ConnectBuild));
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}
void __fastcall hk_CCSerialize(void *msg, void *stream)
{
	if (isWriting(stream) && !g_disabled) {
		{
			std::lock_guard<std::mutex> lk(g_mx); // new connection, need a new hello
			if (g_hostReady) g_cb.log("net: new connection");
			g_hostReady = false;
		}
		if (!appendMarkerSEH(msg)) g_cb.log("net: no room in the join message");
	}
	reinterpret_cast<CCSerialize_t>(o_CCSerialize)(msg, stream);
}

std::string clean(std::string s)
{
	for (auto &c : s)
		if (c == '\t' || c == '\n' || c == '\r') c = ' ';
	return s;
}
std::string line(uint64_t a, uint64_t b, int slot, int flag, std::string const &tmpl, std::string const &name)
{
	char head[96];
	snprintf(head, sizeof head, "%016llx %016llx %d %d ", (unsigned long long)a, (unsigned long long)b, slot, flag);
	return head + (tmpl.empty() ? std::string("-") : clean(tmpl)) + "\t" + clean(name) + "\n";
}
bool parseLine(std::string const &line, uint64_t &a, uint64_t &b, int &slot, int &flag, std::string &tmpl, std::string &name)
{
	unsigned long long x, y;
	char t[128] = {};
	if (sscanf(line.c_str(), "%llx %llx %d %d %127s", &x, &y, &slot, &flag, t) != 5) return false;
	a = x;
	b = y;
	tmpl = strcmp(t, "-") ? t : "";
	auto tab = line.find('\t');
	name = tab == std::string::npos ? "" : line.substr(tab + 1);
	return slot >= 0 && slot < 64;
}
template <class F>
void forLines(std::string const &bytes, F f)
{
	size_t at = bytes.find('\n');
	while (at != std::string::npos && at + 1 < bytes.size()) {
		size_t end = bytes.find('\n', at + 1);
		if (end == std::string::npos) end = bytes.size();
		f(bytes.substr(at + 1, end - at - 1));
		at = end;
	}
}
std::string fullPayload()
{
	std::string s = "F\n";
	for (auto const &r : g_cb.snapshot()) s += line(r.uuid[0], r.uuid[1], r.slot, r.hidden ? 1 : 0, r.templateId, r.name);
	return s;
}
// one "M <uuid>" per character this peer can dress
std::string editableLines(int peer)
{
	std::string s;
	char line[48];
	for (auto const &u : g_cb.editableBy(peer)) {
		snprintf(line, sizeof line, "M %016llx %016llx\n", (unsigned long long)u[0], (unsigned long long)u[1]);
		s += line;
	}
	return s;
}

}

bool Install(Callbacks const &cb, std::wstring const &dir)
{
	g_cb = cb;
#ifndef SLOTMOG_RELEASE
	// dev: put "host", "peer" or "all" in a file called nonet to act like you don't have the mod
	if (FILE *f = _wfopen((dir + L"\\nonet").c_str(), L"r")) {
		char who[16] = {};
		fscanf(f, "%15s", who);
		fclose(f);
		const char *me = GetModuleHandleW(L"SbieDll.dll") ? "peer" : "host";
		if (!strcmp(who, "all") || !strcmp(who, me)) {
			cb.log("net: off (dev switch)");
			g_disabled = true;
			return true;
		}
	}
#endif
	snprintf(g_suffix, sizeof g_suffix, "%s%08lx", Marker, (unsigned long)(GetTickCount() ^ (GetCurrentProcessId() << 12)));
	if (MH_CreateHook(Get<void *>(AddressId::NetPeerPreUpdate), (void *)&hk_PeerPreUpdate, (void **)&o_PeerPreUpdate) != MH_OK) {
		cb.log("net: hook failed");
		return false;
	}
	// patch the vtable instead of the code, SE hooks the same function
	g_ccSlot = Get<void **>(AddressId::NetClientConnectVTable) + 1;
	DWORD old;
	if (!VirtualProtect(g_ccSlot, sizeof(void *), PAGE_READWRITE, &old)) {
		cb.log("net: vtable protect failed");
		return false;
	}
	o_CCSerialize = *g_ccSlot;
	*g_ccSlot = (void *)&hk_CCSerialize;
	VirtualProtect(g_ccSlot, sizeof(void *), old, &old);
	return true;
}

void Shutdown()
{
	g_disabled = true; // must be set first or the peer hook puts us straight back
	Sleep(100);        // wait for any peerWork still running
	if (g_ccSlot && o_CCSerialize) {
		DWORD old;
		if (VirtualProtect(g_ccSlot, sizeof(void *), PAGE_READWRITE, &old)) {
			*g_ccSlot = o_CCSerialize;
			VirtualProtect(g_ccSlot, sizeof(void *), old, &old);
		}
	}
	// dev unload: remove our protocol everywhere, code's about to disappear
	std::vector<void *> peers;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		peers.assign(g_hookedPeers.begin(), g_hookedPeers.end());
	}
	for (void *p : peers) removeProtocolSEH(static_cast<uint8_t *>(p));
}

void Tick(uint32_t rev, bool worldChanged)
{
	if (g_disabled) return;
	std::vector<Packet> in;
	std::set<int> wantFull;
	std::vector<int> peers;
	bool hostReady;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		in.swap(g_inbox);
		wantFull.swap(g_wantFull);
		peers.assign(g_peers.begin(), g_peers.end());
		hostReady = g_hostReady;
		if (worldChanged && hostReady) g_outbox.push_back({false, 0, "R"});
	}
	for (auto &p : in) {
		if (p.toServerSide && p.bytes[0] == 'O') {
			forLines(p.bytes, [&](std::string const &line) {
				Op op{};
				int kind = 0;
				uint64_t a, b;
				if (!parseLine(line, a, b, op.slot, kind, op.templateId, op.name) || kind < 0 || kind > 3) return;
				op.uuid[0] = a;
				op.uuid[1] = b;
				op.kind = (Op::Kind)kind;
				if (!g_cb.applyOp(op, p.peer)) wantFull.insert(p.peer); // refused, resend so the peer undoes it
			});
		} else if (!p.toServerSide && p.bytes[0] == 'F' && hostReady) {
			save_looks::Records records;
			Uuids editable;
			forLines(p.bytes, [&](std::string const &line) {
				unsigned long long x, y;
				if (line.size() > 2 && line[0] == 'M' && line[1] == ' ') {
					if (sscanf(line.c_str() + 2, "%llx %llx", &x, &y) == 2) editable.push_back({x, y});
					return;
				}
				save_looks::Record r{};
				int hidden = 0;
				uint64_t a, b;
				if (!parseLine(line, a, b, r.slot, hidden, r.templateId, r.name)) return;
				r.uuid[0] = a;
				r.uuid[1] = b;
				r.hidden = hidden != 0;
				if (!r.hidden && r.templateId.empty()) return;
				records.push_back(std::move(r));
			});
			g_cb.log("net: host's list: %zu records, %zu characters ours", records.size(), editable.size());
			g_cb.applyEditable(editable);
			g_cb.applyFull(records);
		}
	}
	if (peers.empty()) {
		g_sentRev = rev;
		return;
	}
	bool changed = rev != g_sentRev;
	if (!changed && wantFull.empty()) return;
	std::string full = fullPayload();
	std::map<int, std::string> payload; // before the lock! callbacks take g_mx in slotmog.cpp
	for (int peer : peers)
		if (changed || wantFull.count(peer)) payload[peer] = full + editableLines(peer);
	std::lock_guard<std::mutex> lk(g_mx);
	for (auto &[peer, bytes] : payload) {
		std::erase_if(g_outbox, [&](Packet const &p) { return p.toServerSide && p.peer == peer && p.bytes[0] == 'F'; });
		g_outbox.push_back({true, peer, std::move(bytes)});
	}
	g_sentRev = rev;
}

std::vector<int> JoinedPeers()
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_joined;
}

bool IsRemoteClient()
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_hostReady && !g_disabled;
}

void SendOp(Op const &op)
{
	std::string s = "O\n" + line(op.uuid[0], op.uuid[1], op.slot, op.kind, op.templateId, op.name);
	std::lock_guard<std::mutex> lk(g_mx);
	if (g_hostReady) g_outbox.push_back({false, 0, s});
}

}
