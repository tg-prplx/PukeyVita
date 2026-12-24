// SoundCue evaluation (R038): follows the node graph of a SoundCue asset through the Blueprint
// objects (audio.cpp soundResolve). SoundNodeSwitch uses the exact UE/x64 semantics
// (ParseNodes 0x142E728D0): a found IntParameter selects ChildNodes[value + 1], a missing one
// ChildNodes[0], an out-of-range index falls back to 0; a null child is silence.
#include "core/audio.hpp"
#include "core/vm.hpp"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pv::audio {
using pv::io::Kind;
using pv::io::Objects;
using pv::io::Value;

namespace {
std::string stringProperty(const Value* v) {
    if (!v) return {};
    if (v->kind == Kind::name || v->kind == Kind::str || v->kind == Kind::text)
        return v->s == "None" ? std::string() : v->s;
    return {};
}

std::string rawPath(const Value& v, int depth = 0) {
    if (depth > 6) return {};
    if (v.kind != Kind::structure && !v.s.empty() && v.s != "None") return v.s;
    if (v.kind == Kind::structure) {
        if (!v.s.empty() && v.s != "None") return v.s;
        for (const char* key : {"Path", "Sound", "SoundWave", "AssetPathName"}) {
            if (const Value* p = v.field(key)) {
                std::string s = rawPath(*p, depth + 1);
                if (!s.empty()) return s;
            }
        }
        for (const auto& it : v.items) {
            std::string s = rawPath(it, depth + 1);
            if (!s.empty() && (s.find('/') != std::string::npos || s.find("Bacchus") != std::string::npos))
                return s;
        }
    }
    return {};
}

int childObject(const Objects& o, const Value* value, int depth = 0) {
    (void)o;
    if (!value || depth > 4) return -1;
    if (value->object >= 0) return value->object;
    if (value->kind == Kind::object) return -1;
    const std::string raw = rawPath(*value);
    if (raw.empty()) return -1;
    // ChildNodes store loaded object references; a soft path is resolved by the caller's VM.
    return -1;
}

struct Eval {
    pv::vm::Machine& vm;
    const CueParams* params;
    CueSelection result;
    std::string why;
    bool found = false;
    double weightScale = 1.0;   // volume multiplier accumulated by Modulator/Mixer

    const Value* prop(int obj, const char* name) const {
        if (obj < 0 || std::size_t(obj) >= vm.objects.all.size()) return nullptr;
        return vm.objects.property(obj, name);
    }

    bool paramInt(const std::string& name, int& out) const {
        if (!params) return false;
        auto it = params->ints.find(name);
        if (it != params->ints.end()) { out = it->second; return true; }
        return false;
    }
    bool paramBool(const std::string& name, bool& out) const {
        if (!params) return false;
        auto it = params->bools.find(name);
        if (it != params->bools.end()) { out = it->second; return true; }
        int iv = 0;
        if (paramInt(name, iv)) { out = iv != 0; return true; }
        return false;
    }

