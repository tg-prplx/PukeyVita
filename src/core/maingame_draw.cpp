// Drawing of Blueprint actors over the 3D background (R035): the scene (scene.cpp) draws only the
// StaticMeshComponents of the level packages as loaded; spawned actors (BP_Glass, BP_Drink, Fam)
// are drawn here from their runtime values. Spec and findings: build/code/r035_draw.md.
#include "core/maingame.hpp"
#include "core/collect.hpp"
#include "core/video.hpp"
#include "core/gfx.hpp"
#include "core/memstat.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace pv::game {
using pv::vm::Instance;
using pv::vm::Machine;
using pv::io::Value;
using pv::io::Objects;
using pv::io::Kind;
using pv::io::Byte;

namespace {
// Caches found by the address of an object forget it before it is deleted: a new one may get the same.
std::vector<std::function<void(const pv::vm::Marker&)>> forgetters;
template<class Map, class Key> bool forgets(Map& cache, Key of) {
    forgetters.push_back([&cache, of](const pv::vm::Marker& m) {
        for (auto it = cache.begin(); it != cache.end();) {
            const Instance* i = of(it->first);
            if (m.kept(i) && !i->destroyed) ++it; else it = cache.erase(it);
        }
    });
    return true;
}
constexpr double deg = 3.14159265358979323846 / 180.0;

struct Xf { double m[12]{}; };            // row-vector transform as in scene.cpp
struct CompDef { int obj = -1, tmpl = -1, parent = -1; std::string name; Instance* inst = nullptr; };
struct WUV { double x, y, z, u, v; };
struct Item {
    double depth = 0;
    int tex = -1, slice = 0;
    int limit = 256;                         // the longest side of its picture
    double tint[4] = {1, 1, 1, 1};
    const Byte* pixels = nullptr;            // decoded video frame (RGBA), overrides tex
    int pixelW = 0, pixelH = 0;
    std::uint32_t revision = 0;              // of the pixels, 0: may change every frame
    bool chromaKey = false;
    double desat = 0, bright = 1;
    std::vector<WUV> verts;
    // Static actor meshes: transformed vertex buffer cached by mesh/transform/tint and
    // shared between frames and command lists (no per-frame copy of large meshes).
    std::shared_ptr<std::vector<gfx::Vertex3D>> sharedVerts;
    double center[3] = {0, 0, 0};
    bool hasCenter = false;
    bool board = false;                      // the scoreboard: its icons and numbers
    bool fam = false;                        // Fam herself: another colour table of the level look
    bool smooth = false;                     // filtered on the CPU too
    bool haze = false;                       // the cone of light over the bottles
    bool trimmed = false;                    // the picture is cut to its visible part (R085)
    double over = 0;                         // drawn this much nearer than it stands
    // R081: with a GPU backend the mesh itself is drawn and the vertices stay where they are.
    const pv::io::StaticMeshData* mesh = nullptr;
    int meshObj = -1;
    Xf world;
};
struct CachedImage {
    int w = 0, h = 0;
    std::vector<Byte> rgba;
    pv::io::Mount::Trim trim;                // of a trimmed picture
    std::uint32_t used = 0;                  // drawTick() of the last use
};
// A widget drawn into an empty buffer has its colour multiplied by its opacity. The sprites want it
// plain, and clear texels take the colour of a neighbour so that filtering leaves no dark rim (R081).
void straightAlpha(std::vector<Byte>& px, int w, int h) {
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        const unsigned a = px[i + 3];
        if (!a || a == 255) continue;
        for (int c = 0; c < 3; ++c) px[i + std::size_t(c)] = Byte(std::min(255u, (px[i + std::size_t(c)] * 255u + a / 2) / a));
    }
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        Byte* p = &px[(std::size_t(y) * w + x) * 4];
        if (p[3]) continue;
        const int near[4][2] = {{x - 1, y}, {x + 1, y}, {x, y - 1}, {x, y + 1}};
        for (const auto& n : near) {
            if (n[0] < 0 || n[1] < 0 || n[0] >= w || n[1] >= h) continue;
            const Byte* q = &px[(std::size_t(n[1]) * w + n[0]) * 4];
            if (!q[3]) continue;
            p[0] = q[0]; p[1] = q[1]; p[2] = q[2];
            break;
        }
    }
}

// A property name with its hashes: one name is looked up in the values of an instance and in
// its template chain, for the same few names of every component on every frame (R078).
struct Name {
    const char* text;
    pv::NameHash hash;
    constexpr Name(const char* n) : text(n), hash(std::string_view(n)) {}
};
constexpr Name nLocation("RelativeLocation"), nRotation("RelativeRotation"), nScale("RelativeScale3D"),
    nVisible("bVisible"), nHidden("bHidden"), nHiddenInGame("bHiddenInGame"), nAttachParent("AttachParent"),
    nFamAnimation("@famAnimation"), nFamTime("@famAnimationTime"), nTransform("@transform"), nBrightness("@scalar:Brightness");

double fld(const Value* v, const char* n, double other = 0) {
    const Value* f = v ? v->field(n) : nullptr;
    if (!f) return other;
    return f->kind == Kind::float32 || f->kind == Kind::float64 ? f->f : double(f->i);
}
int objectOf(const Value* v) {
    if (!v) return -1;
    if (v->object >= 0) return v->object;
    if (v->instance && v->instance->object >= 0) return v->instance->object;
    return -1;
}
const Value* propOf(const Objects& o, const Instance* a, const Name& n) {
    if (a) {
        auto it = a->values.find(n.text, n.hash.a);
        if (it != a->values.end() && it->second.kind != Kind::unknown) return &it->second;
        if (a->object >= 0) return o.property(a->object, n.text, n.hash);
    }
    return nullptr;
}
const Value* dataProp(const Objects& o, const Value* ref, const Name& n) {
    if (!ref) return nullptr;
    if (ref->instance) return propOf(o, ref->instance, n);
    if (ref->object >= 0) return o.property(ref->object, n.text, n.hash);
    return nullptr;
}
bool truthOf(const Value* v) { return v && pv::vm::truth(*v); }
double numOf(const Value* v, double other = 0) {
    if (!v || v->kind == Kind::unknown) return other;
    return pv::vm::number(*v);
}

