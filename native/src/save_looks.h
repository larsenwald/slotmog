#pragma once

#include <cstdint>

namespace save_looks {

using Log = void (*)(const char*, ...);
bool Install(uintptr_t base, Log log);

}
