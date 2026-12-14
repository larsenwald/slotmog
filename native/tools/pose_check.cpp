#define _CRT_SECURE_NO_WARNINGS
// tries every weapon next to every other one and prints the ones that end up on no bone or on the same bone
// pose_check pose_types.txt
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "../src/weapon_pose.h"
using namespace weapon_pose;

std::map<std::string, uint32_t> ids;
std::vector<std::string> names;
uint32_t Id(std::string const& s) {
    if (s == "NONE") return NoString;
    auto [it, fresh] = ids.try_emplace(s, (uint32_t)names.size());
    if (fresh) names.push_back(s);
    return it->second;
}
const char* Name(uint32_t id) { return id == NoString ? "none" : names[id].c_str(); }

struct Weapon { std::string name; Type type; };

int main(int argc, char** argv) {
    FILE* f = argc > 1 ? fopen(argv[1], "r") : nullptr;
    if (!f) return puts("no types file"), 2;
    std::vector<Weapon> weapons;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char guid[64], s[8][64];
        if (sscanf(line, "etype %63s %63s %63s %63s %63s %63s %63s %63s %63s", guid, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]) != 9) continue;
        Type t;
        t.mainStowed = Id(s[2]); t.mainDrawn = Id(s[3]);
        t.offStowed = Id(s[4]); t.offDrawn = Id(s[5]);
        t.oneStowed = Id(s[6]); t.oneDrawn = Id(s[7]);
        t.twoHanded = strstr(s[0], "2H") != nullptr;
        t.shield = !strcmp(s[0], "Shield1H");
        if (t.mainDrawn == NoString && !t.shield) continue;   // clothes, instruments and so on
        weapons.push_back({ std::string(s[0]) + " " + std::string(guid).substr(0, 8), t });
    }
    fclose(f);

    int pairs = 0, bad = 0;
    for (auto& m : weapons) for (auto& o : weapons) for (int drawn = 0; drawn < 2; ++drawn) {
        if (m.type.shield) continue;
        ++pairs;
        Hands h = Decide(&m.type, &o.type, drawn != 0);
        const char* why = h.main == NoString ? "main has no bone" : h.off == NoString ? "off has no bone" : h.main == h.off ? "same bone" : nullptr;
        if (!why) continue;
        if (++bad <= 40) printf("%s: %s + %s, %s (%s, %s)\n", why, m.name.c_str(), o.name.c_str(), drawn ? "drawn" : "away", Name(h.main), Name(h.off));
    }
    printf("%zu weapons, %d pairs, %d bad\n", weapons.size(), pairs, bad);
    return bad != 0;
}