void identity(Xf& x) { std::memset(x.m, 0, sizeof(x.m)); x.m[0] = x.m[4] = x.m[8] = 1; }
// FTransform relative, rows X, Y, Z (scaled) and T; UE FRotationMatrix(Pitch, Yaw, Roll).
struct Relative { double loc[3] = {0, 0, 0}, rot[3] = {0, 0, 0}, scl[3] = {1, 1, 1}; };   // rot: pitch, yaw, roll
Relative relativeOf(const Value* loc, const Value* rot, const Value* scl) {
    Relative r;
    r.loc[0] = fld(loc, "X", 0); r.loc[1] = fld(loc, "Y", 0); r.loc[2] = fld(loc, "Z", 0);
    r.rot[0] = fld(rot, "Pitch", 0); r.rot[1] = fld(rot, "Yaw", 0); r.rot[2] = fld(rot, "Roll", 0);
    r.scl[0] = fld(scl, "X", 1); r.scl[1] = fld(scl, "Y", 1); r.scl[2] = fld(scl, "Z", 1);
    return r;
}
void relativeMatrix(const Relative& rel, double m[12]) {
    const double p = rel.rot[0] * deg, y = rel.rot[1] * deg, r = rel.rot[2] * deg;
    const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(r), cr = std::cos(r);
    const double sx = rel.scl[0], syy = rel.scl[1], sz = rel.scl[2];
    const double rows[9] = {cp * cy, cp * sy, sp,
                            sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp,
                            -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
    for (int k = 0; k < 3; ++k) { m[k] = rows[k] * sx; m[3 + k] = rows[3 + k] * syy; m[6 + k] = rows[6 + k] * sz; }
    m[9] = rel.loc[0]; m[10] = rel.loc[1]; m[11] = rel.loc[2];
}
void relativeValues(const Value* loc, const Value* rot, const Value* scl, double m[12]) {
    relativeMatrix(relativeOf(loc, rot, scl), m);
}
// child (relative to parent) then parent: world = child * parent.
void compose(const double c[12], const double p[12], double out[12]) {
    double r[12];
    for (int row = 0; row < 4; ++row) {
        const double x = c[3 * row], y = c[3 * row + 1], z = c[3 * row + 2];
        for (int k = 0; k < 3; ++k) r[3 * row + k] = x * p[k] + y * p[3 + k] + z * p[6 + k] + (row == 3 ? p[9 + k] : 0);
    }
    std::memcpy(out, r, sizeof(r));
}
void compose(const double c[12], const Xf& p, Xf& out) { compose(c, p.m, out.m); }
void compose(const double c[12], const Xf& p, double out[12]) { compose(c, p.m, out); }
void pointOf(const Xf& x, double px, double py, double pz, double out[3]) {
    for (int k = 0; k < 3; ++k) out[k] = px * x.m[k] + py * x.m[3 + k] + pz * x.m[6 + k] + x.m[9 + k];
}


// ---- components of an actor (level export components or the SCS templates) -------------------
const std::vector<CompDef>& scsComponents(const Objects& o, int classObj) {
    static const std::vector<CompDef> empty;
    static std::map<std::pair<const Objects*,int>, std::vector<CompDef>> cache;
    const auto cacheKey = std::make_pair(&o, classObj);
    auto cached = cache.find(cacheKey);
    if (cached != cache.end()) return cached->second;
    std::vector<CompDef> out;
    if (classObj < 0 || std::size_t(classObj) >= o.all.size()) return empty;
    const Value* scs = o.property(classObj, "SimpleConstructionScript");
    const int scsObj = objectOf(scs);
    if (scsObj < 0) return empty;
    const Value* nodes = o.property(scsObj, "AllNodes");
    if (!nodes) return empty;
    std::map<int, int> nodeIndex;             // SCS_Node object -> component index
    for (auto& e : nodes->items) {
        const int node = objectOf(&e);
        if (node < 0) continue;
        const Value* tmpl = o.property(node, "ComponentTemplate");
        const Value* name = o.property(node, "InternalVariableName");
        CompDef c;
        c.obj = objectOf(tmpl);
        c.tmpl = c.obj;
        if (name) c.name = name->s;
        if (c.name.empty() && c.obj >= 0) c.name = o.all[std::size_t(c.obj)].name;
        nodeIndex[node] = int(out.size());
        out.push_back(c);
    }
    for (auto& e : nodes->items) {
        const int node = objectOf(&e);
        auto it = nodeIndex.find(node);
        if (it == nodeIndex.end()) continue;
        const Value* children = o.property(node, "ChildNodes");
        if (!children) continue;
        for (auto& ch : children->items) {
            auto ci = nodeIndex.find(objectOf(&ch));
            if (ci != nodeIndex.end() && ci->second != it->second) out[std::size_t(ci->second)].parent = it->second;
        }
    }
    return cache.emplace(cacheKey, std::move(out)).first->second;
}
bool isLevelActor(const Objects& o, const Instance* a) {
    if (!a || a->object < 0 || std::size_t(a->object) >= o.all.size()) return false;
    const int outer = o.all[std::size_t(a->object)].outer;
    return outer >= 0 && std::size_t(outer) < o.all.size() && o.all[std::size_t(outer)].cls == "Level";
}
std::vector<CompDef> actorComponents(Machine& vm, const Objects& o, const Instance* a, bool level) {
    const int classObj = a ? (a->classObject >= 0 ? a->classObject : (a->object >= 0 ? o.all[std::size_t(a->object)].classObject : -1)) : -1;
    const std::vector<CompDef>& scs = scsComponents(o, classObj);
    if (!level) {
        // R065: no name maps for the per-frame non-level path (drinks, sprites, Fam).
        std::vector<CompDef> out = scs;
        std::map<Instance*, int> instIndex;
        for (std::size_t k = 0; k < out.size(); ++k) {
            if (a) {
                auto it = a->values.find(out[k].name);
                if (it != a->values.end() && it->second.kind == Kind::object) out[k].inst = vm.instance(it->second);
            }
            if (out[k].inst) instIndex[out[k].inst] = int(k);
        }
        for (std::size_t k = 0; k < out.size(); ++k) {
            if (!out[k].inst) continue;
            auto it = out[k].inst->values.find("AttachParent");
            if (it == out[k].inst->values.end() || it->second.kind != Kind::object) continue;
            Instance* parent = vm.instance(it->second);
            auto found = instIndex.find(parent);
            if (parent && found != instIndex.end() && found->second != int(k)) out[k].parent = found->second;
        }
        return out;
    }
    std::map<std::string, int> tmplByName;
    std::map<std::string, std::string> parentNameByName;
    for (std::size_t k = 0; k < scs.size(); ++k) {
        tmplByName[scs[k].name] = scs[k].tmpl;
        if (scs[k].parent >= 0) parentNameByName[scs[k].name] = scs[std::size_t(scs[k].parent)].name;
    }
    std::vector<CompDef> out;
    if (!a || a->object < 0 || std::size_t(a->object) >= o.all.size()) return out;
    static std::map<std::tuple<const Objects*,int,const Instance*>, std::vector<CompDef>> levelCache;
    static const bool listed = forgets(levelCache, [](const auto& k) { return std::get<2>(k); });
    (void)listed;
    const auto levelKey = std::make_tuple(&o, a->object, a);
    auto levelIt = levelCache.find(levelKey);
    if (levelIt != levelCache.end()) return levelIt->second;
    std::map<int, int> byObj;
    auto add = [&](int obj, const std::string& name) {
        if (obj < 0 || std::size_t(obj) >= o.all.size()) return;
        if (o.all[std::size_t(obj)].cls.find("Component") == std::string::npos) return;
        if (byObj.count(obj)) return;
        CompDef c;
        c.obj = obj;
        c.name = name.empty() ? o.all[std::size_t(obj)].name : name;
        auto t = tmplByName.find(c.name);
        if (t != tmplByName.end()) c.tmpl = t->second;
        Value v;
        v.kind = Kind::object;
        v.object = obj;
        c.inst = vm.instance(v);
        byObj[obj] = int(out.size());
        out.push_back(c);
    };
    for (auto& p : o.all[std::size_t(a->object)].props) {
        if (p.kind == Kind::object) add(p.object, p.name);
        else if (p.kind == Kind::array) for (auto& e : p.items) if (e.kind == Kind::object) add(e.object, std::string());
    }
    if (const Value* root = o.property(a->object, "RootComponent")) add(objectOf(root), std::string());
    std::map<Instance*, int> instIndex;
    for (std::size_t k = 0; k < out.size(); ++k) if (out[k].inst) instIndex[out[k].inst] = int(k);
    for (std::size_t k = 0; k < out.size(); ++k) {
        int parent = -1;
        if (out[k].inst) {
            auto it = out[k].inst->values.find("AttachParent");
            if (it != out[k].inst->values.end() && it->second.kind == Kind::object) {
                Instance* p = vm.instance(it->second);
                auto found = instIndex.find(p);
                if (p && found != instIndex.end() && found->second != int(k)) parent = found->second;
            }
        }
        if (parent < 0) {
            const Value* ap = o.property(out[k].obj, "AttachParent");
            auto it = byObj.find(objectOf(ap));
            if (it != byObj.end() && it->second != int(k)) parent = it->second;
        }
        if (parent < 0) {
            auto pn = parentNameByName.find(out[k].name);
            if (pn != parentNameByName.end())
                for (std::size_t j = 0; j < out.size(); ++j) if (out[j].name == pn->second && j != k) parent = int(j);
        }
        out[k].parent = parent;
    }
    if (out.empty()) return scs;
    levelCache.emplace(levelKey, out);
    return out;
}
struct CompSet {
    std::vector<CompDef> comps;
    std::vector<Xf> world;
    int find(const char* name) const {
        for (std::size_t k = 0; k < comps.size(); ++k) if (comps[k].name == name) return int(k);
        return -1;
    }
};
const Value* compProp(const Objects& o, const CompDef& c, const Name& n) {
    if (c.inst) {
        auto it = c.inst->values.find(n.text, n.hash.a);
        if (it != c.inst->values.end() && it->second.kind != Kind::unknown) return &it->second;
        if (c.inst->object >= 0) {
            const Value* v = o.property(c.inst->object, n.text, n.hash);
            if (v && v->kind != Kind::unknown) return v;
        }
    }
    if (c.obj >= 0) {
        const Value* v = o.property(c.obj, n.text, n.hash);
        if (v && v->kind != Kind::unknown) return v;
    }
    if (c.tmpl >= 0) return o.property(c.tmpl, n.text, n.hash);
    return nullptr;
}
void computeWorldOf(std::size_t idx, const std::vector<CompDef>& comps, const std::vector<Xf>& local,
                    const Xf& actor, std::vector<Xf>& world, std::vector<char>& done, int depth = 0) {
    if (done[idx]) return;
    done[idx] = 1;
    const int parent = comps[idx].parent;
    if (parent >= 0 && std::size_t(parent) < comps.size() && parent != int(idx) && depth < 32) {
        computeWorldOf(std::size_t(parent), comps, local, actor, world, done, depth + 1);
        compose(local[idx].m, world[std::size_t(parent)], world[idx].m);
    } else compose(local[idx].m, actor, world[idx]);
}
using Tune = std::function<void(const std::vector<CompDef>&, std::vector<Xf>&)>;
CompSet actorGeometry(Machine& vm, const Objects& o, Instance* a, bool level, const Xf& actorXf, const Tune& tune = Tune()) {
    CompSet g;
    g.comps = actorComponents(vm, o, a, level);
    const std::size_t n = g.comps.size();
    std::vector<Xf> local(n);
    for (std::size_t k = 0; k < n; ++k)
        relativeValues(compProp(o, g.comps[k], nLocation), compProp(o, g.comps[k], nRotation),
                       compProp(o, g.comps[k], nScale), local[k].m);
    if (tune) tune(g.comps, local);
    g.world.resize(n);
    std::vector<char> done(n, 0);
    for (std::size_t k = 0; k < n; ++k) computeWorldOf(k, g.comps, local, actorXf, g.world, done);
    return g;
}
// Geometry of a spawned actor (glasses, drinks, sprites) for this frame. The component list is
// rebuilt only when a component instance or its parent has changed, a local matrix only when its
// location, rotation or scale has (both are compared on every call). R078.
template <class Tuner>
const CompSet& spawnedGeometry(Machine& vm, const Objects& o, Instance* a, const Xf& actorXf, const Tuner& tune) {
    struct Entry {
        const std::vector<CompDef>* scs = nullptr;
        std::vector<Name> names;
        std::vector<Instance*> parents;
        std::vector<Relative> relative;
        std::vector<Xf> own, local;
        std::vector<char> done;
        CompSet set;
    };
    static std::map<const Instance*, Entry> cache;
    static const bool listed = forgets(cache, [](const Instance* k) { return k; });
    (void)listed;
    if (cache.size() > 256) cache.clear();
    Entry& e = cache[a];
    const int classObj = a->classObject >= 0 ? a->classObject : (a->object >= 0 ? o.all[std::size_t(a->object)].classObject : -1);
    const std::vector<CompDef>& scs = scsComponents(o, classObj);
    auto instanceOf = [&](std::size_t k) -> Instance* {
        auto it = a->values.find(e.names[k].text, e.names[k].hash.a);
        return it != a->values.end() && it->second.kind == Kind::object ? vm.instance(it->second) : nullptr;
    };
    auto parentOf = [&](Instance* inst) -> Instance* {
        if (!inst) return nullptr;
        auto it = inst->values.find(nAttachParent.text, nAttachParent.hash.a);
        return it != inst->values.end() && it->second.kind == Kind::object ? vm.instance(it->second) : nullptr;
    };
    bool same = e.scs == &scs && e.set.comps.size() == scs.size();
    for (std::size_t k = 0; same && k < scs.size(); ++k) {
        Instance* inst = instanceOf(k);
        same = inst == e.set.comps[k].inst && parentOf(inst) == e.parents[k];
    }
    const std::size_t n = scs.size();
    if (!same) {
        e.scs = &scs;
        e.set.comps = actorComponents(vm, o, a, false);
        e.names.clear();
        e.parents.clear();
        for (const CompDef& c : scs) e.names.emplace_back(c.name.c_str());
        for (const CompDef& c : e.set.comps) e.parents.push_back(parentOf(c.inst));
        e.relative.assign(n, Relative{});
        e.own.assign(n, Xf{});
        for (std::size_t k = 0; k < n; ++k) relativeMatrix(e.relative[k], e.own[k].m);
        e.set.world.resize(n);
    }
    for (std::size_t k = 0; k < n; ++k) {
        const CompDef& c = e.set.comps[k];
        const Relative now = relativeOf(compProp(o, c, nLocation), compProp(o, c, nRotation), compProp(o, c, nScale));
        if (!std::memcmp(&now, &e.relative[k], sizeof(now))) continue;
        e.relative[k] = now;
        relativeMatrix(now, e.own[k].m);
    }
    e.local = e.own;
    tune(e.set.comps, e.local);
    e.done.assign(n, 0);
    for (std::size_t k = 0; k < n; ++k) computeWorldOf(k, e.set.comps, e.local, actorXf, e.set.world, e.done);
    return e.set;
}
// R065: static level actors (Board, handlers, level paper props) never change their
// component transforms; cache the computed CompSet instead of rebuilding all component
// matrices with property lookups on every frame.
const CompSet& levelGeometry(Machine& vm, const Objects& o, Instance* a) {
    static const CompSet empty;
    static std::map<std::pair<const Objects*,const Instance*>,CompSet> cache;
    static const bool listed=forgets(cache,[](const auto& k) { return k.second; });
    (void)listed;
    if (!a) return empty;
    const auto key=std::make_pair(&o,static_cast<const Instance*>(a));
    auto it=cache.find(key);
    if (it!=cache.end()) return it->second;
    Xf identityXf; identity(identityXf);
    return cache.emplace(key,actorGeometry(vm,o,a,true,identityXf)).first->second;
}
// The scoreboard slides in, turns, tilts and shakes by its timelines (R083): its geometry is built
// again when a component was given another place. moved: components away from their place in the level.
const CompSet& movingGeometry(Machine& vm, const Objects& o, Instance* a, std::map<int, std::array<double, 12>>& moved) {
    const CompSet& rest = levelGeometry(vm, o, a);
    struct Entry {
        std::vector<Relative> relative;
        CompSet set;
        bool away = false;
    };
    static std::map<std::pair<const Objects*, const Instance*>, Entry> cache;
    static const bool listed = forgets(cache, [](const auto& k) { return k.second; });
    (void)listed;
    Entry& e = cache[std::make_pair(&o, static_cast<const Instance*>(a))];
    const std::size_t n = rest.comps.size();
    bool given = false, same = e.relative.size() == n;
    if (!same) e.relative.assign(n, Relative{});
    for (std::size_t k = 0; k < n; ++k) {
        Instance* inst = rest.comps[k].inst;
        if (!inst) continue;
        auto own = [&](const Name& name) -> const Value* {
            auto it = inst->values.find(name.text, name.hash.a);
            return it != inst->values.end() ? &it->second : nullptr;
        };
        const Value* loc = own(nLocation);
        const Value* rot = own(nRotation);
        const Value* scl = own(nScale);
        if (!loc && !rot && !scl) continue;
        given = true;
        const Relative now = relativeOf(loc, rot, scl);
        if (same && !std::memcmp(&now, &e.relative[k], sizeof(now))) continue;
        same = false;
        e.relative[k] = now;
    }
    if (!given) { moved.clear(); return rest; }
    if (!same) {
        Xf identityXf;
        identity(identityXf);
        e.set = actorGeometry(vm, o, a, true, identityXf);
        e.away = false;
        moved.clear();
        for (std::size_t k = 0; k < n; ++k) {
            double most = 0;
            for (int q = 0; q < 12; ++q) most = std::max(most, std::fabs(e.set.world[k].m[q] - rest.world[k].m[q]) * (q < 9 ? 10 : 1));
            if (most < 1e-3) continue;
            e.away = true;
            std::array<double, 12>& m = moved[rest.comps[k].obj];
            std::copy(e.set.world[k].m, e.set.world[k].m + 12, m.begin());
        }
    }
    return e.away ? e.set : rest;
}
bool componentVisible(const Objects& o, const CompDef& c) {
    if (const Value* v = compProp(o, c, nVisible)) if (!pv::vm::truth(*v)) return false;
    if (const Value* v = compProp(o, c, nHiddenInGame)) if (pv::vm::truth(*v)) return false;
    return true;
}

// ---- textures, meshes, sprites ---------------------------------------------------------------
constexpr int kTrimmed = -1;                 // in place of the slice: a picture cut to its visible part
std::map<std::tuple<int, int, int>, CachedImage>& imageCache() {
    static std::map<std::tuple<int, int, int>, CachedImage> cache;
    return cache;
}
std::uint32_t& drawTick() {                  // calls of drawActors()
    static std::uint32_t tick = 0;
    return tick;
}
const CachedImage* keepImage(pv::io::Mount& mount, int texture, int slice, int limit, const pv::io::Texture& t, CachedImage&& img, bool ahead) {
    static const bool traced = std::getenv("PV_TEXTRACE") != nullptr;
    if (traced) std::fprintf(stderr, "scene picture %s %s %ux%u -> %dx%d limit %d%s%s\n", mount.objects()->all[std::size_t(texture)].name.c_str(),
                             t.format.c_str(), unsigned(t.width), unsigned(t.height), img.w, img.h, limit, slice == kTrimmed ? " trimmed" : "",
                             ahead ? " ahead" : "");
    img.used = drawTick();
    auto inserted = imageCache().insert_or_assign(std::make_tuple(texture, slice, limit), std::move(img)).first;
    return inserted->second.w ? &inserted->second : nullptr;
}
const CachedImage* imageOf(pv::io::Mount& mount, int texture, int slice, int limit) {
    if (texture < 0) return nullptr;
    auto& cache = imageCache();
    auto it = cache.find(std::make_tuple(texture, slice, limit));
    if (it != cache.end()) { it->second.used = drawTick(); return it->second.w ? &it->second : nullptr; }
    pv::watchdog::Scope textureScope("load/texture");
    CachedImage img;
    pv::io::Texture t;
    pv::io::U w = 0, h = 0;
    if (mount.texture(texture, pv::io::U(limit), t, w, h, img.rgba, pv::io::U(std::max(0, slice)), slice == kTrimmed ? &img.trim : nullptr) == pv::io::Status::ok) {
        img.w = int(w); img.h = int(h);
    } else img.rgba.clear();
    return keepImage(mount, texture, slice, limit, t, std::move(img), false);
}
// R085: a trimmed picture without waiting for it. late: it is being prepared by the thread of
// Mount. Without that thread it is loaded here at once.
const CachedImage* pictureOf(pv::io::Mount& mount, int texture, int limit, bool& late, bool wanted = true) {
    if (texture < 0) return nullptr;
    auto it = imageCache().find(std::make_tuple(texture, kTrimmed, limit));
    if (it != imageCache().end()) { if (wanted) it->second.used = drawTick(); return it->second.w ? &it->second : nullptr; }
    if (pv::io::Mount::aheadPossible()) {
        CachedImage img;
        pv::io::Texture t;
        pv::io::U w = 0, h = 0;
        const int got = mount.textureTake(texture, pv::io::U(limit), 0, t, w, h, img.rgba, &img.trim, wanted);
        if (got > 0) {
            img.w = int(w); img.h = int(h);
            return keepImage(mount, texture, kTrimmed, limit, t, std::move(img), true);
        }
        if (got == 0 || mount.textureAhead(texture, pv::io::U(limit), 0, wanted, true)) { late = true; return nullptr; }
        if (!wanted) return nullptr;
    }
    return imageOf(mount, texture, kTrimmed, limit);
}
// Pictures that were not drawn for a while make room for others. The command lists of the latest
// frames may still point into the rest.
void trimImages() {
    if (!pv::io::Mount::aheadPossible()) return;
    constexpr std::size_t kKept = 24u * 1024 * 1024;
    constexpr std::uint32_t kIdle = 300;
    auto& cache = imageCache();
    std::size_t bytes = 0;
    for (const auto& [key, img] : cache) bytes += img.rgba.size();
    while (bytes > kKept) {
        auto oldest = cache.end();
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            // Digits and the like cost little and are drawn again and again.
            if (it->second.rgba.size() < 64 * 1024 || drawTick() - it->second.used < kIdle) continue;
            if (oldest == cache.end() || drawTick() - it->second.used > drawTick() - oldest->second.used) oldest = it;
        }
        if (oldest == cache.end()) return;
        bytes -= oldest->second.rgba.size();
        cache.erase(oldest);
    }
}
// Puts the corners of a flat item around the trimmed picture; its depth stays that of the whole one.
bool fitTrimmed(Item& item, const CachedImage& img) {
    const std::vector<WUV>& v = item.verts;
    if (v.size() < 3 || !img.trim.w || !img.trim.h) return false;
    double lo[2] = {1e30, 1e30}, hi[2] = {-1e30, -1e30};
    if (!item.hasCenter) {
        double sum[3] = {0, 0, 0};
        for (const WUV& p : v) { sum[0] += p.x; sum[1] += p.y; sum[2] += p.z; }
        for (int k = 0; k < 3; ++k) item.center[k] = sum[k] / double(v.size());
        item.hasCenter = true;
    }
    for (const WUV& p : v) {
        lo[0] = std::min(lo[0], p.u); hi[0] = std::max(hi[0], p.u);
        lo[1] = std::min(lo[1], p.v); hi[1] = std::max(hi[1], p.v);
    }
    const double full[2] = {double(img.trim.w), double(img.trim.h)};
    const double at[2] = {double(img.trim.x), double(img.trim.y)}, size[2] = {double(img.w), double(img.h)};
    for (int k = 0; k < 2; ++k) {
        lo[k] = std::max(lo[k], at[k] / full[k]);
        hi[k] = std::min(hi[k], (at[k] + size[k]) / full[k]);
        if (lo[k] >= hi[k]) return false;
    }
    // The place is linear in u and v: taken from the largest triangle of the item.
    double best = 0;
    std::size_t from = 0;
    for (std::size_t k = 0; k + 2 < v.size(); k += 3) {
        const double d = (v[k + 1].u - v[k].u) * (v[k + 2].v - v[k].v) - (v[k + 2].u - v[k].u) * (v[k + 1].v - v[k].v);
        if (std::fabs(d) > std::fabs(best)) { best = d; from = k; }
    }
    if (std::fabs(best) < 1e-12) return false;
    const WUV a = v[from], b = v[from + 1], c = v[from + 2];
    auto corner = [&](double pu, double pv) {
        const double du = pu - a.u, dv = pv - a.v;
        const double s = (du * (c.v - a.v) - dv * (c.u - a.u)) / best, t = (dv * (b.u - a.u) - du * (b.v - a.v)) / best;
        return WUV{a.x + s * (b.x - a.x) + t * (c.x - a.x), a.y + s * (b.y - a.y) + t * (c.y - a.y), a.z + s * (b.z - a.z) + t * (c.z - a.z),
                   (pu * full[0] - at[0]) / size[0], (pv * full[1] - at[1]) / size[1]};
    };
    const WUV p0 = corner(lo[0], lo[1]), p1 = corner(hi[0], lo[1]), p2 = corner(hi[0], hi[1]), p3 = corner(lo[0], hi[1]);
    item.verts = {p0, p1, p2, p0, p2, p3};
    item.trimmed = true;
    return true;
}
std::map<int, pv::io::StaticMeshData>& meshCache() {
    static std::map<int, pv::io::StaticMeshData> cache;
    return cache;
}
std::map<int, char>& meshTried() {
    static std::map<int, char> tried;
    return tried;
}
const pv::io::StaticMeshData* meshOf(pv::io::Mount& mount, int meshObj) {
    if (meshObj < 0) return nullptr;
    auto& cache = meshCache();
    auto it = cache.find(meshObj);
    if (it != cache.end()) return &it->second;
    auto& tried = meshTried();
    if (tried.count(meshObj)) return nullptr;
    pv::watchdog::Scope meshScope("load/mesh");
    tried[meshObj] = 1;
    pv::io::StaticMeshData data;
    std::string why;
    if (mount.staticMesh(meshObj, data, &why) != pv::io::Status::ok) return nullptr;
    return &cache.emplace(meshObj, std::move(data)).first->second;
}
int firstSpriteOfFlipbook(const Objects& o, int flipbook) {
    if (flipbook < 0) return -1;
    const Value* frames = o.property(flipbook, "KeyFrames");
    if (!frames) return -1;
    for (auto& f : frames->items) {
        const Value* sprite = f.field("Sprite");
        const int id = objectOf(sprite);
        if (id >= 0) return id;
    }
    return -1;
}
int flipbookSpriteAt(const Objects& o, int flipbook, double time) {
    if (flipbook < 0) return -1;
    const Value* frames = o.property(flipbook, "KeyFrames");
    if (!frames || frames->items.empty()) return -1;
    const Value* rate = o.property(flipbook, "FramesPerSecond");
    const double fps = rate && numOf(rate, 0) > 0 ? numOf(rate) : 15.0;
    const std::int64_t want = time > 0 ? std::int64_t(std::floor(time * fps)) : 0;
    std::int64_t at = 0;
    int last = -1;
    for (auto& f : frames->items) {
        const int sprite = objectOf(f.field("Sprite"));
        const Value* run = f.field("FrameRun");
        const std::int64_t n = std::max<std::int64_t>(1, run ? std::int64_t(std::llround(numOf(run, 1))) : 1);
        if (sprite >= 0) last = sprite;
        if (want < at + n) return sprite >= 0 ? sprite : last;
        at += n;
    }
    return last;
}
struct Cam {
    double f[3], r[3], u[3], cx, cy, cz, focal, nearZ;
    int W, H;
};
Cam makeCamera(const pv::scene::Camera& c, int w, int h) {
    Cam cam{};
    const double yaw = c.yaw * deg, pitch = c.pitch * deg, roll = c.roll * deg;
    cam.f[0] = std::cos(pitch) * std::cos(yaw); cam.f[1] = std::cos(pitch) * std::sin(yaw); cam.f[2] = std::sin(pitch);
    // Same UE FRotationMatrix(Pitch, Yaw, Roll) basis as scene.cpp.
    const double r0[3] = {-std::sin(yaw), std::cos(yaw), 0};
    const double u0[3] = {-std::sin(pitch) * std::cos(yaw), -std::sin(pitch) * std::sin(yaw), std::cos(pitch)};
    const double cr = std::cos(roll), sr = std::sin(roll);
    for (int k = 0; k < 3; ++k) {
        cam.r[k] = cr * r0[k] - sr * u0[k];
        cam.u[k] = sr * r0[k] + cr * u0[k];
    }
    cam.cx = c.x; cam.cy = c.y; cam.cz = c.z;
    cam.focal = (w / 2.0) / std::tan(c.fov * deg / 2);
    cam.nearZ = 5;
    cam.W = w; cam.H = h;
    return cam;
}
bool addSprite(const Objects& o, int spriteObj, const Xf& world, const double tint[4], std::vector<Item>& items) {
    if (spriteObj < 0 || std::size_t(spriteObj) >= o.all.size()) return false;
    const Value* tex = o.property(spriteObj, "BakedSourceTexture");
    Item item;
    item.tex = objectOf(tex);
    std::memcpy(item.tint, tint, sizeof(item.tint));
    const Value* ppuVal = o.property(spriteObj, "PixelsPerUnrealUnit");
    double ppu = numOf(ppuVal, 1.0);
    if (std::fabs(ppu) < 1e-6) ppu = 1.0;
    const Value* data = o.property(spriteObj, "BakedRenderData");
    if (data && data->items.size() >= 3) {
        for (auto& v : data->items) {
            const double x = fld(&v, "X", 0), y = fld(&v, "Y", 0);          // baked in centimetres already
            const double u = fld(&v, "Z", 0), vv = fld(&v, "W", 0);
            double wxyz[3];
            pointOf(world, x, 0, y, wxyz);
            item.verts.push_back({wxyz[0], wxyz[1], wxyz[2], u, vv});
        }
    } else {
        const Value* dim = o.property(spriteObj, "BakedSourceDimension");
        double w = fld(dim, "X", 0), h = fld(dim, "Y", 0);
        if (w <= 0 || h <= 0) return false;
        const double xs[4] = {-w / 2 / ppu, w / 2 / ppu, w / 2 / ppu, -w / 2 / ppu};
        const double ys[4] = {-h / 2 / ppu, -h / 2 / ppu, h / 2 / ppu, h / 2 / ppu};
        const double us[4] = {0, 1, 1, 0}, vs[4] = {1, 1, 0, 0};
        const int order[6] = {0, 1, 2, 0, 2, 3};
        for (int k = 0; k < 6; ++k) {
            const int i = order[k];
            double wxyz[3];
            pointOf(world, xs[i], 0, ys[i], wxyz);
            item.verts.push_back({wxyz[0], wxyz[1], wxyz[2], us[i], vs[i]});
        }
    }
    if (item.verts.size() == 4) {
        const WUV v0 = item.verts[0], v1 = item.verts[1], v2 = item.verts[2], v3 = item.verts[3];
        item.verts = {v0, v1, v2, v0, v2, v3};
    }
    if (item.verts.size() < 3 || item.tex < 0) return false;
    items.push_back(std::move(item));
    return true;
}
// Sizes asked for (R085). The frames of Fam are 1920x1080 and fill the screen: halved once, one of
// 2560x1440 as well; her figure in the search is 2220x4312. The glass has 1200x1200, the fire 700x700.
constexpr int kFamLimit = 1280, kSpriteLimit = 360;
// A sprite with its trimmed picture. False while the picture is being prepared (late) or missing.
bool addPicture(pv::io::Mount& mount, const Objects& o, int sprite, const Xf& world, const double tint[4], int limit,
                std::vector<Item>& items, bool& late) {
    if (sprite < 0 || std::size_t(sprite) >= o.all.size()) return false;
    const CachedImage* img = pictureOf(mount, objectOf(o.property(sprite, "BakedSourceTexture")), limit, late);
    if (!img || !addSprite(o, sprite, world, tint, items)) return false;
    items.back().limit = limit;
    items.back().smooth = true;
    if (!fitTrimmed(items.back(), *img)) items.pop_back();      // nothing to see in it
    return true;
}
bool addMesh(pv::io::Mount& mount, int meshObj, const Xf& world, int tex, int slice, const double tint[4], std::vector<Item>& items) {
    const pv::io::StaticMeshData* m = meshOf(mount, meshObj);
    if (!m || tex < 0 || m->indices.empty()) return false;
    if (gfx::backend()) {
        // Shelf, bottles and the cone of light are 67 thousand vertices: converting them for the GPU
        // took most of a frame on the console (R081). Its depth is that of the mean vertex.
        struct Middle { const pv::io::StaticMeshData* mesh = nullptr; double at[3] = {0, 0, 0}; };
        static std::map<int, Middle> middles;
        Middle& middle = middles[meshObj];
        if (middle.mesh != m) {
            middle = Middle{};
            middle.mesh = m;
            std::size_t n = 0;
            for (pv::io::U idx : m->indices) if (std::size_t(idx) < m->vertices) {
                for (int k = 0; k < 3; ++k) middle.at[k] += m->positions[3 * std::size_t(idx) + std::size_t(k)];
                ++n;
            }
            if (n) for (double& v : middle.at) v /= double(n);
        }
        Item item;
        item.tex = tex; item.slice = slice;
        std::memcpy(item.tint, tint, sizeof(item.tint));
        item.mesh = m; item.meshObj = meshObj; item.world = world;
        pointOf(world, middle.at[0], middle.at[1], middle.at[2], item.center);
        item.hasCenter = true;
        items.push_back(std::move(item));
        return true;
    }
    struct MeshCacheEntry {
        int mesh=-1, tex=-1, slice=0;
        double world[12]{}, tint[4]{};
        std::shared_ptr<std::vector<gfx::Vertex3D>> verts;
        double center[3]{};
    };
    static std::map<std::uint64_t, MeshCacheEntry> meshVertexCache;
    std::uint32_t lane[2]={2166136261u,0x9747b28cu};
    auto mix=[&lane](const void* data, std::size_t n) {
        const unsigned char* p=static_cast<const unsigned char*>(data);
        for (std::size_t k=0;k+4<=n;k+=4) {
            std::uint32_t word;
            std::memcpy(&word,p+k,4);
            lane[0]=(lane[0]^word)*16777619u;
            lane[0]^=lane[0]>>13;
            lane[1]=(lane[1]+word)*0x5bd1e995u;
            lane[1]^=lane[1]>>15;
        }
    };
    const int part[3]={meshObj,tex,slice};
    mix(part,sizeof(part));
    mix(world.m,sizeof(world.m));
    mix(tint,4*sizeof(double));
    const std::uint64_t key=(std::uint64_t(lane[0])<<32)|lane[1];
    auto cached=meshVertexCache.find(key);
    const bool hit=cached!=meshVertexCache.end() && cached->second.mesh==meshObj && cached->second.tex==tex &&
                   cached->second.slice==slice &&
                   !std::memcmp(cached->second.world,world.m,sizeof(world.m)) &&
                   !std::memcmp(cached->second.tint,tint,4*sizeof(double));
    Item item;
    item.tex=tex; item.slice=slice;
    std::memcpy(item.tint,tint,sizeof(item.tint));
    if (hit) {
        item.sharedVerts=cached->second.verts;
        std::memcpy(item.center,cached->second.center,sizeof(item.center));
        item.hasCenter=true;
        items.push_back(std::move(item));
        return true;
    }
    auto verts=std::make_shared<std::vector<gfx::Vertex3D>>();
    verts->reserve(m->indices.size());
    double sum[3]={0,0,0};
    const double r=tint[0], g=tint[1], b=tint[2], a=tint[3];
    for (pv::io::U idx : m->indices) {
        if (std::size_t(idx) >= m->vertices) continue;
        const float* p = &m->positions[3 * std::size_t(idx)];
        double wxyz[3];
        pointOf(world, p[0], p[1], p[2], wxyz);
        const double u = m->uvs.size() > 2 * std::size_t(idx) + 1 ? m->uvs[2 * std::size_t(idx)] : 0;
        const double v = m->uvs.size() > 2 * std::size_t(idx) + 1 ? m->uvs[2 * std::size_t(idx) + 1] : 0;
        gfx::Vertex3D vx;
        vx.x=wxyz[0]; vx.y=wxyz[1]; vx.z=wxyz[2]; vx.u=u; vx.v=v;
        vx.r=r; vx.g=g; vx.b=b; vx.a=a;
        verts->push_back(vx);
        sum[0]+=wxyz[0]; sum[1]+=wxyz[1]; sum[2]+=wxyz[2];
    }
    if (verts->size() < 3) return false;
    item.sharedVerts=verts;
    const double count=double(verts->size());
    item.center[0]=sum[0]/count; item.center[1]=sum[1]/count; item.center[2]=sum[2]/count;
    item.hasCenter=true;
    if (meshVertexCache.size()>=128) meshVertexCache.clear();
    MeshCacheEntry entry;
    entry.mesh=meshObj; entry.tex=tex; entry.slice=slice;
    std::memcpy(entry.world,world.m,sizeof(world.m));
    std::memcpy(entry.tint,tint,4*sizeof(double));
    entry.verts=verts;
    std::memcpy(entry.center,item.center,sizeof(item.center));
    meshVertexCache.emplace(key,std::move(entry));
    items.push_back(std::move(item));
    return true;
}

