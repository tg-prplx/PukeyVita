// Transforms of scene components and actors (R035): SceneComponent.K2_Set/Add*, K2_GetComponent*,
// SetWorldScale3D, Actor.K2_GetActorLocation/Rotation, K2_SetActorLocation/Rotation, GetTransform,
// K2_AddActorLocalOffset... over RelativeLocation/Rotation/Scale3D and AttachParent.
//
// Representation (measured on the packages and the spawned actors):
//   component Instance: values or object template properties RelativeLocation (Vector),
//     RelativeRotation (Rotator, degrees), RelativeScale3D (Vector), AttachParent (object);
//   spawned actor: values["@transform"] (struct Transform: Translation, Rotation (Quat in cooked
//     data or Rotator from MakeTransform/GetTransform), Scale3D), components made by
//     MainGame::createComponents have outer = actor;
//   level actor: RootComponent of the actor object; its root component's relative transform is world.
// World = local chain of AttachParent composed with the actor base (@transform of the spawned actor,
// identity for a level actor). Row-vector affine matrices as in maingame_draw.cpp:
//   p_world = p_local * M, rows 0..2 = scaled basis, row 3 = translation (m[9..11]).
// Writing a world transform converts back to the parent's frame with the inverse affine matrix.
// Engine semantics follow UE (USceneComponent::Add/SetLocal/Relative/World*, AActor wrappers via
// RootComponent). Arguments: setters take the value first and ignore bSweep/out hit/bTeleport.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;
constexpr double kRad = 180.0 / kPi;

// Row-vector affine transform: rows 0..2 linear basis, row 3 translation.
struct Xf { double m[12]{}; };

Value& arg(Call& c, std::size_t i) {
    static Value none;
    none = Value{};
    return i < c.args.size() && c.args[i] ? *c.args[i] : none;
}
double num(const Value* v, double other = 0) {
    if (!v || v->kind == Kind::unknown) return other;
    return v->kind == Kind::float32 || v->kind == Kind::float64 ? v->f : double(v->i);
}
const Value* prop(Machine& vm, Instance* i, const char* n) {
    if (!i) return nullptr;
    auto it = i->values.find(n);
    if (it != i->values.end() && it->second.kind != Kind::unknown) return &it->second;
    if (i->object >= 0) {
        const Value* v = vm.objects.property(i->object, n);
        if (v && v->kind != Kind::unknown) return v;
    }
    return nullptr;
}
void readVec(const Value* v, double out[3], double dx, double dy, double dz) {
    out[0] = num(v ? v->field("X") : nullptr, dx);
    out[1] = num(v ? v->field("Y") : nullptr, dy);
    out[2] = num(v ? v->field("Z") : nullptr, dz);
}
void identity(Xf& x) {
    std::memset(x.m, 0, sizeof(x.m));
    x.m[0] = x.m[4] = x.m[8] = 1;
}

