#include "game_addresses.h"

#include <windows.h>
#include <array>
#include <cstring>

namespace game_addresses {
namespace {

enum class Mode { Direct, Rip };
constexpr size_t count = static_cast<size_t>(Id::Count);
constexpr size_t noIndex = count;
constexpr size_t bucketCount = 16384;

struct Signature {
    const char* name;
    const char* text;
    Mode mode;
    uint8_t offset;
    bool probe;
};

constexpr Signature signatures[]{
#define SIG(name, mode, offset, steam, probe, pattern) {#name, pattern, Mode::mode, offset, probe != 0},
#include "game_signatures.inc"
#undef SIG
};
static_assert(std::size(signatures) == count);
std::array<uintptr_t, count> addresses{};

struct Pattern {
    std::array<uint8_t, 128> bytes{};
    std::array<uint8_t, 128> mask{};
    uint32_t key{};
    uint8_t anchor{}, size{}, matches{};
    size_t next = noIndex;
    uintptr_t result{};
};

uint8_t Hex(char c) { return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'A' + 10); }

Pattern Parse(const char* text) {
    Pattern p;
    unsigned length = 0, longest = 0;
    for (; *text; ++p.size) {
        if (*text != '?') {
            p.bytes[p.size] = (Hex(text[0]) << 4) | Hex(text[1]);
            p.mask[p.size] = 0xff;
            if (++length > longest) {
                longest = length;
                p.anchor = static_cast<uint8_t>(p.size + 1 - length);
            }
        } else {
            length = 0;
        }
        text += 2;
        if (*text == ' ') ++text;
    }
    std::memcpy(&p.key, p.bytes.data() + p.anchor, sizeof(p.key));
    return p;
}

uint32_t Bucket(uint32_t key) {
    return ((key ^ (key >> 14)) * 0x9e3779b1u) >> 18;
}

bool Matches(Pattern const& p, const uint8_t* at) {
    for (unsigned j = 0; j != p.size; ++j)
        if ((at[j] & p.mask[j]) != p.bytes[j]) return false;
    return true;
}

bool Required(Signature const& signature) {
#if defined(SLOTMOG_NOESIS_PROBE) && !defined(SLOTMOG_RELEASE)
    (void)signature;
    return true;
#else
    return !signature.probe;
#endif
}

}

uintptr_t Address(Id id) { return addresses[static_cast<size_t>(id)]; }

bool Resolve(uintptr_t imageBase, void (*log)(const char*, ...)) {
    if (!imageBase) return false;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(imageBase + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    auto section = IMAGE_FIRST_SECTION(nt);
    const auto end = section + nt->FileHeader.NumberOfSections;
    while (section != end && std::memcmp(section->Name, ".text\0\0", 8) != 0) ++section;
    if (section == end || !(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) return false;
    const auto imageSize = nt->OptionalHeader.SizeOfImage;
    const auto codeSize = section->Misc.VirtualSize;
    if (codeSize < sizeof(uint32_t) || section->VirtualAddress >= imageSize ||
        codeSize > imageSize - section->VirtualAddress) return false;

    LARGE_INTEGER start{}, finish{}, frequency{};
    QueryPerformanceCounter(&start);
    std::array<Pattern, count> patterns;
    std::array<uint16_t, bucketCount> heads;
    heads.fill(static_cast<uint16_t>(noIndex));
    for (size_t i = 0; i < count; ++i) {
        if (!Required(signatures[i])) continue;
        auto& p = patterns[i];
        p = Parse(signatures[i].text);
        const auto bucket = Bucket(p.key);
        p.next = heads[bucket];
        heads[bucket] = static_cast<uint16_t>(i);
    }

    const auto code = reinterpret_cast<const uint8_t*>(imageBase + section->VirtualAddress);
    for (size_t cursor = 0; cursor <= codeSize - sizeof(uint32_t); ++cursor) {
        uint32_t key;
        std::memcpy(&key, code + cursor, sizeof key);
        for (size_t i = heads[Bucket(key)]; i != noIndex; i = patterns[i].next) {
            auto& p = patterns[i];
            if (key != p.key || cursor < p.anchor || p.matches == 2) continue;
            const size_t offset = cursor - p.anchor;
            if (p.size > codeSize - offset || !Matches(p, code + offset)) continue;
            ++p.matches;
            const auto& sig = signatures[i];
            const auto operand = code + offset + sig.offset;
            p.result = reinterpret_cast<uintptr_t>(operand);
            if (sig.mode == Mode::Rip) {
                int32_t displacement;
                std::memcpy(&displacement, operand, sizeof displacement);
                p.result += sizeof(displacement) + static_cast<intptr_t>(displacement);
            }
        }
    }

    bool ok = true;
    for (size_t i = 0; i < count; ++i) {
        if (!Required(signatures[i])) continue;
        const auto& p = patterns[i];
        if (p.matches != 1 || p.result < imageBase || p.result - imageBase >= imageSize) {
            log("signature %s: %s", signatures[i].name,
                p.matches == 0 ? "missing" : p.matches == 2 ? "ambiguous" : "target outside image");
            ok = false;
        }
    }
    if (ok) {
        for (size_t i = 0; i < count; ++i)
            if (Required(signatures[i])) addresses[i] = patterns[i].result;
    }
    QueryPerformanceCounter(&finish);
    QueryPerformanceFrequency(&frequency);
    log("signature scan %s (%.1f ms)", ok ? "passed" : "failed",
        1000.0 * (finish.QuadPart - start.QuadPart) / frequency.QuadPart);
    return ok;
}

}