// ---- Fam video (R035): PAK range source and one decoder per movie file ---------------
struct PakMovieSource {
    const pv::io::Pak* pak = nullptr;
    pv::io::PakFile file;
    std::shared_ptr<pv::video::FileSource> local;   // R037 re-encoded replacement file
    std::uint64_t size() const { return local ? local->size() : file.size; }
    static bool read(void* context, std::uint64_t offset, pv::video::Byte* dst, std::uint32_t len) {
        auto* self = static_cast<PakMovieSource*>(context);
        if (!self) return false;
        if (self->local) return self->local->read(offset, dst, len);
        return self->pak &&
               self->pak->readRange(self->file, offset, dst, pv::io::U(len)) == pv::io::Status::ok;
    }
};
struct FamVideoEntry {
    std::unique_ptr<PakMovieSource> source;
    std::unique_ptr<pv::video::Decoder> decoder;
    bool openFailed = false;
    std::uint64_t lastUse = 0;
};
std::map<std::string, FamVideoEntry>& famVideoCache() {
    static std::map<std::string, FamVideoEntry> cache;
    return cache;
}
// late: the picture on the screen is not of this clip yet; broken: it never will be.
std::string famShownClip;                    // empty: the picture on the screen is not of a movie
const pv::video::Decoder* famHeldFrame() {   // the picture shown last, while the next one is prepared
    const auto last = famVideoCache().find(famShownClip);
    return last != famVideoCache().end() && last->second.decoder && last->second.decoder->hold() ? last->second.decoder.get() : nullptr;
}
const pv::video::Decoder* famVideoFrame(Machine& vm, pv::io::Mount& mount, const std::string& file,
                                        double time, bool loop, bool& late, bool& broken) {
    late = broken = false;
    pv::watchdog::Scope videoScope("video/decode");
    auto& cache = famVideoCache();
    static std::uint64_t useTick = 0;
    // R063: keep a few clips cached by file (standby + reaction on the board) instead of
    // dropping the whole cache whenever another clip is requested. The decoder itself
    // owns one hardware context at a time and evicts it only on a real clip change.
    auto it = cache.find(file);
    if (it == cache.end()) {
#ifdef __vita__
        constexpr std::size_t kMaxFamClips = 3;             // the output rings kept by video_vita.cpp
#else
        constexpr std::size_t kMaxFamClips = 4;
#endif
        while (cache.size() >= kMaxFamClips) {
            auto oldest = cache.begin();
            for (auto c = cache.begin(); c != cache.end(); ++c)
                if (c->second.lastUse < oldest->second.lastUse) oldest = c;
            cache.erase(oldest);
        }
        FamVideoEntry entry;
        entry.source = std::make_unique<PakMovieSource>();
        // R037: a re-encoded replacement in overrideDir() is read instead of the PAK movie.
        std::string overridePath;
        if (pv::video::findOverride(file, overridePath)) {
            entry.source->local = std::make_shared<pv::video::FileSource>();
            if (!entry.source->local->open(overridePath)) entry.source->local.reset();
        }
        if (!entry.source->local) {
            entry.source->pak = mount.pak();
            if (!entry.source->pak || !entry.source->pak->find(file, entry.source->file)) {
                entry.openFailed = true;
                if (vm.trace) vm.trace("fam video not found " + file);
            }
        }
        if (!entry.openFailed) {
            pv::video::Input input;
            input.context = entry.source.get();
            input.read = &PakMovieSource::read;
            input.size = entry.source->size();
            entry.decoder = pv::video::createDecoder();
            if (!entry.decoder || !entry.decoder->open(input, 1280, 720)) {
                entry.openFailed = true;
                if (vm.trace) vm.trace("fam video open failed " + file + " " +
                                       (entry.decoder ? entry.decoder->error() : std::string("no decoder")));
                entry.decoder.reset();
            } else {
                entry.decoder->setBackground(true);
            }
        }
        it = cache.emplace(file, std::move(entry)).first;
    }
    it->second.lastUse = ++useTick;
    // R081: until the clip has a picture of its own the last one of the clip before stays. The
    // standby flipbook used to be drawn instead: another animation, at a quarter of the size.
    pv::video::Decoder* clip = it->second.openFailed ? nullptr : it->second.decoder.get();
    bool picture = false;
    if (clip) {
        clip->setLoop(loop);
        picture = clip->frame(time);
        if (picture && clip->current()) { famShownClip = file; return clip; }
        broken = !clip->isOpen();
    } else {
        broken = true;
    }
    late = !broken;
    const auto last = cache.find(famShownClip);
    if (last != cache.end() && last->second.decoder && last->second.decoder->hold()) {
        last->second.lastUse = ++useTick;
        return last->second.decoder.get();
    }
    return picture ? clip : nullptr;
}
int resolveObjectRef(Machine& vm, const Value* v) {
    if (!v) return -1;
    if (v->object >= 0) return v->object;
    if (v->instance && v->instance->object >= 0) return v->instance->object;
    if (!v->s.empty() && v->s != "None" && v->s.compare(0, 6, "/Game/") == 0) {
        Value ref;
        ref.s = v->s;
        return vm.resolve(ref);
    }
    return -1;
}
// /Engine/BasicShapes/Plane: a 100x100 quad in local XY facing +Z. Under PlaneMovie's
// transform local +X is screen-right and local +Y is screen-down, so v=0 is at Y=-50.
void addVideoQuad(const Xf& world, const Byte* pixels, int pw, int ph, bool chroma,
                  const double tint[4], std::vector<Item>& items) {
    if (!pixels || pw <= 0 || ph <= 0) return;
    static const double corners[4][2] = {{-50, -50}, {50, -50}, {50, 50}, {-50, 50}};
    static const double uvs[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    static const int order[6] = {0, 1, 2, 0, 2, 3};
    Item item;
    item.tex = -1;
    item.pixels = pixels;
    item.pixelW = pw;
    item.pixelH = ph;
    item.chromaKey = chroma;
    std::memcpy(item.tint, tint, sizeof(item.tint));
    item.verts.reserve(6);
    for (int k = 0; k < 6; ++k) {
        const int i = order[k];
        double wxyz[3];
        pointOf(world, corners[i][0], corners[i][1], 0.0, wxyz);
        item.verts.push_back({wxyz[0], wxyz[1], wxyz[2], uvs[i][0], uvs[i][1]});
    }
    items.push_back(std::move(item));
}

// Cuts an upright quad (addVideoQuad) at the line of sight over an edge along X at (edgeY, edgeZ):
// the actors are drawn without the depth of the level.
void hideBehind(Item& item, double eyeY, double eyeZ, double edgeY, double edgeZ) {
    if (item.verts.size() != 6 || eyeZ <= edgeZ || eyeY <= edgeY) return;
    double low = 1e30, high = -1e30, vLow = 0, vHigh = 0;
    for (const WUV& v : item.verts) {
        if (v.z < low) { low = v.z; vLow = v.v; }
        if (v.z > high) { high = v.z; vHigh = v.v; }
    }
    const double y = item.verts[0].y;
    if (y >= edgeY || high - low < 1e-6) return;
    const double cut = eyeZ + (edgeZ - eyeZ) * (y - eyeY) / (edgeY - eyeY);
    if (cut <= low) return;
    if (cut >= high) { item.verts.clear(); return; }
    for (WUV& v : item.verts) if (v.z < cut) {
        v.v = vLow + (vHigh - vLow) * (cut - low) / (high - low);
        v.z = cut;
    }
}
// The tubes of the scoreboard with their liquid (state: maingame_boardfx.cpp) and the eyes of its skull.
// Their materials are procedural (M_BoardLiquid, M_BoardEye_Stylized, M_BoardEyeHalo): baked here into
// small pictures, colours by reference 16 (R087-EYE).
struct Paint {
    int w = 0, h = 0;
    std::vector<Byte> px;
    Paint(int width, int height, const std::function<void(double, double, double[4])>& at) : w(width), h(height) {
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            double c[4] = {0, 0, 0, 255};
            at((x + 0.5) / w, (y + 0.5) / h, c);
            for (double v : c) px.push_back(Byte(std::max(0.0, std::min(255.0, v + 0.5))));
        }
    }
};
const Paint& liquidPaint(int side) {                        // u around the tube, v up its 39.47 cm
    static const auto of = [](const double top[3], const double bottom[3], double seed) {
        return Paint(16, 128, [=](double u, double v, double c[4]) {
            const double z = v * 39.47;
            const double glow = std::pow(std::max(0.0, std::min(1.0, (23.7 - z) / (23.7 - 5.9))), 1.3);
            const double vein = std::sin(6.2832 * (u * 2 + 0.6 * std::sin(z * 0.9 + seed)) + z * 0.55 + seed) * std::sin(z * 1.7 + 6.2832 * u + seed);
            const double light = 1 + 0.07 * vein * (1 - 0.6 * glow);
            for (int k = 0; k < 3; ++k) c[k] = (top[k] + (bottom[k] - top[k]) * glow) * light;
        });
    };
    static const double fam[2][3] = {{194, 52, 132}, {207, 152, 178}}, player[2][3] = {{16, 182, 137}, {142, 192, 180}};
    static const Paint paints[2] = {of(fam[0], fam[1], 0), of(player[0], player[1], 2)};
    return paints[side];
}
// M_BoardLiquidBubble: a ring (0.4 to 0.88 of it) with a spot of light; about two pixels on the screen (R088-EYE).
const Paint& bubblePaint(int side) {
    static const auto of = [](double r, double g, double b) {
        return Paint(8, 8, [=](double u, double v, double c[4]) {
            const double x = u * 2 - 1, y = 1 - v * 2, d = std::hypot(x, y);
            const double ring = std::max(0.0, std::min(1.0, (0.95 - d) / 0.15)) * (d < 0.4 ? 0.45 : 1.0);
            const double spot = std::hypot(x + 0.3, y - 0.3) < 0.3 ? 1.0 : ring;
            c[0] = r; c[1] = g; c[2] = b;
            c[3] = 255 * 0.75 * std::max(ring, spot);
        });
    };
    static const Paint paints[2] = {of(255, 206, 232), of(206, 250, 236)};
    return paints[side];
}
const Paint& eyePaint() {
    static const Paint paint(32, 32, [](double u, double v, double c[4]) {
        const double x = u * 2 - 1, y = 1 - v * 2, r = std::hypot(x, y);
        const double body[3] = {226, 52, 146}, edge[3] = {104, 22, 66}, shine[3] = {255, 214, 240};
        const double rim = std::max(0.0, std::min(1.0, (r - 0.45) / 0.5)) * (y < 0 ? 1.0 : 0.65);
        const double spot = std::max(0.0, std::min(1.0, 1.4 - std::hypot((x + 0.3) / 0.3, (y - 0.38) / 0.34)));
        for (int k = 0; k < 3; ++k) c[k] = (body[k] + (edge[k] - body[k]) * rim) * (1 - spot) + shine[k] * spot;
        c[3] = 255 * std::max(0.0, std::min(1.0, (0.98 - r) / 0.12));
    });
    return paint;
}
const Paint& haloPaint() {
    static const Paint paint(32, 32, [](double u, double v, double c[4]) {
        const double r = std::hypot(u * 2 - 1, v * 2 - 1);
        c[0] = 255; c[1] = 96; c[2] = 178;
        c[3] = 255 * std::pow(std::max(0.0, 1 - r), 2.2);
    });
    return paint;
}
void paintItem(const Paint& p, std::vector<WUV> verts, double alpha, std::vector<Item>& items) {
    if (verts.empty()) return;
    Item item;
    item.pixels = p.px.data(); item.pixelW = p.w; item.pixelH = p.h; item.revision = 1;
    item.smooth = true;
    item.tint[3] = alpha;
    item.verts = std::move(verts);
    items.push_back(std::move(item));
}
int assetObject(Machine& vm, const std::string& pkg, const std::string& name) {
    int k = vm.objects.find(pkg, name);
    if (k >= 0) return k;
    if (vm.require(pkg)) return vm.objects.find(pkg, name);
    return -1;
}
int compMeshObject(const Objects& o, const CompSet& g, int compIndex) {
    if (compIndex < 0) return -1;
    return objectOf(compProp(o, g.comps[std::size_t(compIndex)], "StaticMesh"));
}
// SpriteColor of a Paper2D component: a vertex colour of 0..1 (ToFColor(false)) multiplied in linear light,
// ours in the light of the screen.
void spriteTint(const Value* color, double tint[4]) {
    const char* const names[4] = {"R", "G", "B", "A"};
    for (int k = 0; k < 4; ++k) {
        const double c = color ? std::max(0.0, std::min(1.0, fld(color, names[k], 1))) : 1.0;
        tint[k] = k < 3 && c < 1 ? std::pow(c, 1 / 2.2) : c;
    }
}
int midTexture(const Objects& o, const CompDef& c, const char* param) {
    if (!c.inst) return -1;
    auto it = c.inst->values.find("@material:0");
    if (it == c.inst->values.end() || !it->second.instance) return -1;
    const Value* v = dataProp(o, &it->second, param);
    return objectOf(v);
}
} // namespace