    bool node(int obj, int depth) {
        if (found || depth > 24) return true;
        const Objects& o = vm.objects;
        if (obj < 0 || std::size_t(obj) >= o.all.size()) return false;
        const std::string cls = o.all[std::size_t(obj)].cls;

        if (cls == "SoundNodeWavePlayer" || cls.find("SoundNodeWavePlayer") != std::string::npos) {
            const Value* sw = prop(obj, "SoundWave");
            if (!sw || (sw->object < 0 && sw->s.empty())) sw = prop(obj, "SoundWaveAssetPtr");
            std::string raw;
            int waveObj = sw ? sw->object : -1;
            if (sw) raw = rawPath(*sw);
            std::string path;
            if (waveObj >= 0 && std::size_t(waveObj) < o.all.size()) path = assetKey(o.fullName(waveObj));
            else if (!raw.empty()) path = assetKey(raw);
            if (path.empty()) { why = "cue"; return true; }
            result.asset = path;
            result.volume = float(weightScale);
            if (const Value* loop = prop(obj, "bLooping")) result.loop = pv::vm::truth(*loop);
            found = true;
            return true;
        }
        if (cls == "SoundNodeSwitch" || cls.find("SoundNodeSwitch") != std::string::npos) {
            const std::string name = stringProperty(prop(obj, "IntParameterName"));
            int param = 0;
            const bool got = !name.empty() && paramInt(name, param);
            const Value* children = prop(obj, "ChildNodes");
            int index = got ? param + 1 : 0;
            if (!children || children->items.empty()) { why = "cue"; return true; }
            if (index < 0 || std::size_t(index) >= children->items.size()) index = 0;
            int child = childObject(o, &children->items[std::size_t(index)]);
            if (child < 0) { why = "cue"; return true; }  // null child: silence
            return node(child, depth + 1);
        }
        if (cls == "SoundNodeRandom" || cls.find("SoundNodeRandom") != std::string::npos) {
            const Value* children = prop(obj, "ChildNodes");
            if (!children || children->items.empty()) { why = "cue"; return true; }
            const Value* weights = prop(obj, "Weights");
            const Value* used = prop(obj, "HasBeenUsed");
            const bool withoutReplacement = [&] {
                const Value* v = prop(obj, "bRandomizeWithoutReplacement");
                return v && pv::vm::truth(*v);
            }();
            std::vector<int> candidates;
            for (std::size_t i = 0; i < children->items.size(); ++i) {
                if (childObject(o, &children->items[i]) < 0) continue;
                if (withoutReplacement && used && i < used->items.size() && pv::vm::truth(used->items[i]))
                    continue;
                candidates.push_back(int(i));
            }
            if (candidates.empty()) {
                for (std::size_t i = 0; i < children->items.size(); ++i)
                    if (childObject(o, &children->items[i]) >= 0) candidates.push_back(int(i));
            }
            if (candidates.empty()) { why = "cue"; return true; }
            double total = 0.0;
            for (int i : candidates) {
                double w = 1.0;
                if (weights && std::size_t(i) < weights->items.size())
                    w = pv::vm::number(weights->items[std::size_t(i)]);
                total += std::max(0.0, w);
            }
            int chosen = candidates.front();
            if (total > 0.0) {
                double r = (double(vm.random() & 0xffffffu) / 16777216.0) * total;
                double acc = 0.0;
                for (int i : candidates) {
                    double w = 1.0;
                    if (weights && std::size_t(i) < weights->items.size())
                        w = pv::vm::number(weights->items[std::size_t(i)]);
                    if (w <= 0.0) continue;
                    acc += w;
                    if (r < acc) { chosen = i; break; }
                }
            }
            int child = childObject(o, &children->items[std::size_t(chosen)]);
            if (child < 0) { why = "cue"; return true; }
            return node(child, depth + 1);
        }
        if (cls == "SoundNodeModulator" || cls.find("SoundNodeModulator") != std::string::npos) {
            auto range = [&](const char* lo, const char* hi, double def) {
                const Value* a = prop(obj, lo);
                const Value* b = prop(obj, hi);
                const double mn = a ? pv::vm::number(*a) : def;
                const double mx = b ? pv::vm::number(*b) : mn;
                if (mx <= mn) return mn;
                const double t = double(vm.random() & 0xffffffu) / 16777216.0;
                return mn + (mx - mn) * t;
            };
            const double vol = range("VolumeMin", "VolumeMax", 1.0);
            const double prev = weightScale;
            weightScale *= std::max(0.0, vol);
            const bool ok = child(obj, depth);
            weightScale = prev;
            return ok;
        }
        if (cls == "SoundNodeMixer" || cls.find("SoundNodeMixer") != std::string::npos) {
            // All inputs play together in UE; the engine plays the first non-null input with its
            // InputVolume (the game data has no Mixer nodes).
            const Value* children = prop(obj, "ChildNodes");
            const Value* volumes = prop(obj, "InputVolume");
            if (!children) return false;
            for (std::size_t i = 0; i < children->items.size(); ++i) {
                int child = childObject(o, &children->items[i]);
                if (child < 0) continue;
                double vol = 1.0;
                if (volumes && i < volumes->items.size()) vol = pv::vm::number(volumes->items[i]);
                const double prev = weightScale;
                weightScale *= std::max(0.0, vol);
                if (node(child, depth + 1)) { weightScale = prev; return true; }
                weightScale = prev;
            }
            return false;
        }
        if (cls == "SoundNodeConcatenator" || cls.find("SoundNodeConcatenator") != std::string::npos) {
            const Value* children = prop(obj, "ChildNodes");
            const Value* volumes = prop(obj, "InputVolume");
            if (!children) return false;
            for (std::size_t i = 0; i < children->items.size(); ++i) {
                int child = childObject(o, &children->items[i]);
                if (child < 0) continue;
                double vol = 1.0;
                if (volumes && i < volumes->items.size()) vol = pv::vm::number(volumes->items[i]);
                const double prev = weightScale;
                weightScale *= std::max(0.0, vol);
                if (node(child, depth + 1)) { weightScale = prev; return true; }
                weightScale = prev;
            }
            return false;
        }
        if (cls == "SoundNodeLooping" || cls.find("SoundNodeLooping") != std::string::npos) {
            const Value* indefinite = prop(obj, "bLoopIndefinitely");
            const Value* count = prop(obj, "LoopCount");
            if ((indefinite && pv::vm::truth(*indefinite)) ||
                (count && pv::vm::number(*count) > 1.0))
                result.loop = true;
            return child(obj, depth);
        }
        if (cls == "SoundNodeDelay" || cls.find("SoundNodeDelay") != std::string::npos) {
            const Value* a = prop(obj, "DelayMin");
            const Value* b = prop(obj, "DelayMax");
            const double mn = a ? pv::vm::number(*a) : 0.0;
            const double mx = b ? pv::vm::number(*b) : mn;
            if (mx > mn) result.delay += mn + (mx - mn) * (double(vm.random() & 0xffffffu) / 16777216.0);
            else result.delay += std::max(0.0, mn);
            return child(obj, depth);
        }
        if (cls == "SoundNodeBranch" || cls.find("SoundNodeBranch") != std::string::npos) {
            const std::string name = stringProperty(prop(obj, "BoolParameterName"));
            bool b = false;
            if (!name.empty()) paramBool(name, b);
            const Value* children = prop(obj, "ChildNodes");
            if (!children || children->items.empty()) return false;
            const std::size_t idx = b ? 1 : 0;
            if (idx >= children->items.size()) return false;
            int child = childObject(o, &children->items[idx]);
            if (child < 0) { why = "cue"; return true; }
            return node(child, depth + 1);
        }
        // Other nodes (attenuation, envelope, etc.): pass through FirstNode / first child.
        if (const Value* sw = prop(obj, "SoundWave")) {
            int waveObj = sw->object;
            std::string path;
            if (waveObj >= 0 && std::size_t(waveObj) < o.all.size()) path = assetKey(o.fullName(waveObj));
            else { std::string raw = rawPath(*sw); if (!raw.empty()) path = assetKey(raw); }
            if (!path.empty()) {
                result.asset = path;
                result.volume = float(weightScale);
                found = true;
                return true;
            }
        }
        return child(obj, depth);
    }

