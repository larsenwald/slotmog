// co-op sync. works like Script Extender does it: extra message type + extra protocol on each peer, and a marker
// in the join message so we know who has the mod.
//
// IMPORTANT: a game without slotmog crashes if it gets our message. never send to a peer that hasn't shown the
// marker, and peers wait for the host's hello.
#include <windows.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "MinHook.h"
#include "net_sync.h"

namespace net_sync
{
namespace
{

// offsets for 4.1.1.7854485
constexpr uintptr_t RVA_AllocGet = 0x40ea530; // ls::GlobalAllocator::Get()
constexpr uintptr_t RVA_Alloc = 0x41704e0;    // Alloc(allocator, size, pool, 0, alignment)
constexpr uintptr_t RVA_Free = 0x41705c0;     // Free(allocator, ptr)
constexpr int VT_SendSingle = 24;             // AbstractPeer::SendMessageSinglePeer(peerId, msg)
constexpr uint32_t MsgId = 399;               // vanilla stops at 325, SE uses 400
constexpr uint32_t MsgClientConnect = 6;
constexpr uint32_t Magic = 0x31474d53; // "SMG1"
constexpr uint32_t MaxPayload = 1u << 20;
constexpr char Marker[] = " Slotmog_1_";

uintptr_t g_base = 0;
char g_suffix[32]; // marker + nonce, so we can spot our own local connection

void *GAlloc(size_t n)
{
	auto get = reinterpret_cast<void *(*)()>(g_base + RVA_AllocGet);
	auto alloc = reinterpret_cast<void *(*)(void *, size_t, int, int, uint64_t)>(g_base + RVA_Alloc);
	return alloc(get(), n, 2, 0, 8);
}
void GFree(void *p)
{
	auto get = reinterpret_cast<void *(*)()>(g_base + RVA_AllocGet);
	reinterpret_cast<void (*)(void *, void *)>(g_base + RVA_Free)(get(), p);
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

}

}