// A widget on a plane in the world (WidgetComponent). It is laid out at its DrawSize and drawn at half of
// it: a third of that is the size of the scoreboard on the screen (R081). The CPU draws it, so only when
// some widget value or the layout revision changed since the previous frame.
void addWidgetPlane(pv::ui::Screen& screen, pv::ui::Widget& widget, const Value* size, int wide, int high, const Xf& at, std::vector<Item>& items) {
    // stamp: of the picture, no two are the same; the address of the bytes may be used again.
    struct Buffer { std::vector<Byte> data; std::uint64_t revision = ~0ull; std::uint32_t stamp = 0; };
    static std::map<pv::ui::Widget*, Buffer> buffers;
    static const bool listed = forgets(buffers, [](const Instance* k) { return k; });
    static std::uint32_t stamps = 1;
    (void)listed;
    const double dw = fld(size, "X", wide), dh = fld(size, "Y", high);
    const int w = std::max(1, int(dw) / 2), h = std::max(1, int(dh) / 2);
    Buffer& entry = buffers[&widget];
    if (entry.revision != widget.treeRevision || entry.data.size() != std::size_t(w) * h * 4) {
        pv::watchdog::Scope wbScope("act/widgetbuf");
        entry.data.assign(std::size_t(w) * h * 4, 0);
        screen.layout(widget, float(2 * w), float(2 * h));
        screen.drawToBuffer(widget, entry.data.data(), w, h, 0.5f);
        straightAlpha(entry.data, w, h);
        entry.revision = widget.treeRevision;
        entry.stamp = ++stamps;
    }
    auto corner = [&](double y, double z, double u, double v) {
        double p[3];
        pointOf(at, 0.0, y * dw, z * dh, p);
        return WUV{p[0], p[1], p[2], u, v};
    };
    Item item;
    item.tex = -1;
    item.desat = 0;
    item.smooth = true;
    item.pixels = entry.data.data();
    item.revision = entry.stamp;
    item.pixelW = w; item.pixelH = h;
    item.verts = {
        corner(+0.5, +0.5, 0.0, 0.0), corner(-0.5, +0.5, 1.0, 0.0), corner(-0.5, -0.5, 1.0, 1.0),
        corner(+0.5, +0.5, 0.0, 0.0), corner(-0.5, -0.5, 1.0, 1.0), corner(+0.5, -0.5, 0.0, 1.0)};
    items.push_back(std::move(item));
}
struct MainGame::BoardGlass {
    static void add(MainGame& game, const Objects& o, const CompSet& g, const pv::scene::Camera& eye, std::vector<Item>& items) {
        game.boardSeen = game.liquidTime;
        const auto facing = [&](const Xf& at) {             // the front of the board is its +Y
            return at.m[3] * (eye.x - at.m[9]) + at.m[4] * (eye.y - at.m[10]) + at.m[5] * (eye.z - at.m[11]) > 0;
        };
        const auto place = [](const Xf& at, double x, double y, double z, double u, double v) {
            double p[3];
            pointOf(at, x, y, z, p);
            return WUV{p[0], p[1], p[2], u, v};
        };
        const auto quad = [](std::vector<WUV>& out, const WUV& a, const WUV& b, const WUV& c, const WUV& d) {
            for (const WUV* v : {&a, &b, &c, &a, &c, &d}) out.push_back(*v);
        };
        static const Paint glass(1, 1, [](double, double, double c[4]) { c[0] = 46; c[1] = 37; c[2] = 38; });
        static const char* const tubes[2] = {"SM_BoardTube_Left", "SM_BoardTube_Right"};
        static const char* const liquids[2] = {"LiquidMesh_Left", "LiquidMesh_Right"};
        for (int side = 0; side < 2; ++side) {
            const int tube = g.find(tubes[side]), liquid = g.find(liquids[side]);
            if (tube >= 0) {
                game.boardPartsHidden.insert(g.comps[std::size_t(tube)].obj);
                const Xf& at = g.world[std::size_t(tube)];
                if (facing(at) && componentVisible(o, g.comps[std::size_t(tube)])) {
                    std::vector<WUV> v;
                    quad(v, place(at, -1.25, 1.2, 21.3, 0, 0), place(at, 1.25, 1.2, 21.3, 1, 0), place(at, 1.25, 1.2, -20.4, 1, 1), place(at, -1.25, 1.2, -20.4, 0, 1));
                    paintItem(glass, std::move(v), 0.8, items);
                }
            }
            if (liquid < 0) continue;
            game.boardPartsHidden.insert(g.comps[std::size_t(liquid)].obj);
            const Xf& at = g.world[std::size_t(liquid)];
            BoardLiquid& l = game.boardLiquids[side];
            std::copy(at.m, at.m + 12, l.at);
            l.placed = true;
            if (l.fill <= 0.0005 || !facing(at)) continue;
            constexpr int parts = 6;
            constexpr double radius = 1.04;
            const double turn = std::fmod(game.liquidTime * 0.02, 1.0);         // the veins go round
            std::vector<WUV> v, cap;
            WUV low[parts + 1], high[parts + 1], back[parts + 1];
            for (int k = 0; k <= parts; ++k) {
                const double x = radius * (2.0 * k / parts - 1), y = std::sqrt(std::max(0.0, radius * radius - x * x));
                const double z = l.surface(x, y, game.liquidTime), u = turn + 0.5 * k / parts;
                low[k] = place(at, x, y, 0, u, 0);
                high[k] = place(at, x, y, z, u, z / 39.47);
                back[k] = place(at, x, -y, l.surface(x, -y, game.liquidTime), 0.5, 0.05);
                high[k].v = std::max(0.0, std::min(1.0, high[k].v));
            }
            for (int k = 0; k < parts; ++k) quad(cap, back[k], back[k + 1], high[k + 1], high[k]);
            for (WUV& p : cap) { p.u = 0.5; p.v = 0.1; }                        // the surface is lighter
            for (int k = 0; k < parts; ++k) quad(v, low[k], low[k + 1], high[k + 1], high[k]);
            paintItem(liquidPaint(side), std::move(cap), 1, items);
            paintItem(liquidPaint(side), std::move(v), 1, items);
            // The board was there before it was looked at: its bubbles too.
            if (!l.warm) for (int n = 0; n < 80; ++n) l.bubble(0.1);
            l.warm = true;
            // They sit on the side of the tube that faces the camera and look at it.
            const double away[3] = {eye.x - at.m[9], eye.y - at.m[10], eye.z - at.m[11]};
            double toward[2] = {0, 0};
            for (int k = 0; k < 3; ++k) { toward[0] += away[k] * at.m[k]; toward[1] += away[k] * at.m[3 + k]; }
            const double far = std::max(1e-6, std::hypot(toward[0], toward[1])), fx = toward[0] / far, fy = toward[1] / far;
            std::vector<WUV> dots;
            for (const BoardLiquid::Bubble& b : l.bubbles) {
                const double w = std::max(-0.95, std::min(0.95, b.across + 0.04 * std::sin(b.phase + b.turn * b.age))), s = std::sqrt(1 - w * w);
                const double x = 1.06 * (s * fx - w * fy) + 0.2 * fx, y = 1.06 * (s * fy + w * fx) + 0.2 * fy, z = b.low + b.speed * b.age;
                if (z > l.surface(x, y, game.liquidTime) - 0.45) continue;
                const double half = 0.5 * b.size * (1 + 0.05 * std::min(1.0, b.age * 0.25)), hx = -fy * half, hy = fx * half;
                quad(dots, place(at, x - hx, y - hy, z + half, 0, 0), place(at, x + hx, y + hy, z + half, 1, 0),
                     place(at, x + hx, y + hy, z - half, 1, 1), place(at, x - hx, y - hy, z - half, 0, 1));
            }
            paintItem(bubblePaint(side), std::move(dots), 1, items);
        }
        static const char* const eyes[3] = {"EyeMesh_Left", "EyeMesh_Center", "EyeMesh_Right"};
        for (int k = 0; k < 3; ++k) {
            const int ci = g.find(eyes[k]);
            double& since = game.eyeShownAt[k];
            const bool on = ci >= 0 && componentVisible(o, g.comps[std::size_t(ci)]) && facing(g.world[std::size_t(ci)]);
            if (ci >= 0) game.boardPartsHidden.insert(g.comps[std::size_t(ci)].obj);
            // EyeHideDuration of the constructor (0x144E3EEF0): the light goes out in 0.12 s.
            constexpr double hide = 0.12;
            double& gone = game.eyeGoneAt[k];
            if (!on) {
                const bool there = ci >= 0 && facing(g.world[std::size_t(ci)]);
                if (since >= 0) { gone = there ? game.liquidTime : -1; game.eyesMoveUntil = std::max(game.eyesMoveUntil, game.liquidTime + 0.2); }
                since = -1;
                if (gone < 0 || !there || game.liquidTime - gone >= hide) { gone = -1; continue; }
            } else {
                gone = -1;
                if (since < 0) { since = game.liquidTime; game.eyesMoveUntil = since + 0.5; }
            }
            const float left = on ? 1.0f : float(1 - (game.liquidTime - gone) / hide);
            // A ball of 160 units: only its side to the camera is seen.
            const Xf& at = g.world[std::size_t(ci)];
            const double radius = 160 * std::sqrt(at.m[6] * at.m[6] + at.m[7] * at.m[7] + at.m[8] * at.m[8]);
            double to[3] = {eye.x - at.m[9], eye.y - at.m[10], eye.z - at.m[11]};
            const double away = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
            if (away < 1 || radius <= 0) continue;
            const double flat = std::max(1e-6, std::hypot(to[0], to[1]));
            const double right[3] = {to[1] / flat, -to[0] / flat, 0};
            const double up[3] = {-to[2] * to[0] / (flat * away), -to[2] * to[1] / (flat * away), flat / away};
            // The bridge of the nose hides the far eye: its edge on the screen, from the middle of the eye.
            double least = -1e9, most = 1e9;
            if (k != 1) {
                double edge[3];
                pointOf(at, (k == 0 ? 2.2 : -2.2) / 0.007, 4.0 / 0.007, 0, edge);
                const double s = (edge[0] - at.m[9]) * right[0] + (edge[1] - at.m[10]) * right[1];
                (at.m[0] * right[0] + at.m[1] * right[1] > 0) == (k == 0) ? most = s : least = s;
            }
            const auto card = [&](double w, double h) {
                std::vector<WUV> v;
                const double from = std::max(-1.0, least / w), till = std::min(1.0, most / w);
                if (from >= till) return v;
                const auto corner = [&](double x, double y, double u, double t) {
                    WUV p{0, 0, 0, u, t};
                    p.x = at.m[9] + right[0] * x * w + up[0] * y * h;
                    p.y = at.m[10] + right[1] * x * w + up[1] * y * h;
                    p.z = at.m[11] + right[2] * x * w + up[2] * y * h;
                    return p;
                };
                const double u0 = from * 0.5 + 0.5, u1 = till * 0.5 + 0.5;
                quad(v, corner(from, 1, u0, 0), corner(till, 1, u1, 0), corner(till, -1, u1, 1), corner(from, -1, u0, 1));
                return v;
            };
            const double age = on ? game.liquidTime - since : 10;
            // AppearT1..T3, AppearScale0..3 and AppearEmis0..3 of MI_BoardEye_P1_R1: it jumps out and settles.
            const auto appear = [age](double a, double b, double c, double d) {
                return age < 0.03 ? a + (b - a) * age / 0.03 : age < 0.10 ? b + (c - b) * (age - 0.03) / 0.07 : age < 0.45 ? c + (d - c) * (age - 0.10) / 0.35 : d;
            };
            const double size = radius * appear(0.85, 1.2, 1.05, 1);
            // HaloT1..T3 and StreakT1..T3: the flash when it lights up.
            const auto pulse = [age](double rise, double hold, double end) {
                return age < rise ? age / rise : age < hold ? 1.0 : age < end ? std::pow(1 - (age - hold) / (end - hold), 2) : 0.0;
            };
            const double halo = pulse(0.03, 0.14, 0.45), streak = pulse(0.02, 0.055, 0.18);
            paintItem(haloPaint(), card(radius * 2.2, radius * 2.2), 0.35 * left, items);
            paintItem(eyePaint(), card(size, size), left, items);
            // Fam offers a rule: brighter eyes, a halo of up to 2.75 usual ones (R087).
            if (const double boost = game.eyeBoost() * appear(1.5, 3, 1.6, 1); boost > 1.001 && !items.empty()) items.back().bright = std::pow(boost, 1 / 2.2);
            for (double more = on ? game.boardHalo() : 0; more > 0.01; more -= 1)
                paintItem(haloPaint(), card(radius * 5, radius * 5), std::min(1.0, more), items);
            if (halo > 0.01) paintItem(haloPaint(), card(radius * 5, radius * 5), halo, items);
            if (streak > 0.01) paintItem(haloPaint(), card(radius * 25 * (0.4 + 0.6 * std::min(1.0, age / 0.055)), radius * 0.5), streak, items);
        }
    }
};
void forgetDrawn(const pv::vm::Marker& m) { for (auto& f : forgetters) f(m); }
void MainGame::preload(pv::io::Mount& mount) {
    if (!vm || !screen) return;
    pv::watchdog::Scope preloadScope("load/preload");
    // Packages loaded on demand by the match/comic after the level (R065: 0.6 s and 101 ms
    // load/package frames; trace R067: 108/15/7 packages) and the assets the board draws.
    static const char* const packages[] = {
        "/Game/Bacchus/Gameplay/MainGame/State/GA_MainGameState_Start",
        "/Game/Bacchus/Art/UI/MainGame/WB_MainGame",
        "/Game/Bacchus/Art/UI/MainGame/Board/WB_MainGame_Board",
        "/Game/Bacchus/Art/UI/PlayerAnimation/WB_PlayerAnimation",
        "/Game/Bacchus/Art/UI/Common/Number/T2DA_Number",
        "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_STANDBY_A_TYPEC_02/PF_FAM_STANDBY_A_TYPEC_02_FRONT",
        "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_STANDBY_A_TYPEC_02/PF_FAM_STANDBY_A_TYPEC_02_BACK",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0010",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0020",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0030",
        // R091: 81 packages at once when the player sits down, 7 to 38 in the middle of the match.
        "/Game/Bacchus/Maps/Sandbox/MainGame/LV_Sandbox_MainGame_Light_Event000",
        "/Game/Bacchus/Maps/Sandbox/MainGame/LV_Sandbox_MainGame_Light_MainGame_Backup",
        "/Game/Bacchus/Art/Character/Fam/Animation/FP_FAM_RESULT_A_TYPEB_01_FRONT",
        "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_PUKE_A_01/PF_FAM_PUKE_A_01_FRONT",
        "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_WIN_A_TYPEA/PF_FAM_WIN_A_TYPEA_FRONT",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0050",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0060",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0080",
        "/Game/Bacchus/Gameplay/MainGame/Drink/DA_Drink_0090",
    };
    for (const char* p:packages) vm->require(p);
    // What the search asks for in its first frame, and the scripts and tables of the evening.
    comingPackages.clear();
    if (pv::io::Mount::aheadPossible()) {
        // R092: the code of what the first rounds show, the pictures of its windows, and what the match
        // asks for later. The console read each of them in the frame that needed it, 40 to 500 ms.
        for (const char* p:{"Art/UI/MainGame/SelectGlass/WB_MainGame_SelectGlassGuide","Art/UI/PlayerAnimation/WB_PlayerAnimation",
                            "Art/UI/Choice/WB_Choise","Art/UI/UINav/WB_UINavButton_NoImage","Gameplay/MainGame/Other/GA_MainGame_UpdateDrunkEffect",
                            "Gameplay/MainGame/State/GA_MainGameState_PlayDrinkToBoard","Art/UI/MainGame/WB_MainGame_DrinkDeckBonus",
                            "Art/UI/MainGame/FamRule/WB_MainGame_CurrentFamRule","Gameplay/MainGame/Drink/BP_Drink",
                            "Art/UI/Common/WB_TutorialDialogButton","Gameplay/Prop/Glass/BP_Glass",
                            "Gameplay/MainGame/State/GA_MainGameState_ShuffleDrinksOnBoard","Art/LevelSequence/LS_GlassShuffle",
                            "Gameplay/MainGame/State/GA_MainGameState_SelectGlassPlayer","Gameplay/Character/Fam/Ability/GA_Fam_WaitPlayerAction",
                            "Gameplay/MainGame/State/GA_MainGameState_SelectTrickCard","Gameplay/MainGame/State/GA_MainGameState_SelectGlassBartender",
                            "Gameplay/Character/Fam/Ability/GA_Fam_SelectGlass","Gameplay/MainGame/State/GA_MainGameState_SelectedGlassBoth",
                            "Gameplay/MainGame/State/GA_MainGameState_Cheer","Art/UI/MainGame/DrinkResult/WB_MainGame_DrinkResult",
                            "Art/UI/MainGame/DrinkResult/WB_MainGame_DrinkResult_Number","Art/UI/Choice/WB_ChoiseHandItem_Right",
                            "Art/UI/MainGame/BeforeStart/WB_MainGame_BeforeStart_V2","Art/UI/Common/WB_CommonDialogue",
                            "Gameplay/MainGame/State/GA_MainGameState_DrawCard","Art/UI/MainGame/DrawCard/WB_MainGame_SkillCard_Draw",
                            "Art/UI/MainGame/DrawCard/WB_MainGame_DrawCard","Art/UI/MainGame/BeforeStart/WB_MainGame_SkillCard",
                            "Gameplay/MainGame/State/GA_MainGameState_SuggestChangeRules","Art/UI/MainGame/RunSkill/WB_MainGame_RunSkill",
                            "Gameplay/MainGame/SkillItem/Skill/Ability/GA_SkillEffect_SelectGlassTwice",
                            "Gameplay/MainGame/SkillItem/Skill/Ability/GA_SkillEffect_SelectGlass_CheckGlassAlcohol",
                            "Art/UI/MainGame/FamRule/WB_MainGame_SuggestFamRule","Gameplay/MainGame/State/GA_MainGameState_BustPlayer",
                            "Gameplay/MainGame/State/GA_MainGameState_GameOver","Art/UI/GameOver/WB_GameOver","Art/UI/GameOver/WB_GameOver_StatusUp"})
            comingPackages.push_back(std::string("*/Game/Bacchus/")+p);
        for (const char* p:{"Bacchus_GUI_06_HandUI_OK-Cancel-01_normal_Hand_normal_obi_1W_Dup_0",
                            "Bacchus_GUI_06_HandUI_OK-Cancel-02_Focus_Hand_focus_obi_1W_Dup_1",
                            "Bacchus_GUI_06_HandUI_OK-Cancel-01_normal_Hand_normal_obi_2W_Dup_0","T_StatusCheckButton_Fill",
                            "Bacchus_GUI_05_AcceptBUTTON_Base_Button_Hovered","Bacchus_GUI_05_AcceptBUTTON_Base_Button_Normal","DialogueBox_sub",
                            "line_alcohol","line_0316","title03_Button_Hovered_","Bacchus_GUI_01_DaialogueBASE-01_DialogueBox_Obi",
                            "T_BOTTLE_I_00_Hellmouth_010","T_BOTTLE_I_00_Hellquila_020","T_GLASS_A_TYPEA_LOOP_0001",
                            "N2_0_Number_blackborder","N2_1_Number_blackborder","N2_2_Number_blackborder","N2_3_Number_blackborder",
                            "N2_4_Number_blackborder","N2_5_Number_blackborder","N2_6_Number_blackborder","N2_7_Number_blackborder",
                            "N2_8_Number_blackborder","N2_9_Number_blackborder"})
            comingPackages.push_back(std::string("#")+p);
        for (const char* p:{"Gameplay/MainGame/SkillItem/FamSkill/DA_FamTrickCutIn","Audio/SE/FemmeTrick_Bottle","Audio/SE/FemmeTrick_Rule",
                            "Art/Character/Fam/Animation/T_FAM_TRICK/PF_FAM_TRICK_TYPE-BOTTLE","Art/Character/Fam/Animation/T_FAM_TRICK/PF_FAM_TRICK_TYPE-RULE",
                            "Gameplay/MainGame/SkillItem/DA_SkillItemV2_0004","Gameplay/MainGame/SkillItem/DA_SkillItemV2_0005",
                            "Gameplay/MainGame/SkillItem/DA_SkillItemV2_0006","Gameplay/MainGame/SkillItem/DA_SkillItemV2_0007",
                            "Gameplay/MainGame/SkillItem/DA_SkillItemV2_0008","Gameplay/MainGame/SkillItem/DA_SkillItemV2_0009",
                            "Gameplay/MainGame/SkillItem/DA_SkillItemV2_0010","Gameplay/MainGame/SkillItem/FamSkill/DA_FamSkillItem_0003",
                            "Gameplay/MainGame/SkillItem/FamSkill/DA_FamSkillItem_0004","Gameplay/MainGame/SkillItem/FamSkill/DA_FamSkillItem_0005",
                            "Gameplay/MainGame/SkillItem/FamSkill/DA_FamSkillItem_0007","Audio/SE/Trick_Lighter","Audio/SE/Trick_TwoHand",
                            "Audio/SE/TrickCardVanish","Audio/SE/Playerlimit","Audio/SE/PlayerVomit","Audio/SE/FamPunch","Audio/ME/me002",
                            "Audio/ME/me004","Audio/ME/me006","Audio/BGM/bgm110","Audio/BGM/bgm130","Audio/BGM/bgm160","Audio/BGM/bgm200",
                            "Movie/Player/T_PLAYER_BLOODVOMIT_A","Movie/Player/T_PLAYER_PRAY_SOUL_A","Text/DA_LocalizeTextData_FamRule",
                            "Text/DA_LocalizeTextData_Help","Text/DA_LocalizeTextData_Item","Art/UI/Common/WB_TutorialDialog",
                            "Gameplay/MainGame/Drink/DA_Drink_0100","Gameplay/MainGame/Drink/DA_Drink_0110",
                            "Gameplay/Character/Fam/Anim/Drink/DA_FamAnim_Drink_A_Key","Art/Character/Fam/Animation/FP_FAM_RESULT_A_TYPEA_01_FRONT",
                            "Art/Character/Fam/Animation/PF_FAM_PUKE_A_02/PF_FAM_PUKE_A_02_FRONT","Art/UI/Tips/WB_TipsList",
                            "Art/UI/SeachMode/WB_ItemGet","Audio/SE/Soul_Gain","Audio/SE/Soul_Confess","Audio/SE/TextType_SOUL",
                            "Audio/SE/Book_Open","Audio/SE/DoorIsLocked","Text/DA_LocalizeTextData_Bar_Femme",
                            "EventScript/Search/CS_Search_BarDrink","EventScript/Search/CS_Search_BarDrink_CheersVoice",
                            "EventScript/Search/CS_Search_BarDrink_DrinkVoice","EventScript/Search/CS_Search_BarDrinkTalk",
                            "EventScript/Search/CS_Search_FamTalk_Normal","EventScript/Search/CS_Serach_ConfirmFinishSearch",
                            "EventScript/Search/CS_Search_Tips","Art/Character/Ghost/Animation/PF_GHOST_A_02_PassiveNormal",
                            "Art/Character/Ghost/Animation/PF_GHOST_A_01_NormalTrick","Art/Character/Ghost/Animation/PF_GHOST_A_01_SpecialTrick_050",
                            "Art/Character/Ghost/Animation/PF_GHOST_A_01_SpecialTrick_060","Art/Character/Ghost/Animation/PF_GHOST_A_01_SpecialTrick_080",
                            "Art/Character/Ghost/Animation/PF_GHOST_A_01_SpecialTrick_090"})
            comingPackages.push_back(std::string("/Game/Bacchus/")+p);
    }
    for (const char* p:{"Text/DA_LocalizeTextData_Battle","Text/DA_LocalizeTextData_Trick","EventScript/Battle/CS_Battle_Drink_Low",
                        "EventScript/Battle/CS_Battle_Drink_High","Gameplay/Character/Fam/Anim/Drink/DA_FamAnim_Drink_Weak_A_00_NoVoice",
                        "Art/UI/Common/WB_ShowImageCommand","EventScript/Event/EVENT_010/DA_FamAnim_Event_010_00",
                        "EventScript/Event/EVENT_010/PF_FAM_PUKE_A_02_FRONT_Event_010_00","EventScript/Event/EVENT_010/DA_FamAnim_Event_010_01",
                        "EventScript/Event/EVENT_010/PF_FAM_PUKE_A_02_FRONT_Event_010_01","EventScript/Event/EVENT_010/DA_FamAnim_Event_010_02",
                        "Art/UI/MainGame/WB_OverkillBonus","Gameplay/Character/Fam/Anim/Idle/DA_FamAnim_Idle_A_03",
                        "Maps/Sandbox/MainGame/LV_Sandbox_MainGame_Light_Search_Backup","Art/UI/Common/WB_MessageBlackBelt",
                        "Text/DA_LocalizeTextData_Bar_Souls","Text/DA_LocalizeTextData_Past","Text/DA_LocalizeTextData_BarTalk",
                        "EventScript/Search/CS_Search_AcquireSoul","Art/UI/SeachMode/WB_SoulResult","Art/UI/SeachMode/WB_SoulTrickResult"})
        comingPackages.push_back(std::string("/Game/Bacchus/")+p);
    addPointPackages(comingPackages);
    addSoulPackages(comingPackages);
    std::reverse(comingPackages.begin(),comingPackages.end());      // taken from the back
    comingWait=2;
    const Objects& o=vm->objects;
    auto textureOf=[&](const char* name)->int {
        for (std::size_t k=0;k<o.all.size();++k)
            if (o.all[k].name==name && (o.all[k].cls=="Texture2D" || o.all[k].cls=="Texture2DArray")) return int(k);
        return -1;
    };
    // Board and drink sprites (R065 tex.log: T_BOTTLE 82+78 ms, T_Board01_C, T_ChainShelf01_C).
    for (const char* n:{"T_BOTTLE_I_00_Hellmouth_010","T_BOTTLE_I_00_Hellquila_020",
                        "T_Board01_C","T_ChainShelf01_C","T_GLASS_A_TYPEA_LOOP_0001",
                        "Bacchus_GUI_09_BOARDlayout_02_rule01"}) {
        const int t=textureOf(n);
        if (t>=0) imageOf(mount,t,0,256);
    }
    // Widget images loaded when the choice panel appears (Change frame, R065 tex.log).
    static const char* const uiTextures[] = {
        "T2DArray_Choise_Wait",
        "T2DArray_Choise_No",
        "T2DArray_Choise_Yes",
        "Bacchus_GUI_09_BOARDlayout_02_line_Dup_0",
        "Bacchus_GUI_09_BOARDlayout_02_shikiri",
        "Bacchus_GUI_06_HandUI_OK-Cancel-02_Focus_Hand_focus_obi_1W_Dup_0",
        "Bacchus_GUI_06_HandUI_OK-Cancel-01_normal_Hand_normal_obi_1W_Dup_1",
        "Bacchus_GUI_06_HandUI_OK-Cancel-02_Focus_Hand_focus_obi_2W_Dup_0",
        "Bacchus_GUI_06_HandUI_OK-Cancel-01_normal_Hand_money_coin",
        "Bacchus_GUI_01_DaialogueBASE-02_Fam_Obi",
        "Bacchus_GUI_10_CoinFlip_coin_back",
        "DialogueBox_Obi_White",
        "HELP_ICON",
        "daialgue_0316",
        "Bacchus_GUI_08_Money_Money_obi",
        "Bacchus_GUI_01_DaialogueBASE-01_DialogueBox",
    };
    for (const char* n:uiTextures) screen->preloadTexture(n);
    // T2DA_Number: all 24 slices at the actor limit 128 (80x110 RGBA: 0.85 MB); the 13 MB
    // package is evicted by scene/UI package traffic, so decode every digit now.
    if (const int n=textureOf("T2DA_Number"); n>=0) {
        const pv::io::U slices=mount.textureSlices(n);
        for (pv::io::U s=0;s<slices && s<32;++s) imageOf(mount,n,int(s),128);
    }
    if (vm->trace) {
        int found=0;
        for (const char* n:uiTextures) if (textureOf(n)>=0) ++found;
        vm->trace("preload textures "+std::to_string(found)+"/"+std::to_string(sizeof(uiTextures)/sizeof(uiTextures[0])));
    }
}

