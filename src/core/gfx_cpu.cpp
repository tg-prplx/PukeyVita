// CPU reference backend for the rendering command list (R035). The rasterization code is the
// same math as the former direct renderers of scene.cpp / maingame_draw.cpp / umg.cpp /
// maingame_fx.cpp, driven by gfx::Frame commands, so PC frames stay byte-identical.
#include "core/gfx.hpp"
#include "core/canvas.hpp"
#include "core/memstat.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pv::gfx {
namespace {
thread_local Frame* active = nullptr;
Backend* gpuBackend = nullptr;
Stats gStats;
bool gOverlay = false;
std::atomic<std::uint64_t> gFrameSerial{0};

constexpr double degrees = 3.14159265358979323846 / 180.0;
using Byte = std::uint8_t;
using U = std::uint32_t;

struct Cam {
    double f[3], r[3], u[3], cx, cy, cz, focal, nearZ;
    int W, H;
};

Cam cameraOf(const Camera3D& c, int viewW, int viewH) {
    Cam cam{};
    for (int k = 0; k < 3; ++k) { cam.f[k] = c.f[k]; cam.r[k] = c.r[k]; cam.u[k] = c.u[k]; }
    cam.cx = c.x; cam.cy = c.y; cam.cz = c.z;
    cam.focal = c.focal; cam.nearZ = c.nearZ;
    cam.W = viewW; cam.H = viewH;
    return cam;
}

// ---- scene (mesh) rasterizer: identical to the former Scene::render body --------------------
struct CV { double x, y, z, u, v; }; // camera space (z forward), texture coordinates

void transformSceneVertex(const pv::io::StaticMeshData& m, U vi, const Draw3D& d, const Cam& cam, CV& out) {
    const float* p = &m.positions[3 * std::size_t(vi)];
    double w[3];
    for (int k = 0; k < 3; ++k) w[k] = p[0] * d.matrix[k] + p[1] * d.matrix[3 + k] + p[2] * d.matrix[6 + k] + d.matrix[9 + k];
    const double dx = w[0] - cam.cx, dy = w[1] - cam.cy, dz = w[2] - cam.cz;
    out.x = dx * cam.r[0] + dy * cam.r[1] + dz * cam.r[2];
    out.y = dx * cam.u[0] + dy * cam.u[1] + dz * cam.u[2];
    out.z = dx * cam.f[0] + dy * cam.f[1] + dz * cam.f[2];
    out.u = m.uvs.size() > 2 * std::size_t(vi) + 1 ? m.uvs[2 * std::size_t(vi)] : 0;
    out.v = m.uvs.size() > 2 * std::size_t(vi) + 1 ? m.uvs[2 * std::size_t(vi) + 1] : 0;
}

void drawScene(const Draw3D& d, const Spot3D& spot, const Cam& cam, Byte* rgba, std::vector<float>& depth, int W, int H) {
    const auto& m = *d.mesh;
    const double light[3] = {0.3, 0.5, 0.81};
    const double focal = cam.focal, nearZ = cam.nearZ;
    const TextureRef& tex = d.texture;
    const bool hasTex = tex.pixels && tex.w > 0 && tex.h > 0;
    const U first = d.indexFirst, count = d.indexCount;
    for (U t = 0; t + 2 < count; t += 3) {
        const U i0 = m.indices[std::size_t(first + t)];
        const U i1 = m.indices[std::size_t(first + t + 1)];
        const U i2 = m.indices[std::size_t(first + t + 2)];
        CV tri[3];
        transformSceneVertex(m, i0, d, cam, tri[0]);
        transformSceneVertex(m, i1, d, cam, tri[1]);
        transformSceneVertex(m, i2, d, cam, tri[2]);
        // Lambert term from the face normal (camera space, two-sided).
        const double ax = tri[1].x - tri[0].x, ay = tri[1].y - tri[0].y, az = tri[1].z - tri[0].z;
        const double bx = tri[2].x - tri[0].x, by = tri[2].y - tri[0].y, bz = tri[2].z - tri[0].z;
        double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
        const double nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (nl <= 0) continue;
        nx /= nl; ny /= nl; nz /= nl;
        const double shade = d.flat ? 1.0 : 0.35 + 0.65 * std::fabs(nx * light[0] + ny * light[1] - nz * light[2]);
        const double facing = d.spot ? std::fabs(nx * cam.r[2] + ny * cam.u[2] + nz * cam.f[2]) : 0;   // up or down
        // Clip against the near plane.
        CV poly[4];
        int n = 0;
        for (int e = 0; e < 3; ++e) {
            const CV& a = tri[e]; const CV& b = tri[(e + 1) % 3];
            if (a.z >= nearZ) poly[n++] = a;
            if ((a.z >= nearZ) != (b.z >= nearZ)) {
                const double t2 = (nearZ - a.z) / (b.z - a.z);
                poly[n++] = {a.x + (b.x - a.x) * t2, a.y + (b.y - a.y) * t2, nearZ, a.u + (b.u - a.u) * t2, a.v + (b.v - a.v) * t2};
            }
        }
        if (n < 3) continue;
        struct S { double x, y, iz, uz, vz; } sp[4];
        for (int k = 0; k < n; ++k) {
            const double iz = 1.0 / poly[k].z;
            sp[k] = {W / 2.0 + poly[k].x * focal * iz, H / 2.0 - poly[k].y * focal * iz, iz, poly[k].u * iz, poly[k].v * iz};
        }
        for (int fan = 1; fan + 1 < n; ++fan) {
            const S& A = sp[0]; const S& B = sp[fan]; const S& C = sp[fan + 1];
            const double area = (B.x - A.x) * (C.y - A.y) - (B.y - A.y) * (C.x - A.x);
            if (std::fabs(area) < 1e-9) continue;
            // Back faces have positive screen area in y-down pixels with this camera
            // (verified on the bar scene: shelves keep their contents); single-sided
            // materials (TwoSided=false) cull them (R040).
            if (!d.twoSided && area > 0) continue;
            const int x0 = std::max(0, int(std::floor(std::min({A.x, B.x, C.x}))));
            const int x1 = std::min(W - 1, int(std::ceil(std::max({A.x, B.x, C.x}))));
            const int y0 = std::max(0, int(std::floor(std::min({A.y, B.y, C.y}))));
            const int y1 = std::min(H - 1, int(std::ceil(std::max({A.y, B.y, C.y}))));
            for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
                const double px = x + 0.5, py = y + 0.5;
                double w0 = (B.x - px) * (C.y - py) - (B.y - py) * (C.x - px);
                double w1 = (C.x - px) * (A.y - py) - (C.y - py) * (A.x - px);
                double w2 = (A.x - px) * (B.y - py) - (A.y - py) * (B.x - px);
                if (area < 0) { w0 = -w0; w1 = -w1; w2 = -w2; }
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                const double sum = w0 + w1 + w2;
                w0 /= sum; w1 /= sum; w2 /= sum;
                const double iz = w0 * A.iz + w1 * B.iz + w2 * C.iz;
                const float z = float(1.0 / iz);
                float& dz = depth[std::size_t(y) * W + x];
                if (z >= dz) continue;                  // what is cut out or blended leaves the depth as it was
                Byte* out = rgba + 4 * (std::size_t(y) * W + x);
                double cr = d.baseColor[0], cg = d.baseColor[1], cb = d.baseColor[2];
                double ca = 1.0;
                if (hasTex) {
                    double tu = (w0 * A.uz + w1 * B.uz + w2 * C.uz) / iz;
                    double tv = (w0 * A.vz + w1 * B.vz + w2 * C.vz) / iz;
                    tu -= std::floor(tu); tv -= std::floor(tv);
                    const int ix = std::min(tex.w - 1, int(tu * tex.w)), iy = std::min(tex.h - 1, int(tv * tex.h));
                    const Byte* texel = &tex.pixels[4 * (std::size_t(iy) * tex.w + ix)];
                    cr = texel[0]; cg = texel[1]; cb = texel[2]; ca = texel[3] / 255.0;
                }
                const double lit = shade * d.brightness;
                double lr = std::min(255.0, cr * lit * d.light[0]), lg = std::min(255.0, cg * lit * d.light[1]), lb = std::min(255.0, cb * lit * d.light[2]);
                if (d.spot) {
                    const double vx = (px - W / 2.0) / (focal * iz), vy = (H / 2.0 - py) / (focal * iz), vz = 1.0 / iz;
                    double at[3];
                    for (int k = 0; k < 3; ++k) at[k] = vx * cam.r[k] + vy * cam.u[k] + vz * cam.f[k];
                    at[0] += cam.cx - spot.x; at[1] += cam.cy - spot.y; at[2] += cam.cz - spot.z;
                    const double r = (at[0] * at[0] + at[1] * at[1]) / std::max(1.0, at[2] * at[2]);
                    double s = std::max(0.0, std::min(1.0, (spot.outer - r) / (spot.outer - spot.inner)));
                    s *= s * facing;
                    if (d.spot == 2) s *= std::max(0.0, std::min(1.0, (r - spot.shadow) / (0.25 * spot.shadow + 1e-9)));
                    lr = std::min(255.0, lr + s * (cr * spot.color[0] + 255 * spot.haze));
                    lg = std::min(255.0, lg + s * (cg * spot.color[1] + 255 * spot.haze));
                    lb = std::min(255.0, lb + s * (cb * spot.color[2] + 255 * spot.haze));
                }
                if (d.blend == MaterialBlend::Masked) {
                    // Masked: clip the opacity mask, surviving pixels are opaque (UE Masked).
                    if (ca < (d.alphaClip > 0 ? d.alphaClip : 0.3333)) continue;
                    dz = z;
                    out[0] = Byte(lr); out[1] = Byte(lg); out[2] = Byte(lb);
                } else if (d.blend == MaterialBlend::Translucent) {
                    const double a = std::max(0.0, std::min(1.0, ca));
                    if (a <= 0.0) continue;
                    out[0] = Byte(lr * a + out[0] * (1 - a));
                    out[1] = Byte(lg * a + out[1] * (1 - a));
                    out[2] = Byte(lb * a + out[2] * (1 - a));
                } else if (d.blend == MaterialBlend::Additive) {
                    const double a = std::max(0.0, std::min(1.0, ca));
                    out[0] = Byte(std::min(255.0, out[0] + lr * a));
                    out[1] = Byte(std::min(255.0, out[1] + lg * a));
                    out[2] = Byte(std::min(255.0, out[2] + lb * a));
                } else {
                    dz = z;
                    out[0] = Byte(lr); out[1] = Byte(lg); out[2] = Byte(lb);
                }
            }
        }
    }
}

