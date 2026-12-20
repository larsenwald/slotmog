#include "game_addresses.h"

#include <windows.h>
#include <array>
#include <cstring>
#include <string>
#include <vector>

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
    bool optional = false;   // a miss doesn't fail the scan
};

constexpr Signature signatures[]{
#define SIGNATURE_0(name, mode, offset, pattern) {#name, pattern, Mode::mode, offset, false},
#ifdef SLOTMOG_RELEASE
#define SIGNATURE_1(name, mode, offset, pattern) {nullptr, nullptr, Mode::Direct, 0, true},
#else
#define SIGNATURE_1(name, mode, offset, pattern) {#name, pattern, Mode::mode, offset, true},
#endif
// 2: always optional
#define SIGNATURE_2(name, mode, offset, pattern) {#name, pattern, Mode::mode, offset, false, true},
#define SIG(name, mode, offset, steam, probe, pattern) SIGNATURE_##probe(name, mode, offset, pattern)
#include "game_signatures.inc"
#undef SIG
#undef SIGNATURE_2
#undef SIGNATURE_1
#undef SIGNATURE_0
};
static_assert(std::size(signatures) == count);
std::array<uintptr_t, count> addresses{};
uintptr_t base = 0;
const uint8_t* text = nullptr;
size_t textSize = 0, textRva = 0;
const uint8_t* rdata = nullptr;
size_t rdataSize = 0;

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
    return !signature.optional;
#else
    return !signature.probe && !signature.optional;
#endif
}

bool Scan(Signature const& signature) {
#ifdef SLOTMOG_RELEASE
    return !signature.probe;
#else
    (void)signature;
    return true;
#endif
}

}

uintptr_t Address(Id id) { return addresses[static_cast<size_t>(id)]; }

namespace {
// These patterns are only unique in one build because the code around them is inlined all over. DX11 and Vulkan
// differ exactly here so look them up by name.
std::array<bool, count> byName{};

int32_t Rel(const uint8_t* at) { int32_t d; std::memcpy(&d, at, 4); return d; }

// Noesis lazy interface type:
// mov rax,[type]; test rax,rax; jnz; lea r8,..; lea rdx,..; lea rcx,"<name>"; call; mov [type],rax
uintptr_t NoesisInterfaceType(const char* name) {
    const size_t n = std::strlen(name) + 1;
    const uint8_t* str = nullptr;
    for (size_t i = 1; i + n <= rdataSize && !str; ++i)
        if (!rdata[i - 1] && std::memcmp(rdata + i, name, n) == 0) str = rdata + i;
    if (!str) return 0;
    uintptr_t found = 0;
    for (size_t i = 0; i + 45 <= textSize; ++i) {
        const uint8_t* c = text + i;
        if (c[0] != 0x48 || c[1] != 0x8b || c[2] != 0x05 || c[7] != 0x48 || c[8] != 0x85 || c[9] != 0xc0 || c[10] != 0x75 ||
            c[12] != 0x4c || c[13] != 0x8d || c[14] != 0x05 || c[19] != 0x48 || c[20] != 0x8d || c[21] != 0x15 ||
            c[26] != 0x48 || c[27] != 0x8d || c[28] != 0x0d || c[33] != 0xe8 || c[38] != 0x48 || c[39] != 0x89 || c[40] != 0x05) continue;
        if (reinterpret_cast<uintptr_t>(c + 33) + Rel(c + 29) != reinterpret_cast<uintptr_t>(str)) continue;
        const uintptr_t type = reinterpret_cast<uintptr_t>(c + 7) + Rel(c + 3);
        if (type != reinterpret_cast<uintptr_t>(c + 45) + Rel(c + 41)) continue;
        if (found && found != type) return 0;   // ambiguous, don't use either
        found = type;
    }
    return found;
}

uintptr_t ComponentTypeIdIn(uintptr_t equipable, const char* typeName);
}

template <class Patterns> void ResolveByName(Patterns& patterns, void (*log)(const char*, ...)) {
    struct { Id id; const char* name; bool component; } const named[]{
        { Id::NoesisICommandType, "ICommand", false },
        { Id::TID_GameObjectVisual, "eoc::GameObjectVisualComponent", true },
        { Id::TID_InventoryContainer, "eoc::inventory::ContainerComponent", true },
        { Id::TID_InventoryOwner, "eoc::inventory::OwnerComponent", true },
    };
    const size_t equipable = static_cast<size_t>(Id::TID_Equipable);
    for (auto const& e : named) {
        const size_t i = static_cast<size_t>(e.id);
        byName[i] = true;
        if (patterns[i].matches == 1) continue;   // already got it from the pattern
        const uintptr_t eq = patterns[equipable].matches == 1 ? patterns[equipable].result : 0;
        const uintptr_t a = e.component ? (eq ? ComponentTypeIdIn(eq, e.name) : 0) : NoesisInterfaceType(e.name);
        if (a) { patterns[i].matches = 1; patterns[i].result = a; }
        else log("%s: not found by name either", e.name);
    }
}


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
        if (!Scan(signatures[i])) continue;
        auto& p = patterns[i];
        p = Parse(signatures[i].text);
        const auto bucket = Bucket(p.key);
        p.next = heads[bucket];
        heads[bucket] = static_cast<uint16_t>(i);
    }

    const auto code = reinterpret_cast<const uint8_t*>(imageBase + section->VirtualAddress);
    base = imageBase; text = code; textSize = codeSize; textRva = section->VirtualAddress;
    for (auto s = IMAGE_FIRST_SECTION(nt); s != end; ++s)
        if (std::memcmp(s->Name, ".rdata\0\0", 8) == 0 && s->VirtualAddress < imageSize &&
            s->Misc.VirtualSize <= imageSize - s->VirtualAddress) {
            rdata = reinterpret_cast<const uint8_t*>(imageBase + s->VirtualAddress);
            rdataSize = s->Misc.VirtualSize;
        }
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
    ResolveByName(patterns, log);
    for (size_t i = 0; i < count; ++i) {
        if (!Scan(signatures[i])) continue;
        const auto& p = patterns[i];
        if (p.matches == 1 && p.result >= imageBase && p.result - imageBase < imageSize) {
            addresses[i] = p.result;
        } else {
            addresses[i] = 0;
            log("signature %s: %s", signatures[i].name,
                p.matches == 0 ? "missing" : p.matches == 2 ? "ambiguous" : "target outside image");
            if (Required(signatures[i]) || byName[i]) ok = false;
        }
    }
    QueryPerformanceCounter(&finish);
    QueryPerformanceFrequency(&frequency);
    log("signature scan %s (%.1f ms)", ok ? "passed" : "failed",
        1000.0 * (finish.QuadPart - start.QuadPart) / frequency.QuadPart);
    return ok;
}