void MainGame::preloadNext(double dt) {
    if (!comingParts.empty()) {
        // The deepest ones first: each call then loads the one package it names. Not in every frame.
        if ((comingWait-=dt)>0) return;
        comingWait=0.03;
        const std::string part=std::move(comingParts.back());
        comingParts.pop_back();
        vm->require(part);
        if (comingParts.empty()) vm->archive().bringDone();
        return;
    }
    if (comingPackages.empty() || (comingWait-=dt)>0) return;
    const long long left=pv::memstat::freeHeap();
    if (left>=0 && left<24ll*1024*1024) { comingWait=5; return; }
    if (comingPackages.back()[0]=='#') {
        if (screen) screen->preloadTexture(comingPackages.back().substr(1));
        comingPackages.pop_back();
        return;
    }
    const bool code=comingPackages.back()[0]=='*';
    const std::string next=comingPackages.back().substr(code ? 1 : 0);
    if (pv::io::Mount::aheadPossible()) {
        // R092: on the console every one of these stood 40 to 300 ms in the frame, for the card.
        const bool there=code ? vm->warmed(next) || !vm->archive().loaded(next) : vm->archive().loaded(next);
        const int state=there ? 1 : vm->archive().bring(next,comingParts,code);
        if (!state) return;
        comingPackages.pop_back();
        if (there) return;
        if (code) { if (state>0) vm->warm(next); vm->archive().bringDone(); }
        else if (comingParts.empty()) vm->require(next);
        return;
    }
    comingWait=0.15;
    comingPackages.pop_back();
    if (!code) vm->require(next);
}

int materialBaseTexture(const Objects& o, int material) {
    int found = -1;
    int mat = material;
    for (int depth = 0; depth < 8 && mat >= 0 && std::size_t(mat) < o.all.size(); ++depth) {
        const Value* params = o.property(mat, "TextureParameterValues");
        if (params) {
            for (int pass = 0; pass < 2 && found < 0; ++pass)
                for (auto& p : params->items) {
                    const Value* info = p.field("ParameterInfo");
                    const Value* name = info ? info->field("Name") : nullptr;
                    const Value* tex = p.field("ParameterValue");
                    if (!name || !tex || tex->object < 0) continue;
                    std::string n = name->s;
                    for (auto& ch : n) ch = char(std::tolower(static_cast<unsigned char>(ch)));
                    const bool colour = n.find("base") != std::string::npos || n.find("albedo") != std::string::npos ||
                                        n.find("diffuse") != std::string::npos || n == "color" || n == "colour" ||
                                        (n.size() > 2 && n.compare(n.size() - 2, 2, "_c") == 0);
                    if (pass == 0 ? colour : n.find("normal") == std::string::npos && n.find("orm") == std::string::npos) {
                        found = tex->object; break;
                    }
                }
        }
        if (found >= 0) break;
        if (const Value* streamed = o.property(mat, "TextureStreamingData")) {
            for (auto& t : streamed->items) {
                const Value* name = t.field("TextureName");
                if (!name) continue;
                const std::string& n = name->s;
                if (n.size() > 2 && (n.compare(n.size() - 2, 2, "_C") == 0 || n.compare(n.size() - 2, 2, "_D") == 0 ||
                                     n.find("BaseColor") != std::string::npos || n.find("Albedo") != std::string::npos)) {
                    int f = o.find(o.all[std::size_t(mat)].package, n);
                    if (f < 0) for (std::size_t k = 0; k < o.all.size() && f < 0; ++k)
                        if (o.all[k].cls == "Texture2D" && o.all[k].name == n) f = int(k);
                    if (f >= 0) { found = f; break; }
                }
            }
        }
        if (found >= 0) break;
        const Value* parent = o.property(mat, "Parent");
        mat = parent && parent->object >= 0 ? parent->object : -1;
    }
    return found;
}
int staticMeshTexture(const Objects& o, int mesh) {
    if (mesh < 0 || std::size_t(mesh) >= o.all.size()) return -1;
    const Value* slots = o.property(mesh, "StaticMaterials");
    if (!slots) return -1;
    for (auto& s : slots->items) {
        const int mat = objectOf(s.field("MaterialInterface"));
        const int tex = materialBaseTexture(o, mat);
        if (tex >= 0) return tex;
    }
    return -1;
}