// ---- sprite rasterizer: identical to maingame_draw.cpp rasterTriangle -----------------------
struct WUV { double x, y, z, u, v; };
void drawSpriteTriangle(const Draw3D& item, const Cam& cam, const WUV in[3], const double tint[4], Byte* rgba) {
    CV tri[3];
    for (int k = 0; k < 3; ++k) {
        const WUV& p = in[k];
        const double dx = p.x - cam.cx, dy = p.y - cam.cy, dz = p.z - cam.cz;
        tri[k] = {dx * cam.r[0] + dy * cam.r[1] + dz * cam.r[2],
                  dx * cam.u[0] + dy * cam.u[1] + dz * cam.u[2],
                  dx * cam.f[0] + dy * cam.f[1] + dz * cam.f[2], p.u, p.v};
    }
    CV poly[4];
    int n = 0;
    for (int e = 0; e < 3; ++e) {
        const CV& a = tri[e]; const CV& b = tri[(e + 1) % 3];
        if (a.z >= cam.nearZ) poly[n++] = a;
        if ((a.z >= cam.nearZ) != (b.z >= cam.nearZ)) {
            const double t = (cam.nearZ - a.z) / (b.z - a.z);
            poly[n++] = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, cam.nearZ,
                         a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t};
        }
    }
    if (n < 3) return;
    struct S { double x, y, iz, uz, vz; } sp[4];
    for (int k = 0; k < n; ++k) {
        const double iz = 1.0 / poly[k].z;
        sp[k] = {cam.W / 2.0 + poly[k].x * cam.focal * iz,
                 cam.H / 2.0 - poly[k].y * cam.focal * iz,
                 iz, poly[k].u * iz, poly[k].v * iz};
    }
    const int iw = item.texture.w, ih = item.texture.h;
    const Byte* base = item.texture.pixels;
    for (int fan = 1; fan + 1 < n; ++fan) {
        const S& A = sp[0]; const S& B = sp[fan]; const S& C = sp[fan + 1];
        const double area = (B.x - A.x) * (C.y - A.y) - (B.y - A.y) * (C.x - A.x);
        if (std::fabs(area) < 1e-9) continue;
        const int x0 = std::max(0, int(std::floor(std::min({A.x, B.x, C.x}))));
        const int x1 = std::min(cam.W - 1, int(std::ceil(std::max({A.x, B.x, C.x}))));
        const int y0 = std::max(0, int(std::floor(std::min({A.y, B.y, C.y}))));
        const int y1 = std::min(cam.H - 1, int(std::ceil(std::max({A.y, B.y, C.y}))));
        for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
            const double px = x + 0.5, py = y + 0.5;
            double w0 = (B.x - px) * (C.y - py) - (B.y - py) * (C.x - px);
            double w1 = (C.x - px) * (A.y - py) - (C.y - py) * (A.x - px);
            double w2 = (A.x - px) * (B.y - py) - (A.y - py) * (B.x - px);
            if (area < 0) { w0 = -w0; w1 = -w1; w2 = -w2; }
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            const double sum = w0 + w1 + w2;
            w0 /= sum; w1 /= sum; w2 /= sum;
            const double iz = w0 * A.iz + w1 * B.iz + w2 * C.iz;
            if (iz <= 0) continue;
            double tu = (w0 * A.uz + w1 * B.uz + w2 * C.uz) / iz;
            double tv = (w0 * A.vz + w1 * B.vz + w2 * C.vz) / iz;
            tu -= std::floor(tu); tv -= std::floor(tv);
            if (!base || !iw || !ih) continue;
            double texel[4];
            if (item.texture.bilinear && !item.chromaKey) {
                const double fx = tu * iw - 0.5, fy = tv * ih - 0.5;
                const int bx = int(std::floor(fx)), by = int(std::floor(fy));
                const double ax = fx - bx, ay = fy - by;
                const int xs[2] = {std::max(0, bx), std::min(iw - 1, bx + 1)}, ys[2] = {std::max(0, by), std::min(ih - 1, by + 1)};
                const double wx[2] = {1.0 - ax, ax}, wy[2] = {1.0 - ay, ay};
                for (double& v : texel) v = 0;
                for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {
                    const Byte* t = base + 4 * (std::size_t(ys[j]) * iw + xs[i]);
                    for (int c = 0; c < 4; ++c) texel[c] += wx[i] * wy[j] * t[c];
                }
            } else {
                const int ix = std::min(iw - 1, int(tu * iw));
                const int iy = std::min(ih - 1, int(tv * ih));
                const Byte* t = base + 4 * (std::size_t(iy) * iw + ix);
                for (int c = 0; c < 4; ++c) texel[c] = t[c];
            }
            double tr = texel[0], tg = texel[1], tb = texel[2];
            double a = (texel[3] / 255.0) * tint[3];
            if (item.chromaKey) {
                // Green screen key (assumption, same thresholds as umg.cpp): green above
                // red and blue becomes transparent with a soft edge, spill is suppressed.
                const double key = tg - std::max(tr, tb);
                a *= std::max(0.0, std::min(1.0, 1.0 - (key - 40.0) / 60.0));
                tg = std::min(tg, std::max(tr, tb));
            }
            if (item.desaturate > 0.0f) {
                const double luma = 0.299 * tr + 0.587 * tg + 0.114 * tb;
                tr = luma + (tr - luma) * (1.0 - item.desaturate);
                tg = luma + (tg - luma) * (1.0 - item.desaturate);
                tb = luma + (tb - luma) * (1.0 - item.desaturate);
            }
            if (item.brightness != 1.0f) {
                tr *= item.brightness; tg *= item.brightness; tb *= item.brightness;
            }
            if (item.blend == MaterialBlend::Masked) {
                // Masked material (BaseM_ChromaKey OpacityMaskClipValue): clip the chroma mask,
                // surviving pixels stay opaque (R040).
                if (a < (item.alphaClip > 0 ? item.alphaClip : 0.3333)) continue;
                a = tint[3];
            }
            if (a <= 0.001) continue;
            Byte* out = rgba + 4 * (std::size_t(y) * cam.W + x);
            const double inv = 1.0 - a;
            if (item.blend == MaterialBlend::Additive) {
                out[0] = Byte(std::min(255.0, std::max(0.0, out[0] + tr * tint[0] * a)));
                out[1] = Byte(std::min(255.0, std::max(0.0, out[1] + tg * tint[1] * a)));
                out[2] = Byte(std::min(255.0, std::max(0.0, out[2] + tb * tint[2] * a)));
            } else {
                const double cr = tr * tint[0] * a + out[0] * inv;
                const double cg = tg * tint[1] * a + out[1] * inv;
                const double cb = tb * tint[2] * a + out[2] * inv;
                out[0] = Byte(std::min(255.0, std::max(0.0, cr)));
                out[1] = Byte(std::min(255.0, std::max(0.0, cg)));
                out[2] = Byte(std::min(255.0, std::max(0.0, cb)));
            }
            out[3] = 255;
        }
    }
}