// FRotationMatrix(Pitch, Yaw, Roll), rows as axes of the rotated frame (same as relativeValues in
// maingame_draw.cpp: row 0 forward X, row 1 right Y, row 2 up Z).
void rotMatrixAngles(const double ang[3], double r[9]) {
    const double p = ang[0] * kDeg, y = ang[1] * kDeg, ro = ang[2] * kDeg;
    const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y);
    const double sr = std::sin(ro), cr = std::cos(ro);
    r[0] = cp * cy;
    r[1] = cp * sy;
    r[2] = sp;
    r[3] = sr * sp * cy - cr * sy;
    r[4] = sr * sp * sy + cr * cy;
    r[5] = -sr * cp;
    r[6] = -(cr * sp * cy + sr * sy);
    r[7] = cy * sr - cr * sp * sy;
    r[8] = cr * cp;
}
// FMatrix::Rotator on a normalized rotation matrix.
void anglesFromMatrix(const double r[9], double ang[3]) {
    const double sp = std::max(-1.0, std::min(1.0, r[2]));
    ang[0] = std::asin(sp) * kRad;
    if (std::fabs(sp) < 0.999999) {
        ang[1] = std::atan2(r[1], r[0]) * kRad;
        ang[2] = std::atan2(-r[5], r[8]) * kRad;
    } else {
        // Gimbal lock: pick roll 0, yaw from the second axis.
        ang[1] = std::atan2(-r[3], r[4]) * kRad;
        ang[2] = 0.0;
    }
}
// Rotation struct of a value: Rotator (Pitch/Yaw/Roll degrees) or Quat (X/Y/Z/W), as in cooked
// FTransform data (e.g. BP_Player_Search.Save Spawn Transform has a Quat) and MakeTransform.
void rotationMatrixValue(const Value* rot, double r[9]) {
    if (!rot || rot->kind == Kind::unknown) {
        const double zero[3] = {0, 0, 0};
        rotMatrixAngles(zero, r);
        return;
    }
    const bool rotator = rot->field("Pitch") || rot->field("Yaw") || rot->field("Roll") ||
                         rot->type == "Rotator";
    if (!rotator && (rot->field("X") || rot->field("Y") || rot->field("Z") || rot->field("W"))) {
        double x = num(rot->field("X")), y = num(rot->field("Y")), z = num(rot->field("Z"));
        double w = num(rot->field("W"), 1.0);
        const double n = std::sqrt(x * x + y * y + z * z + w * w);
        if (n > 1e-12) { x /= n; y /= n; z /= n; w /= n; }
        else { x = y = z = 0; w = 1; }
        r[0] = 1 - 2 * (y * y + z * z);
        r[1] = 2 * (x * y + z * w);
        r[2] = 2 * (x * z - y * w);
        r[3] = 2 * (x * y - z * w);
        r[4] = 1 - 2 * (x * x + z * z);
        r[5] = 2 * (y * z + x * w);
        r[6] = 2 * (x * z + y * w);
        r[7] = 2 * (y * z - x * w);
        r[8] = 1 - 2 * (x * x + y * y);
        return;
    }
    const double ang[3] = {num(rot->field("Pitch")), num(rot->field("Yaw")),
                           num(rot->field("Roll"))};
    rotMatrixAngles(ang, r);
}
void readRotatorAngles(const Value* rot, double ang[3]) {
    ang[0] = ang[1] = ang[2] = 0;
    if (!rot || rot->kind == Kind::unknown) return;
    if (rot->field("Pitch") || rot->field("Yaw") || rot->field("Roll") || rot->type == "Rotator") {
        ang[0] = num(rot->field("Pitch"));
        ang[1] = num(rot->field("Yaw"));
        ang[2] = num(rot->field("Roll"));
        return;
    }
    if (rot->field("X") || rot->field("Y") || rot->field("Z") || rot->field("W")) {
        double r[9];
        rotationMatrixValue(rot, r);
        anglesFromMatrix(r, ang);
    }
}
// A = S * R: row 0 scaled by X, row 1 by Y, row 2 by Z (relativeValues in maingame_draw.cpp).
void buildXf(const double r[9], const double scl[3], const double loc[3], Xf& x) {
    for (int k = 0; k < 3; ++k) {
        x.m[k] = r[k] * scl[0];
        x.m[3 + k] = r[3 + k] * scl[1];
        x.m[6 + k] = r[6 + k] * scl[2];
    }
    x.m[9] = loc[0];
    x.m[10] = loc[1];
    x.m[11] = loc[2];
}
// Inverse of the scaled rotation and translation: scale = row lengths, rotation = unit rows.
void decomposeXf(const Xf& x, double loc[3], double r[9], double scl[3]) {
    loc[0] = x.m[9];
    loc[1] = x.m[10];
    loc[2] = x.m[11];
    const double a = x.m[0], b = x.m[1], c = x.m[2];
    const double d = x.m[3], e = x.m[4], f = x.m[5];
    const double g = x.m[6], h = x.m[7], i = x.m[8];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    for (int row = 0; row < 3; ++row) {
        double v0 = x.m[3 * row], v1 = x.m[3 * row + 1], v2 = x.m[3 * row + 2];
        const double len = std::sqrt(v0 * v0 + v1 * v1 + v2 * v2);
        scl[row] = len;
        if (len > 1e-12) {
            r[3 * row] = v0 / len;
            r[3 * row + 1] = v1 / len;
            r[3 * row + 2] = v2 / len;
        } else {
            r[3 * row] = r[3 * row + 1] = r[3 * row + 2] = 0;
            r[3 * row + row] = 1;
        }
    }
    if (det < 0 && scl[0] > 0) {
        scl[0] = -scl[0];
        r[0] = -r[0];
        r[1] = -r[1];
        r[2] = -r[2];
    }
}
// out = a * b (row-vector matrices: apply a then b).
void matMul3(const double a[9], const double b[9], double out[9]) {
    double t[9];
    for (int row = 0; row < 3; ++row) {
        const double x = a[3 * row], y = a[3 * row + 1], z = a[3 * row + 2];
        for (int k = 0; k < 3; ++k)
            t[3 * row + k] = x * b[k] + y * b[3 + k] + z * b[6 + k];
    }
    std::memcpy(out, t, sizeof(t));
}
void transformDir(const double v[3], const double r[9], double out[3]) {
    out[0] = v[0] * r[0] + v[1] * r[3] + v[2] * r[6];
    out[1] = v[0] * r[1] + v[1] * r[4] + v[2] * r[7];
    out[2] = v[0] * r[2] + v[1] * r[5] + v[2] * r[8];
}
// child then parent: world = child * parent.
void compose(const double c[12], const double p[12], double out[12]) {
    double r[12];
    for (int row = 0; row < 4; ++row) {
        const double x = c[3 * row], y = c[3 * row + 1], z = c[3 * row + 2];
        for (int k = 0; k < 3; ++k)
            r[3 * row + k] = x * p[k] + y * p[3 + k] + z * p[6 + k] + (row == 3 ? p[9 + k] : 0);
    }
    std::memcpy(out, r, sizeof(r));
}
bool invert(const double m[12], double out[12]) {
    const double a = m[0], b = m[1], c = m[2];
    const double d = m[3], e = m[4], f = m[5];
    const double g = m[6], h = m[7], i = m[8];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (std::fabs(det) < 1e-12) return false;
    const double id = 1.0 / det;
    const double ai = (e * i - f * h) * id, bi = (c * h - b * i) * id, ci = (b * f - c * e) * id;
    const double di = (f * g - d * i) * id, ei = (a * i - c * g) * id, fi = (c * d - a * f) * id;
    const double gi = (d * h - e * g) * id, hi = (b * g - a * h) * id, ii = (a * e - b * d) * id;
    out[0] = ai; out[1] = bi; out[2] = ci;
    out[3] = di; out[4] = ei; out[5] = fi;
    out[6] = gi; out[7] = hi; out[8] = ii;
    const double tx = m[9], ty = m[10], tz = m[11];
    out[9] = -(tx * ai + ty * di + tz * gi);
    out[10] = -(tx * bi + ty * ei + tz * hi);
    out[11] = -(tx * ci + ty * fi + tz * ii);
    return true;
}