    bool child(int obj, int depth) {
        if (const Value* first = prop(obj, "FirstNode")) {
            if (first->object >= 0) return node(first->object, depth + 1);
        }
        if (const Value* children = prop(obj, "ChildNodes")) {
            for (const auto& c : children->items) {
                if (c.object >= 0 && node(c.object, depth + 1)) return true;
            }
        }
        return false;
    }
};

}  // namespace

bool cueSelect(pv::vm::Machine& vm, int cueObject, const CueParams* params,
               CueSelection& out, std::string& why) {
    out = CueSelection{};
    why.clear();
    const Objects& o = vm.objects;
    if (cueObject < 0 || std::size_t(cueObject) >= o.all.size()) { why = "cue"; return false; }
    int start = -1;
    if (const Value* first = o.property(cueObject, "FirstNode")) start = first->object;
    if (start < 0) {
        if (const Value* children = o.property(cueObject, "ChildNodes"))
            for (const auto& c : children->items)
                if (c.object >= 0) { start = c.object; break; }
    }
    if (start < 0) {
        // A cue without nodes or a direct SoundWave reference.
        const Value* sw = o.property(cueObject, "SoundWave");
        if (sw) {
            int waveObj = sw->object;
            std::string raw = rawPath(*sw);
            if (waveObj >= 0 && std::size_t(waveObj) < o.all.size()) out.asset = assetKey(o.fullName(waveObj));
            else if (!raw.empty()) out.asset = assetKey(raw);
            if (!out.asset.empty()) return true;
        }
        why = "cue";
        return false;
    }
    Eval e{vm, params, {}, {}, false, 1.0};
    e.node(start, 0);
    if (!e.found || e.result.asset.empty()) {
        why = e.why.empty() ? "cue" : e.why;
        return false;
    }
    out = e.result;
    return true;
}

}  // namespace pv::audio
