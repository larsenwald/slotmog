#define _CRT_SECURE_NO_WARNINGS
// runs every weapon pair through weapon_pose.h
// pose_check pose_types.txt
// tries all combinations of view, rage, drawn, main and off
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
    if (s == "NONE" || s == "-") return NoString;
    auto [it, fresh] = ids.try_emplace(s, (uint32_t)names.size());
    if (fresh) names.push_back(s);
    return it->second;
}
const char* Name(uint32_t id) { return id == NoString ? "none" : names[id].c_str(); }
struct Weapon { std::string name; Type type; uint32_t props; bool ranged; };

int main(int argc, char** argv) {
    FILE* f = argc > 1 ? fopen(argv[1], "r") : nullptr;
    if (!f) return puts("no types file"), 2;
    std::vector<Weapon> weapons;
    std::vector<Type> shields;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char guid[64], s[8][64];
        if (sscanf(line, "etype %63s %63s %63s %63s %63s %63s %63s %63s %63s", guid, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]) != 9) continue;
        Type t;
        t.known = true;
        t.mainStowed = Id(s[2]); t.mainDrawn = Id(s[3]);
        t.offStowed = Id(s[4]); t.offDrawn = Id(s[5]); t.oneStowed = Id(s[6]); t.oneDrawn = Id(s[7]);
        const std::string one = s[0];
        t.alwaysTwoHanded = one.size() > 2 && one.substr(one.size() - 2) == "2H";
        t.shieldStance = one == "Shield1H";
        t.shield = !strcmp(guid, "fac6dd3a-6ceb-40fc-91e8-6f39c33cd98a");
        static const char* const skip[] = { "NONE", "Unarmed1H", "Drum1H", "Flute1H", "Lute1H", "Lyre1H", "Violin1H", "Sling1H" };
        bool weapon = t.mainDrawn != NoString || t.shield;
        for (auto x : skip) weapon &= one != x;
        if (!weapon) continue;
        if (one == "Shield1H") { shields.push_back(t); continue; }
        const bool ranged = one.rfind("Crossbow", 0) == 0 || one.rfind("Bow", 0) == 0;
        for (uint32_t p : { 0u, TwoHandedProperty, VersatileProperty })
            weapons.push_back({ std::string(guid).substr(0, 8) + (p == 0 ? "" : p == TwoHandedProperty ? "/2H" : "/V"), t, p | (ranged ? 0 : MeleeProperty), ranged });
    }
    fclose(f);
    const Bones bones{ Id("Dummy_Sheath_Upper_L"), Id("Dummy_Sheath_Upper_R"), Id("Dummy_L_Hand"), Id("Dummy_R_Hand") };
    printf("%zu weapon kinds (types x properties), %zu shield types\n", weapons.size(), shields.size());

    unsigned long long states = 0, vanilla = 0, withLooks = 0;
    std::map<std::string, std::pair<unsigned long long, std::string>> failures;
    for (int ranged = 0; ranged < 2; ++ranged) {
        struct Candidate { Piece piece; std::string name; bool realTwoHanded, shownTwoHanded, hasOff; };
        std::vector<Candidate> mains, offs;
        mains.push_back({ {}, "-", false, false, true });
        offs.push_back({ {}, "-", false, false, true });
        std::vector<Weapon> ws;
        for (auto& w : weapons) if (w.ranged == (ranged == 1)) ws.push_back(w);
        auto two = [](Type const& t, uint32_t p) { return t.alwaysTwoHanded || (p & TwoHandedProperty); };
        auto add = [&](std::vector<Candidate>& to, bool off, Kind kind, bool worn, Type const& shown, uint32_t props, Type const& real, uint32_t realProps, std::string name) {
            Piece p; p.kind = kind; p.worn = worn; p.type = shown; p.properties = props; p.realType = real;
            to.push_back({ p, name, kind == Kind::Item && two(real, realProps), two(shown, props), shown.offDrawn != NoString });
        };
        for (int off = 0; off < 2; ++off) {
            auto& to = off ? offs : mains;
            std::vector<Weapon> kinds = ws;
            if (off && !ranged) for (auto& s : shields) kinds.push_back({ "shield", s, 0, false });
            for (auto& real : kinds) {
                // no 2H in the off hand
                if (off && two(real.type, real.props)) continue;
                add(to, off, Kind::Item, false, real.type, real.props, real.type, real.props, real.name);
                for (auto& look : kinds) add(to, off, Kind::Item, true, look.type, look.props, real.type, real.props, real.name + ">" + look.name);
            }
            for (auto& look : kinds) if (!look.type.shield) add(to, off, Kind::Look, false, look.type, look.props, look.type, look.props, "()>" + look.name);
        }
        for (auto const& m : mains) for (auto const& o : offs) {
            if (m.piece.kind == Kind::None && o.piece.kind == Kind::None) continue;
            if (m.realTwoHanded && o.piece.kind == Kind::Item) continue;   // game takes the off hand off
            for (int v = 0; v < 2; ++v) for (int rage = 0; rage < 2; ++rage) for (int draw = 0; draw < (v ? 2 : 4); ++draw) {   // 0 both away, 1 both out, 2/3 just one
                const int drawn = draw == 1;
                const View view = v ? View::Sheet : View::World;
                Piece main = m.piece, off = o.piece;
                main.drawn = draw == 1 || draw == 2; off.drawn = draw == 1 || draw == 3;
                const bool looks = main.worn || off.worn || main.kind == Kind::Look || off.kind == Kind::Look;
                const Pose pose = Decide(view, main, off, rage != 0, bones);
                ++states;
                auto fail = [&](const char* what) {
                    auto& e = failures[what];
                    if (!e.first++) {
                        char b[512];
                        snprintf(b, sizeof b, "%s main %s off %s%s%s: main %s off %s", v ? "sheet" : "world", m.name.c_str(), o.name.c_str(),
                                 draw == 0 ? " stowed" : draw == 1 ? " drawn" : draw == 2 ? " main drawn" : " off drawn", rage ? " raging" : "", Name(BoneOf(main.type, pose.main)), Name(BoneOf(off.type, pose.off)));
                        e.second = b;
                    }
                };
                if (!looks) { ++vanilla; continue; }
                ++withLooks;
                const uint32_t mb = BoneOf(main.type, pose.main), ob = BoneOf(off.type, pose.off);
                const bool ms = pose.main.shown, os = pose.off.shown;
                const bool body = WornOnBody(main.type) || WornOnBody(off.type);
                // bone exists
                if (ms && mb == NoString) fail("main look on no bone");
                if (os && ob == NoString) fail("off look on no bone");
                // no shared bones (scabbards etc don't count)
                if (ms && os && mb == ob && !body) fail("both on one bone");
                // no 2H grip with an off hand weapon
                const bool mh = ms && pose.main.args.drawn, oh = os && pose.off.args.drawn;
                if (mh && oh && !body && mb == bones.leftHand) fail("main weapon in the left hand beside an off-hand one");
            }
        }
    }
    printf("%llu states: %llu without looks, %llu with\n", states, vanilla, withLooks);
    for (auto& [what, e] : failures) printf("FAIL %-44s %10llu  e.g. %s\n", what.c_str(), e.first, e.second.c_str());
    if (failures.empty()) puts("all good");
    return failures.empty() ? 0 : 1;
}