// ---- stored values -------------------------------------------------------------------------
void setNumber(Value& f, const char* n, double x) {
    f.name = n;
    f.kind = Kind::float64;
    f.f = x;
    f.i = 0;
    f.s.clear();
    f.type.clear();
    f.object = -1;
    f.instance = nullptr;
    if (!f.items.empty()) f.items.clear();
}
void storeVec(Value& v, const char* propName, const double p[3]) {
    v.name = propName ? propName : "";
    v.kind = Kind::structure;
    v.type = "Vector";
    v.f = 0;
    v.i = 0;
    v.s.clear();
    v.object = -1;
    v.instance = nullptr;
    if (v.items.size() != 3) v.items.resize(3);
    setNumber(v.items[0], "X", p[0]);
    setNumber(v.items[1], "Y", p[1]);
    setNumber(v.items[2], "Z", p[2]);
}
void storeRot(Value& v, const char* propName, const double ang[3]) {
    v.name = propName ? propName : "";
    v.kind = Kind::structure;
    v.type = "Rotator";
    v.f = 0;
    v.i = 0;
    v.s.clear();
    v.object = -1;
    v.instance = nullptr;
    if (v.items.size() != 3) v.items.resize(3);
    setNumber(v.items[0], "Pitch", ang[0]);
    setNumber(v.items[1], "Yaw", ang[1]);
    setNumber(v.items[2], "Roll", ang[2]);
}
void storeTransform(Value& v, const char* propName, const double loc[3], const double ang[3],
                    const double scl[3]) {
    v.name = propName ? propName : "";
    v.kind = Kind::structure;
    v.type = "Transform";
    v.f = 0;
    v.i = 0;
    v.s.clear();
    v.object = -1;
    v.instance = nullptr;
    if (v.items.size() != 3) v.items.resize(3);
    storeVec(v.items[0], "Translation", loc);
    storeRot(v.items[1], "Rotation", ang);
    storeVec(v.items[2], "Scale3D", scl);
}
void putVec(Instance* i, const char* n, const double p[3]) {
    if (i) storeVec(i->values[n], n, p);
}
void putRot(Instance* i, const char* n, const double ang[3]) {
    if (i) storeRot(i->values[n], n, ang);
}
void resultVec(Value& r, const double p[3]) { storeVec(r, "", p); }
void resultRot(Value& r, const double ang[3]) { storeRot(r, "", ang); }
void resultTransform(Value& r, const double loc[3], const double ang[3], const double scl[3]) {
    storeTransform(r, "", loc, ang, scl);
}

struct TfParts { double loc[3] = {0, 0, 0}; double ang[3] = {0, 0, 0}; double scl[3] = {1, 1, 1}; };
void parseTransform(const Value* tf, TfParts& p) {
    p = TfParts{};
    if (!tf || tf->kind == Kind::unknown) return;
    if (const Value* tr = tf->field("Translation")) readVec(tr, p.loc, 0, 0, 0);
    if (const Value* ro = tf->field("Rotation")) readRotatorAngles(ro, p.ang);
    if (const Value* sc = tf->field("Scale3D")) readVec(sc, p.scl, 1, 1, 1);
}
void argVec(Call& c, std::size_t i, double out[3], double dx = 0, double dy = 0, double dz = 0) {
    readVec(&arg(c, i), out, dx, dy, dz);
}
void argRot(Call& c, std::size_t i, double ang[3]) { readRotatorAngles(&arg(c, i), ang); }

void assignOut(Call& c, std::size_t i, const Value& v) {
    if (i < c.args.size() && c.args[i]) assign(*c.args[i], v);
}

