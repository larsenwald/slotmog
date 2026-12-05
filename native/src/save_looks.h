#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace save_looks {

struct Record {
    uint64_t uuid[2];
    int slot;
    bool hidden;
    std::string templateId;
    std::string name;
};

using Records = std::vector<Record>;
using Snapshot = Records (*)();
using Restore = void (*)(Records const&, bool unloading);
using Log = void (*)(const char*, ...);

bool Install(uintptr_t base, Snapshot snapshot, Restore restore, Log log);
bool DisableSessionHook();

}