void drawSprite(const Draw3D& item, const Cam& cam, Byte* rgba) {
    const std::size_t n = item.vertices.size();
    auto vertex = [&](std::size_t k) -> const Vertex3D& {
        if (!item.indices.empty() && k < item.indices.size()) return item.vertices[item.indices[k]];
        return item.vertices[k];
    };
    if (!item.indices.empty()) {
        for (std::size_t k = 0; k + 2 < item.indices.size(); k += 3) {
            WUV t[3];
            double tint[4];
            for (int j = 0; j < 3; ++j) {
                const Vertex3D& v = vertex(k + std::size_t(j));
                t[j] = {v.x, v.y, v.z, v.u, v.v};
                if (j == 0) { tint[0] = v.r; tint[1] = v.g; tint[2] = v.b; tint[3] = v.a; }
            }
            drawSpriteTriangle(item, cam, t, tint, rgba);
        }
        return;
    }
    for (std::size_t k = 0; k + 2 < n; k += 3) {
        const Vertex3D& a = item.vertices[k], &b = item.vertices[k + 1], &c = item.vertices[k + 2];
        const WUV t[3] = {{a.x, a.y, a.z, a.u, a.v}, {b.x, b.y, b.z, b.u, b.v}, {c.x, c.y, c.z, c.u, c.v}};
        const double tint[4] = {a.r, a.g, a.b, a.a};
        drawSpriteTriangle(item, cam, t, tint, rgba);
    }
}

// ---- 2D quad rasterizer: identical to umg.cpp fill()/drawText() -----------------------------
U srgb(float linear) {
    linear = std::max(0.0f, std::min(1.0f, linear));
    const float s = linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    return U(s * 255.0f + 0.5f);
}
void blend(Byte* o, U r, U g, U b, U a) {
    if (!a) return;
    o[0] = Byte((r * a + o[0] * (255 - a)) / 255);
    o[1] = Byte((g * a + o[1] * (255 - a)) / 255);
    o[2] = Byte((b * a + o[2] * (255 - a)) / 255);
    o[3] = Byte(a + o[3] * (255 - a) / 255);
}
// Material blend mode of UI quads (R040): Translucent and AlphaComposite are the standard
// sRGB-space alpha blend Slate uses; Additive adds src*alpha; Modulate multiplies the target.
void blendPixel(Byte* o, U r, U g, U b, U a, MaterialBlend mode) {
    if (mode == MaterialBlend::Additive) {
        if (!a) return;
        o[0] = Byte(std::min<U>(255, U(o[0]) + r * a / 255));
        o[1] = Byte(std::min<U>(255, U(o[1]) + g * a / 255));
        o[2] = Byte(std::min<U>(255, U(o[2]) + b * a / 255));
        o[3] = Byte(std::min<U>(255, U(o[3]) + a));
        return;
    }
    if (mode == MaterialBlend::Invert) {
        const U c[3] = {r, g, b};
        for (int k = 0; k < 3; ++k) o[k] = Byte((c[k] * (255 - o[k]) + o[k] * (255 - c[k])) / 255);
        return;
    }
    if (mode == MaterialBlend::Subtract || mode == MaterialBlend::Gain) {
        const U c[3] = {r, g, b};
        for (int k = 0; k < 3; ++k)
            o[k] = mode == MaterialBlend::Gain ? Byte(std::min<U>(255, o[k] + o[k] * c[k] / 255)) : Byte(o[k] > c[k] ? o[k] - c[k] : 0);
        return;
    }
    if (mode == MaterialBlend::Modulate) {
        o[0] = Byte(U(o[0]) * r / 255);
        o[1] = Byte(U(o[1]) * g / 255);
        o[2] = Byte(U(o[2]) * b / 255);
        o[3] = Byte(U(o[3]) * a / 255);
        return;
    }
    blend(o, r, g, b, a);
}