// ---- transform hierarchy -------------------------------------------------------------------
Instance* parentOf(Machine& vm, Instance* comp) {
    if (!comp) return nullptr;
    const Value* ap = prop(vm, comp, "AttachParent");
    if (!ap) return nullptr;
    Instance* p = vm.instance(*ap);
    return p && p != comp ? p : nullptr;
}
void actorXf(Machine& vm, Instance* actor, Xf& out) {
    identity(out);
    if (!actor) return;
    const Value* tf = prop(vm, actor, "@transform");
    if (!tf || tf->kind == Kind::unknown) return;
    TfParts p;
    parseTransform(tf, p);
    double r[9];
    rotMatrixAngles(p.ang, r);
    buildXf(r, p.scl, p.loc, out);
}
void localXf(Machine& vm, Instance* comp, Xf& out) {
    double loc[3], scl[3], r[9];
    readVec(prop(vm, comp, "RelativeLocation"), loc, 0, 0, 0);
    readVec(prop(vm, comp, "RelativeScale3D"), scl, 1, 1, 1);
    rotationMatrixValue(prop(vm, comp, "RelativeRotation"), r);
    buildXf(r, scl, loc, out);
}
void worldXf(Machine& vm, Instance* comp, Xf& out) {
    identity(out);
    if (!comp) return;
    Xf locals[32];
    Instance* chain[32];
    int n = 0;
    Instance* cur = comp;
    while (cur && n < 32) {
        chain[n] = cur;
        localXf(vm, cur, locals[n]);
        ++n;
        Instance* p = parentOf(vm, cur);
        if (!p) break;
        bool loop = false;
        for (int k = 0; k < n; ++k) if (chain[k] == p) { loop = true; break; }
        if (loop) break;
        cur = p;
    }
    Xf base;
    identity(base);
    if (n > 0) {
        Instance* actor = chain[n - 1]->outer;
        if (actor) {
            const Value* tf = prop(vm, actor, "@transform");
            if (tf && tf->kind != Kind::unknown) {
                TfParts p;
                parseTransform(tf, p);
                double r[9];
                rotMatrixAngles(p.ang, r);
                buildXf(r, p.scl, p.loc, base);
            }
        }
    }
    out = base;
    for (int k = n - 1; k >= 0; --k) {
        Xf t;
        compose(locals[k].m, out.m, t.m);
        out = t;
    }
}
void parentWorldXf(Machine& vm, Instance* comp, Xf& out) {
    Instance* p = parentOf(vm, comp);
    if (p) { worldXf(vm, p, out); return; }
    identity(out);
    Instance* actor = comp ? comp->outer : nullptr;
    if (actor) {
        const Value* tf = prop(vm, actor, "@transform");
        if (tf && tf->kind != Kind::unknown) {
            TfParts part;
            parseTransform(tf, part);
            double r[9];
            rotMatrixAngles(part.ang, r);
            buildXf(r, part.scl, part.loc, out);
        }
    }
}
void setLocalXf(Machine& vm, Instance* comp, const Xf& local) {
    (void)vm;
    double loc[3], r[9], scl[3], ang[3];
    decomposeXf(local, loc, r, scl);
    anglesFromMatrix(r, ang);
    putVec(comp, "RelativeLocation", loc);
    putRot(comp, "RelativeRotation", ang);
    putVec(comp, "RelativeScale3D", scl);
}
void setWorldXf(Machine& vm, Instance* comp, const Xf& world) {
    if (!comp) return;
    Xf parent, inv, local;
    parentWorldXf(vm, comp, parent);
    if (invert(parent.m, inv.m)) compose(world.m, inv.m, local.m);
    else local = world;
    setLocalXf(vm, comp, local);
}
void getLocalParts(Machine& vm, Instance* comp, TfParts& p) {
    readVec(prop(vm, comp, "RelativeLocation"), p.loc, 0, 0, 0);
    readRotatorAngles(prop(vm, comp, "RelativeRotation"), p.ang);
    readVec(prop(vm, comp, "RelativeScale3D"), p.scl, 1, 1, 1);
}
void buildParts(const TfParts& p, Xf& out) {
    double r[9];
    rotMatrixAngles(p.ang, r);
    buildXf(r, p.scl, p.loc, out);
}
Instance* rootOf(Machine& vm, Instance* actor) {
    if (!actor) return nullptr;
    const Value* rv = prop(vm, actor, "RootComponent");
    if (!rv) return nullptr;
    Instance* root = vm.instance(*rv);
    return root && root != actor ? root : nullptr;
}
void actorWorldXf(Machine& vm, Instance* actor, Xf& out) {
    identity(out);
    if (!actor) return;
    if (Instance* root = rootOf(vm, actor)) { worldXf(vm, root, out); return; }
    actorXf(vm, actor, out);
}
void storeTransformProp(Instance* actor, const char* propName, const double loc[3],
                        const double ang[3], const double scl[3]) {
    if (actor) storeTransform(actor->values[propName], propName, loc, ang, scl);
}
void setActorWorldXf(Machine& vm, Instance* actor, const Xf& world) {
    if (!actor) return;
    if (Instance* root = rootOf(vm, actor)) { setWorldXf(vm, root, world); return; }
    double loc[3], r[9], scl[3], ang[3];
    decomposeXf(world, loc, r, scl);
    anglesFromMatrix(r, ang);
    storeTransformProp(actor, "@transform", loc, ang, scl);
}
void setActorLocRot(Machine& vm, Instance* actor, const double* loc, const double* ang) {
    Xf w;
    actorWorldXf(vm, actor, w);
    double cloc[3], cr[9], cscl[3], r[9];
    decomposeXf(w, cloc, cr, cscl);
    if (ang) rotMatrixAngles(ang, r);
    else std::memcpy(r, cr, sizeof(r));
    buildXf(r, cscl, loc ? loc : cloc, w);
    setActorWorldXf(vm, actor, w);
}
void actorScaleVec(Machine& vm, Instance* actor, double out[3]) {
    Xf w;
    actorWorldXf(vm, actor, w);
    double loc[3], r[9], scl[3];
    decomposeXf(w, loc, r, scl);
    out[0] = scl[0]; out[1] = scl[1]; out[2] = scl[2];
}
void actorAxisVec(Machine& vm, Instance* actor, int axis, double out[3]) {
    Xf w;
    actorWorldXf(vm, actor, w);
    double loc[3], r[9], scl[3];
    decomposeXf(w, loc, r, scl);
    out[0] = r[3 * axis]; out[1] = r[3 * axis + 1]; out[2] = r[3 * axis + 2];
}
void componentAxisVec(Machine& vm, Instance* comp, int axis, double out[3]) {
    Xf w;
    worldXf(vm, comp, w);
    double loc[3], r[9], scl[3];
    decomposeXf(w, loc, r, scl);
    out[0] = r[3 * axis]; out[1] = r[3 * axis + 1]; out[2] = r[3 * axis + 2];
}
void componentWorldParts(Machine& vm, Instance* comp, double loc[3], double r[9], double scl[3],
                         double ang[3]) {
    Xf w;
    worldXf(vm, comp, w);
    decomposeXf(w, loc, r, scl);
    anglesFromMatrix(r, ang);
}
// Component rotation add: local frame (D * R) or parent frame (R * D); translation and scale kept.
void componentAddRotation(Machine& vm, Instance* comp, const double deltaAng[3], int mode) {
    // mode 0: local (AddLocalRotation), 1: relative (parent frame), 2: world
    double d[9];
    rotMatrixAngles(deltaAng, d);
    if (mode == 2) {
        Xf w;
        worldXf(vm, comp, w);
        double loc[3], r[9], scl[3], r2[9];
        decomposeXf(w, loc, r, scl);
        matMul3(r, d, r2);
        buildXf(r2, scl, loc, w);
        setWorldXf(vm, comp, w);
        return;
    }
    TfParts p;
    getLocalParts(vm, comp, p);
    double r[9], r2[9], out[3];
    rotMatrixAngles(p.ang, r);
    if (mode == 0) matMul3(d, r, r2);
    else matMul3(r, d, r2);
    anglesFromMatrix(r2, out);
    putRot(comp, "RelativeRotation", out);
}

} // namespace