namespace {
struct Registration { uintptr_t typeId, context; };

int32_t Disp(const uint8_t* at) { int32_t d; std::memcpy(&d, at, 4); return d; }

// component registration, static init does:
//   lea rax,[typeId]; lea rcx,[rsp+20h]; mov [node],rax; call GetTypeName<T>; movups xmm0,[rax]; mov rax,[listHead]
std::vector<Registration> Registrations(const char* typeName) {
    std::vector<Registration> out;
    if (!text || !rdata) return out;
    // some are declared as "class ", rest are structs
    const bool named = std::strncmp(typeName, "class ", 6) == 0;
    const std::string key = std::string("GetTypeName<") + (named ? "" : "struct ") + typeName + ">(void)";
    const uint8_t* hit = nullptr;
    for (size_t i = 0; i + key.size() <= rdataSize; ++i)
        if (rdata[i] == 'G' && std::memcmp(rdata + i, key.data(), key.size()) == 0) { hit = rdata + i; break; }
    if (!hit) return out;
    const uint8_t* first = hit;
    while (first > rdata && first[-1]) --first;
    const uintptr_t lo = reinterpret_cast<uintptr_t>(first), hi = reinterpret_cast<uintptr_t>(hit) + key.size();
    std::vector<uintptr_t> functions;   // functions that reference the string
    for (size_t i = 0; i + 7 <= textSize; ++i) {
        if ((text[i] != 0x48 && text[i] != 0x4c) || text[i + 1] != 0x8d || (text[i + 2] & 0xc7) != 0x05) continue;
        const uintptr_t target = reinterpret_cast<uintptr_t>(text + i + 7) + Disp(text + i + 3);
        if (target < lo || target > hi) continue;
        // walk back to the int3 padding. has to be 16-aligned, 0xcc shows up inside instructions too
        // (vulkan build)
        size_t f = i;
        while (f > 0 && !(text[f - 1] == 0xcc && (textRva + f) % 16 == 0) && i - f < 0x400) --f;
        functions.push_back(reinterpret_cast<uintptr_t>(text + f));
    }
    if (functions.empty()) return out;
    static const uint8_t before[] = { 0x48, 0x8d, 0x05, 0, 0, 0, 0, 0x48, 0x8d, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x05 };
    for (size_t i = 19; i + 15 <= textSize; ++i) {
        if (text[i] != 0xe8) continue;
        const uintptr_t target = reinterpret_cast<uintptr_t>(text + i + 5) + Disp(text + i + 1);
        bool ours = false;
        for (auto f : functions) ours |= f == target;
        if (!ours) continue;
        const uint8_t* b = text + i - 19;
        if (std::memcmp(b, before, 3) || std::memcmp(b + 7, before + 7, 8)) continue;
        const uint8_t* a = text + i + 5;
        if (a[0] != 0x0f || a[1] != 0x10 || a[2] != 0x00 || a[3] != 0x48 || a[4] != 0x8b || a[5] != 0x05) continue;
        out.push_back({ reinterpret_cast<uintptr_t>(b + 7) + Disp(b + 3), reinterpret_cast<uintptr_t>(a + 10) + Disp(a + 6) });
    }
    return out;
}
}

namespace {
// registry = whichever one Equipable is in. 0 if that's not exactly one
uintptr_t ComponentTypeIdIn(uintptr_t equipable, const char* typeName) {
    uintptr_t context = 0;
    for (auto const& r : Registrations("eoc::EquipableComponent")) if (r.typeId == equipable) context = r.context;
    if (!context) return 0;
    uintptr_t found = 0;
    int matches = 0;
    for (auto const& r : Registrations(typeName)) if (r.context == context) { found = r.typeId; ++matches; }
    return matches == 1 ? found : 0;
}
}

uintptr_t ComponentTypeId(const char* typeName, void (*log)(const char*, ...)) {
    const uintptr_t equipable = Address(Id::TID_Equipable);
    uintptr_t context = 0;
    for (auto const& r : Registrations("eoc::EquipableComponent")) if (r.typeId == equipable) context = r.context;
    uintptr_t found = 0;
    int matches = 0;
    if (context)
        for (auto const& r : Registrations(typeName)) if (r.context == context) { found = r.typeId; ++matches; }
    if (matches != 1) {
        log("component %s: %s", typeName, !context ? "registry not found" : matches ? "ambiguous" : "missing");
        return 0;
    }
    return found;
}

}