// A turned quad (Quad2D::turn): every canvas pixel is mapped back into the upright quad.
void drawTurnedQuad(const Quad2D& q, Byte* rgba, int viewW, int viewH) {
    const bool glyph = q.kind == QuadKind::Glyph;
    const float s = glyph ? 1.0f : q.scale;
    const float x0 = q.x0 * s, y0 = q.y0 * s, x1 = q.x1 * s, y1 = q.y1 * s;
    const float* m = q.turn;
    const float det = m[0] * m[4] - m[1] * m[3];
    if (x1 <= x0 || y1 <= y0 || std::fabs(det) < 1e-6f) return;
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (int k = 0; k < 4; ++k) {
        const float cx = k & 1 ? x1 : x0, cy = k & 2 ? y1 : y0;
        const float px = m[0] * cx + m[1] * cy + m[2], py = m[3] * cx + m[4] * cy + m[5];
        bx0 = std::min(bx0, px); bx1 = std::max(bx1, px);
        by0 = std::min(by0, py); by1 = std::max(by1, py);
    }
    const int ix0 = std::max(0, int(std::floor(bx0))), ix1 = std::min(viewW, int(std::ceil(bx1)));
    const int iy0 = std::max(0, int(std::floor(by0))), iy1 = std::min(viewH, int(std::ceil(by1)));
    const bool textured = q.texture.pixels && q.texture.w > 0 && q.texture.h > 0 && q.kind != QuadKind::Solid;
    if (glyph && !textured) return;
    const U tr = glyph ? q.color[0] : srgb(q.r), tg = glyph ? q.color[1] : srgb(q.g), tb = glyph ? q.color[2] : srgb(q.b);
    const float ta = glyph ? q.color[3] / 255.0f : std::max(0.0f, std::min(1.0f, q.a));
    const int sw = q.texture.w, sh = q.texture.h;
    for (int y = iy0; y < iy1; ++y) for (int x = ix0; x < ix1; ++x) {
        const float dx = x + 0.5f - m[2], dy = y + 0.5f - m[5];
        const float lx = (m[4] * dx - m[1] * dy) / det, ly = (m[0] * dy - m[3] * dx) / det;
        // Coverage of the slanted edges: distance to the nearest side, half a pixel soft.
        const float inside = std::min(std::min(lx - x0, x1 - lx), std::min(ly - y0, y1 - ly));
        const float cover = std::max(0.0f, std::min(1.0f, inside + 0.5f));
        if (cover <= 0.0f) continue;
        Byte* out = rgba + (std::size_t(y) * viewW + x) * 4;
        if (!textured) { blendPixel(out, tr, tg, tb, U(ta * cover * 255.0f), q.blend); continue; }
        float su = std::max(0.0f, std::min(1.0f, (lx - x0) / (x1 - x0))), sv = std::max(0.0f, std::min(1.0f, (ly - y0) / (y1 - y0)));
        su = q.u0 + su * (q.u1 - q.u0); sv = q.v0 + sv * (q.v1 - q.v0);
        if (q.wrapU) su -= std::floor(su);
        if (q.wrapV) sv -= std::floor(sv);
        const float u = su * sw - 0.5f, v = sv * sh - 0.5f;
        const int u0 = std::max(0, std::min(sw - 1, int(std::floor(u)))), v0 = std::max(0, std::min(sh - 1, int(std::floor(v))));
        const int u1 = std::min(sw - 1, u0 + 1), v1 = std::min(sh - 1, v0 + 1);
        const float fu = std::max(0.0f, std::min(1.0f, u - float(u0))), fv = std::max(0.0f, std::min(1.0f, v - float(v0)));
        float px[4];
        for (int ch = 0; ch < 4; ++ch) {
            const auto at = [&](int tx, int ty) { return float(q.texture.pixels[(std::size_t(ty) * sw + tx) * 4 + ch]); };
            px[ch] = (at(u0, v0) * (1 - fu) + at(u1, v0) * fu) * (1 - fv) + (at(u0, v1) * (1 - fu) + at(u1, v1) * fu) * fv;
        }
        if (glyph) { blendPixel(out, tr, tg, tb, U(px[3] * ta), q.blend); continue; }
        if (q.texture.chromaKey) {
            const float key = px[1] - std::max(px[0], px[2]);
            px[3] *= std::max(0.0f, std::min(1.0f, 1.0f - (key - 40.0f) / 60.0f));
            px[1] = std::min(px[1], std::max(px[0], px[2]));
        }
        if (q.alphaClip > 0.0f) { if (px[3] < q.alphaClip * 255.0f) continue; px[3] = 255.0f; }
        blendPixel(out, U(px[0] * tr / 255), U(px[1] * tg / 255), U(px[2] * tb / 255), U(px[3] * ta * cover), q.blend);
    }
}
void drawQuad(const Quad2D& q, Byte* rgba, int viewW, int viewH) {
    if (q.turned) { drawTurnedQuad(q, rgba, viewW, viewH); return; }
    const float scale = q.scale;
    const int ix0 = std::max(0, int(std::floor(q.x0 * scale))), iy0 = std::max(0, int(std::floor(q.y0 * scale)));
    const int ix1 = std::min(viewW, int(std::ceil(q.x1 * scale))), iy1 = std::min(viewH, int(std::ceil(q.y1 * scale)));
    const int cx0 = std::max(ix0, q.clipX0), cy0 = std::max(iy0, q.clipY0);
    const int cx1 = std::min(ix1, q.clipX1), cy1 = std::min(iy1, q.clipY1);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    if (q.kind == QuadKind::Glyph) {
        const int ox = int(q.x0), oy = int(q.y0);
        const int gw = int(q.x1) - ox, gh = int(q.y1) - oy;
        if (!q.texture.pixels || gw <= 0 || gh <= 0) return;
        for (int y = std::max(0, std::max(oy, q.clipY0)); y < std::min(viewH, std::min(oy + gh, q.clipY1)); ++y) {
            for (int x = std::max(0, std::max(ox, q.clipX0)); x < std::min(viewW, std::min(ox + gw, q.clipX1)); ++x) {
                const U alpha = q.texture.pixels[4 * (std::size_t(y - oy) * gw + (x - ox)) + 3];
                const U a = alpha * q.color[3] / 255;
                if (!a) continue;
                Byte* o = rgba + (std::size_t(y) * viewW + x) * 4;
                blendPixel(o, q.color[0], q.color[1], q.color[2], a, q.blend);
            }
        }
        return;
    }
    const U tr = srgb(q.r), tg = srgb(q.g), tb = srgb(q.b);
    const float ta = std::max(0.0f, std::min(1.0f, q.a));
    if (q.kind == QuadKind::Solid || !q.texture.pixels) {
        const U a = U(ta * 255);
        if (q.radius > 0.0f || q.outlineWidth > 0.0f) {
            // DrawAs=RoundedBox: rounded rect with an optional inner outline, coverage AA.
            const float px0 = q.x0 * scale, py0 = q.y0 * scale, px1 = q.x1 * scale, py1 = q.y1 * scale;
            const float rpx = std::min(q.radius * scale, std::min(px1 - px0, py1 - py0) * 0.5f);
            const float hx = (px1 - px0) * 0.5f - rpx, hy = (py1 - py0) * 0.5f - rpx;
            const float ox = (px0 + px1) * 0.5f, oy = (py0 + py1) * 0.5f;
            const float ow = q.outlineWidth * scale;
            for (int y = cy0; y < cy1; ++y) for (int x = cx0; x < cx1; ++x) {
                const float dx = x + 0.5f - ox, dy = y + 0.5f - oy;
                const float qx = std::fabs(dx) - hx, qy = std::fabs(dy) - hy;
                const float d = std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) + std::max(qy, 0.0f) * std::max(qy, 0.0f)) +
                                std::min(std::max(qx, qy), 0.0f) - rpx;
                const float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
                if (cov <= 0.0f) continue;
                Byte* out = rgba + (std::size_t(y) * viewW + x) * 4;
                const bool edge = ow > 0.0f && d > -ow;
                const U a2 = U(ta * (edge ? q.outline[3] / 255.0f : 1.0f) * cov * 255.0f + 0.5f);
                if (edge) blendPixel(out, q.outline[0], q.outline[1], q.outline[2], a2, q.blend);
                else blendPixel(out, tr, tg, tb, a2, q.blend);
            }
            return;
        }
        for (int y = cy0; y < cy1; ++y) for (int x = cx0; x < cx1; ++x) {
            Byte* out = rgba + (std::size_t(y) * viewW + x) * 4;
            blendPixel(out, tr, tg, tb, a, q.blend);
        }
        return;
    }
    const int sw = q.texture.w, sh = q.texture.h;
    const Byte* pixels = q.texture.pixels;
    if (!sw || !sh) return;
    const float bx0 = q.x0, by0 = q.y0, bx1 = q.x1, by1 = q.y1;
    const bool chroma = q.texture.chromaKey;
    const float uRange = q.u1 - q.u0, vRange = q.v1 - q.v0;
    for (int y = cy0; y < cy1; ++y) for (int x = cx0; x < cx1; ++x) {
        Byte* out = rgba + (std::size_t(y) * viewW + x) * 4;
        // Bilinear sample at the pixel centre inside the UV sub-rectangle (9-slice/atlas).
        float su = ((x + 0.5f) / scale - bx0) / (bx1 - bx0);
        float sv = ((y + 0.5f) / scale - by0) / (by1 - by0);
        if (q.wrapU) { su = (q.u0 + su * uRange); su -= std::floor(su); }
        else su = q.u0 + std::max(0.0f, std::min(1.0f, su)) * uRange;
        if (q.wrapV) { sv = (q.v0 + sv * vRange); sv -= std::floor(sv); }
        else sv = q.v0 + std::max(0.0f, std::min(1.0f, sv)) * vRange;
        const float u = su * sw - 0.5f, v = sv * sh - 0.5f;
        const int u0 = std::max(0, std::min(sw - 1, int(std::floor(u)))), v0 = std::max(0, std::min(sh - 1, int(std::floor(v))));
        const int u1 = std::min(sw - 1, u0 + 1), v1 = std::min(sh - 1, v0 + 1);
        const float fu = std::max(0.0f, std::min(1.0f, u - float(u0))), fv = std::max(0.0f, std::min(1.0f, v - float(v0)));
        float px[4];
        for (int ch = 0; ch < 4; ++ch) {
            const float a = pixels[(std::size_t(v0) * sw + u0) * 4 + ch], b = pixels[(std::size_t(v0) * sw + u1) * 4 + ch];
            const float c2 = pixels[(std::size_t(v1) * sw + u0) * 4 + ch], d = pixels[(std::size_t(v1) * sw + u1) * 4 + ch];
            px[ch] = (a * (1 - fu) + b * fu) * (1 - fv) + (c2 * (1 - fu) + d * fu) * fv;
        }
        if (chroma) {
            const float key = px[1] - std::max(px[0], px[2]);
            px[3] *= std::max(0.0f, std::min(1.0f, 1.0f - (key - 40.0f) / 60.0f));
            px[1] = std::min(px[1], std::max(px[0], px[2]));
        }
        U alpha;
        if (q.alphaClip > 0.0f) {          // Masked material: clip on the material opacity mask
            if (px[3] < q.alphaClip * 255.0f) continue;
            alpha = U(ta * 255.0f);
        } else {
            alpha = U(px[3] * ta);
        }
        blendPixel(out, U(px[0] * tr / 255), U(px[1] * tg / 255), U(px[2] * tb / 255), alpha, q.blend);
    }
}