// Level look (R083): the drifting smoke and the pink glow of the shelves are added to the room before
// the actors; what is added is divided by the gain that follows. The speed of the smoke is a guess.
// BCS_FaceCameraComponent (tick 0x144DB4290): the yaw of the component follows the camera, pitch and
// roll stay zero. The search has three of them, KeyImagePivot of the things lying in the room.
bool MainGame::turnKeyImages(const pv::scene::Camera& camera, std::map<int, std::array<double, 12>>& places) {
    const bool rose = focusLifted;
    focusLifted = false;
    const Objects& o = vm->objects;
    for (Instance* a : actors) {
        if (!a || a->destroyed || a->object < 0 || a->cls != "BP_InteractObjectReward_C") continue;
        const CompSet& g = levelGeometry(*vm, o, a);
        const int pivot = g.find("KeyImagePivot"), image = g.find("KeyImage");
        if (pivot < 0 || image < 0) continue;
        const Xf& at = g.world[std::size_t(pivot)];
        Relative turned;
        for (int k = 0; k < 3; ++k) {
            turned.loc[k] = at.m[9 + k];
            turned.scl[k] = std::sqrt(at.m[3 * k] * at.m[3 * k] + at.m[3 * k + 1] * at.m[3 * k + 1] + at.m[3 * k + 2] * at.m[3 * k + 2]);
        }
        turned.rot[1] = std::atan2(camera.y - at.m[10], camera.x - at.m[9]) / deg;
        auto lift = a->values.find("@lift");
        if (lift != a->values.end()) turned.loc[2] += numOf(&lift->second, 0) * numOf(vm->get(a, "FocusLiftHeight"), 0);
        double parent[12], own[12];
        relativeMatrix(turned, parent);
        const CompDef& cd = g.comps[std::size_t(image)];
        relativeValues(compProp(o, cd, nLocation), compProp(o, cd, nRotation), compProp(o, cd, nScale), own);
        std::array<double, 12>& out = places[cd.obj];
        compose(own, parent, out.data());
    }
    return rose;
}
void MainGame::drawLook(pv::io::Mount& mount, gfx::Frame& frame, int width, int height) {
    const LookGrade g = lookGrade();
    static const std::string dir = "/Game/Bacchus/Art/PostProcess/LevelLook/Textures/";
    auto linear = [](double s) { s = std::max(0.0, std::min(1.0, s)); return float(s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4)); };
    auto put = [&](const char* name, const double colour[3], double shift) {
        if (colour[0] + colour[1] + colour[2] < 0.01) return;
        const int tex = assetObject(*vm, dir + name, name);
        const CachedImage* img = imageOf(mount, tex, 0, 480);
        if (!img) return;
        for (int part = 0; part < (shift > 0 ? 2 : 1); ++part) {
            gfx::Quad2D q;
            q.kind = gfx::QuadKind::Image;
            q.x0 = part ? float(width * (1 - shift)) : 0; q.x1 = part || shift <= 0 ? float(width) : float(width * (1 - shift));
            q.y1 = float(height);
            q.u0 = part ? 0 : float(shift); q.u1 = part ? float(shift) : 1;
            q.clipX1 = width; q.clipY1 = height;
            q.r = linear(colour[0] / (1 + g.gain[0])); q.g = linear(colour[1] / (1 + g.gain[1])); q.b = linear(colour[2] / (1 + g.gain[2]));
            q.a = 1;
            q.blend = gfx::MaterialBlend::Additive;
            q.texture.key = gfx::texKey(tex, 0, 480);
            q.texture.pixels = img->rgba.data();
            q.texture.w = img->w; q.texture.h = img->h;
            q.texture.wrap = false;
            q.texture.bilinear = true;
            frame.addQuad(std::move(q));
        }
    };
    put("T_LevelLook_Smoke_L2", g.smoke, std::fmod(g.time * 0.02, 1.0));
    put("T_LevelLook_Screen_L3", g.screen, 0);
}
void MainGame::drawActors(pv::io::Mount& mount, const pv::scene::Camera& camera, pv::io::Byte* rgba, int width, int height, int layer) {
    if (!vm || !rgba || width <= 0 || height <= 0) return;
    if (!mount.objects()) return;
    if (layer != 1) { glassSpots.clear(); bottleSpots.clear(); shownBooks.clear(); }
    // Assets referenced by name rather than by the level closure.
    static const std::string numPkg = "/Game/Bacchus/Art/UI/Common/Number/T2DA_Number";
    static const std::string famFrontPkg = "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_STANDBY_A_TYPEC_02/PF_FAM_STANDBY_A_TYPEC_02_FRONT";
    static const std::string famBackPkg = "/Game/Bacchus/Art/Character/Fam/Animation/PF_FAM_STANDBY_A_TYPEC_02/PF_FAM_STANDBY_A_TYPEC_02_BACK";
    // Results of the searches by name below, until other packages are loaded (R078).
    struct Assets {
        const Machine* vm = nullptr;
        pv::io::U version = 0;
        std::size_t objects = 0;
        int number = -1, famFront = -1, famBack = -1;
        std::map<int, int> meshTexture;                     // StaticMesh -> texture of its material
        std::map<int, int> iconTexture;                     // material of a rule icon -> texture
        std::map<std::string, char> famLoaded;              // Fam animation assets already required
        std::set<int> books;                                // flipbooks whose pictures were asked for
        std::vector<std::pair<int, int>> warm;              // textures the thread prepares, and their limits (R085)
        std::map<std::pair<const void*, int>, int> held;    // component -> sprite it shows now
        bool current(const Machine& m) const { return vm == &m && version == m.packageVersion() && objects == m.objects.all.size(); }
        void reset(const Machine& m) {
            vm = &m; version = m.packageVersion(); objects = m.objects.all.size();
            meshTexture.clear(); iconTexture.clear(); famLoaded.clear(); books.clear(); warm.clear(); held.clear();
        }
    };
    static Assets assets;
    if (!assets.current(*vm)) {
        assets.number = assetObject(*vm, numPkg, "T2DA_Number");
        assets.famFront = assetObject(*vm, famFrontPkg, "PF_FAM_STANDBY_A_TYPEC_02_FRONT");
        assets.famBack = assetObject(*vm, famBackPkg, "PF_FAM_STANDBY_A_TYPEC_02_BACK");
        assets.reset(*vm);
    }
    // Load the Fam animation assets (and their soft media/flipbook references) before taking
    // the Objects reference: require() may reallocate the object list.
    for (Instance* a : actors) {
        if (!a) continue;
        auto it = a->values.find(nFamAnimation.text, nFamAnimation.hash.a);
        if (it == a->values.end() || (it->second.object < 0 && it->second.s.empty())) continue;
        const std::string assetKey = it->second.object >= 0 ? std::to_string(it->second.object) : it->second.s;
        if (assets.famLoaded.count(assetKey)) continue;
        Value assetRef = it->second;
        const int assetObj = vm->resolve(assetRef);
        if (assetObj < 0) continue;
        Value media, front, back;
        {
            const Objects& cur = *mount.objects();
            if (const Value* data = cur.property(assetObj, "FamAnimationData")) {
                if (data->type == "BCS_FamAnimationData_MediaSource") {
                    if (const Value* m = data->field("MediaSource")) media = *m;
                } else if (data->type == "BCS_FamAnimationData_Flipbook") {
                    if (const Value* f = data->field("FlipbookFront")) front = *f;
                    if (const Value* b = data->field("FlipbookBack")) back = *b;
                }
            }
        }
        Value* refs[3] = {&media, &front, &back};
        for (const Value* v : refs) {
            if (v->object >= 0 || v->s.empty() || v->s == "None" || v->s.compare(0, 6, "/Game/") != 0)
                continue;
            Value ref;
            ref.s = v->s;
            vm->resolve(ref);
        }
        if (!assets.current(*vm)) assets.reset(*vm);
        assets.famLoaded[assetKey] = 1;
    }
    const Objects& o = *mount.objects();
    if (o.all.empty()) return;
    const Cam cam = makeCamera(camera, width, height);
    std::vector<Item> items;
    items.reserve(64);

    // What an actor is does not change after its creation: kept in Instance::drawFlags. Only the
    // Paper2D components of a spawned actor are searched again when its values have grown (and
    // every 32nd frame anyway).
    enum : std::uint16_t {
        kKnown = 1, kLevel = 2, kPaper = 4, kGlass = 8, kDrink = 16, kFam = 32, kBoard = 64, kDrinkBoard = 128,
        kGlassHandler = 256, kDrinkHandler = 512, kBoardClass = 1024, kFigure = 2048,
        kSpecial = kGlass | kDrink | kFam | kBoard | kDrinkBoard
    };
    ++drawTick();
    trimImages();
    auto paperClass = [](const std::string& c) { return c == "PaperFlipbookComponent" || c == "PaperSpriteComponent"; };
    auto levelPaper = [&](const Instance* a) {
        auto isPaper = [&](int obj) { return obj >= 0 && std::size_t(obj) < o.all.size() && paperClass(o.all[std::size_t(obj)].cls); };
        for (auto& p : o.all[std::size_t(a->object)].props) {
            if (p.kind == Kind::object && isPaper(p.object)) return true;
            if (p.kind == Kind::array) for (auto& e : p.items) if (e.kind == Kind::object && isPaper(e.object)) return true;
        }
        return false;
    };
    auto flagsOf = [&](Instance* a, std::size_t slot) -> std::uint16_t {
        std::uint16_t f = a->drawFlags;
        if (!(f & kKnown)) {
            f = kKnown;
            if (a->cls == "BP_Glass_C" || vm->isA(a, "BCS_Glass")) f |= kGlass;
            if (a->cls == "BP_Drink_C") f |= kDrink;
            if (a->cls == "BP_BT0000_C" || vm->isA(a, "BCS_Drinker_Bartender")) f |= kFam;
            if (a->cls == "BP_Board_C" || vm->isA(a, "BCS_Board")) f |= kBoard;
            if (a->cls == "BP_DrinkBoard_C") f |= kDrinkBoard;
            if (a->cls == "BP_Board_C" || a->cls == "BP_DrinkBoard_C") f |= kBoardClass;
            if (a->cls == "BP_LookPlayerCamera_C") f |= kFigure;
            if (vm->isA(a, "BCS_GlassPlacementHandler")) f |= kGlassHandler;
            if (vm->isA(a, "BCS_DrinkPlacementHandler")) f |= kDrinkHandler;
            if (isLevelActor(o, a)) f |= kLevel;
            if ((f & kLevel) && levelPaper(a)) f |= kPaper;
            a->drawFlags = f;
        }
        if (!(f & (kLevel | kSpecial)) && (a->drawScan != a->values.inserts + 1 || ((drawTick() + slot) & 31u) == 0)) {
            a->drawScan = a->values.inserts + 1;
            f = std::uint16_t(f & ~kPaper);
            for (auto& [nm, v] : a->values)
                if (v.kind == Kind::object && v.instance && paperClass(v.instance->cls)) { f |= kPaper; break; }
            a->drawFlags = f;
        }
        return f;
    };
    auto actorVisible = [&](const Instance* a, std::uint16_t f) {
        if (const Value* h = propOf(o, a, nHidden)) if (pv::vm::truth(*h)) return false;
        if (const Value* h = propOf(o, a, nHiddenInGame)) if (pv::vm::truth(*h)) return false;
        // ChobiScript HideBoard/ShowBoard and ShowFam/HideFam.
        if (boardHidden && (f & kDrinkBoard)) return false;      // BP_Board hides itself
        if (f & kFam) {
            if (!famVisible) return false;
        }
        return true;
    };

    Instance* glassHandler = nullptr;
    Instance* drinkHandler = nullptr;
    Instance* drinkBoard = nullptr;
    for (std::size_t k = 0; k < actors.size(); ++k) {
        Instance* a = actors[k];
        if (!a || a->destroyed) continue;
        const std::uint16_t f = flagsOf(a, k);
        if (!glassHandler && (f & kGlassHandler)) glassHandler = a;
        if (!drinkHandler && (f & kDrinkHandler)) drinkHandler = a;
        if (!drinkBoard && (f & kDrinkBoard)) drinkBoard = a;
    }
    const Xf identityXf = [] { Xf x; identity(x); return x; }();
    Xf glassHandlerWorld = identityXf;
    double glassSpawnOffset[3] = {0, 0, 0};
    if (glassHandler) {
        const CompSet& g = levelGeometry(*vm, o, glassHandler);
        bool found = false;
        for (std::size_t k = 0; k < g.comps.size(); ++k) if (g.comps[k].parent < 0) { glassHandlerWorld = g.world[k]; found = true; break; }
        if (!found && !g.world.empty()) glassHandlerWorld = g.world[0];
        const Value* so = propOf(o, glassHandler, "SpawnLocationOffset");
        glassSpawnOffset[0] = fld(so, "X", 0); glassSpawnOffset[1] = fld(so, "Y", 0); glassSpawnOffset[2] = fld(so, "Z", 0);
    }
    // BP_DrinkBoard.Show plays a timeline that lowers Board from Saved Relative Location to 0; the
    // timeline component evaluates the float track, but K2_SetRelativeLocation is not implemented in
    // the VM yet, so the board world transform is completed here from the same variables.
    static const CompSet noComponents;
    const CompSet* drinkBoardSet = &noComponents;
    if (drinkBoard) {
        // R065: the board transform only depends on Saved Relative Locaiton and the timeline
        // alpha; rebuild the component matrices only when those values change (3.4 ms/frame
        // on the Vita board otherwise).
        const Value* sv = propOf(o, drinkBoard, "Saved Relative Locaiton");
        const Value* tv = propOf(o, drinkBoard, "Timeline_NewTrack_0_4F860B3D4F0BA1DEFED340A40902F40A");
        const double saved[3] = {fld(sv, "X", 0), fld(sv, "Y", 0), fld(sv, "Z", 0)};
        const double alpha = std::max(0.0, std::min(1.0, numOf(tv, 1)));
        static const Objects* cacheObjects = nullptr;
        static Instance* cacheActor = nullptr;
        static double cacheSaved[3] = {0, 0, 0}, cacheAlpha = -1;
        static bool cacheHasTune = false;
        static CompSet cacheGeom;
        const bool hasTune = sv && tv;
        const bool cached = cacheObjects == &o && cacheActor == drinkBoard &&
                            cacheSaved[0] == saved[0] && cacheSaved[1] == saved[1] &&
                            cacheSaved[2] == saved[2] && cacheAlpha == alpha && cacheHasTune == hasTune &&
                            !cacheGeom.comps.empty();
        if (!cached) {
            auto tune = [&](const std::vector<CompDef>& comps, std::vector<Xf>& local) {
                for (std::size_t k = 0; k < comps.size(); ++k) {
                    if (comps[k].name != "Board") continue;
                    if (!sv || !tv) continue;
                    const double s[3] = {fld(sv, "X", local[k].m[9]), fld(sv, "Y", local[k].m[10]), fld(sv, "Z", local[k].m[11])};
                    const double a = std::max(0.0, std::min(1.0, numOf(tv, 1)));
                    local[k].m[9] = s[0] * (1.0 - a);
                    local[k].m[10] = s[1] * (1.0 - a);
                    local[k].m[11] = s[2] * (1.0 - a);
                }
            };
            cacheGeom = actorGeometry(*vm, o, drinkBoard, true, identityXf, tune);
            cacheObjects = &o; cacheActor = drinkBoard;
            cacheSaved[0] = saved[0]; cacheSaved[1] = saved[1]; cacheSaved[2] = saved[2];
            cacheAlpha = alpha; cacheHasTune = hasTune;
        }
        drinkBoardSet = &cacheGeom;
    }
    const CompSet& drinkBoardGeom = *drinkBoardSet;
    int drinkBoardPoint[3] = {-1, -1, -1};
    for (int k = 0; k < 3; ++k) {
        const char* names[3] = {"Point00", "Point01", "Point02"};
        drinkBoardPoint[k] = drinkBoardGeom.find(names[k]);
    }
    const int t2daNumber = assets.number;
    const int famFrontObj = assets.famFront;
    const int famBackObj = assets.famBack;

    auto drinkPointIndex = [&](Instance* a) -> int {
        if (drinkBoard) {
            for (const char* pn : {"Spawned Drinks", "SpawnedDrinks"}) {
                if (const Value* arr = propOf(o, drinkBoard, pn))
                    for (std::size_t k = 0; k < arr->items.size(); ++k)
                        if (vm->instance(arr->items[k]) == a) return int(k);
            }
        }
        int order = 0;                                      // position among the drinks
        for (const Instance* d : actors) {
            if (d == a) return order;
            if (d && !d->destroyed && (d->drawFlags & kDrink)) ++order;
        }
        return 0;
    };
    auto materialTexture = [&](int materialObj) -> int {
        int material = materialObj;
        for (int depth = 0; depth < 8 && material >= 0; ++depth) {
            if (const Value* params = o.property(material, "TextureParameterValues")) {
                for (auto& p : params->items) {
                    const Value* info = p.field("ParameterInfo");
                    const Value* name = info ? info->field("Name") : nullptr;
                    const Value* tex = p.field("ParameterValue");
                    if (!name || objectOf(tex) < 0) continue;
                    std::string n = name->s;
                    for (auto& ch : n) ch = char(std::tolower(static_cast<unsigned char>(ch)));
                    if (n.find("texture") != std::string::npos || n.find("base") != std::string::npos ||
                        n.find("albedo") != std::string::npos || n.find("diffuse") != std::string::npos)
                        return objectOf(tex);
                }
            }
            if (const Value* streamed = o.property(material, "TextureStreamingData")) {
                for (auto& t : streamed->items) {
                    const Value* name = t.field("TextureName");
                    if (!name) continue;
                    const int k = o.find(o.all[std::size_t(material)].package, name->s);
                    if (k >= 0) return k;
                }
            }
            material = objectOf(o.property(material, "Parent"));
        }
        return -1;
    };

    auto tuneGlassScale = [&](const std::vector<CompDef>& comps, std::vector<Xf>& local, const Instance* a) {
        for (std::size_t k = 0; k < comps.size(); ++k) {
            if (comps[k].name != "Scale") continue;
            const Value* lv = a ? propOf(o, a, "Timeline_Location_48F165CB4A04FDDA00E24990068B2952") : nullptr;
            const Value* pv = a ? propOf(o, a, "Timeline_Pitch_48F165CB4A04FDDA00E24990068B2952") : nullptr;
            if (!lv && !pv) continue;
            Relative rel = relativeOf(nullptr, nullptr, compProp(o, comps[k], nScale));
            rel.loc[0] = fld(lv, "X", 0) * 0.5; rel.loc[1] = fld(lv, "Y", 0) * 0.5; rel.loc[2] = fld(lv, "Z", 0) * 0.5;
            rel.rot[0] = numOf(pv, 0) * 8;
            relativeMatrix(rel, local[k].m);
        }
    };
    auto tuneDrinkScale = [&](const std::vector<CompDef>& comps, std::vector<Xf>& local, const Instance* a) {
        for (std::size_t k = 0; k < comps.size(); ++k) {
            if (comps[k].name != "Scale") continue;
            const Value* lv = a ? propOf(o, a, "Timeline_Location_8BBBC2B64ED047BE6606A493EAFBEF53") : nullptr;
            const Value* pv = a ? propOf(o, a, "Timeline_Pitch_8BBBC2B64ED047BE6606A493EAFBEF53") : nullptr;
            if (!lv && !pv) continue;
            Relative rel = relativeOf(nullptr, nullptr, compProp(o, comps[k], nScale));
            rel.loc[0] = fld(lv, "X", 0) * 0.5; rel.loc[1] = fld(lv, "Y", 0) * 0.5; rel.loc[2] = fld(lv, "Z", 0) * 0.5 + 35.0;
            rel.rot[0] = numOf(pv, 0) * 8;
            relativeMatrix(rel, local[k].m);
        }
    };

    // The pictures of a flipbook are prepared by the thread of Mount: the glass has 18 of them, half
    // a second each on the console. One of them in every frame used to be loaded here (R085).
    auto texturesOf = [&](int book) {
        std::vector<int> list;
        if (const Value* frames = o.property(book, "KeyFrames")) for (const auto& f : frames->items) {
            const int sprite = objectOf(f.field("Sprite"));
            const int tex = sprite >= 0 ? objectOf(o.property(sprite, "BakedSourceTexture")) : -1;
            if (tex >= 0 && std::find(list.begin(), list.end(), tex) == list.end()) list.push_back(tex);
        }
        return list;
    };
    auto warmBook = [&](int book) {
        if (book < 0 || !assets.books.insert(book).second || !pv::io::Mount::aheadPossible()) return;
        for (int tex : texturesOf(book)) assets.warm.push_back({tex, kSpriteLimit});
    };
    assets.warm.erase(std::remove_if(assets.warm.begin(), assets.warm.end(), [&](const std::pair<int, int>& w) {
        bool late = false;
        pictureOf(mount, w.first, w.second, late, false);
        return !late;
    }), assets.warm.end());
    // A sprite of a component; until its picture is there the one before stays (R085).
    auto addShown = [&](const CompDef& c, int sprite, const Xf& at, const double tint[4]) -> bool {
        const std::pair<const void*, int> key{c.inst, c.obj >= 0 ? c.obj : c.tmpl};
        bool late = false;
        if (addPicture(mount, o, sprite, at, tint, kSpriteLimit, items, late)) { assets.held[key] = sprite; return true; }
        if (!late) return false;
        picturesLate = true;
        const auto before = assets.held.find(key);
        bool again = false;
        return before != assets.held.end() && before->second != sprite && addPicture(mount, o, before->second, at, tint, kSpriteLimit, items, again);
    };
    // The frame a flipbook component shows now.
    auto addBook = [&](const CompDef& c, const Xf& at, const double tint[4]) -> bool {
        const Value* source = compProp(o, c, "SourceFlipbook");
        int book = objectOf(source);
        if (book < 0 && source && !source->s.empty() && source->s != "None") book = vm->resolve(*source);
        if (book < 0) return false;
        const int sprite = bookFrame(book, bookTime(c.inst, book));
        shownBooks.push_back({c.inst, book, sprite});
        warmBook(book);
        return sprite >= 0 && addShown(c, sprite, at, tint);
    };
    const double eye[3] = {camera.x, camera.y, camera.z};
    // ---- actors -----------------------------------------------------------------------------
    {
    pv::watchdog::Scope actLoop("act/loop");
    for (std::size_t actorIndex = 0; actorIndex < actors.size(); ++actorIndex) {
        Instance* a = actors[actorIndex];
        if (!a || a->destroyed) continue;
        const std::uint16_t kinds = flagsOf(a, actorIndex);
        if (!(kinds & (kSpecial | kPaper | kFigure))) continue;     // most level actors: nothing to draw here
        if (!actorVisible(a, kinds)) continue;
        const bool specialGlass = (kinds & kGlass) != 0;
        const bool specialDrink = (kinds & kDrink) != 0;
        const bool specialFam = (kinds & kFam) != 0;
        const bool specialBoard = (kinds & kBoard) != 0;
        const bool specialDrinkBoard = (kinds & kDrinkBoard) != 0;
        if (layer == 1 && !specialFam) continue;
        if (layer == 2 && specialFam) continue;
        if (specialBoard) {
            pv::watchdog::Scope actScope("act/board");
            if (layer == 1) continue;
            const std::size_t firstOfBoard = items.size();
            const CompSet& g = movingGeometry(*vm, o, a, boardMoved);
            boardPartsHidden.clear();
            for (const CompDef& c : g.comps) if (!componentVisible(o, c)) boardPartsHidden.insert(c.obj);
            BoardGlass::add(*this, o, g, camera, items);
            // Rule skill icon below the board (RuleIcon_Left): /Engine/BasicShapes/Plane is not
            // loaded in the project closure, so the 10x10 cm plane is drawn as a textured quad
            // with the material's texture (MID created by BP_Board.UserConstructionScript).
            const auto faces = [&](const Xf& at, int axis) {
                return at.m[axis] * (camera.x - at.m[9]) + at.m[axis + 1] * (camera.y - at.m[10]) + at.m[axis + 2] * (camera.z - at.m[11]) > 0;
            };
            const int frame = g.find("BoardMesh");
            const bool front = frame < 0 || faces(g.world[std::size_t(frame)], 3);      // its +Y; the drink is on the back
            for (const char* iconName : {"RuleIcon_Left", "RuleIcon_Right"}) {
                const int ci = front ? g.find(iconName) : -1;
                if (ci < 0) continue;
                const CompDef& cd = g.comps[std::size_t(ci)];
                if (!componentVisible(o, cd)) continue;
                const Value* over = compProp(o, cd, "OverrideMaterials");
                int mat = over && !over->items.empty() ? objectOf(&over->items[0]) : -1;
                int tex = -1;
                const auto knownIcon = assets.iconTexture.find(mat);
                if (knownIcon != assets.iconTexture.end()) tex = knownIcon->second;
                else if (mat >= 0) {
                    const Value* params = o.property(mat, "TextureParameterValues");
                    if (params) for (auto& p : params->items) {
                        const Value* pv = p.field("ParameterValue");
                        if (!pv) continue;
                        tex = objectOf(pv);
                        if (tex < 0 && !pv->s.empty()) {
                            std::string want = pv->s;
                            const auto dot = want.rfind('.');
                            if (dot != std::string::npos) want = want.substr(dot + 1);
                            const auto slash = want.rfind('/');
                            if (slash != std::string::npos) want = want.substr(slash + 1);
                            for (std::size_t q = 0; q < o.all.size(); ++q)
                                if (o.all[q].cls == "Texture2D" && o.all[q].name == want) { tex = int(q); break; }
                        }
                        if (tex >= 0) break;
                    }
                    if (tex < 0) tex = materialBaseTexture(o, mat);
                    if (assets.current(*vm)) assets.iconTexture[mat] = tex;
                }
                if (tex < 0) continue;
                const CachedImage* img = imageOf(mount, tex, 0, 256);
                if (!img) continue;
                Item item;
                item.tex = tex;
                item.desat = 0; item.bright = 1.25;   // as the numbers of the board (R081-EYE)
                const Xf& w = g.world[std::size_t(ci)];
                auto corner = [&](double x, double y, double u, double v) {
                    double p[3];
                    pointOf(w, x, y, 0.0, p);
                    return WUV{p[0], p[1], p[2], u, v};
                };
                item.verts = {
                    corner(-50, -50, 0, 0), corner(50, -50, 1, 0), corner(50, 50, 1, 1),   // +Y looks down (R087)
                    corner(-50, -50, 0, 0), corner(50, 50, 1, 1), corner(-50, 50, 0, 1)};
                item.depth = 0;
                items.push_back(std::move(item));
            }
            int wi = g.find(front ? "Widget" : "WidgetBack");
            if (wi < 0) wi = g.find(front ? "BoardWidget" : "BoardWidgetBack");
            if (wi >= 0) {
                const CompDef& cd = g.comps[std::size_t(wi)];
                pv::ui::Widget* uw = nullptr;
                if (cd.inst) {
                    auto it = cd.inst->values.find("@widget");
                    if (it != cd.inst->values.end() && it->second.instance)
                        uw = dynamic_cast<pv::ui::Widget*>(it->second.instance);
                }
                if (uw && screen) {
                    // The back is drawn at the size it asks for (bDrawAtDesiredSize): that of its SizeBox.
                    const pv::ui::Widget* box = front ? nullptr : screen->find(*uw, "SizeBox_0");
                    const Value *wide = box ? screen->get(*box, "WidthOverride") : nullptr, *high = box ? screen->get(*box, "HeightOverride") : nullptr;
                    addWidgetPlane(*screen, *uw, front ? compProp(o, cd, "DrawSize") : nullptr, int(numOf(wide, 512)), int(numOf(high, 512)),
                                   g.world[std::size_t(wi)], items);
                    items.back().bright = 1.2;           // the glow of its white (R081-EYE, reference 14)
                }
            }
            for (std::size_t k = firstOfBoard; k < items.size(); ++k) items[k].board = true;
            continue;
        }
        if (specialDrinkBoard) {
            pv::watchdog::Scope actScope("act/drinkBoard");
            if (layer == 1) continue;
            const int bi = drinkBoard ? drinkBoardGeom.find("Board") : -1;
            if (bi >= 0) {
                const CompDef& cd = drinkBoardGeom.comps[std::size_t(bi)];
                const int mesh = objectOf(compProp(o, cd, "StaticMesh"));
                auto known = assets.meshTexture.find(mesh);
                if (known == assets.meshTexture.end()) known = assets.meshTexture.emplace(mesh, staticMeshTexture(o, mesh)).first;
                const int tex = known->second;
                const double unlit[4] = {0.28, 0.24, 0.29, 1};     // R078-EYE: a dark silhouette in reference 14
                if (mesh >= 0 && tex >= 0) addMesh(mount, mesh, drinkBoardGeom.world[std::size_t(bi)], tex, 0, unlit, items);
            }
            // The cone of light over the bottles (SM_GodRays, MI_Godray: translucent, unlit). Its
            // noise is left out, colour and strength are chosen by eye (R078-EYE, references 14, 16).
            const int ri = drinkBoard ? drinkBoardGeom.find("SM_GodRays") : -1;
            if (ri >= 0 && componentVisible(o, drinkBoardGeom.comps[std::size_t(ri)])) {
                static const Byte haze[16] = {244, 206, 214, 44, 244, 206, 214, 44, 244, 206, 214, 44, 244, 206, 214, 44};
                const int mesh = objectOf(compProp(o, drinkBoardGeom.comps[std::size_t(ri)], "StaticMesh"));
                const std::size_t before = items.size();
                const double plain[4] = {1, 1, 1, 1};
                if (mesh >= 0) addMesh(mount, mesh, drinkBoardGeom.world[std::size_t(ri)], 0, 0, plain, items);
                for (std::size_t k = before; k < items.size(); ++k) {
                    Item& ray = items[k];
                    ray.tex = -1;
                    ray.pixels = haze; ray.pixelW = 2; ray.pixelH = 2; ray.revision = 1;
                    ray.center[0] = camera.x; ray.center[1] = camera.y; ray.center[2] = camera.z;   // over the bottles
                    ray.hasCenter = true;
                    ray.haze = true;
                }
            }
            continue;
        }
        if (kinds & kFigure) {
            // Fam behind the counter while the player looks for things (LV_Sandbox_SearchMode_Fam): the
            // plane of the engine with her picture, turned to the camera by the Blueprint (R083).
            if (layer == 1 || !levelShown(a)) continue;
            static std::map<int, std::array<double, 12>> own;
            const CompSet& g = movingGeometry(*vm, o, a, own);
            const int ci = g.find("Plane");
            if (ci < 0 || !componentVisible(o, g.comps[std::size_t(ci)])) continue;
            const CompDef& cd = g.comps[std::size_t(ci)];
            int tex = midTexture(o, cd, "@texture:Texture");
            if (tex < 0) if (const Value* over = compProp(o, cd, "OverrideMaterials"))
                if (!over->items.empty()) tex = materialTexture(objectOf(&over->items[0]));
            if (tex < 0) continue;
            const Xf& w = g.world[std::size_t(ci)];
            const double top[3] = {w.m[9], w.m[10], w.m[11] + 60}, middle[3] = {w.m[9], w.m[10], w.m[11] + 20};
            if (!walkWorld.sees(eye, top, 30) && !walkWorld.sees(eye, middle, 30)) continue;
            auto corner = [&](double x, double y, double u, double v) {
                double p[3];
                pointOf(w, x, y, 0.0, p);
                return WUV{p[0], p[1], p[2], u, v};
            };
            bool late = false;
            const CachedImage* img = pictureOf(mount, tex, kFamLimit, late);    // its mip of 555 x 1078
            if (late) picturesLate = true;
            if (!img) continue;
            Item item;
            item.tex = tex;
            item.limit = kFamLimit;
            item.smooth = true;
            item.verts = {corner(-50, -50, 0, 0), corner(50, -50, 1, 0), corner(50, 50, 1, 1),
                          corner(-50, -50, 0, 0), corner(50, 50, 1, 1), corner(-50, 50, 0, 1)};
            if (!fitTrimmed(item, *img)) continue;
            items.push_back(std::move(item));
            if (counter.valid) hideBehind(items.back(), camera.y, camera.z, counter.y, counter.z);
            continue;
        }
        if (specialGlass) {
            pv::watchdog::Scope actScope("act/glass");
            const double off = numOf(propOf(o, a, "@offset"), 0);
            const double local[3] = {off * glassSpawnOffset[0], off * glassSpawnOffset[1], off * glassSpawnOffset[2]};
            double pos[3];
            pointOf(glassHandlerWorld, local[0], local[1], local[2], pos);
            // Its place is its transform: the glass of Fam slides in from behind (R083).
            if (const Value* tf = propOf(o, a, nTransform)) if (const Value* tr = tf->field("Translation")) {
                pos[0] = fld(tr, "X", pos[0]); pos[1] = fld(tr, "Y", pos[1]); pos[2] = fld(tr, "Z", pos[2]);
            }
            Xf base; identity(base); base.m[9] = pos[0]; base.m[10] = pos[1]; base.m[11] = pos[2];
            auto tune = [&](const std::vector<CompDef>& comps, std::vector<Xf>& local) { tuneGlassScale(comps, local, a); };
            const CompSet& g = spawnedGeometry(*vm, o, a, base, tune);
            const int fbComp = g.find("PaperFlipbook_Glass");
            if (fbComp >= 0) {
                const CompDef& c = g.comps[std::size_t(fbComp)];
                double tint[4];
                spriteTint(compProp(o, c, "SpriteColor"), tint);
                for (const char* name : {"Flipbook Start", "Flipbook Loop", "Flipbook Pick", "Flipbook Selected"}) warmBook(objectOf(propOf(o, a, name)));
                if (componentVisible(o, c)) {
                    const Xf& at = g.world[std::size_t(fbComp)];
                    addBook(c, at, tint);
                    const gfx::Camera3D view = gfx::makeCamera3D(camera.x, camera.y, camera.z, camera.yaw, camera.pitch, camera.roll, camera.fov, width, height);
                    const double dx = at.m[9] - view.x, dy = at.m[10] - view.y, dz = at.m[11] - view.z;
                    const double ahead = dx * view.f[0] + dy * view.f[1] + dz * view.f[2];
                    if (ahead > view.nearZ)
                        glassSpots.push_back({a, width * 0.5 + (dx * view.r[0] + dy * view.r[1] + dz * view.r[2]) * view.focal / ahead,
                                              height * 0.5 - (dx * view.u[0] + dy * view.u[1] + dz * view.u[2]) * view.focal / ahead, view.focal / ahead});
                }
            }
            // The effect of the skill that opened it.
            if (const int over = g.find("PaperFlipbook_OpenToPlayer"); over >= 0 && componentVisible(o, g.comps[std::size_t(over)])) {
                double tint[4];
                spriteTint(compProp(o, g.comps[std::size_t(over)], "SpriteColor"), tint);
                addBook(g.comps[std::size_t(over)], g.world[std::size_t(over)], tint);
            }
            const Value* drink = propOf(o, a, "DrinkData");
            const Value* alcoholVal = dataProp(o, drink, "Alcohol");
            const Value* effect = propOf(o, a, "EffectToDrink");
            const double mult = effect ? fld(effect, "Multiplier", 1.0) : 1.0;
            int value = int(std::trunc(numOf(alcoholVal, 0) * mult));
            value = std::max(-99, std::min(999, value));
            const bool opened = truthOf(propOf(o, a, "bIsOpenedToPlayer"));
            const bool focused = truthOf(propOf(o, a, "IsFocused"));
            const bool two = opened && (value < 0 || value >= 10);
            // A word instead of the number: the choice between two glasses, the drink at the bar (R087).
            if (const int li = g.find("LabelWidget"); li >= 0 && screen) {
                const CompDef& cd = g.comps[std::size_t(li)];
                if (cd.inst && componentVisible(o, cd)) {
                    auto it = cd.inst->values.find("@widget");
                    if (it != cd.inst->values.end() && it->second.instance)
                        if (auto* label = dynamic_cast<pv::ui::Widget*>(it->second.instance))
                            addWidgetPlane(*screen, *label, compProp(o, cd, "DrawSize"), 480, 240, g.world[std::size_t(li)], items);
                    continue;
                }
            }
            auto drawDigit = [&](const char* compName, int slice, double localX) {
                const int ci = g.find(compName);
                if (ci < 0 || slice < 0 || t2daNumber < 0) return;
                const CompDef& cd = g.comps[std::size_t(ci)];
                // The number is hidden for a moment while the effect of a skill opens the glass.
                if (cd.parent >= 0 && !componentVisible(o, g.comps[std::size_t(cd.parent)])) return;
                Relative rel = relativeOf(nullptr, compProp(o, cd, nRotation), compProp(o, cd, nScale));
                rel.loc[0] = localX; rel.loc[1] = 0; rel.loc[2] = 9;
                Xf localXf;
                relativeMatrix(rel, localXf.m);
                Xf planeWorld;
                const int parent = cd.parent;
                if (parent >= 0) compose(localXf.m, g.world[std::size_t(parent)], planeWorld);
                else compose(localXf.m, base, planeWorld);
                const int mesh = compMeshObject(o, g, ci);
                // Dark while the glasses are shuffled (R086); a linear value, as the colour of a sprite.
                const double lit = std::pow(std::max(0.0, std::min(1.0, numOf(compProp(o, cd, nBrightness), 1))), 1 / 2.2);
                const double tint[4] = {lit, lit, lit, 1};
                if (mesh >= 0) addMesh(mount, mesh, planeWorld, t2daNumber, slice, tint, items);
            };
            // BCS_Glass.ApplyWideNumber (0x144DC4120): below -9 and over 99 there are three figures, a third
            // plane between the two, WideNumberSpacing 12 apart (focused 9).
            if (opened && (value < -9 || value > 99)) {
                const int size = std::abs(value), lit = focused ? 11 : 0;
                const double apart = focused ? 9.0 : 12.0;
                drawDigit("SM_DrinkPlane0", value < 0 ? 22 + (focused ? 1 : 0) : size / 100 + lit, -apart);
                drawDigit("SM_DrinkPlane1", size / 10 % 10 + lit, 0);
                drawDigit("SM_DrinkPlane1", size % 10 + lit, apart);
            } else if (two) {
                const int tens = value < 0 ? (focused ? 23 : 22) : (value / 10 + (focused ? 11 : 0));
                const int ones = (std::abs(value) % 10) + (focused ? 11 : 0);
                drawDigit("SM_DrinkPlane0", tens, focused ? -5.0 : -7.0);
                drawDigit("SM_DrinkPlane1", ones, focused ? 5.0 : 7.0);
            } else {
                drawDigit("SM_DrinkPlane1", (opened ? (std::abs(value) % 10) : 10) + (focused ? 11 : 0), 0.0);
            }
            continue;
        }
        if (specialDrink) {
            pv::watchdog::Scope actScope("act/drink");
            int pi = std::max(0, std::min(2, drinkPointIndex(a)));
            Xf base; identity(base);
            if (drinkBoardPoint[pi] >= 0) {
                base.m[9] = drinkBoardGeom.world[std::size_t(drinkBoardPoint[pi])].m[9];
                base.m[10] = drinkBoardGeom.world[std::size_t(drinkBoardPoint[pi])].m[10];
                base.m[11] = drinkBoardGeom.world[std::size_t(drinkBoardPoint[pi])].m[11];
            } else if (drinkHandler) {
                CompSet hg = actorGeometry(*vm, o, drinkHandler, true, identityXf);
                Xf hw = identityXf;
                for (std::size_t k = 0; k < hg.comps.size(); ++k) if (hg.comps[k].parent < 0) { hw = hg.world[k]; break; }
                const Value* po = propOf(o, drinkHandler, "PlaceOffest");
                const double d = (pi - 2.5);
                const double local[3] = {d * fld(po, "X", 0), d * fld(po, "Y", 0), d * fld(po, "Z", 0)};
                double pos[3]; pointOf(hw, local[0], local[1], local[2], pos);
                base.m[9] = pos[0]; base.m[10] = pos[1]; base.m[11] = pos[2];
            }
            auto tune = [&](const std::vector<CompDef>& comps, std::vector<Xf>& local) { tuneDrinkScale(comps, local, a); };
            const CompSet& g = spawnedGeometry(*vm, o, a, base, tune);
            const Value* drink = propOf(o, a, "DrinkData");
            const double white[4] = {1, 1, 1, 1};
            // What the cursor or the pad can point at: the bounds of its collision box on the screen.
            if (const int box = g.find("Box"); box >= 0) {
                const Xf& at = g.world[std::size_t(box)];
                const Value* extent = compProp(o, g.comps[std::size_t(box)], "BoxExtent");
                const double half[3] = {fld(extent, "X", 32), fld(extent, "Y", 32), fld(extent, "Z", 32)};
                double reach[3];
                for (int i = 0; i < 3; ++i) reach[i] = std::fabs(at.m[i]) * half[0] + std::fabs(at.m[3 + i]) * half[1] + std::fabs(at.m[6 + i]) * half[2];
                const gfx::Camera3D view = gfx::makeCamera3D(camera.x, camera.y, camera.z, camera.yaw, camera.pitch, camera.roll, camera.fov, width, height);
                double low[2] = {1e9, 1e9}, high[2] = {-1e9, -1e9}, on[2];
                const auto seen = [&](double px, double py, double pz) {
                    const double d[3] = {px - view.x, py - view.y, pz - view.z};
                    const double deep = d[0] * view.f[0] + d[1] * view.f[1] + d[2] * view.f[2];
                    if (deep <= view.nearZ) return false;
                    on[0] = (width * 0.5 + (d[0] * view.r[0] + d[1] * view.r[1] + d[2] * view.r[2]) * view.focal / deep) * 1920 / width;
                    on[1] = (height * 0.5 - (d[0] * view.u[0] + d[1] * view.u[1] + d[2] * view.u[2]) * view.focal / deep) * 1080 / height;
                    return true;
                };
                // Only a bottle whose own place is in the picture.
                bool there = seen(base.m[9], base.m[10], base.m[11]) && on[0] >= 0 && on[1] >= 0 && on[0] < 1920 && on[1] < 1080;
                for (int k = 0; k < 8 && there; ++k) {
                    there = seen(at.m[9] + (k & 1 ? reach[0] : -reach[0]), at.m[10] + (k & 2 ? reach[1] : -reach[1]), at.m[11] + (k & 4 ? reach[2] : -reach[2]));
                    for (int i = 0; i < 2 && there; ++i) { low[i] = std::min(low[i], on[i]); high[i] = std::max(high[i], on[i]); }
                }

                if (there) {
                    const BottleSpot spot{a, low[0], low[1], high[0] - low[0], high[1] - low[1]};
                    bottleSpots.insert(std::upper_bound(bottleSpots.begin(), bottleSpots.end(), spot, [](const BottleSpot& p, const BottleSpot& q) {
                        return p.x + p.w * 0.5 < q.x + q.w * 0.5; }), spot);
                }
            }
            const int plane = g.find("Plane");
            if (plane >= 0) {
                int icon = midTexture(o, g.comps[std::size_t(plane)], "@texture:Texture");
                if (icon < 0) {
                    const Value* iconVal = dataProp(o, drink, "Icon");
                    icon = objectOf(iconVal);
                    if (icon < 0 && iconVal && iconVal->s.compare(0, 6, "/Game/") == 0) icon = vm->resolve(*iconVal);
                }
                const int mesh = compMeshObject(o, g, plane);
                if (mesh >= 0 && icon >= 0) addMesh(mount, mesh, g.world[std::size_t(plane)], icon, 0, white, items);
            }
            if (truthOf(dataProp(o, drink, "bIsSpecial"))) {
                const int aura = g.find("Plane1");
                if (aura >= 0 && componentVisible(o, g.comps[std::size_t(aura)])) {
                    int tex = -1;
                    const CompDef& cd = g.comps[std::size_t(aura)];
                    const int src = cd.obj >= 0 ? cd.obj : cd.tmpl;
                    if (const Value* mats = src >= 0 ? o.property(src, "OverrideMaterials") : nullptr)
                        if (!mats->items.empty()) tex = materialTexture(objectOf(&mats->items[0]));
                    const int mesh = compMeshObject(o, g, aura);
                    if (tex >= 0) addMesh(mount, mesh, g.world[std::size_t(aura)], tex, 0, white, items);
                }
            }
            const int alcohol = int(numOf(dataProp(o, drink, "Alcohol"), 0));
            const bool focused = truthOf(propOf(o, a, "IsFocused"));
            const bool two = alcohol < 0 || alcohol >= 10;
            auto drawNumber = [&](const char* compName, int slice) {
                const int ci = g.find(compName);
                if (ci < 0 || slice < 0 || t2daNumber < 0) return;
                const int mesh = compMeshObject(o, g, ci);
                if (mesh >= 0) addMesh(mount, mesh, g.world[std::size_t(ci)], t2daNumber, slice, white, items);
            };
            if (two) {
                const int tens = alcohol < 0 ? (focused ? 23 : 22) : (alcohol / 10 + (focused ? 11 : 0));
                const int ones = (std::abs(alcohol) % 10) + (focused ? 11 : 0);
                drawNumber("SM_DrinkPlane0", tens);
                drawNumber("SM_DrinkPlane1", ones);
            } else {
                drawNumber("SM_DrinkPlane", (std::abs(alcohol) % 10) + (focused ? 11 : 0));
            }
            continue;
        }
        if (specialFam) {
            pv::watchdog::Scope actScope("act/fam");
            auto noTune = [](const std::vector<CompDef>&, std::vector<Xf>&) {};
            const CompSet& g = (kinds & kLevel) ? levelGeometry(*vm, o, a) : spawnedGeometry(*vm, o, a, identityXf, noTune);
            const double white[4] = {1, 1, 1, 1};
            // The AnimationObjects of her animation (R087): famShift moves the actor, famPart and
            // famScale her picture component, along the axes of its parent and about its own place.
            const int bookRoot = g.find("PaperFlipbook_Root");
            auto placed = [&](std::size_t k, int part) {
                Xf at = g.world[k];
                const double* origin = part >= 0 ? g.world[std::size_t(part)].m + 9 : at.m + 9;
                const double from[3] = {origin[0], origin[1], origin[2]};
                const int parent = part >= 0 ? g.comps[std::size_t(part)].parent : -1;
                for (int i = 0; i < 9; ++i) at.m[i] *= famScale;
                for (int i = 0; i < 3; ++i) {
                    at.m[9 + i] = from[i] + (at.m[9 + i] - from[i]) * famScale + famShift[i];
                    for (int axis = 0; axis < 3; ++axis)
                        at.m[9 + i] += famPart[axis] * (parent >= 0 ? g.world[std::size_t(parent)].m[3 * axis + i] : axis == i ? 1.0 : 0.0);
                }
                return at;
            };
            auto addMovie = [&](const pv::video::Decoder* frame, int plane) {
                const std::size_t from = items.size();
                addVideoQuad(placed(std::size_t(plane), plane), frame->framePixels(), int(frame->width()), int(frame->height()), true, white, items);
                for (std::size_t k = from; k < items.size(); ++k) {
                    items[k].fam = true;                    // her colours are those of the movie (references 09, 10 and 15)
                    if (counter.valid && !fxInSearch()) hideBehind(items[k], camera.y, camera.z, counter.y, counter.z);
                }
            };
            // Her open mouth over the movie, while she speaks (maingame_lips.cpp).
            auto addMouth = [&](const std::string& source, double seconds, int plane) {
                loadMouths();
                bool late = false;
                static std::string warmed;
                if (warmed != source) {                     // read before the first word
                    warmed = source;
                    for (int t : mouthPictures(source)) { late = false; pictureOf(mount, t, 256, late, false); if (late) assets.warm.push_back({t, 256}); }
                }
                double at[4];
                const int texture = mouthPicture(source, seconds, at);
                late = false;
                const CachedImage* img = texture >= 0 ? pictureOf(mount, texture, 256, late) : nullptr;
                if (!img) { if (late) picturesLate = true; return; }
                Item item;
                item.tex = texture;
                item.limit = 256;
                item.smooth = item.fam = true;
                const Xf world = placed(std::size_t(plane), plane);
                double p[3];
                pointOf(world, 0, 0, 0, item.center);
                item.hasCenter = true;
                item.over = 5e-4;                           // under the numbers of the scoreboard
                static const int order[6] = {0, 1, 2, 0, 2, 3};
                for (int k : order) {
                    const double u = k == 1 || k == 2 ? 1 : 0, v = k >= 2 ? 1 : 0;
                    pointOf(world, -50 + 100 * (at[0] + (at[2] - at[0]) * u), -50 + 100 * (at[1] + (at[3] - at[1]) * v), 0, p);
                    item.verts.push_back({p[0], p[1], p[2], u, v});
                }
                if (fitTrimmed(item, *img)) items.push_back(std::move(item));
            };
            // The two layers of a flipbook of her: both of one moment, or none.
            struct Pose { int back = -1, front = -1; };
            static Pose posed;                              // on the screen now
            auto addPose = [&](const Pose& p, bool& late) -> bool {
                const std::size_t from = items.size();
                const std::pair<const char*, int> layers[2] = {{"PaperFlipbook_Back", p.back}, {"PaperFlipbook_Front", p.front}};
                bool any = false;
                for (const auto& [name, sprite] : layers) {
                    const int ci = sprite >= 0 ? g.find(name) : -1;
                    // The template flipbooks are bVisible=false; PlayFamAnimation selects the
                    // assets here and the actor already passed the bHidden check.
                    if (ci >= 0 && addPicture(mount, o, sprite, placed(std::size_t(ci), bookRoot), white, kFamLimit, items, late)) any = true;
                }
                if (late) items.resize(from);
                for (std::size_t k = from; k < items.size(); ++k) items[k].fam = true;
                return any && !late;
            };
            auto showPose = [&](const Pose& p) {
                bool late = false;
                if (addPose(p, late)) { posed = p; famShownClip.clear(); return; }
                if (!late) return;
                famPictureLate = picturesLate = true;
                famPictureWait = 1.5;                       // two pictures from the archive
                const int plane = g.find("PlaneMovie");
                bool again = false;
                if (const pv::video::Decoder* before = plane >= 0 ? famHeldFrame() : nullptr) addMovie(before, plane);
                else addPose(posed, again);
            };
            const Value* animRef = propOf(o, a, nFamAnimation);
            if (animRef && (animRef->kind == Kind::str || animRef->kind == Kind::name) && !animRef->s.empty()) {
                const int assetObj = resolveObjectRef(*vm, animRef);
                const Value* data = assetObj >= 0 ? o.property(assetObj, "FamAnimationData") : nullptr;
                if (data && data->type == "BCS_FamAnimationData_MediaSource") {
                    const int sourceObj = resolveObjectRef(*vm, data->field("MediaSource"));
                    const Value* path = sourceObj >= 0 ? o.property(sourceObj, "FilePath") : nullptr;
                    if (path && !path->s.empty()) {
                        std::string p = path->s;
                        if (!p.compare(0, 2, "./")) p = p.substr(2);
                        const std::string pakPath = "PUKEY_GODDESS_SHOT_TRICK/Content/" + p;
                        const double t = numOf(propOf(o, a, "@famAnimationTime"), 0);
                        const Value* loops = propOf(o, a, "@famAnimationLoop");
                        bool late = false, broken = false;
                        const pv::video::Decoder* frame =
                            famVideoFrame(*vm, mount, pakPath, t, loops && pv::vm::truth(*loops), late, broken);
                        famPictureLate = late;
                        famPictureWait = 0.6;
                        const int plane = g.find("PlaneMovie");
                        if (frame && plane >= 0) {
                            addMovie(frame, plane);
                            if (!late) addMouth(o.all[std::size_t(sourceObj)].package, frame->frameTime(), plane);
                            continue;
                        }
                        if (!broken && plane >= 0) {                // the clip is being read
                            bool again = false;
                            addPose(posed, again);
                            continue;
                        }
                    }
                } else if (data && data->type == "BCS_FamAnimationData_Flipbook") {
                    const double t = numOf(propOf(o, a, "@famAnimationTime"), 0);
                    const int front = resolveObjectRef(*vm, data->field("FlipbookFront"));
                    const int back = resolveObjectRef(*vm, data->field("FlipbookBack"));
                    if (front >= 0 || back >= 0) {
                        // All pictures of a new animation are asked for at once, the first ones last:
                        // the latest request is served first.
                        static std::pair<int, int> asked{-1, -1};
                        static double askedAt = 0;
                        const bool again = asked == std::make_pair(front, back) && t >= askedAt;
                        askedAt = t;
                        if (!again) {
                            asked = {front, back};
                            if (pv::io::Mount::aheadPossible()) {
                                const std::vector<int> lists[2] = {texturesOf(front), texturesOf(back)};
                                for (std::size_t k = std::max(lists[0].size(), lists[1].size()); k-- > 0;) {
                                    bool late = false;
                                    for (const auto& list : lists) if (k < list.size()) pictureOf(mount, list[k], kFamLimit, late);
                                    for (const auto& list : lists) if (late && k < list.size()) assets.warm.push_back({list[k], kFamLimit});
                                }
                            }
                        }
                        showPose({flipbookSpriteAt(o, back, t), flipbookSpriteAt(o, front, t)});
                        continue;
                    }
                }
            }
            auto famComp = [&](const char* name, int fallbackFlipbook) {
                const int ci = g.find(name);
                if (ci < 0) return -1;
                const CompDef& cd = g.comps[std::size_t(ci)];
                int fb = objectOf(compProp(o, cd, "SourceFlipbook"));
                bool visible = componentVisible(o, cd);
                if (fb < 0) { fb = fallbackFlipbook; visible = true; }
                return visible ? firstSpriteOfFlipbook(o, fb) : -1;
            };
            showPose({famComp("PaperFlipbook_Back", famBackObj), famComp("PaperFlipbook_Front", famFrontObj)});
            continue;
        }
        // Other actors: Paper2D components only (skip actors without any, to keep the frame cheap).
        pv::watchdog::Scope actScope("act/other");
        const bool level = (kinds & kLevel) != 0;
        Xf actorXf = identityXf;
        if (!level) {
            if (const Value* tf = propOf(o, a, nTransform)) {
                const Value* tr = tf->field("Translation");
                const Value* ro = tf->field("Rotation");
                const Value* sc = tf->field("Scale3D");
                if (tr || ro || sc) relativeValues(tr, ro, sc, actorXf.m);
            }
        }
        auto noTune = [](const std::vector<CompDef>&, std::vector<Xf>&) {};
        static std::map<int, std::array<double, 12>> away;
        const bool turns = level && std::find(turning.begin(), turning.end(), a) != turning.end();
        const CompSet& g = turns ? movingGeometry(*vm, o, a, away) : level ? levelGeometry(*vm, o, a) : spawnedGeometry(*vm, o, a, actorXf, noTune);
        for (std::size_t k = 0; k < g.comps.size(); ++k) {
            const CompDef& cd = g.comps[k];
            const int src = cd.obj >= 0 ? cd.obj : cd.tmpl;
            if (src < 0) continue;
            const std::string& cls = o.all[std::size_t(src)].cls;
            if (cls != "PaperFlipbookComponent" && cls != "PaperSpriteComponent") continue;
            if (!componentVisible(o, cd)) continue;
            double tint[4] = {1, 1, 1, 1};
            spriteTint(compProp(o, cd, "SpriteColor"), tint);
            // The flames of the room stand behind its walls and furniture; the ghosts of the search
            // shine through them (BaseM_SpriteMaterial_DisableDepthTest).
            if (a->cls == "PaperFlipbookActor" && subLevels.count(o.all[std::size_t(a->object)].package) && !levelShown(a)) continue;
            if (level && (fxInSearch() || a->cls == "PaperFlipbookActor") && a->cls != "BP_InteractObjectReward_C") {
                const double at[3] = {g.world[k].m[9], g.world[k].m[10], g.world[k].m[11] + 8};
                if (!walkWorld.sees(eye, at, 30)) continue;
            }
            Xf at = g.world[k];
            if (a->cls == "BP_InteractObject_Rabbit_C") {    // bFaceCamera: turned as the flame of a candle is
                const double yaw = std::atan2(at.m[10] - eye[1], at.m[9] - eye[0]) + 3.14159265358979 / 2;
                double size[3];
                for (int row = 0; row < 3; ++row) size[row] = std::sqrt(at.m[3 * row] * at.m[3 * row] + at.m[3 * row + 1] * at.m[3 * row + 1] + at.m[3 * row + 2] * at.m[3 * row + 2]);
                const double c = std::cos(yaw), s = std::sin(yaw);
                const double turned[9] = {c * size[0], s * size[0], 0, -s * size[1], c * size[1], 0, 0, 0, size[2]};
                std::copy(turned, turned + 9, at.m);
            }
            if (cls == "PaperFlipbookComponent") addBook(cd, at, tint);
            else {
                const int sp = objectOf(compProp(o, cd, "SourceSprite"));
                if (sp >= 0) addShown(cd, sp, at, tint);
            }
        }
    }
    }
    if (items.empty()) return;
    const bool haze = std::any_of(items.begin(), items.end(), [](const Item& i) { return i.haze; });
    for (auto& item : items) {
        if (haze && item.tex == t2daNumber && t2daNumber >= 0) { item.depth = -1; continue; }   // over the cone of light (reference 14)
        if (item.hasCenter) {
            const double dx = item.center[0] - camera.x, dy = item.center[1] - camera.y, dz = item.center[2] - camera.z;
            item.depth = dx * cam.f[0] + dy * cam.f[1] + dz * cam.f[2] - item.over;
            continue;
        }
        double sum = 0;
        for (auto& v : item.verts) {
            const double dx = v.x - camera.x, dy = v.y - camera.y, dz = v.z - camera.z;
            sum += dx * cam.f[0] + dy * cam.f[1] + dz * cam.f[2];
        }
        item.depth = item.verts.empty() ? 0 : sum / double(item.verts.size());
    }
    {
        pv::watchdog::Scope sortScope("act/sort");
        // The scoreboard stands nearer than Fam: its numbers follow her and the frame around them.
        double nearest = 1e30;
        for (const Item& item : items) if (item.chromaKey) nearest = std::min(nearest, item.depth);
        for (Item& item : items) if (item.board && item.depth >= nearest) item.depth = nearest - 1e-3;
        std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.depth > b.depth; });
    }
    const auto drawFrameOfBoard = [this] {
        if (!boardScene) return;
        const std::function<void()> draw = std::move(boardScene);
        boardScene = nullptr;
        draw();
    };
    if (std::none_of(items.begin(), items.end(), [](const Item& i) { return i.board; })) drawFrameOfBoard();
    gfx::Frame* rec = gfx::current();
    gfx::Frame local;
    if (!rec) {
        local.reset(width, height);
        local.camera = gfx::makeCamera3D(camera.x, camera.y, camera.z, camera.yaw, camera.pitch, camera.roll, camera.fov, width, height);
        rec = &local;
    } else if (!rec->camera.valid) {
        rec->camera = gfx::makeCamera3D(camera.x, camera.y, camera.z, camera.yaw, camera.pitch, camera.roll, camera.fov, width, height);
    }
    const LookGrade levelLook = lookGrade();
    for (auto& item : items) {
        if (item.board) drawFrameOfBoard();
        const int limit = item.tex == t2daNumber ? 128 : item.limit;
        const int slice = item.trimmed ? kTrimmed : item.slice;
        const CachedImage* img = item.pixels ? nullptr : imageOf(mount, item.tex, slice, limit);
        if (!item.pixels && !img) continue;
        gfx::Draw3D batch;
        batch.lambert = false;
        batch.alphaBlend = true;
        batch.depthTest = false;
        batch.depthWrite = false;
        batch.chromaKey = item.chromaKey;
        batch.desaturate = float(item.desat);
        batch.brightness = float(item.bright);
        if (item.fam && levelLook.on) {                     // her own colour table
            for (int k = 0; k < 3; ++k) item.tint[k] *= levelLook.fam[k];
            batch.desaturate = float(std::max(item.desat, levelLook.famGrey));
        }
        // MI_Fam_Movie (Parent BaseM_ChromaKey): BlendMode=Masked, OpacityMaskClipValue=0.3333;
        // Paper2D sprites use BaseM_SpriteMaterial (Translucent). R040.
        batch.blend = item.chromaKey ? gfx::MaterialBlend::Masked : gfx::MaterialBlend::Translucent;
        batch.alphaClip = item.chromaKey ? 0.3333f : 0.0f;
        batch.texture.wrap = !item.trimmed;
        batch.texture.bilinear = item.chromaKey || item.smooth;     // the CPU takes the nearest texel of a movie
        batch.texture.chromaKey = item.chromaKey;
        if (item.pixels) {
            batch.texture.key = gfx::dynamicKey(item.pixels);
            batch.texture.pixels = item.pixels;
            batch.texture.w = item.pixelW;
            batch.texture.h = item.pixelH;
            batch.texture.dynamic = true;
            batch.texture.revision = item.revision;
        } else {
            batch.texture.key = gfx::texKey(item.tex, slice, limit);
            batch.texture.pixels = img->rgba.data();
            batch.texture.w = img->w;
            batch.texture.h = img->h;
            batch.texture.dynamic = false;
        }
        if (item.mesh) {
            batch.mesh = item.mesh;
            batch.meshKey = item.meshObj | 0x40000000;      // apart from the meshes of the room
            batch.indexCount = std::uint32_t(item.mesh->indices.size());
            std::memcpy(batch.matrix, item.world.m, sizeof(batch.matrix));
            for (int k = 0; k < 4; ++k) batch.tint[k] = float(item.tint[k]);
        } else if (item.sharedVerts) {
            batch.vertices = gfx::VertexList(item.sharedVerts);
        } else {
            batch.vertices.resize(item.verts.size());
            for (std::size_t k = 0; k < item.verts.size(); ++k) {
                gfx::Vertex3D& v = batch.vertices[k];
                v.x = item.verts[k].x; v.y = item.verts[k].y; v.z = item.verts[k].z;
                v.u = item.verts[k].u; v.v = item.verts[k].v;
                v.r = item.tint[0]; v.g = item.tint[1]; v.b = item.tint[2]; v.a = item.tint[3];
            }
        }
        rec->addDraw(std::move(batch));
    }
    if (&local == rec) gfx::cpu::execute(local, rgba, width, height);
}

