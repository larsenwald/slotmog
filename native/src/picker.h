#pragma once

#include <cstdint>

namespace picker
{

struct Callbacks
{
    // UI thread. nullptr preview = clear
    void (*preview)(uint64_t characterHandle, int slot, const char* itemUuid);
    void (*choose)(uint64_t characterHandle, int slot, const char* itemUuid);
    bool (*allowed)(uint64_t characterHandle, int slot, const char* itemUuid);
    bool (*hasLook)(uint64_t characterHandle, int slot);
};

bool Install(const Callbacks&);
void Open(uint64_t characterHandle, const char* characterUuid, int slot);
bool Active();

}