// ---- screen post effects --------------------------------------------------------------------
void applyEffects(const ScreenEffects& fx, Byte* rgba, int viewW, int viewH) {
    if (!rgba || viewW <= 0 || viewH <= 0) return;
    if (fx.vignette <= 0.001 && !(fx.drunkEnabled && fx.drunkLevel > 0) && fx.dof <= 0.001 &&
        fx.radial <= 0.001 && fx.dark <= 0.001 && !fx.tone.active) return;
    const std::size_t bytes = std::size_t(viewW) * viewH * 4;
    std::vector<Byte> cur(rgba, rgba + bytes), tmp(bytes);
    auto clampByte = [](double v) { return Byte(std::max(0.0, std::min(255.0, v))); };
    auto at = [&](int x, int y, const std::vector<Byte>& buf, std::size_t ch) -> double {
        x = std::max(0, std::min(viewW - 1, x)); y = std::max(0, std::min(viewH - 1, y));
        return double(buf[(std::size_t(y) * viewW + x) * 4 + ch]);
    };
    // 1 + tan^2 of ComputeVignetteMask: tan = intensity*p, p reaches sqrt(2) in the corners.
    const double lensNorm = 2.0 / (double(viewW) * viewW + double(viewH) * viewH);
    auto lensAt = [&](int x, int y, double intensity) {
        const double k = std::max(0.0, std::min(2.0, intensity));
        const double rx = (double(x) / (viewW - 1) - 0.5) * 2.0 * viewW, ry = (double(y) / (viewH - 1) - 0.5) * 2.0 * viewH;
        return 1.0 + k * k * lensNorm * (rx * rx + ry * ry);
    };
    // Drunk wobble (levels 1..4: 1-2 double vision, 3-4 full-screen wave + colour separation).
    if (fx.drunkEnabled && fx.drunkLevel > 0) {
        const double amount = std::min(10.0, 1.0 + 1.6 * fx.drunkLevel) * (viewW / 960.0);
        const double t = fx.time;
        for (int y = 0; y < viewH; ++y) for (int x = 0; x < viewW; ++x) {
            const double dx = std::sin(y * 0.055 + t * 4.7) * amount + std::sin((x + y) * 0.021 + t * 3.1) * amount * 0.45;
            const double dy = std::cos(x * 0.043 + t * 5.3) * amount;
            const int sx = int(std::lround(x + dx)), sy = int(std::lround(y + dy));
            const std::size_t o = (std::size_t(y) * viewW + x) * 4;
            tmp[o + 0] = clampByte(at(sx + int(amount * 0.6), sy, cur, 0));
            tmp[o + 1] = clampByte(at(sx, sy, cur, 1));
            tmp[o + 2] = clampByte(at(sx - int(amount * 0.6), sy, cur, 2));
            tmp[o + 3] = cur[o + 3];
        }
        cur.swap(tmp);
    }
    // Radial blur from the target centre.
    if (fx.radial > 0.001) {
        const double cx = fx.radialCenterX * viewW, cy = fx.radialCenterY * viewH, s = std::max(0.0, std::min(1.0, fx.radial)) * 0.18;
        for (int y = 0; y < viewH; ++y) for (int x = 0; x < viewW; ++x) {
            double r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 5; ++k) {
                const double f = double(k) / 4.0 * s;
                const int sx = int(std::lround(x + (cx - x) * f)), sy = int(std::lround(y + (cy - y) * f));
                r += at(sx, sy, cur, 0); g += at(sx, sy, cur, 1); b += at(sx, sy, cur, 2); a += at(sx, sy, cur, 3);
            }
            const std::size_t o = (std::size_t(y) * viewW + x) * 4;
            tmp[o + 0] = clampByte(r / 5); tmp[o + 1] = clampByte(g / 5); tmp[o + 2] = clampByte(b / 5); tmp[o + 3] = clampByte(a / 5);
        }
        cur.swap(tmp);
    }
    // Depth of field: cheap separable box blur with a radius scaled by the blended strength.
    if (fx.dof > 0.001) {
        const int radius = std::max(1, int(fx.dof * 8.0 * viewW / 960.0));
        for (int y = 0; y < viewH; ++y) {
            int sum[4] = {0, 0, 0, 0}, count = 0;
            auto addPixel = [&](int x, int sign) {
                const std::size_t i = (std::size_t(y) * viewW + x) * 4;
                for (int c = 0; c < 4; ++c) sum[c] += sign * int(cur[i + c]);
            };
            for (int x = 0; x <= std::min(viewW - 1, radius); ++x) { addPixel(x, 1); ++count; }
            for (int x = 0; x < viewW; ++x) {
                const std::size_t o = (std::size_t(y) * viewW + x) * 4;
                for (int c = 0; c < 4; ++c) tmp[o + c] = clampByte(double(sum[c]) / count);
                const int drop = x - radius; if (drop >= 0) { addPixel(drop, -1); --count; }
                const int add = x + radius + 1; if (add < viewW) { addPixel(add, 1); ++count; }
            }
        }
        for (int x = 0; x < viewW; ++x) {
            int sum[4] = {0, 0, 0, 0}, count = 0;
            auto addPixel = [&](int y, int sign) {
                const std::size_t i = (std::size_t(y) * viewW + x) * 4;
                for (int c = 0; c < 4; ++c) sum[c] += sign * int(tmp[i + c]);
            };
            for (int y = 0; y <= std::min(viewH - 1, radius); ++y) { addPixel(y, 1); ++count; }
            for (int y = 0; y < viewH; ++y) {
                const std::size_t o = (std::size_t(y) * viewW + x) * 4;
                const int drop = y - radius; if (drop >= 0) { addPixel(drop, -1); --count; }
                const int add = y + radius + 1; if (add < viewH) { addPixel(add, 1); ++count; }
                for (int c = 0; c < 4; ++c) cur[o + c] = clampByte(double(sum[c]) / count);
            }
        }
    }
    // The film curve and the fog of the backdrop (SceneTone), once when it is made.
    if (fx.tone.active) {
        Byte table[3][256];
        for (int c = 0; c < 3; ++c) for (int i = 0; i < 256; ++i)
            table[c][i] = clampByte(255.0 * toneOf(fx.tone, c, i / 255.0) + 0.5);
        const bool lens = fx.tone.vignette > 0.001f;
        for (int y = 0; y < viewH; ++y) for (int x = 0; x < viewW; ++x) {
            const std::size_t o = (std::size_t(y) * viewW + x) * 4;
            const double q = lens ? lensAt(x, y, fx.tone.vignette) : 1.0;
            for (int c = 0; c < 3; ++c) {
                const Byte v = table[c][cur[o + std::size_t(c)]];
                cur[o + std::size_t(c)] = lens ? clampByte(255.0 * vignetteLift(v / 255.0, q) + 0.5) : v;
            }
        }
    }
    // Vignette and the dark blendable: one factor for the whole 3D picture.
    if (fx.vignette > 0.001 || fx.dark > 0.001) {
        constexpr int kSteps = 1024;
        const double span = std::max(1e-9, lensAt(0, 0, fx.vignette) - 1.0);
        std::vector<double> fade(kSteps + 2);
        for (int i = 0; i < kSteps + 2; ++i) fade[std::size_t(i)] = vignetteFade(1.0 + span * i / kSteps);
        for (int y = 0; y < viewH; ++y) for (int x = 0; x < viewW; ++x) {
            const double step = std::min(double(kSteps), (lensAt(x, y, fx.vignette) - 1.0) / span * kSteps);
            const int i = int(step);
            double k = fade[std::size_t(i)] + (fade[std::size_t(i) + 1] - fade[std::size_t(i)]) * (step - i);
            if (fx.dark > 0.001) {
                const double rx = double(x) / (viewW - 1) * 2.0 - 1.0, ry = double(y) / (viewH - 1) * 2.0 - 1.0;
                k *= darkFade(std::sqrt(rx * rx + ry * ry), fx.dark);
            }
            const std::size_t o = (std::size_t(y) * viewW + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) cur[o + c] = clampByte(cur[o + c] * k);
        }
    }    std::memcpy(rgba, cur.data(), bytes);
}

} // namespace