// The glass is spawned at its slot of the handler (SpawnLocationOffset per display index): its
// Blueprint reads this place back and moves the actor from there (R078: the glass of a script
// slides in with K2_SetActorLocation).
void MainGame::placeGlass(Instance* glass, Instance* handler) {
    if (!glass || !handler) return;
    double step[3];
    readVec(prop(*vm, handler, "SpawnLocationOffset"), step, 0, 0, 0);
    const Value* slot = prop(*vm, glass, "@offset");
    const double n = slot && slot->kind != Kind::unknown ? pv::vm::number(*slot) : 0;
    const double from[3] = {n * step[0], n * step[1], n * step[2]};
    placeAround(glass, handler, from);
}
// The actor stands at an offset in the space of another one (a glass and its handler).
void MainGame::placeAround(Instance* actor, Instance* root, const double from[3]) {
    if (!actor || !root) return;
    Xf at;
    actorWorldXf(*vm, root, at);
    double loc[3];
    for (int k = 0; k < 3; ++k) loc[k] = at.m[9 + k] + from[0] * at.m[k] + from[1] * at.m[3 + k] + from[2] * at.m[6 + k];
    const double ang[3] = {0, 0, 0}, scl[3] = {1, 1, 1};
    storeTransformProp(actor, "@transform", loc, ang, scl);
}
void MainGame::attachTransforms() {
    Machine& m = *vm;
    auto reg = [this, &m](const char* key, std::function<void(Call&)> fn) {
        auto once = std::make_shared<bool>(false);
        m.natives[key] = [this, once, key, fn = std::move(fn)](Call& c) {
            if (!*once) {
                *once = true;
                if (vm->trace) vm->trace(std::string("transform native ") + key);
            }
            fn(c);
        };
    };

    // ---- SceneComponent: relative --------------------------------------------------------
    reg("SceneComponent.K2_SetRelativeLocation", [](Call& c) {
        double v[3];
        argVec(c, 0, v);
        putVec(c.self, "RelativeLocation", v);
    });
    reg("SceneComponent.K2_SetRelativeRotation", [](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        putRot(c.self, "RelativeRotation", ang);
    });
    reg("SceneComponent.K2_SetRelativeLocationAndRotation", [](Call& c) {
        double v[3], ang[3];
        argVec(c, 0, v);
        argRot(c, 1, ang);
        putVec(c.self, "RelativeLocation", v);
        putRot(c.self, "RelativeRotation", ang);
    });
    reg("SceneComponent.K2_SetRelativeTransform", [](Call& c) {
        TfParts p;
        parseTransform(&arg(c, 0), p);
        putVec(c.self, "RelativeLocation", p.loc);
        putRot(c.self, "RelativeRotation", p.ang);
        putVec(c.self, "RelativeScale3D", p.scl);
    });
    reg("SceneComponent.K2_AddRelativeLocation", [this, &m](Call& c) {
        double delta[3], cur[3];
        argVec(c, 0, delta);
        readVec(prop(m, c.self, "RelativeLocation"), cur, 0, 0, 0);
        cur[0] += delta[0]; cur[1] += delta[1]; cur[2] += delta[2];
        putVec(c.self, "RelativeLocation", cur);
    });
    reg("SceneComponent.K2_AddRelativeRotation", [this, &m](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        componentAddRotation(m, c.self, ang, 1);
    });
    reg("SceneComponent.K2_AddLocalOffset", [this, &m](Call& c) {
        double delta[3], wloc[3], r[9], scl[3], ang[3], worldDelta[3];
        argVec(c, 0, delta);
        Xf w;
        worldXf(m, c.self, w);
        decomposeXf(w, wloc, r, scl);
        anglesFromMatrix(r, ang);
        (void)ang;
        transformDir(delta, r, worldDelta);
        w.m[9] += worldDelta[0];
        w.m[10] += worldDelta[1];
        w.m[11] += worldDelta[2];
        setWorldXf(m, c.self, w);
    });
    reg("SceneComponent.K2_AddLocalRotation", [this, &m](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        componentAddRotation(m, c.self, ang, 0);
    });
    reg("SceneComponent.K2_AddWorldOffset", [this, &m](Call& c) {
        double delta[3];
        argVec(c, 0, delta);
        Xf w;
        worldXf(m, c.self, w);
        w.m[9] += delta[0];
        w.m[10] += delta[1];
        w.m[11] += delta[2];
        setWorldXf(m, c.self, w);
    });
    reg("SceneComponent.K2_AddWorldRotation", [this, &m](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        componentAddRotation(m, c.self, ang, 2);
    });
    // ComposeRotators(A, B): A first, then B (FQuat(B) * FQuat(A)).
    reg("KismetMathLibrary.ComposeRotators", [](Call& c) {
        double a[3], b[3], ra[9], rb[9], r[9], out[3];
        argRot(c, 0, a);
        argRot(c, 1, b);
        rotMatrixAngles(a, ra);
        rotMatrixAngles(b, rb);
        matMul3(ra, rb, r);
        anglesFromMatrix(r, out);
        resultRot(c.result, out);
    });
    // ---- SceneComponent: world -----------------------------------------------------------
    reg("SceneComponent.K2_SetWorldLocation", [this, &m](Call& c) {
        double loc[3];
        argVec(c, 0, loc);
        Xf w;
        worldXf(m, c.self, w);
        w.m[9] = loc[0];
        w.m[10] = loc[1];
        w.m[11] = loc[2];
        setWorldXf(m, c.self, w);
    });
    reg("SceneComponent.K2_SetWorldRotation", [this, &m](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        double loc[3], r[9], scl[3], cur[3], r2[9];
        componentWorldParts(m, c.self, loc, r, scl, cur);
        rotMatrixAngles(ang, r2);
        Xf w;
        buildXf(r2, scl, loc, w);
        setWorldXf(m, c.self, w);
    });
    reg("SceneComponent.K2_SetWorldLocationAndRotation", [this, &m](Call& c) {
        double loc[3], ang[3];
        argVec(c, 0, loc);
        argRot(c, 1, ang);
        double r[9], scl[3], curloc[3], cur[9], curAng[3];
        componentWorldParts(m, c.self, curloc, cur, scl, curAng);
        rotMatrixAngles(ang, r);
        Xf w;
        buildXf(r, scl, loc, w);
        setWorldXf(m, c.self, w);
    });
    reg("SceneComponent.SetWorldScale3D", [this, &m](Call& c) {
        double scl[3];
        argVec(c, 0, scl, 1, 1, 1);
        double loc[3], r[9], curScl[3], cur[3];
        componentWorldParts(m, c.self, loc, r, curScl, cur);
        Xf w;
        buildXf(r, scl, loc, w);
        setWorldXf(m, c.self, w);
    });
    // ---- SceneComponent: getters ---------------------------------------------------------
    reg("SceneComponent.K2_GetComponentLocation", [this, &m](Call& c) {
        Xf w;
        worldXf(m, c.self, w);
        const double loc[3] = {w.m[9], w.m[10], w.m[11]};
        resultVec(c.result, loc);
    });
    reg("SceneComponent.K2_GetComponentRotation", [this, &m](Call& c) {
        double loc[3], r[9], scl[3], ang[3];
        componentWorldParts(m, c.self, loc, r, scl, ang);
        resultRot(c.result, ang);
    });
    reg("SceneComponent.K2_GetComponentScale", [this, &m](Call& c) {
        double loc[3], r[9], scl[3], ang[3];
        componentWorldParts(m, c.self, loc, r, scl, ang);
        resultVec(c.result, scl);
    });
    auto getComponentToWorld = [this, &m](Call& c) {
        double loc[3], r[9], scl[3], ang[3];
        componentWorldParts(m, c.self, loc, r, scl, ang);
        resultTransform(c.result, loc, ang, scl);
    };
    reg("SceneComponent.K2_GetComponentToWorld", getComponentToWorld);
    reg("SceneComponent.GetComponentToWorld", getComponentToWorld);
    auto getRelativeTransform = [this, &m](Call& c) {
        TfParts p;
        if (c.self) getLocalParts(m, c.self, p);
        resultTransform(c.result, p.loc, p.ang, p.scl);
    };
    reg("SceneComponent.GetRelativeTransform", getRelativeTransform);
    reg("SceneComponent.K2_GetRelativeTransform", getRelativeTransform);
    reg("SceneComponent.GetForwardVector", [this, &m](Call& c) {
        double v[3];
        componentAxisVec(m, c.self, 0, v);
        resultVec(c.result, v);
    });
    reg("SceneComponent.GetRightVector", [this, &m](Call& c) {
        double v[3];
        componentAxisVec(m, c.self, 1, v);
        resultVec(c.result, v);
    });
    reg("SceneComponent.GetUpVector", [this, &m](Call& c) {
        double v[3];
        componentAxisVec(m, c.self, 2, v);
        resultVec(c.result, v);
    });
    auto socketLocation = [this, &m](Call& c) {
        Xf w;
        worldXf(m, c.self, w);
        const double loc[3] = {w.m[9], w.m[10], w.m[11]};
        resultVec(c.result, loc);
    };
    reg("SceneComponent.GetSocketLocation", socketLocation);
    reg("SceneComponent.K2_GetSocketLocation", socketLocation);

    // ---- Actor: getters ------------------------------------------------------------------
    reg("Actor.K2_GetActorLocation", [this, &m](Call& c) {
        Xf w;
        actorWorldXf(m, c.self, w);
        const double loc[3] = {w.m[9], w.m[10], w.m[11]};
        resultVec(c.result, loc);
    });
    reg("Actor.K2_GetActorRotation", [this, &m](Call& c) {
        Xf w;
        actorWorldXf(m, c.self, w);
        double loc[3], r[9], scl[3], ang[3];
        decomposeXf(w, loc, r, scl);
        anglesFromMatrix(r, ang);
        resultRot(c.result, ang);
    });
    auto getActorScale = [this, &m](Call& c) {
        double scl[3];
        actorScaleVec(m, c.self, scl);
        resultVec(c.result, scl);
    };
    reg("Actor.GetActorScale3D", getActorScale);
    reg("Actor.K2_GetActorScale3D", getActorScale);
    reg("Actor.GetTransform", [this, &m](Call& c) {
        Xf w;
        actorWorldXf(m, c.self, w);
        double loc[3], r[9], scl[3], ang[3];
        decomposeXf(w, loc, r, scl);
        anglesFromMatrix(r, ang);
        resultTransform(c.result, loc, ang, scl);
    });
    auto actorAxis = [this, &m](Call& c, int axis) {
        double v[3];
        actorAxisVec(m, c.self, axis, v);
        resultVec(c.result, v);
    };
    reg("Actor.GetActorForwardVector", [actorAxis](Call& c) { actorAxis(c, 0); });
    reg("Actor.GetActorRightVector", [actorAxis](Call& c) { actorAxis(c, 1); });
    reg("Actor.GetActorUpVector", [actorAxis](Call& c) { actorAxis(c, 2); });

    // ---- Actor: setters (through RootComponent, or @transform without a root) -------------
    reg("Actor.K2_SetActorLocation", [this, &m](Call& c) {
        double loc[3];
        argVec(c, 0, loc);
        setActorLocRot(m, c.self, loc, nullptr);
        c.result = makeBool(true);
    });
    reg("Actor.K2_SetActorRotation", [this, &m](Call& c) {
        double ang[3];
        argRot(c, 0, ang);
        setActorLocRot(m, c.self, nullptr, ang);
        c.result = makeBool(true);
    });
    reg("Actor.K2_SetActorLocationAndRotation", [this, &m](Call& c) {
        double loc[3], ang[3];
        argVec(c, 0, loc);
        argRot(c, 1, ang);
        setActorLocRot(m, c.self, loc, ang);
        c.result = makeBool(true);
    });
    reg("Actor.K2_SetActorTransform", [this, &m](Call& c) {
        TfParts p;
        parseTransform(&arg(c, 0), p);
        Xf w;
        buildParts(p, w);
        setActorWorldXf(m, c.self, w);
        c.result = makeBool(true);
    });
    reg("Actor.K2_SetActorRelativeLocation", [this, &m](Call& c) {
        double loc[3];
        argVec(c, 0, loc);
        if (Instance* root = rootOf(m, c.self)) putVec(root, "RelativeLocation", loc);
        else {
            Xf w;
            actorXf(m, c.self, w);
            w.m[9] = loc[0];
            w.m[10] = loc[1];
            w.m[11] = loc[2];
            setActorWorldXf(m, c.self, w);
        }
    });
    auto actorLocalOffset = [this, &m](Call& c) {
        double delta[3], loc[3], r[9], scl[3], ang[3], worldDelta[3];
        argVec(c, 0, delta);
        Xf w;
        actorWorldXf(m, c.self, w);
        decomposeXf(w, loc, r, scl);
        anglesFromMatrix(r, ang);
        (void)ang;
        transformDir(delta, r, worldDelta);
        w.m[9] += worldDelta[0];
        w.m[10] += worldDelta[1];
        w.m[11] += worldDelta[2];
        setActorWorldXf(m, c.self, w);
    };
    reg("Actor.K2_AddActorLocalOffset", actorLocalOffset);
    reg("Actor.K2_AddActorWorldOffset", [this, &m](Call& c) {
        double delta[3];
        argVec(c, 0, delta);
        Xf w;
        actorWorldXf(m, c.self, w);
        w.m[9] += delta[0];
        w.m[10] += delta[1];
        w.m[11] += delta[2];
        setActorWorldXf(m, c.self, w);
    });
    auto actorRotationAdd = [this, &m](Call& c, bool local) {
        double ang[3], loc[3], r[9], scl[3], r2[9], cur[3], d[9];
        argRot(c, 0, ang);
        rotMatrixAngles(ang, d);
        Xf w;
        actorWorldXf(m, c.self, w);
        decomposeXf(w, loc, r, scl);
        anglesFromMatrix(r, cur);
        (void)cur;
        if (local) matMul3(d, r, r2);       // local frame: new world rot = D * R
        else matMul3(r, d, r2);             // world frame: new world rot = R * D
        buildXf(r2, scl, loc, w);
        setActorWorldXf(m, c.self, w);
    };
    reg("Actor.K2_AddActorLocalRotation", [actorRotationAdd](Call& c) { actorRotationAdd(c, true); });
    reg("Actor.K2_AddActorWorldRotation", [actorRotationAdd](Call& c) { actorRotationAdd(c, false); });
    reg("Actor.SetActorScale3D", [this, &m](Call& c) {
        double scl[3];
        argVec(c, 0, scl, 1, 1, 1);
        Xf w;
        actorWorldXf(m, c.self, w);
        double loc[3], r[9], curScl[3];
        decomposeXf(w, loc, r, curScl);
        buildXf(r, scl, loc, w);
        setActorWorldXf(m, c.self, w);
    });

    // ---- Transform structure helpers used by the Blueprints -------------------------------
    // BreakTransform(Transform, out Location, out Rotation, out Scale): UE converts the Transform
    // rotation (Quat in data, Rotator from MakeTransform) to a Rotator.
    reg("KismetMathLibrary.BreakTransform", [](Call& c) {
        TfParts p;
        parseTransform(&arg(c, 0), p);
        Value loc, rot, scl;
        storeVec(loc, "", p.loc);
        storeRot(rot, "", p.ang);
        storeVec(scl, "", p.scl);
        assignOut(c, 1, loc);
        assignOut(c, 2, rot);
        assignOut(c, 3, scl);
    });
    // KismetMathLibrary.GetForwardVector/GetRightVector/GetUpVector(Rotator) -> unit axes.
    reg("KismetMathLibrary.GetForwardVector", [](Call& c) {
        double ang[3], r[9];
        argRot(c, 0, ang);
        rotMatrixAngles(ang, r);
        resultVec(c.result, r);
    });
    reg("KismetMathLibrary.GetRightVector", [](Call& c) {
        double ang[3], r[9];
        argRot(c, 0, ang);
        rotMatrixAngles(ang, r);
        resultVec(c.result, r + 3);
    });
    reg("KismetMathLibrary.GetUpVector", [](Call& c) {
        double ang[3], r[9];
        argRot(c, 0, ang);
        rotMatrixAngles(ang, r);
        resultVec(c.result, r + 6);
    });
}
} // namespace pv::game