int MainGame::prepareBooks(pv::io::Mount& mount) {
    const Objects& o = vm->objects;
    std::set<int> pictures;
    for (std::size_t k = 0; k < o.all.size(); ++k) {
        const Value* data = o.property(int(k), "FamAnimationData");
        if (!data || data->type != "BCS_FamAnimationData_Flipbook") continue;
        for (const char* side : {"FlipbookFront", "FlipbookBack"}) {
            const int book = resolveObjectRef(*vm, data->field(side));
            const Value* frames = book >= 0 ? o.property(book, "KeyFrames") : nullptr;
            if (frames) for (const auto& f : frames->items) {
                const int sprite = objectOf(f.field("Sprite"));
                const int tex = sprite >= 0 ? objectOf(o.property(sprite, "BakedSourceTexture")) : -1;
                if (tex >= 0) pictures.insert(tex);
            }
        }
    }
    int count = 0;
    for (int tex : pictures) {
        pv::io::Texture info;
        pv::io::Mount::Trim trim;
        pv::io::U w = 0, h = 0;
        std::vector<Byte> rgba;
        if (mount.texture(tex, pv::io::U(kFamLimit), info, w, h, rgba, 0, &trim) == pv::io::Status::ok) ++count;
    }
    return count;
}
} // namespace pv::game