namespace {
// Film curve of UE with its default settings (FilmToneMap: slope 0.88, toe 0.55, shoulder 0.26,
// white clip 0.04); the turn to AP1 and back is left out.
double film(double x) {
    if (x <= 1e-7) return 0;
    constexpr double slope = 0.88, toe = 0.55, shoulder = 0.26, white = 0.04;
    constexpr double toeScale = 1 - toe, shoulderScale = 1 + white - shoulder;
    const double bt = 0.18 / toeScale - 1;
    const double toeMatch = std::log10(0.18) - 0.5 * std::log((1 + bt) / (1 - bt)) * (toeScale / slope);
    const double straight = (1 - toe) / slope - toeMatch, shoulderMatch = shoulder / slope - straight;
    const double at = std::log10(x), line = slope * (at + straight);
    const double low = at < toeMatch ? 2 * toeScale / (1 + std::exp(-2 * slope / toeScale * (at - toeMatch))) : line;
    const double high = at > shoulderMatch ? 1 + white - 2 * shoulderScale / (1 + std::exp(2 * slope / shoulderScale * (at - shoulderMatch))) : line;
    double t = std::max(0.0, std::min(1.0, (at - toeMatch) / (shoulderMatch - toeMatch)));
    if (shoulderMatch < toeMatch) t = 1 - t;
    t = (3 - 2 * t) * t * t;
    return std::max(0.0, std::min(1.0, low + (high - low) * t));
}
} // namespace

double toneOf(const SceneTone& tone, int channel, double c) {
    double x = c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    x = x * tone.exposure + tone.haze[channel];
    if (tone.contrast != 1.0f) x = 0.18 * std::pow(x / 0.18, double(tone.contrast));
    x = film(x);
    return x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055;
}
void toneCurve(const SceneTone& tone, int channel, float p[6]) {
    constexpr int n = 6, points = 128;
    double m[n][n + 1] = {};
    for (int i = 0; i <= points; ++i) {
        const double c = double(i) / points, y = toneOf(tone, channel, c);
        double power[n] = {1};
        for (int k = 1; k < n; ++k) power[k] = power[k - 1] * c;
        for (int r = 0; r < n; ++r) {
            for (int k = 0; k < n; ++k) m[r][k] += power[r] * power[k];
            m[r][n] += power[r] * y;
        }
    }
    for (int k = 0; k < n; ++k) {
        int best = k;
        for (int r = k + 1; r < n; ++r) if (std::fabs(m[r][k]) > std::fabs(m[best][k])) best = r;
        std::swap(m[k], m[best]);
        for (int r = 0; r < n; ++r) {
            if (r == k || m[k][k] == 0) continue;
            const double f = m[r][k] / m[k][k];
            for (int j = k; j <= n; ++j) m[r][j] -= f * m[k][j];
        }
    }
    for (int k = 0; k < n; ++k) p[k] = m[k][k] != 0 ? float(m[k][n] / m[k][k]) : 0.0f;
}

