#pragma once

#include <cstdint>

namespace empty_slots
{

inline constexpr uint64_t NullItem = 0xffc0000000000000ull;
inline constexpr uint8_t SlotCount = 19;
struct Looks
{
    void* templates[SlotCount]{};
};
using FindLooks = bool (*)(void* world, uint64_t character, Looks& looks);
using GetCampMode = uint8_t (*)(void* world, uint64_t character);

bool Install(uintptr_t base, FindLooks findLooks, GetCampMode getCampMode);
void AddPaperdollLook(void* request, uint8_t slot, void* params);

}
