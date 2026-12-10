#pragma once

#include <cstdint>

namespace game_addresses {

enum class Id {
#define SIG(name, ...) name,
#include "game_signatures.inc"
#undef SIG
    Count
};

bool Resolve(uintptr_t imageBase, void (*log)(const char*, ...));
uintptr_t Address(Id id);

template <class T> T Get(Id id) { return reinterpret_cast<T>(Address(id)); }

}