void moveBackdrop(Backdrop& b, const Camera3D& base, const Camera3D& cam, double depth) {
    b.moved = cam.x != base.x || cam.y != base.y || cam.z != base.z || cam.focal != base.focal;
    for (int k = 0; k < 3; ++k) b.moved = b.moved || cam.f[k] != base.f[k] || cam.r[k] != base.r[k];
    if (!b.moved) return;
    const double* const axes[3] = {base.r, base.u, base.f};
    const double at[3] = {cam.x - base.x, cam.y - base.y, cam.z - base.z};
    const double wide = cam.width / cam.focal * depth, tall = cam.height / cam.focal * depth;
    for (int i = 0; i < 3; ++i) {
        double x = 0, y = 0, c = 0;
        for (int k = 0; k < 3; ++k) {
            x += axes[i][k] * cam.r[k] * wide;
            y -= axes[i][k] * cam.u[k] * tall;
            c += axes[i][k] * (at[k] + cam.f[k] * depth);
        }
        // Picture coordinates: right and up are scaled by the focal length of the base view.
        const double scale = i == 0 ? base.focal / base.width : i == 1 ? -base.focal / base.height : 1.0;
        b.map[i][0] = x * scale; b.map[i][1] = y * scale; b.map[i][2] = (c - 0.5 * (x + y)) * scale;
    }
}
void backdropPlace(const Backdrop& b, double x, double y, float& u, float& v) {
    double p[3];
    for (int i = 0; i < 3; ++i) p[i] = b.map[i][0] * x + b.map[i][1] * y + b.map[i][2];
    const double f = std::max(p[2], 1.0);
    u = float(0.5 + p[0] / f);
    v = float(0.5 + p[1] / f);
}
Camera3D makeCamera3D(double x, double y, double z, double yawDeg, double pitchDeg, double rollDeg,
                      double fov, int viewW, int viewH) {
    Camera3D c;
    c.x = x; c.y = y; c.z = z;
    c.width = viewW; c.height = viewH; c.valid = true;
    const double yaw = yawDeg * degrees, pitch = pitchDeg * degrees, roll = rollDeg * degrees;
    c.f[0] = std::cos(pitch) * std::cos(yaw);
    c.f[1] = std::cos(pitch) * std::sin(yaw);
    c.f[2] = std::sin(pitch);
    // UE FRotationMatrix(Pitch, Yaw, Roll): Roll turns the right/up axes around the view direction.
    const double r0[3] = {-std::sin(yaw), std::cos(yaw), 0};
    const double u0[3] = {-std::sin(pitch) * std::cos(yaw), -std::sin(pitch) * std::sin(yaw), std::cos(pitch)};
    const double cosRoll = std::cos(roll), sinRoll = std::sin(roll);
    for (int k = 0; k < 3; ++k) {
        c.r[k] = cosRoll * r0[k] - sinRoll * u0[k];
        c.u[k] = sinRoll * r0[k] + cosRoll * u0[k];
    }
    c.focal = (viewW / 2.0) / std::tan(fov * degrees / 2);
    c.nearZ = 5;
    return c;
}

Frame* current() { return active; }
Scope::Scope(Frame& frame) : previous(active) { active = &frame; pv::memstat::trackGfxFrame(frame); }
Scope::~Scope() { active = previous; }
void setBackend(Backend* b) { gpuBackend = b; }
Backend* backend() { return gpuBackend; }
Stats& stats() { return gStats; }
void recordBuild(double us) {
    Stats& s = gStats;
    s.frames++;
    gFrameSerial.fetch_add(1, std::memory_order_release);
    s.lastBuildUs = us;
    s.avgBuildUs = s.avgBuildUs * 0.9 + us * 0.1;
}
void recordCpu(double us) { gStats.lastCpuUs = us; }
std::uint64_t frameSerial() { return gFrameSerial.load(std::memory_order_acquire); }
void setOverlayEnabled(bool enabled) { gOverlay = enabled; }
bool overlayEnabled() { return gOverlay; }
void Frame::addNegative(double amount, const float light[3], const float dark[3], double contrast) {
    const double a = std::max(0.0, std::min(1.0, amount));
    if (a <= 0.001) return;
    // Quad colours are linear and become sRGB when drawn: the wanted sRGB value is turned back.
    auto linear = [](double s) { s = std::max(0.0, std::min(1.0, s)); return float(s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4)); };
    float flip[3], scale[3], add[3];
    bool any = false;
    for (int k = 0; k < 3; ++k) {
        // out = (1 - a) t + a (dark + (light - dark) ((1 - t - 0.5) contrast + 0.5)) = p + q t
        const double span = light[k] - dark[k];
        const double q = 1.0 - a - a * span * contrast;
        const double p = a * (dark[k] + span * (0.5 + 0.5 * contrast));
        flip[k] = q < 0 ? 1.0f : 0.0f;
        any = any || q < 0;
        scale[k] = linear(std::fabs(q));
        add[k] = linear(q < 0 ? p + q : p);
    }
    auto put = [&](const float c[3], MaterialBlend mode) {
        Quad2D full;
        full.x1 = float(width); full.y1 = float(height);
        full.clipX1 = width; full.clipY1 = height;
        full.r = c[0]; full.g = c[1]; full.b = c[2]; full.a = 1;
        full.blend = mode;
        addQuad(std::move(full));
    };
    if (any) put(flip, MaterialBlend::Invert);
    put(scale, MaterialBlend::Modulate);
    put(add, MaterialBlend::Additive);
}
void Frame::addGrade(const double drop[3], const double gain[3]) {
    auto linear = [](double s) { s = std::max(0.0, std::min(1.0, s)); return float(s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4)); };
    auto put = [&](const double c[3], MaterialBlend mode) {
        if (c[0] < 0.002 && c[1] < 0.002 && c[2] < 0.002) return;
        Quad2D full;
        full.x1 = float(width); full.y1 = float(height);
        full.clipX1 = width; full.clipY1 = height;
        full.r = linear(c[0]); full.g = linear(c[1]); full.b = linear(c[2]); full.a = 1;
        full.blend = mode;
        addQuad(std::move(full));
    };
    put(drop, MaterialBlend::Subtract);
    put(gain, MaterialBlend::Gain);
}
void appendOverlay(Frame& frame) {
    if (!gOverlay || frame.width <= 0 || frame.height <= 0) return;
    char text[96];
    const double renderUs = gStats.lastRenderUs > 0 ? gStats.lastRenderUs : gStats.lastCpuUs;
    std::snprintf(text, sizeof(text), "FPS %.1f BLD %.1f REN %.1f MS",
                  gStats.fps, gStats.avgBuildUs / 1000.0, renderUs / 1000.0);
    // 5x7 diagnostic font (canvas.hpp) into a 2x-scaled RGBA text texture (white, alpha=255).
    constexpr int scale = 2, cw = 6 * scale, ch = 9 * scale;
    const int len = int(std::strlen(text));
    const int tw = std::max(1, len * cw), th = ch;
    static std::vector<Byte> pixels;
    pixels.assign(std::size_t(tw) * th * 4, 0);
    pv::memstat::trackVector(pixels.data(), pv::memstat::Cat::gfx, pixels.capacity(), 1, "overlay_pixels");
    int px = 0;
    for (int i = 0; i < len; ++i, px += cw) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ') continue;
        const unsigned char* glyph = nullptr;
        static constexpr unsigned char dot[5] = {0, 96, 96, 0, 0};
        if (c >= '0' && c <= '9') glyph = pv::graphics::font[c - '0'];
        else if (c >= 'A' && c <= 'Z') glyph = pv::graphics::font[c - 'A' + 10];
        else if (c == '.') glyph = dot;
        if (!glyph) continue;
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row)
                if ((glyph[col] >> row) & 1)
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx) {
                            const int x = px + (col + 1) * scale + sx, y = 2 + row * scale + sy;
                            if (x < 0 || x >= tw || y < 0 || y >= th) continue;
                            Byte* o = &pixels[(std::size_t(y) * tw + x) * 4];
                            o[0] = 255; o[1] = 255; o[2] = 255; o[3] = 255;
                        }
    }
    const float x0 = 4.0f, y0 = 4.0f;
    {
        Quad2D bg;
        bg.kind = QuadKind::Solid;
        bg.x0 = x0 - 2; bg.y0 = y0 - 2; bg.x1 = x0 + float(tw) + 2; bg.y1 = y0 + float(th) + 2;
        bg.scale = 1.0f;
        bg.clipX0 = 0; bg.clipY0 = 0; bg.clipX1 = frame.width; bg.clipY1 = frame.height;
        bg.r = 0; bg.g = 0; bg.b = 0; bg.a = 0.55f;
        frame.addQuad(std::move(bg));
    }
    Quad2D q;
    q.kind = QuadKind::Image;
    q.x0 = x0; q.y0 = y0; q.x1 = x0 + float(tw); q.y1 = y0 + float(th);
    q.scale = 1.0f;
    q.clipX0 = 0; q.clipY0 = 0; q.clipX1 = frame.width; q.clipY1 = frame.height;
    q.r = 1; q.g = 1; q.b = 1; q.a = 0.9f;
    q.texture.key = dynamicKey(pixels.data());
    q.texture.pixels = pixels.data();
    q.texture.w = tw; q.texture.h = th;
    q.texture.wrap = false; q.texture.bilinear = true; q.texture.dynamic = true;
    frame.addQuad(std::move(q));
}

