#define _CRT_SECURE_NO_WARNINGS
// runs every weapon pair through weapon_pose.h and checks it against the game's rules
// usage: pose_check pose_types.txt pose_stances.txt
// (or a fresh dump, dev command "etypes")
// tries all combinations of view, rage, drawn, main and off
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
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

// from WeaponAnimationSetData.lsx, "-" = empty hand
std::set<std::pair<uint32_t, uint32_t>> stances;
bool StanceExists(uint32_t main, uint32_t off) { return stances.count({ main, off }) != 0; }

// not using the ones from weapon_pose.h, if those are wrong this wouldn't notice
bool TwoHander(Piece const& p) { return p.kind != Kind::None && (p.type.alwaysTwoHanded || (p.properties & 0x400)); }
bool TwoHandGrip(Piece const& p) { return (p.properties & 0xc00) != 0; }

int main(int argc, char** argv) {
    FILE* f = argc > 1 ? fopen(argv[1], "r") : nullptr;
    FILE* g = argc > 2 ? fopen(argv[2], "r") : nullptr;
    if (!f || !g) return puts("usage: pose_check pose_types.txt pose_stances.txt"), 2;
    std::vector<Weapon> weapons;
    std::vector<Type> shields;
    char line[512];
    for (char a[64], b[64]; fgets(line, sizeof line, g);)
        if (sscanf(line, "stance %63s %63s", a, b) == 2) stances.insert({ Id(a), Id(b) });
    fclose(g);
    while (fgets(line, sizeof line, f)) {
        char guid[64], s[8][64];
        if (sscanf(line, "etype %63s %63s %63s %63s %63s %63s %63s %63s %63s", guid, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]) != 9) continue;
        Type t;
        t.known = true;
        t.family1H = Id(s[0]); t.family2H = Id(s[1]); t.mainStowed = Id(s[2]); t.mainDrawn = Id(s[3]);
        t.offStowed = Id(s[4]); t.offDrawn = Id(s[5]); t.oneStowed = Id(s[6]); t.oneDrawn = Id(s[7]);
        const std::string one = s[0];
        t.alwaysTwoHanded = one.size() > 2 && one.substr(one.size() - 2) == "2H";
        t.loneOffStance = StanceExists(NoString, t.family1H);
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
    const Bones bones{ Id("Dummy_Sheath_Upper_L"), Id("Dummy_Sheath_Upper_R"), Id("Dummy_L_Hand"), Id("Dummy_R_Hand"), Id("Small1H") };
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
                        snprintf(b, sizeof b, "%s main %s off %s%s%s: main %s off %s stance %s + %s", v ? "sheet" : "world", m.name.c_str(), o.name.c_str(),
                                 draw == 0 ? " stowed" : draw == 1 ? " drawn" : draw == 2 ? " main drawn" : " off drawn", rage ? " raging" : "", Name(BoneOf(main.type, pose.main)), Name(BoneOf(off.type, pose.off)),
                                 Name(pose.mainFamily), Name(pose.offFamily));
                        e.second = b;
                    }
                };
                if (!looks) {   // no looks = same as game
                    ++vanilla;
                    if (main.kind != Kind::None && !(pose.main.args == GameArgs(view, main, off, false, rage != 0))) fail("not the game's answer (main)");
                    if (off.kind != Kind::None && !(pose.off.args == GameArgs(view, off, main, true, rage != 0))) fail("not the game's answer (off)");
                    if (pose.main.bone != NoString || pose.off.bone != NoString) fail("moved a weapon without a look");
                    uint32_t fm = NoString, fo = NoString;
                    const bool a = main.kind == Kind::Item, b = off.kind == Kind::Item;
                    if (a) fm = !b && TwoHandGrip(main) ? main.type.family2H : main.type.family1H;
                    if (b) fo = !a && TwoHandGrip(off) ? off.type.family2H : off.type.family1H;
                    if (fm != pose.mainFamily || fo != pose.offFamily) fail("not the game's stance");
                    continue;
                }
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
                // look never held next to a 2H
                if (v && drawn && ms && os && ((TwoHander(main) && oh && off.kind == Kind::Look) || (TwoHander(off) && off.kind == Kind::Look && oh && main.kind != Kind::None) ||
                                               (TwoHander(main) && mh && main.kind == Kind::Look && off.kind == Kind::Item))) fail("look held beside a two-hander");
                // look with both hands free is held
                if (v && drawn && ((off.kind == Kind::Look && main.kind == Kind::None && !oh) || (main.kind == Kind::Look && off.kind == Kind::None && !mh)))
                    fail("lone look not held");
                // stance exists, not 2H next to an off hand
                const bool mainStance = pose.mainFamily != NoString, offStance = pose.offFamily != NoString;
                if ((mainStance || offStance) && !StanceExists(pose.mainFamily, pose.offFamily) && !(!mainStance && off.kind == Kind::Item && !off.worn))
                    fail("no such stance");   // (or the real item's)
                // empty slot looks are never held in the world and don't affect the stance
                if (view == View::World && ((main.kind == Kind::Look && (pose.main.args.drawn || mainStance)) ||
                                            (off.kind == Kind::Look && (pose.off.args.drawn || offStance)))) fail("worn look wielded in the world");
                // real weapons always show
                if (main.kind == Kind::Item && (!(ms || main.type.shield) || pose.main.args.drawn != main.drawn)) fail("real main weapon lost");
                if (off.kind == Kind::Item && (!(os || off.type.shield) || pose.off.args.drawn != off.drawn)) fail("real off weapon lost");
                // same number of weapons in stance and hands or attack anims go missing.
                // shields don't count. not checked: swaps between shield and weapon
                if (view == View::World) {
                    if (mainStance != (main.kind == Kind::Item) && !(off.kind == Kind::Item && main.kind != Kind::Item)) fail("main hand not in the stance");
                    if (offStance != (off.kind == Kind::Item)) fail("off hand not in the stance");
                }
                // off hand only real item stays there
                if (off.kind == Kind::Item && main.kind == Kind::None) {
                    if (off.drawn && !pose.off.args.offHand) fail("lone real off item changes hands");
                    const uint32_t own = off.drawn ? off.type.offDrawn : off.type.offStowed;
                    if (os && own != NoString && ob != own) fail("lone real off item not on its off-hand bone");
                }
                // with the look's stance if there is one
                if (off.kind == Kind::Item && !mainStance) {
                    const uint32_t want = !off.worn ? (TwoHandGrip(off) ? off.type.family2H : off.type.family1H)
                                        : StanceExists(NoString, off.type.family1H) ? off.type.family1H : bones.loneOffFamily;
                    if (pose.offFamily != want) fail("lone real off item in another stance");
                }
                // rage grip only when raging, 2H or versatile melee
                auto rageGrip = [&](Piece const& p, Args const& a) { return a.alternative && !(rage && (p.properties & 0x1000) && TwoHandGrip(p)); };
                if ((ms && rageGrip(main, pose.main.args)) || (os && rageGrip(off, pose.off.args))) fail("raging grip out of place");
                // same as two real weapons, if you could hold them
                Piece rm, ro;
                const bool sheetHeld = view == View::Sheet && drawn;
                if (main.kind != Kind::None && (sheetHeld ? mh : ms || main.type.shield)) { rm = main; rm.kind = Kind::Item; rm.worn = false; rm.realType = rm.type; }
                if (off.kind != Kind::None && (sheetHeld ? oh : os || off.type.shield)) { ro = off; ro.kind = Kind::Item; ro.worn = false; ro.realType = ro.type; }
                rm.drawn = ro.drawn = drawn != 0;
                // game moves a lone off hand weapon to the main hand
                const bool moved = v && drawn && rm.kind == Kind::None && off.kind == Kind::Look && oh && !off.type.shieldStance;
                if (moved) { rm = ro; ro = {}; }
                if (view == View::World && drawn) {   // only real items in hands
                    if (main.kind == Kind::Look) rm = {};
                    if (off.kind == Kind::Look) ro = {};
                }
                const bool stays = rm.kind == Kind::None && ro.kind == Kind::Item;   // see the stance check
                // no off hand bone = can't be an off hand weapon
                const bool noOffBone = ro.kind == Kind::Item && (ro.type.offDrawn == NoString || (!ro.type.shield && ro.type.offStowed == NoString));
                const bool possible = draw < 2 && !noOffBone && !TwoHander(ro) && !(TwoHander(rm) && ro.kind == Kind::Item);
                if (possible) {
                    const Args ga = GameArgs(view, rm, ro, false, rage != 0), gb = GameArgs(view, ro, rm, true, rage != 0);
                    const uint32_t gm = SelectBone(rm.type, ga), go = SelectBone(ro.type, gb);
                    const bool clash = rm.kind == Kind::Item && ro.kind == Kind::Item && gm == go;   // the game overlaps these itself
                    if (rm.kind == Kind::Item && !clash && gm != NoString && (moved ? ob : mb) != gm) fail("main not as the real pair");
                    if (ro.kind == Kind::Item && !stays && !clash && go != NoString && ob != go && gm != NoString) fail("off not as the real pair");
                    const bool a = rm.kind == Kind::Item, b = ro.kind == Kind::Item;
                    const uint32_t fm = !a ? NoString : !b && TwoHandGrip(rm) ? rm.type.family2H : rm.type.family1H;
                    const uint32_t fo = !b ? NoString : !a && TwoHandGrip(ro) ? ro.type.family2H : ro.type.family1H;
                    if (drawn && !stays && (fm != pose.mainFamily || fo != pose.offFamily)) fail("stance not as the real pair");
                }
            }
        }
    }
    printf("%llu states: %llu without looks, %llu with\n", states, vanilla, withLooks);
    for (auto& [what, e] : failures) printf("FAIL %-44s %10llu  e.g. %s\n", what.c_str(), e.first, e.second.c_str());
    if (failures.empty()) puts("all good");
    return failures.empty() ? 0 : 1;
}