namespace cpu {
void execute(const Frame& frame, std::uint8_t* rgba, int viewW, int viewH) {
    if (!rgba || viewW <= 0 || viewH <= 0) return;
    pv::memstat::trackVector(rgba, pv::memstat::Cat::caches, std::size_t(viewW) * viewH * 4, 1, "rgba_target");
    pv::memstat::trackGfxFrame(frame);
    std::vector<float> depth;
    bool depthReady = false;
    for (const Command& cmd : frame.commands) {
        switch (cmd.kind) {
        case CmdKind::Clear:
            if (frame.part == 2) break;
            for (int k = 0; k < viewW * viewH; ++k) {
                rgba[4 * k] = cmd.clearColor[0];
                rgba[4 * k + 1] = cmd.clearColor[1];
                rgba[4 * k + 2] = cmd.clearColor[2];
                rgba[4 * k + 3] = cmd.clearColor[3];
            }
            if (cmd.resetDepth) depthReady = false;
            break;
        case CmdKind::Draw: {
            const Draw3D& d = cmd.draw;
            const Cam cam = cameraOf(frame.camera, viewW, viewH);
            if (d.lambert) {
                if (!d.mesh || (frame.part && d.nearby != (frame.part == 2))) break;
                if (d.depthTest || d.depthWrite) {
                    if (!depthReady || depth.size() != std::size_t(viewW) * viewH) {
                        depth.assign(std::size_t(viewW) * viewH, 1e30f);
                        pv::memstat::trackVector(depth.data(), pv::memstat::Cat::gfx, depth.capacity() * sizeof(float), 1, "depth");
                        depthReady = true;
                    }
                }
                drawScene(d, frame.spot, cam, rgba, depth, viewW, viewH);
            } else {
                drawSprite(d, cam, rgba);
            }
            break;
        }
        case CmdKind::Quad:
            if (cmd.quad.kind != QuadKind::CanvasBox) drawQuad(cmd.quad, rgba, viewW, viewH);
            break;
        case CmdKind::Effects:
            applyEffects(cmd.fx, rgba, viewW, viewH);
            break;
        case CmdKind::HandFallback: {
            // Player hands without their widget.
            const int base = viewW / 2, bottom = viewH - 1;
            const double t = cmd.handTime;
            const int rise = int((60.0 + 30.0 * std::sin(t * 4.0)) * (viewH / 540.0));
            const int hw = std::max(8, viewW / 18), hh = std::max(12, viewH / 5);
            for (int y = bottom - rise - hh; y <= bottom - rise; ++y) if (y >= 0 && y < viewH)
                for (int sx = -hw; sx <= hw; ++sx) {
                    const int x = base + sx; if (x < 0 || x >= viewW) continue;
                    const double edge = 1.0 - std::fabs(double(sx) / hw);
                    const double a = 0.55 * edge;
                    Byte* o = rgba + (std::size_t(y) * viewW + x) * 4;
                    auto bl = [&](Byte& dst, double src) { dst = Byte(dst * (1.0 - a) + src * a); };
                    bl(o[0], 245); bl(o[1], 210); bl(o[2], 170);
                }
            break;
        }
        case CmdKind::WhiteOut: {
            const double a = std::max(0.0, std::min(1.0, cmd.whiteOut.opacity));
            const double cr = cmd.whiteOut.r * 255.0, cg = cmd.whiteOut.g * 255.0, cb = cmd.whiteOut.b * 255.0;
            const std::size_t bytes = std::size_t(viewW) * viewH * 4;
            for (std::size_t i = 0; i + 3 < bytes; i += 4) {
                rgba[i + 0] = Byte(rgba[i + 0] * (1 - a) + cr * a);
                rgba[i + 1] = Byte(rgba[i + 1] * (1 - a) + cg * a);
                rgba[i + 2] = Byte(rgba[i + 2] * (1 - a) + cb * a);
                rgba[i + 3] = Byte(rgba[i + 3] * (1 - a) + 255.0 * a);
            }
            break;
        }
        case CmdKind::Noise: {
            const double a = std::max(0.0, std::min(1.0, cmd.noise.opacity));
            const int noiseFrame = int(cmd.noise.time * std::max(1.0, cmd.noise.fps));
            const int step = viewW >= 960 ? 2 : 1;
            for (int y = 0; y < viewH; y += step) for (int x = 0; x < viewW; x += step) {
                // Same hash expression as the GXM overlay shader (overlay_f): block pixel
                // coordinates and frame through sin(), for CPU/GXM parity (R040).
                const double s = std::sin(double(x) * 12.9898 + double(y) * 78.233 + double(noiseFrame) * 0.37) * 43758.5453;
                const double v = s - std::floor(s);
                const double na = a * 0.45, src = v * 255.0;
                for (int yy = y; yy < std::min(viewH, y + step); ++yy)
                    for (int xx = x; xx < std::min(viewW, x + step); ++xx) {
                        Byte* o = rgba + (std::size_t(yy) * viewW + xx) * 4;
                        for (int c = 0; c < 3; ++c) o[c] = Byte(o[c] * (1.0 - na) + src * na);
                    }
            }
            break;
        }
        }
    }
}

void fillCanvas(const Frame& frame, std::uint32_t* base, int pitch) {
    if (!base) return;
    pv::memstat::trackGfxFrame(frame);
    for (const Command& cmd : frame.commands) {
        if (cmd.kind != CmdKind::Quad || cmd.quad.kind != QuadKind::CanvasBox) continue;
        const Quad2D& q = cmd.quad;
        const int x0 = q.clipX0, x1 = q.clipX1, y0 = q.clipY0, y1 = q.clipY1;
        if (x1 <= x0 || y1 <= y0) continue;
        for (int row = y0; row < y1; ++row)
            std::fill_n(base + std::size_t(row) * pitch + x0, x1 - x0, q.pixel);
    }
}
} // namespace cpu
} // namespace pv::gfx
