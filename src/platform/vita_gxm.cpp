#if defined(__vita__)
// R066: arm-vita-eabi-g++ 15.2 -O3 output of this large file makes vita-elf-create crash
// with heap corruption (0xC0000374), as in DECISIONS 28; -O2 links and converts reliably.
#pragma GCC optimize("O2")
#endif
// Vita GXM backend (R035): executes gfx::Frame command lists on the PS Vita GPU.
// Shaders: precompiled GXP from vita_gxp_blobs.hpp (tools/gxp_build.py) when the source hash matches;
// otherwise runtime Cg compilation uses libshacccg.suprx loaded from ur0:data/libshacccg.suprx (like
// vitaGL); compiled .gxp files are cached in ux0:data/PukeyVita/shaders/. When the module and
// cache are unavailable, startGxm() fails and vita.cpp falls back to the CPU backend.
#include "platform/vita_gxm.hpp"
#include "core/game_pause.hpp"
#include "core/memstat.hpp"
#include "core/video.hpp"
#include "core/watchdog.hpp"
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/shacccg.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "platform/vita_gxp_blobs.hpp"
#include "core/texture.hpp"

namespace pv::platform {
namespace {

constexpr int kWidth = 960, kHeight = 544, kContentHeight = 540, kStride = 1024;
constexpr const char* kShaderDir = "ux0:data/PukeyVita/shaders";

template <typename T> T alignUp(T v, T a) { return (v + a - 1) / a * a; }

// Safe mode flags (R052): set from vita.cpp after reading ux0:data/PukeyVita/gxmsafe.txt.
unsigned gSafeFlags = 0;
// Linear texture rows are padded to 16 bytes so every width (including odd glyphs) gives
// a valid LINEAR_STRIDED byte stride; the texture width metadata stays exact.
unsigned textureRowBytes(int w) { return alignUp<unsigned>(unsigned(w) * 4u, 16u); }
void copyTextureRows(void* dst, const void* src, int w, int h, unsigned strideBytes) {
    const unsigned rowBytes = unsigned(w) * 4u;
    char* d = static_cast<char*>(dst);
    const char* s = static_cast<const char*>(src);
    if (strideBytes == rowBytes) { std::memcpy(d, s, std::size_t(rowBytes) * std::size_t(h)); return; }
    for (int y = 0; y < h; ++y)
        std::memcpy(d + std::size_t(y) * strideBytes, s + std::size_t(y) * rowBytes, rowBytes);
}

// ---- Cg sources ---------------------------------------------------------------------------
const char* const kSceneVSrc = R"CG(
void main(
    float3 aPosition,
    float2 aTexcoord,
    float3 aNormal,
    uniform float4 u_m0,
    uniform float4 u_m1,
    uniform float4 u_m2,
    uniform float4 u_m3,
    uniform float4 u_n0,
    uniform float4 u_n1,
    uniform float4 u_n2,
    out float4 vPosition : POSITION,
    out float2 vTexcoord : TEXCOORD0,
    out float4 vColor : COLOR)
{
    float4 p = float4(aPosition, 1.0f);
    vPosition = float4(dot(u_m0, p), dot(u_m1, p), dot(u_m2, p), dot(u_m3, p));
    vTexcoord = aTexcoord;
    float4 n = float4(aNormal, 0.0f);
    float3 nv = normalize(float3(dot(u_n0, n), dot(u_n1, n), dot(u_n2, n)));
    float shade = max(0.35f + 0.65f * abs(nv.x * 0.3f + nv.y * 0.5f - nv.z * 0.81f), u_n0.w);   // u_n0.w: flat
    vColor = float4(shade, shade, shade, 1.0f);
}
)CG";

const char* const kSceneFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR,
           uniform sampler2D tex, uniform half4 u_tint) : COLOR
{
    half4 c = tex2D<half4>(tex, vTexcoord);
    c.rgb *= vColor.rgb * u_tint.rgb;
    return c;
}
)CG";
const char* const kSceneMaskFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR,
           uniform sampler2D tex, uniform half4 u_tint, uniform half4 u_clip) : COLOR
{
    half4 c = tex2D<half4>(tex, vTexcoord);
    if (c.a < u_clip.x) discard;
    return half4(c.rgb * vColor.rgb * u_tint.rgb, 1.0h);
}
)CG";

// The scene under the narrow lamp (R081): the place in the beam goes to every pixel. Only the
// meshes in the beam are drawn with it.
const char* const kSceneSpotVSrc = R"CG(
void main(
    float3 aPosition,
    float2 aTexcoord,
    float3 aNormal,
    uniform float4 u_m0,
    uniform float4 u_m1,
    uniform float4 u_m2,
    uniform float4 u_m3,
    uniform float4 u_n0,
    uniform float4 u_n1,
    uniform float4 u_n2,
    uniform float4 u_s0,
    uniform float4 u_s1,
    uniform float4 u_s2,
    out float4 vPosition : POSITION,
    out float2 vTexcoord : TEXCOORD0,
    out float3 vSpot : TEXCOORD1,
    out float4 vColor : COLOR)
{
    float4 p = float4(aPosition, 1.0f);
    vPosition = float4(dot(u_m0, p), dot(u_m1, p), dot(u_m2, p), dot(u_m3, p));
    vTexcoord = aTexcoord;
    vSpot = float3(dot(u_s0, p), dot(u_s1, p), dot(u_s2, p));
    float4 n = float4(aNormal, 0.0f);
    float3 nv = normalize(float3(dot(u_n0, n), dot(u_n1, n), dot(u_n2, n)));
    float shade = max(0.35f + 0.65f * abs(nv.x * 0.3f + nv.y * 0.5f - nv.z * 0.81f), u_n0.w);   // u_n0.w: flat
    float3 nw = normalize(float3(dot(u_s0, n), dot(u_s1, n), dot(u_s2, n)));
    vColor = float4(shade, shade, shade, abs(nw.z));
}
)CG";
const char* const kSceneSpotFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, float3 vSpot : TEXCOORD1, half4 vColor : COLOR,
           uniform sampler2D tex, uniform half4 u_tint, uniform float4 u_cone, uniform half4 u_lamp) : COLOR
{
    half4 c = tex2D<half4>(tex, vTexcoord);
    float r = dot(vSpot.xy, vSpot.xy) / (vSpot.z * vSpot.z);
    float2 k = saturate(float2(r, r) * u_cone.xy + u_cone.zw);
    half s = (half)(k.x * k.x * k.y) * vColor.a;
    c.rgb = c.rgb * (vColor.rgb * u_tint.rgb + u_lamp.rgb * s) + u_lamp.a * s;
    return c;
}
)CG";

const char* const kSpriteVSrc = R"CG(
void main(
    float3 aPosition,
    float2 aTexcoord,
    float4 aColor,
    uniform float4 u_m0,
    uniform float4 u_m1,
    uniform float4 u_m2,
    uniform float4 u_m3,
    out float4 vPosition : POSITION,
    out float2 vTexcoord : TEXCOORD0,
    out float4 vColor : COLOR)
{
    float4 p = float4(aPosition, 1.0f);
    vPosition = float4(dot(u_m0, p), dot(u_m1, p), dot(u_m2, p), dot(u_m3, p));
    vTexcoord = aTexcoord;
    vColor = aColor;
}
)CG";

// The same for a mesh kept in GPU memory (R081): one colour, positions of the mesh.
const char* const kSpriteMeshVSrc = R"CG(
void main(
    float3 aPosition,
    float2 aTexcoord,
    uniform float4 u_m0,
    uniform float4 u_m1,
    uniform float4 u_m2,
    uniform float4 u_m3,
    uniform float4 u_color,
    out float4 vPosition : POSITION,
    out float2 vTexcoord : TEXCOORD0,
    out float4 vColor : COLOR)
{
    float4 p = float4(aPosition, 1.0f);
    vPosition = float4(dot(u_m0, p), dot(u_m1, p), dot(u_m2, p), dot(u_m3, p));
    vTexcoord = aTexcoord;
    vColor = u_color;
}
)CG";

// A pixel of the whole screen may cost about 100 instructions per frame at 60 fps, all layers
// together (R080): the common cases have programs of their own without the branches.
const char* const kSpritePlainFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR,
           uniform sampler2D tex, uniform half4 u_colorAdj) : COLOR
{
    half4 t = tex2D<half4>(tex, vTexcoord);
    half luma = dot(t.rgb, half3(0.299h, 0.587h, 0.114h));
    t.rgb = lerp(t.rgb, luma.xxx, u_colorAdj.x) * u_colorAdj.y;
    return t * vColor;
}
)CG";
const char* const kSpriteFSrc = R"CG(
float4 main(float2 vTexcoord : TEXCOORD0, float4 vColor : COLOR,
            uniform sampler2D tex, uniform float4 u_chroma, uniform float4 u_clip,
            uniform float4 u_colorAdj) : COLOR
{
    float4 t = tex2D(tex, vTexcoord);
    if (u_chroma.x > 0.5f) {
        float key = t.g - max(t.r, t.b);
        t.a *= clamp(1.0f - (key - 0.1568627f) / 0.2352941f, 0.0f, 1.0f);
        t.g = min(t.g, max(t.r, t.b));
    }
    // R055: foreground actor colour approximation (R051) of the CPU sprite rasterizer:
    // Desaturate then Brightness, applied after the chroma key and before the tint.
    if (u_colorAdj.x > 0.0f) {
        float luma = 0.299f * t.r + 0.587f * t.g + 0.114f * t.b;
        t.r = luma + (t.r - luma) * (1.0f - u_colorAdj.x);
        t.g = luma + (t.g - luma) * (1.0f - u_colorAdj.x);
        t.b = luma + (t.b - luma) * (1.0f - u_colorAdj.x);
    }
    t.rgb *= u_colorAdj.y;
    float4 c = t * vColor;
    if (u_clip.x > 0.0f) {
        if (c.a < u_clip.x) discard;
        c.a = vColor.a;
    }
    return c;
}
)CG";

// UI fragment shader (R040): texture/glyph tint, chroma key, masked clip, premultiply flag
// for AlphaComposite and DrawAs=RoundedBox SDF (u_round = width, height, radius, outline;
// u_outline = sRGB outline colour). Linked against ui_v with per-blend-mode blend states.
const char* const kUiPlainFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR, uniform sampler2D tex) : COLOR
{
    return tex2D<half4>(tex, vTexcoord) * vColor;
}
)CG";
const char* const kUiPreFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR, uniform sampler2D tex) : COLOR
{
    half4 c = tex2D<half4>(tex, vTexcoord) * vColor;
    c.rgb *= c.a;
    return c;
}
)CG";
const char* const kUiRoundFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, half4 vColor : COLOR, uniform sampler2D tex,
           uniform float4 u_round, uniform half4 u_outline) : COLOR
{
    float2 q = abs((vTexcoord - 0.5f) * u_round.xy) - (u_round.xy * 0.5f - u_round.zz);
    float d = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f) - u_round.z;
    half4 c = tex2D<half4>(tex, vTexcoord) * vColor;
    half4 o = half4(u_outline.rgb, u_outline.a * vColor.a);
    c = lerp(c, o, (half)((u_round.w > 0.0f && d > -u_round.w) ? 1.0f : 0.0f));
    c.a *= (half)(d > 0.0f ? 0.0f : saturate(0.5f - d));
    return c;
}
)CG";
const char* const kUiFSrc = R"CG(
float4 main(float2 vTexcoord : TEXCOORD0, float4 vColor : COLOR,
            uniform sampler2D tex, uniform float4 u_chroma, uniform float4 u_clip,
            uniform float4 u_round, uniform float4 u_outline) : COLOR
{
    float4 t = tex2D(tex, vTexcoord);
    if (u_chroma.x > 0.5f) {
        float key = t.g - max(t.r, t.b);
        t.a *= clamp(1.0f - (key - 0.1568627f) / 0.2352941f, 0.0f, 1.0f);
        t.g = min(t.g, max(t.r, t.b));
    }
    float3 col = t.rgb * vColor.rgb;
    float a = t.a * vColor.a;
    if (u_clip.x > 0.0f) {
        if (t.a < u_clip.x) discard;
        a = vColor.a;
    }
    if (u_clip.y > 0.5f) col *= a;
    if (u_round.x > 0.0f) {
        float2 p = (vTexcoord - 0.5f) * u_round.xy;
        float2 h = u_round.xy * 0.5f - u_round.zz;
        float2 q = abs(p) - h;
        float d = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f) - u_round.z;
        if (d > 0.0f) discard;
        float cov = clamp(0.5f - d, 0.0f, 1.0f);
        if (u_round.w > 0.0f && d > -u_round.w) {
            col = u_outline.rgb;
            a = u_outline.a * vColor.a;
        } else {
            col = t.rgb * vColor.rgb;
            a = t.a * vColor.a;
        }
        a *= cov;
    }
    return float4(col, a);
}
)CG";

const char* const kUiVSrc = R"CG(
void main(
    float2 aPosition,
    float2 aTexcoord,
    float4 aColor,
    uniform float4 u_vp,
    out float4 vPosition : POSITION,
    out float2 vTexcoord : TEXCOORD0,
    out float4 vColor : COLOR)
{
    vPosition = float4(aPosition.x * u_vp.x + u_vp.z, aPosition.y * u_vp.y + u_vp.w, 0.0f, 1.0f);
    vTexcoord = aTexcoord;
    vColor = aColor;
}
)CG";

const char* const kClearVSrc = R"CG(
void main(float2 aPosition, out float4 vPosition : POSITION)
{
    vPosition = float4(aPosition, 1.0f, 1.0f);
}
)CG";

const char* const kClearFSrc = R"CG(
float4 main(uniform float4 u_clear_color) : COLOR
{
    return u_clear_color;
}
)CG";

const char* const kFullscreenVSrc = R"CG(
void main(float2 aPosition, float2 aTexcoord,
          out float4 vPosition : POSITION, out float2 vTexcoord : TEXCOORD0)
{
    vPosition = float4(aPosition, 0.0f, 1.0f);
    vTexcoord = aTexcoord;
}
)CG";

const char* const kCopyFSrc = R"CG(
float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex) : COLOR
{
    return tex2D(tex, vTexcoord);
}
)CG";

// Vignette and the dark edges of the match: a quad blended into the picture, no pass of its own.
// The target is multiplied by gfx::vignetteFade and gfx::darkFade (R083).
const char* const kVignetteVSrc = R"CG(
void main(float2 aPosition, float2 aTexcoord, uniform float4 u_k,
          out float4 vPosition : POSITION, out float4 vP : TEXCOORD0)
{
    vPosition = float4(aPosition, 0.0f, 1.0f);
    vP = float4(aPosition * u_k.xy, aPosition);
}
)CG";
const char* const kVignetteFSrc = R"CG(
half4 main(float4 vP : TEXCOORD0, uniform float4 u_dark) : COLOR
{
    float m = 1.0f / (0.6f + 0.4f * pow(1.0f + dot(vP.xy, vP.xy), 2.4f));
    float t = saturate(sqrt(dot(vP.zw, vP.zw)) * 2.5f - 1.7f);
    m *= 1.0f - u_dark.x * t * t * (3.0f - 2.0f * t);
    return half4(0.0h, 0.0h, 0.0h, (half)m);
}
)CG";
// The waves are longer than 100 pixels: computed per vertex of a 16-pixel grid.
const char* const kDrunkVSrc = R"CG(
void main(float2 aPosition, float2 aTexcoord, uniform float4 u_wave, uniform float4 u_size,
          out float4 vPosition : POSITION, out float2 t0 : TEXCOORD0,
          out float2 t1 : TEXCOORD1, out float2 t2 : TEXCOORD2)
{
    vPosition = float4(aPosition, 0.0f, 1.0f);
    float2 px = aTexcoord * u_size.xy;
    float t = u_wave.x, amt = u_wave.y;
    float2 d;
    d.x = sin(px.y * 0.055f + t * 4.7f) * amt + sin((px.x + px.y) * 0.021f + t * 3.1f) * amt * 0.45f;
    d.y = cos(px.x * 0.043f + t * 5.3f) * amt;
    t0 = aTexcoord + d * u_size.zw;
    t1 = t0 + float2(u_wave.z, 0.0f);
    t2 = t0 - float2(u_wave.z, 0.0f);
}
)CG";
const char* const kDrunkFSrc = R"CG(
half4 main(float2 t0 : TEXCOORD0, float2 t1 : TEXCOORD1, float2 t2 : TEXCOORD2,
           uniform sampler2D tex) : COLOR
{
    half4 c = tex2D<half4>(tex, t0);
    c.r = tex2D<half4>(tex, t1).r;
    c.b = tex2D<half4>(tex, t2).b;
    return c;
}
)CG";

const char* const kRadialVSrc = R"CG(
void main(float2 aPosition, float2 aTexcoord, uniform float4 u_center,
          out float4 vPosition : POSITION, out float2 t0 : TEXCOORD0, out float2 t1 : TEXCOORD1,
          out float2 t2 : TEXCOORD2, out float2 t3 : TEXCOORD3, out float2 t4 : TEXCOORD4)
{
    vPosition = float4(aPosition, 0.0f, 1.0f);
    float2 d = (u_center.xy - aTexcoord) * u_center.z;
    t0 = aTexcoord; t1 = t0 + d; t2 = t1 + d; t3 = t2 + d; t4 = t3 + d;
}
)CG";
const char* const kRadialFSrc = R"CG(
half4 main(float2 t0 : TEXCOORD0, float2 t1 : TEXCOORD1, float2 t2 : TEXCOORD2,
           float2 t3 : TEXCOORD3, float2 t4 : TEXCOORD4, uniform sampler2D tex) : COLOR
{
    return (tex2D<half4>(tex, t0) + tex2D<half4>(tex, t1) + tex2D<half4>(tex, t2) +
            tex2D<half4>(tex, t3) + tex2D<half4>(tex, t4)) * 0.2h;
}
)CG";

// Box blur of a reduced picture (R080): four bilinear samples, places from the vertex program.
const char* const kBlurVSrc = R"CG(
void main(float2 aPosition, float2 aTexcoord, uniform float4 u_off,
          out float4 vPosition : POSITION, out float2 t0 : TEXCOORD0, out float2 t1 : TEXCOORD1,
          out float2 t2 : TEXCOORD2, out float2 t3 : TEXCOORD3)
{
    vPosition = float4(aPosition, 0.0f, 1.0f);
    t0 = aTexcoord - u_off.xy * 3.0f;
    t1 = aTexcoord - u_off.xy;
    t2 = aTexcoord + u_off.xy;
    t3 = aTexcoord + u_off.xy * 3.0f;
}
)CG";
const char* const kBlurFSrc = R"CG(
half4 main(float2 t0 : TEXCOORD0, float2 t1 : TEXCOORD1, float2 t2 : TEXCOORD2,
           float2 t3 : TEXCOORD3, uniform sampler2D tex) : COLOR
{
    return (tex2D<half4>(tex, t0) + tex2D<half4>(tex, t1) + tex2D<half4>(tex, t2) +
            tex2D<half4>(tex, t3)) * 0.25h;
}
)CG";

// SceneTone of the PostProcessVolume and the fog: the curve of every channel is a polynomial
// (gfx::toneCurve), then gfx::vignetteLift. Runs only when the cached 3D background is made.
const char* const kToneFSrc = R"CG(
half4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,
           uniform float4 u_p0, uniform float4 u_p1, uniform float4 u_p2,
           uniform float4 u_p3, uniform float4 u_p4, uniform float4 u_p5, uniform float4 u_lens) : COLOR
{
    half4 t = tex2D<half4>(tex, vTexcoord);
    float3 c = t.rgb;
    c = saturate(u_p0.rgb + c * (u_p1.rgb + c * (u_p2.rgb + c * (u_p3.rgb + c * (u_p4.rgb + c * u_p5.rgb)))));
    float2 p = (vTexcoord * 2.0f - 1.0f) * u_lens.xy;
    float k = pow(1.0f + dot(p, p), 2.4f);
    c = c * (0.6f + 0.4f * k) / max(c + (1.0f - c) * k, 0.000001f);
    return half4(c, t.a);
}
)CG";
struct ShaderDesc {
    const char* name;
    SceShaccCgTargetProfile profile;
    const char* source;
};
const ShaderDesc kShaderDescs[] = {
    {"scene_v", SCE_SHACCCG_PROFILE_VP, kSceneVSrc},
    {"scene_f", SCE_SHACCCG_PROFILE_FP, kSceneFSrc},
    {"scenemask_f", SCE_SHACCCG_PROFILE_FP, kSceneMaskFSrc},
    {"scenespot_v", SCE_SHACCCG_PROFILE_VP, kSceneSpotVSrc},
    {"scenespot_f", SCE_SHACCCG_PROFILE_FP, kSceneSpotFSrc},
    {"sprite_v", SCE_SHACCCG_PROFILE_VP, kSpriteVSrc},
    {"spritemesh_v", SCE_SHACCCG_PROFILE_VP, kSpriteMeshVSrc},
    {"spriteplain_f", SCE_SHACCCG_PROFILE_FP, kSpritePlainFSrc},
    {"sprite_f", SCE_SHACCCG_PROFILE_FP, kSpriteFSrc},
    {"uiplain_f", SCE_SHACCCG_PROFILE_FP, kUiPlainFSrc},
    {"uipre_f", SCE_SHACCCG_PROFILE_FP, kUiPreFSrc},
    {"uiround_f", SCE_SHACCCG_PROFILE_FP, kUiRoundFSrc},
    {"ui_f", SCE_SHACCCG_PROFILE_FP, kUiFSrc},
    {"ui_v", SCE_SHACCCG_PROFILE_VP, kUiVSrc},
    {"clear_v", SCE_SHACCCG_PROFILE_VP, kClearVSrc},
    {"clear_f", SCE_SHACCCG_PROFILE_FP, kClearFSrc},
    {"fullscreen_v", SCE_SHACCCG_PROFILE_VP, kFullscreenVSrc},
    {"copy_f", SCE_SHACCCG_PROFILE_FP, kCopyFSrc},
    {"vignette_v", SCE_SHACCCG_PROFILE_VP, kVignetteVSrc},
    {"vignette_f", SCE_SHACCCG_PROFILE_FP, kVignetteFSrc},
    {"drunk_v", SCE_SHACCCG_PROFILE_VP, kDrunkVSrc},
    {"drunk_f", SCE_SHACCCG_PROFILE_FP, kDrunkFSrc},
    {"radial_v", SCE_SHACCCG_PROFILE_VP, kRadialVSrc},
    {"radial_f", SCE_SHACCCG_PROFILE_FP, kRadialFSrc},
    {"blur_v", SCE_SHACCCG_PROFILE_VP, kBlurVSrc},
    {"blur_f", SCE_SHACCCG_PROFILE_FP, kBlurFSrc},
    {"tone_f", SCE_SHACCCG_PROFILE_FP, kToneFSrc},
};

// ---- libshacccg (runtime Cg compiler) -----------------------------------------------------
const char* gCompileSource = nullptr;

void* shacMalloc(unsigned int size) { return std::malloc(size); }
void shacFree(void* ptr) { std::free(ptr); }
SceShaccCgSourceFile* shacOpenFile(const char*, const SceShaccCgSourceLocation*,
                                   const SceShaccCgCompileOptions*, const char**) {
    static SceShaccCgSourceFile file;
    file.fileName = "<built-in>";
    file.text = gCompileSource;
    file.size = gCompileSource ? SceUInt32(std::strlen(gCompileSource)) : 0;
    return &file;
}

struct DisplayQueueData { void* addr; };
void displayQueueCallback(const void* callbackData) {
    const DisplayQueueData* data = static_cast<const DisplayQueueData*>(callbackData);
    SceDisplayFrameBuf fb{};
    fb.size = sizeof(fb);
    fb.base = data ? data->addr : nullptr;
    fb.pitch = kStride;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = kWidth;
    fb.height = kHeight;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

void* patcherHostAlloc(void*, unsigned int size) { return std::malloc(size); }
void patcherHostFree(void*, void* mem) { std::free(mem); }

// ---- CPU-side helpers ----------------------------------------------------------------------
bool readCacheFile(const std::string& path, std::vector<std::uint8_t>& out) {
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    const SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (size <= 0 || size > 1024 * 1024) { sceIoClose(fd); return false; }
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    out.resize(std::size_t(size));
    const SceSSize got = sceIoRead(fd, out.data(), SceSize(out.size()));
    sceIoClose(fd);
    if (got != SceSSize(out.size())) return false;
    return true;
}
bool writeCacheFile(const std::string& path, const std::uint8_t* data, std::size_t size) {
    sceIoMkdir("ux0:data/PukeyVita", 0777);
    sceIoMkdir(kShaderDir, 0777);
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_CREAT | SCE_O_TRUNC | SCE_O_WRONLY, 0777);
    if (fd < 0) return false;
    const SceSSize wrote = sceIoWrite(fd, data, SceSize(size));
    sceIoClose(fd);
    return wrote == SceSSize(size);
}

struct Mat4 { double m[4][4]{}; };
void matIdentity(Mat4& r) {
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r.m[i][j] = (i == j) ? 1.0 : 0.0;
}
void matMultiply(Mat4& out, const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) {
        double s = 0;
        for (int k = 0; k < 4; ++k) s += a.m[i][k] * b.m[k][j];
        r.m[i][j] = s;
    }
    out = r;
}
void modelMatrix(const double m[12], Mat4& out) {
    // Original row-vector transform: w_k = x*m[k] + y*m[3+k] + z*m[6+k] + m[9+k].
    const double M[4][4] = {
        {m[0], m[3], m[6], m[9]},
        {m[1], m[4], m[7], m[10]},
        {m[2], m[5], m[8], m[11]},
        {0, 0, 0, 1},
    };
    std::memcpy(out.m, M, sizeof(M));
}
bool viewProjMatrix(const gfx::Camera3D& c, int frameW, int frameH, Mat4& out) {
    if (!c.valid) { matIdentity(out); return false; }
    const double W = c.width > 0 ? double(c.width) : double(frameW);
    const double H = c.height > 0 ? double(c.height) : double(frameH);
    if (W <= 0 || H <= 0 || c.focal <= 0) { matIdentity(out); return false; }
    Mat4 view;
    for (int k = 0; k < 3; ++k) {
        view.m[0][k] = c.r[k];
        view.m[1][k] = c.u[k];
        view.m[2][k] = c.f[k];
    }
    view.m[0][3] = -(c.r[0] * c.x + c.r[1] * c.y + c.r[2] * c.z);
    view.m[1][3] = -(c.u[0] * c.x + c.u[1] * c.y + c.u[2] * c.z);
    view.m[2][3] = -(c.f[0] * c.x + c.f[1] * c.y + c.f[2] * c.z);
    view.m[3][3] = 1.0;
    Mat4 proj;
    const double sx = c.focal / (W / 2.0), sy = c.focal / (H / 2.0);
    const double nearZ = c.nearZ > 0 ? c.nearZ : 5.0, farZ = 100000.0;
    const double A = farZ / (farZ - nearZ), B = -farZ * nearZ / (farZ - nearZ);
    proj.m[0][0] = sx;
    proj.m[1][1] = sy;
    proj.m[2][2] = A; proj.m[2][3] = B;
    proj.m[3][2] = 1.0;
    matMultiply(out, proj, view);
    return true;
}
// Combined local normal -> view normal matrix rows (B * (A^-1)^T where B = camera basis).
void normalRows(const gfx::Camera3D& c, const double m[12], double out[3][3]) {
    // A: column-vector model linear part (world = A * local).
    const double A[3][3] = {
        {m[0], m[3], m[6]},
        {m[1], m[4], m[7]},
        {m[2], m[5], m[8]},
    };
    const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1])
                     - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0])
                     + A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    double invT[3][3];
    if (std::fabs(det) < 1e-12) {
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) invT[i][j] = (i == j) ? 1.0 : 0.0;
    } else {
        const double d = 1.0 / det;
        invT[0][0] = (A[1][1] * A[2][2] - A[1][2] * A[2][1]) * d;
        invT[0][1] = (A[1][2] * A[2][0] - A[1][0] * A[2][2]) * d;
        invT[0][2] = (A[1][0] * A[2][1] - A[1][1] * A[2][0]) * d;
        invT[1][0] = (A[0][2] * A[2][1] - A[0][1] * A[2][2]) * d;
        invT[1][1] = (A[0][0] * A[2][2] - A[0][2] * A[2][0]) * d;
        invT[1][2] = (A[0][1] * A[2][0] - A[0][0] * A[2][1]) * d;
        invT[2][0] = (A[0][1] * A[1][2] - A[0][2] * A[1][1]) * d;
        invT[2][1] = (A[0][2] * A[1][0] - A[0][0] * A[1][2]) * d;
        invT[2][2] = (A[0][0] * A[1][1] - A[0][1] * A[1][0]) * d;
    }
    const double B[3][3] = {
        {c.r[0], c.r[1], c.r[2]},
        {c.u[0], c.u[1], c.u[2]},
        {c.f[0], c.f[1], c.f[2]},
    };
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        out[i][j] = B[i][0] * invT[0][j] + B[i][1] * invT[1][j] + B[i][2] * invT[2][j];
    }
}

float srgbByte(float linear) {
    linear = std::max(0.0f, std::min(1.0f, linear));
    const float s = linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    return s;
}

struct SceneVertex { float x, y, z, u, v, nx, ny, nz; };
struct SpriteVertex { float x, y, z, u, v, r, g, b, a; };
struct UiVertex { float x, y, u, v, r, g, b, a; };

// ---- backend -------------------------------------------------------------------------------
class GxmBackend : public gfx::Backend {
public:
    GxmBackend() = default;
    ~GxmBackend() override { cleanup(); }

    bool init(std::string* error);
    bool render(const gfx::Frame* scene, const gfx::Frame& rest) override;
    void present() override;
    void finish() override { if (ctx_) sceGxmFinish(ctx_); }
    void drawTestFrame(int step);   // gxmtest.txt (R050)

private:
    struct Shader {
        std::vector<std::uint8_t> bytes;
        void* host = nullptr;
        std::size_t size = 0;
        const SceGxmProgram* program = nullptr;
        SceGxmShaderPatcherId id = nullptr;
    };
    struct DisplayBuffer {
        void* data = nullptr;
        SceUID uid = -1;
        SceGxmColorSurface surf{};
        SceGxmSyncObject* sync = nullptr;
    };
    struct ColorTarget {
        void* data = nullptr;
        SceUID uid = -1;
        SceGxmColorSurface surf{};
        SceGxmTexture tex{}, smooth{};          // point and bilinear sampling
        SceGxmRenderTarget* render = nullptr;   // of this size; shared, owned by the backend
        const char* name = "";
        int w = 0, h = 0;                       // picture (the surface can have a few rows more)
        const void* quad = nullptr;             // full-target quad, texel centres of this size
    };
    struct CachedTexture {
        SceGxmTexture tex[2]{};
        void* data[2] = {nullptr, nullptr};
        SceUID uid[2] = {-1, -1};
        int slots = 1, cur = 0;
        int w = 0, h = 0;
        std::size_t bytes = 0;
        std::uint64_t lastUse = 0;
        const std::uint8_t* src = nullptr;
        bool dynamic = false;
        bool bilinear = false, wrap = false;
        int format = 0;             // always 0 RGBA8 after R052 (BC is decoded on the CPU)
        int uploadedFrame = -1;     // frameId_ of the last dynamic upload
        std::uint32_t revision = 0; // TextureRef::revision of the last dynamic upload
        int usedFrame = -1;         // frameId_ of the last use: not evicted in that frame
        bool vram = false;          // in CDRAM (large textures) or in main memory
    };
    struct PendingFree { void* data[2]; SceUID uid[2]; int slots; bool vram; std::size_t bytes; };
    // R074: linear texture descriptors over GXM-mapped avcdec output slots (owned by the
    // video decoder, never freed/evicted here).
    struct ExternalTexture {
        SceGxmTexture tex{};
        const void* data = nullptr;
        int w = 0, h = 0;
        std::uint32_t stride = 0;
        bool bilinear = false, wrap = false, valid = false;
    };
    // R081: one block with the vertices and after them 16-bit indices. A mesh with more vertices
    // than such an index reaches is cut into parts with vertices of their own.
    struct MeshPart { std::uint32_t first = 0, count = 0, base = 0; };     // indices; first vertex
    struct CachedMesh {
        void* verts = nullptr;
        SceUID uid = -1;
        std::uint32_t vertexCount = 0;          // of the triangles: three for each
        const std::uint16_t* indices = nullptr;
        std::vector<MeshPart> parts;
        std::size_t bytes = 0;
        std::uint64_t lastUse = 0;
        const void* src = nullptr;
        std::size_t srcIndices = 0;
    };
    struct Uniform {
        const SceGxmProgramParameter* p = nullptr;
        float v[4] = {0, 0, 0, 0};
    };

    // GXM core objects
    bool gxmInitialized_ = false;
    SceGxmContext* ctx_ = nullptr;
    SceGxmRenderTarget* renderTarget_ = nullptr;
    SceGxmDepthStencilSurface depth_{};
    void* depthMem_ = nullptr;
    SceUID depthUid_ = -1;
    void* hostMem_ = nullptr;
    SceGxmShaderPatcher* patcher_ = nullptr;
    void* patcherBuffer_ = nullptr;
    SceUID patcherBufferUid_ = -1;
    void* patcherVertexUsse_ = nullptr;
    SceUID patcherVertexUsseUid_ = -1;
    unsigned int patcherVertexUsseOffset_ = 0;
    void* patcherFragmentUsse_ = nullptr;
    SceUID patcherFragmentUsseUid_ = -1;
    unsigned int patcherFragmentUsseOffset_ = 0;
    DisplayBuffer disp_[2];
    unsigned front_ = 1, back_ = 0;
    ColorTarget rt_[2];
    ColorTarget cache_;             // R066: blurred pause-menu backdrop
    // The 3D background (R080): the scene as drawn, and with depth of field and grading. The
    // room has over a million triangles and stands still: it is drawn again only when it changes.
    ColorTarget room_, graded_;
    ColorTarget small_;             // R091: the room at half size, when the depth of field blurs it anyway
    ColorTarget sharp_;             // R083: the blurred room with the sharp things before it, not graded
    const ColorTarget* gradedAt_ = nullptr;
    std::uint64_t roomKey_ = 0, gradedKey_ = 0;
    bool roomSplit_ = false;        // room_ without the nearby batches
    bool roomSmall_ = false;        // it lies in small_
    double gradedDof_ = 0;
    ColorTarget half_[2], quarter_[2];              // blur
    SceGxmRenderTarget *halfTarget_ = nullptr, *quarterTarget_ = nullptr;
    bool backdropReady_ = false;
    SceGxmTexture whiteTex_{}, clearTex_{};
    void* whiteTexData_ = nullptr;
    SceUID whiteTexUid_ = -1;
    void* seqIndices_ = nullptr;
    SceUID seqIndicesUid_ = -1;
    void* clearNdc_ = nullptr;
    SceUID clearNdcUid_ = -1;
    void* fullscreenVerts_ = nullptr;               // quads for the full, half and quarter size
    SceUID fullscreenVertsUid_ = -1;
    void* gridVerts_ = nullptr;                     // drunk effect
    unsigned gridCount_ = 0;
    void* displayVerts_ = nullptr;
    SceUID displayVertsUid_ = -1;
    int targetW_ = kWidth, targetH_ = kHeight;
    void* dynMem_[2] = {nullptr, nullptr};
    SceUID dynUid_[2] = {-1, -1};
    std::size_t dynSize_[2] = {0, 0};
    int dynCur_ = 0;
    std::size_t dynOffset_ = 0;

    // compiler
    SceUID compilerModule_ = -1;
    bool compilerLoaded_ = false;
    SceShaccCgCallbackList callbacks_{};
    std::map<std::string, Shader> shaders_;

    // patched programs
    struct ScenePipe {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram *fp = nullptr, *fpMask = nullptr, *fpTrans = nullptr, *fpAdd = nullptr;
        const SceGxmProgramParameter *m0 = nullptr, *m1 = nullptr, *m2 = nullptr, *m3 = nullptr;
        const SceGxmProgramParameter *n0 = nullptr, *n1 = nullptr, *n2 = nullptr;
        const SceGxmProgramParameter *uTint = nullptr, *uMaskTint = nullptr, *uClip = nullptr;
    } scene_;
    struct SceneSpotPipe {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram* fp = nullptr;
        const SceGxmProgramParameter *m[4] = {}, *n[3] = {}, *s[3] = {};
        const SceGxmProgramParameter *uTint = nullptr, *uCone = nullptr, *uLamp = nullptr;
    } sceneSpot_;
    struct SpritePipe {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram *fp = nullptr, *fpAdd = nullptr, *plain = nullptr, *plainAdd = nullptr;
        const SceGxmProgramParameter *m0 = nullptr, *m1 = nullptr, *m2 = nullptr, *m3 = nullptr;
        const SceGxmProgramParameter *uChroma = nullptr, *uClip = nullptr, *uColorAdj = nullptr;
        const SceGxmProgramParameter *uPlainAdj = nullptr;
        const SceGxmProgramParameter *uColor = nullptr;     // spriteMesh_ only
    } sprite_, spriteMesh_;
    enum UiBlend { UiAlpha, UiAdd, UiMod, UiPre, UiInv, UiSub, UiGain, UiBlends };     // from UiInv on: solid quads only
    struct UiPipe {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram *full[UiBlends]{}, *plain[UiBlends]{}, *round[UiBlends]{};
        const SceGxmProgramParameter* uVp = nullptr;
        const SceGxmProgramParameter *uChroma = nullptr, *uClip = nullptr;
        const SceGxmProgramParameter *uRound = nullptr, *uOutline = nullptr;
        const SceGxmProgramParameter *rRound = nullptr, *rOutline = nullptr;
    } ui_;
    struct ClearPipe {
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram* fp = nullptr;
        const SceGxmProgramParameter* uColor = nullptr;
    } clear_;
    struct PostPipe {
        SceGxmVertexProgram *vp = nullptr, *vignetteVp = nullptr, *drunkVp = nullptr, *radialVp = nullptr,
                            *blurVp = nullptr;
        SceGxmFragmentProgram *copy = nullptr, *vignette = nullptr, *drunk = nullptr, *radial = nullptr,
                              *blur = nullptr, *tone = nullptr;
        const SceGxmProgramParameter *vK = nullptr, *vDark = nullptr;
        const SceGxmProgramParameter *dWave = nullptr, *dSize = nullptr;
        const SceGxmProgramParameter *rCenter = nullptr, *bOff = nullptr;
        const SceGxmProgramParameter *tCurve[6] = {}, *tLens = nullptr;
    } post_;

    // caches
    std::map<std::uint64_t, std::unique_ptr<CachedTexture>> textures_;
    std::map<std::uint64_t, ExternalTexture> externalTextures_;
    std::vector<std::uint64_t> usedExternal_;
    std::size_t textureBytes_ = 0;      // main memory pool
    std::size_t vramBytes_ = 0;         // CDRAM pool (textures of kVramTexture bytes and more)
    static constexpr std::size_t kVramTexture = 192u * 1024u, kVramGranule = 256u * 1024u;
    std::vector<SpriteVertex> spriteVerts_;
    // Glyphs share a few atlas pages (R078): text becomes one draw per run instead of one per
    // letter, and a new letter needs no memory block and GPU mapping of its own.
    static constexpr int kAtlasSize = 1024, kAtlasPages = 3, kAtlasGlyph = 160;
    struct AtlasPage {
        void* data = nullptr;
        SceUID uid = -1;
        SceGxmTexture tex{};
        int x = 0, y = 0, shelf = 0;
        int usedFrame = -1;
    };
    struct AtlasGlyph { int page = 0; std::uint16_t x = 0, y = 0; };
    AtlasPage atlas_[kAtlasPages];
    std::unordered_map<std::uint64_t, AtlasGlyph> atlasGlyphs_;
    // State of the context since beginScene: repeated settings are not sent again.
    const SceGxmVertexProgram* curVp_ = nullptr;
    const SceGxmFragmentProgram* curFp_ = nullptr;
    int curCull_ = -1, curDepth_ = -1;
    bool curTexValid_ = false;
    SceGxmTexture curTex_{};
    int curVuCount_ = 0, curFuCount_ = 0;   // uniforms in the current default buffers, 0: none
    float curVu_[8][4]{}, curFu_[8][4]{};
    // UI quads with the same state, contiguous in the dynamic buffer, are drawn together.
    struct UiKey { const void* fp; float vp[4]; float fu[4][4]; SceGxmTexture tex; };
    UiKey uiKey_{};
    char* uiStream_ = nullptr;
    unsigned uiCount_ = 0;
    std::uint64_t useClock_ = 0;
    std::vector<PendingFree> pendingFreeTex_;
    std::vector<std::pair<void*, SceUID>> pendingFreeMesh_;
    std::vector<SceUID> memBlocks_;
    std::vector<SceUID> vertexUsseBlocks_;
    std::vector<SceUID> fragmentUsseBlocks_;
    std::map<int, CachedMesh> meshes_;
    std::size_t meshBytes_ = 0;
    std::vector<SceneVertex> meshVerts_;                    // scratch of meshFor()
    std::vector<std::uint16_t> meshIndices_;
    std::vector<float> meshNormals_;
    std::vector<int> usedMeshes_;

    // helpers
    void cleanup();
    void* gpuAllocMap(SceKernelMemBlockType type, unsigned int attrib, std::size_t size,
                      SceUID* uid, const char* name);
    void* gpuUsseAllocMap(bool vertex, std::size_t size, SceUID* uid, unsigned int* offset, const char* name);
    void freeBlock(SceUID uid, bool usseVertex = false, bool usseFragment = false);
    bool loadShader(const char* name, SceShaccCgTargetProfile profile, const char* source,
                    std::string* error);
    const SceGxmProgramParameter* param(const SceGxmProgram* p, const char* name, std::string* error);
    bool buildVertexProgram(const char* shaderName, const char* const* inputs, const int* comps,
                            const int* offsets, int inputCount, int stride, SceGxmVertexProgram** out,
                            std::string* error);
    bool buildFragmentProgram(const char* shaderName, const char* vertexShader, const SceGxmBlendInfo* blend,
                              SceGxmFragmentProgram** out, std::string* error);
    bool buildPipelines(std::string* error);
    bool initPipe();
    bool initTextureStruct(SceGxmTexture& tex, void* data, int w, int h, bool bilinear, bool wrap,
                           int strideBytes = 0);
    void appendLog(const char* text, int n);
    void flushLog();
    void publishCaches();
    bool resolveTexture(const gfx::TextureRef& ref, SceGxmTexture& out);
    bool meshFor(const pv::io::StaticMeshData& mesh, int meshKey, CachedMesh** out);
    void processPendingFrees();
    void evictTextures(std::size_t need, bool vram);
    void dropTexture(std::map<std::uint64_t, std::unique_ptr<CachedTexture>>::iterator it);
    bool atlasGlyph(const gfx::TextureRef& ref, SceGxmTexture& tex, float& u0, float& v0, float& du, float& dv);
    void setVp(const SceGxmVertexProgram* vp);
    void setFp(const SceGxmFragmentProgram* fp);
    void setCull(SceGxmCullMode mode);
    void flushUi();
    void setVertexUniforms(const Uniform* us, int count);
    void setFragmentUniforms(const Uniform* us, int count);
    void bindFragmentTexture(unsigned index, const SceGxmTexture& tex);
    void setDepth(bool test, bool write);
    bool beginScene(SceGxmColorSurface* color, SceGxmSyncObject* sync, bool depth);
    void endScene();
    void drawIndices(unsigned count);
    void drawMesh(const CachedMesh& m, unsigned first, unsigned count);
    void drawChunks(const void* base, unsigned count, unsigned stride);
    void* dynAlloc(std::size_t bytes);
    void drawClear(const gfx::Command& cmd, bool depthAttached);
    void drawSceneBatch(const gfx::Draw3D& d, const gfx::Frame& frame);
    void drawSpriteBatch(const gfx::Draw3D& d, const gfx::Frame& frame);
    void drawUiQuad(const gfx::Quad2D& q, int frameW, int frameH);
    bool initTarget(ColorTarget& t, int w, int h, int surfaceH, SceGxmRenderTarget* render, const void* quad,
                    const char* name);
    // Draws the whole picture src into dst (a scene of its own).
    bool pass(ColorTarget& dst, const SceGxmTexture& src, const SceGxmVertexProgram* vp,
              const SceGxmFragmentProgram* fp, const Uniform* vu, int vn, const Uniform* fu, int fn);
    bool postPass(int& cur, const SceGxmVertexProgram* vp, const SceGxmFragmentProgram* fp, const Uniform* vu, int vn);
    void drawQuad(const void* verts, const SceGxmTexture& tex, const char* kind);
    const ColorTarget* blurred(const SceGxmTexture& src, int radius, bool halved = false);
    const ColorTarget* background(const gfx::Frame& scene, const gfx::Backdrop& b);
    void drawBackground(const ColorTarget& t, const gfx::Backdrop& b);
    void drawVignette(const gfx::ScreenEffects& fx);
    void drawDrunk(int& cur, const gfx::ScreenEffects& fx);
    bool copyToDisplay(int src);
    void clearDisplayBlack();
    void drawCenteredQuad(const SceGxmTexture& tex);
    static Uniform makeUniform(const SceGxmProgramParameter* p, float a, float b, float c, float d);
    static Uniform lensUniform(const SceGxmProgramParameter* p, double intensity);

    // Diagnostics (R050): gxm.log with per-call return codes of the first 5 frames.
    struct FrameCall {
        std::string name;
        unsigned calls = 0;
        unsigned fails = 0;
        int last = 0;
    };
    int check(const char* name, int result);
    void beginFrameDiag(int testStep);
    void endFrameDiag();
    void logDrawLine(const void* stream, unsigned count);
    std::FILE* logFile_ = nullptr;
    std::string pendingLog_;    // R069: gxm.log lines are batched; per-draw fflush stalled frames
    bool initPhase_ = true;
    unsigned logFrames_ = 0;
    unsigned frameDraws_ = 0;
    unsigned framePassMask_ = 0;
    int frameTestStep_ = -1;
    std::vector<FrameCall> frameCalls_;
    int frameId_ = 0;
    const char* drawKind_ = "?";
    const void* drawStream_ = nullptr;
    SceGxmTexture drawTex_{};
    bool drawUsesTex_ = false;
    // Every few seconds one frame waits for the GPU after each of its scenes: perf.log then says
    // what the picture costs the GPU, which no CPU timer shows (R080).
    struct Probe { const char* name = nullptr; long long ns = 0, cpu = 0; };   // cpu: writing the commands
    bool probing_ = false;
    long long probeAt_ = 0, probeNext_ = 0;
    Probe probes_[12];
    int probeCount_ = 0;
    unsigned frameTris_ = 0;
    void probe(const char* name);
    void probeBegin(bool now);
    void probeEnd();
    // R065 diagnostics (ux0:data/PukeyVita/perf.txt): per-30-frame draw/upload summary in
    // ux0:data/PukeyVita/gxmt.log. No file -> no counters, no output.
    bool perfOn_ = false;
    std::FILE* perfFile_ = nullptr;
    unsigned perfFrames_ = 0;
    unsigned perfUploads_ = 0;
    std::size_t perfUploadBytes_ = 0;
    long long perfUploadNs_ = 0;
    unsigned perfResolves_ = 0;
    long long perfSceneNs_ = 0, perfRestNs_ = 0, perfFinishNs_ = 0;
    const char* targetName_ = "none";
    void* targetData_ = nullptr;
};

void GxmBackend::appendLog(const char* text, int n) {
    if (!logFile_ || !text || n <= 0) return;
    pendingLog_.append(text, std::size_t(n));
    if (pendingLog_.size() > 64u * 1024u) flushLog();
}

void GxmBackend::flushLog() {
    if (!logFile_ || pendingLog_.empty()) return;
    std::fwrite(pendingLog_.data(), 1, pendingLog_.size(), logFile_);
    std::fflush(logFile_);
    pendingLog_.clear();
}

int GxmBackend::check(const char* name, int result) {
    if (!logFile_) return result;
    if (initPhase_) {
        std::fprintf(logFile_, "init %s rc=%d%s\n", name, result, result != 0 ? " FAIL" : "");
        return result;
    }
    if (result != 0) {
        char line[160];
        const int n = std::snprintf(line, sizeof(line), "frame %u error %s rc=%d\n", logFrames_, name, result);
        appendLog(line, n);
    }
    if (logFrames_ < 5) {
        for (auto& c : frameCalls_) {
            if (c.name == name) {
                ++c.calls;
                if (result != 0) ++c.fails;
                c.last = result;
                return result;
            }
        }
        FrameCall c;
        c.name = name;
        c.calls = 1;
        c.fails = result != 0 ? 1u : 0u;
        c.last = result;
        frameCalls_.push_back(std::move(c));
    }
    return result;
}

void GxmBackend::beginFrameDiag(int testStep) {
    frameCalls_.clear();
    frameDraws_ = frameTris_ = 0;
    framePassMask_ = 0;
    frameTestStep_ = testStep;
}

void GxmBackend::endFrameDiag() {
    if (!logFile_) return;
    if (logFrames_ < 5) {
        char line[512];
        int n = std::snprintf(line, sizeof(line), "frame %u: draws=%u disp=%u addr=%p", logFrames_,
                              frameDraws_, back_, disp_[back_].data);
        if (frameTestStep_ >= 0 && frameTestStep_ < 4)
            n += std::snprintf(line + n, sizeof(line) - std::size_t(n), " test=%c",
                               char('A' + frameTestStep_));
        static const char* const passNames[] = {
            "drunk", "radial", "dof", "vignette", "screenDark", "whiteout", "noise", "offscreen", "tone"};
        n += std::snprintf(line + n, sizeof(line) - std::size_t(n), " passes=");
        bool any = false;
        for (int i = 0; i < 9; ++i) {
            if (!(framePassMask_ & (1u << i))) continue;
            n += std::snprintf(line + n, sizeof(line) - std::size_t(n), "%s%s", any ? "," : "",
                               passNames[i]);
            any = true;
        }
        if (!any) n += std::snprintf(line + n, sizeof(line) - std::size_t(n), "none");
        n += std::snprintf(line + n, sizeof(line) - std::size_t(n), "\n");
        appendLog(line, n);
        for (const auto& c : frameCalls_) {
            n = std::snprintf(line, sizeof(line), "  %s calls=%u fails=%u last=%d\n",
                              c.name.c_str(), c.calls, c.fails, c.last);
            appendLog(line, n);
        }
        if (logFrames_ == 0) {
            n = std::snprintf(line, sizeof(line),
                              "surfaces: display0=%p display1=%p rt0=%p rt1=%p depth=%p"
                              " size=%dx%d stride=%d depthStride=%u\n",
                              disp_[0].data, disp_[1].data, rt_[0].data, rt_[1].data, depthMem_,
                              kWidth, kHeight, kStride,
                              alignUp<unsigned>(kWidth, SCE_GXM_TILE_SIZEX));
            appendLog(line, n);
        }
    }
    ++logFrames_;
    flushLog();
}

void GxmBackend::logDrawLine(const void* stream, unsigned count) {
    if (!logFile_ || logFrames_ >= 2) return;
    char line[256];
    int n = 0;
    if (drawUsesTex_) {
        const void* texData = sceGxmTextureGetData(&drawTex_);
        const unsigned tw = sceGxmTextureGetWidth(&drawTex_);
        const unsigned th = sceGxmTextureGetHeight(&drawTex_);
        const unsigned fmt = unsigned(sceGxmTextureGetFormat(&drawTex_));
        n = std::snprintf(line, sizeof(line),
                          "draw %u kind=%s target=%s tgt=%p stream=%p count=%u tex=%p %ux%u fmt=0x%08x\n",
                          logFrames_, drawKind_, targetName_, targetData_, stream, count,
                          texData, tw, th, fmt);
    } else {
        n = std::snprintf(line, sizeof(line),
                          "draw %u kind=%s target=%s tgt=%p stream=%p count=%u tex=none\n",
                          logFrames_, drawKind_, targetName_, targetData_, stream, count);
    }
    appendLog(line, n);
}

void GxmBackend::cleanup() {
    flushLog();
    if (patcher_) { sceGxmShaderPatcherDestroy(patcher_); patcher_ = nullptr; }
    if (ctx_) { sceGxmDestroyContext(ctx_); ctx_ = nullptr; }
    for (SceGxmRenderTarget** t : {&renderTarget_, &halfTarget_, &quarterTarget_})
        if (*t) { sceGxmDestroyRenderTarget(*t); *t = nullptr; }
    for (int i = 0; i < 2; ++i) {
        if (disp_[i].sync) { sceGxmSyncObjectDestroy(disp_[i].sync); disp_[i].sync = nullptr; }
    }
    if (gxmInitialized_) { sceGxmTerminate(); gxmInitialized_ = false; }
    // Every GPU allocation was registered once in one of these lists.
    std::vector<SceUID> blocks;
    blocks.swap(memBlocks_);
    for (SceUID id : blocks) freeBlock(id);
    for (SceUID id : vertexUsseBlocks_) freeBlock(id, true, false);
    vertexUsseBlocks_.clear();
    for (SceUID id : fragmentUsseBlocks_) freeBlock(id, false, true);
    fragmentUsseBlocks_.clear();
    textures_.clear(); pendingFreeTex_.clear();
    externalTextures_.clear(); usedExternal_.clear();
    meshes_.clear(); pendingFreeMesh_.clear();
    textureBytes_ = vramBytes_ = 0;
    for (AtlasPage& p : atlas_) p = AtlasPage{};
    atlasGlyphs_.clear();
    meshBytes_ = 0;
    publishCaches();
    for (int i = 0; i < 2; ++i) {
        disp_[i].uid = -1; disp_[i].data = nullptr;
        rt_[i] = half_[i] = quarter_[i] = ColorTarget{};
        dynUid_[i] = -1; dynMem_[i] = nullptr;
    }
    cache_ = room_ = small_ = graded_ = sharp_ = ColorTarget{};
    gradedAt_ = nullptr;
    roomKey_ = gradedKey_ = 0;
    gridVerts_ = nullptr;
    backdropReady_ = false;
    depthUid_ = patcherBufferUid_ = patcherVertexUsseUid_ = patcherFragmentUsseUid_ = -1;
    whiteTexUid_ = seqIndicesUid_ = clearNdcUid_ = fullscreenVertsUid_ = displayVertsUid_ = -1;
    displayVerts_ = nullptr;
    targetH_ = kHeight;
    if (hostMem_) { std::free(hostMem_); hostMem_ = nullptr; }
    for (auto& kv : shaders_) if (kv.second.host) std::free(kv.second.host);
    shaders_.clear();
    if (compilerLoaded_) {
        sceShaccCgReleaseCompiler();
        if (compilerModule_ >= 0) sceKernelStopUnloadModule(compilerModule_, 0, nullptr, 0, nullptr, nullptr);
        compilerLoaded_ = false;
        compilerModule_ = -1;
    }
    if (logFile_) { std::fflush(logFile_); std::fclose(logFile_); logFile_ = nullptr; }
}

void* GxmBackend::gpuAllocMap(SceKernelMemBlockType type, unsigned int attrib,
                              std::size_t size, SceUID* uid, const char* name) {
    if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) size = alignUp<std::size_t>(size, 256 * 1024);
    else size = alignUp<std::size_t>(size, 4 * 1024);
    const SceUID id = sceKernelAllocMemBlock(name, type, SceSize(size), nullptr);
    if (id < 0) return nullptr;
    void* addr = nullptr;
    if (sceKernelGetMemBlockBase(id, &addr) < 0) { sceKernelFreeMemBlock(id); return nullptr; }
    if (check("sceGxmMapMemory",
              sceGxmMapMemory(addr, SceSize(size), static_cast<SceGxmMemoryAttribFlags>(attrib))) < 0) {
        sceKernelFreeMemBlock(id); return nullptr;
    }
    if (uid) *uid = id;
    memBlocks_.push_back(id);
    return addr;
}
void* GxmBackend::gpuUsseAllocMap(bool vertex, std::size_t size, SceUID* uid, unsigned int* offset,
                                  const char* name) {
    size = alignUp<std::size_t>(size, 4 * 1024);
    const SceUID id = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SceSize(size), nullptr);
    if (id < 0) return nullptr;
    void* addr = nullptr;
    if (sceKernelGetMemBlockBase(id, &addr) < 0) { sceKernelFreeMemBlock(id); return nullptr; }
    const int r = vertex
        ? check("sceGxmMapVertexUsseMemory", sceGxmMapVertexUsseMemory(addr, SceSize(size), offset))
        : check("sceGxmMapFragmentUsseMemory", sceGxmMapFragmentUsseMemory(addr, SceSize(size), offset));
    if (r < 0) { sceKernelFreeMemBlock(id); return nullptr; }
    if (uid) *uid = id;
    if (vertex) vertexUsseBlocks_.push_back(id); else fragmentUsseBlocks_.push_back(id);
    return addr;
}
void GxmBackend::freeBlock(SceUID uid, bool usseVertex, bool usseFragment) {
    if (uid < 0) return;
    void* addr = nullptr;
    if (sceKernelGetMemBlockBase(uid, &addr) == 0 && addr) {
        if (usseVertex) sceGxmUnmapVertexUsseMemory(addr);
        else if (usseFragment) sceGxmUnmapFragmentUsseMemory(addr);
        else sceGxmUnmapMemory(addr);
    }
    sceKernelFreeMemBlock(uid);
    if (usseVertex || usseFragment) return;
    auto known = std::find(memBlocks_.begin(), memBlocks_.end(), uid);
    if (known != memBlocks_.end()) { *known = memBlocks_.back(); memBlocks_.pop_back(); }
}

void GxmBackend::publishCaches() {
    pv::memstat::setSub(pv::memstat::Cat::caches, "gxm_textures",
                        static_cast<long long>(textureBytes_ + vramBytes_), static_cast<long long>(textures_.size()));
    pv::memstat::setSub(pv::memstat::Cat::caches, "gxm_meshes",
                        static_cast<long long>(meshBytes_), static_cast<long long>(meshes_.size()));
}

bool GxmBackend::initTextureStruct(SceGxmTexture& tex, void* data, int w, int h, bool bilinear, bool wrap,
                                   int strideBytes) {
    pv::watchdog::Scope validateScope("gxm/validate");
    // R052: every GPU texture is linear RGBA8 (BC decoded on the CPU), row stride padded to
    // 16 bytes; invalid descriptors must never reach the GPU.
    if (!data || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    const unsigned rowBytes = unsigned(w) * 4u;
    if (strideBytes <= 0) strideBytes = int(textureRowBytes(w));
    if (unsigned(strideBytes) < rowBytes || (unsigned(strideBytes) & 15u) != 0) return false;
    int r = check("sceGxmTextureInitLinearStrided",
                  sceGxmTextureInitLinearStrided(&tex, data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                                 static_cast<unsigned>(w), static_cast<unsigned>(h),
                                                 static_cast<unsigned>(strideBytes)));
    if (r < 0) return false;
    if (check("sceGxmTextureValidate", sceGxmTextureValidate(&tex)) < 0) return false;
    // LINEAR_STRIDED uses the mag filter for both minification and magnification; the
    // hardware rejects min/mip filter setters on strided textures.
    sceGxmTextureSetMagFilter(&tex, bilinear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetUAddrMode(&tex, wrap ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&tex, wrap ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
    return true;
}

bool GxmBackend::loadShader(const char* name, SceShaccCgTargetProfile profile, const char* source,
                            std::string* error) {
    if (shaders_.count(name)) return true;
    const std::string path = std::string(kShaderDir) + "/" + name + ".gxp";
    std::vector<std::uint8_t> bytes;
    // Precompiled program of this exact source (tools/gxp_build.py, DECISIONS 114) first:
    // then neither the cache nor libshacccg.suprx is needed.
    bool have = false;
    {
        std::uint32_t h = 0x811C9DC5u;
        for (const char* p = source; *p; ++p) { h ^= std::uint8_t(*p); h *= 0x01000193u; }
        for (const auto& b : pv::gxm_blobs::kBlobs)
            if (std::strcmp(b.name, name) == 0 && b.sourceHash == h) { bytes.assign(b.data, b.data + b.size); have = true; break; }
    }
    if (!have) have = readCacheFile(path, bytes);
    if (!have) {
        if (!compilerLoaded_) {
            if (error) *error = std::string("shader ") + name + ": libshacccg.suprx not loaded and no cache";
            return false;
        }
        SceShaccCgCompileOptions options{};
        if (sceShaccCgInitializeCompileOptions(&options) < 0) {
            if (error) *error = "sceShaccCgInitializeCompileOptions failed";
            return false;
        }
        options.mainSourceFile = "<built-in>";
        options.targetProfile = profile;
        options.entryFunctionName = "main";
        options.useFx = 1;
        options.optimizationLevel = 2;
        options.warningLevel = 1;
        options.locale = SCE_SHACCCG_ENGLISH;
        gCompileSource = source;
        const SceShaccCgCompileOutput* out = sceShaccCgCompileProgram(&options, &callbacks_, 0);
        if (!out) {
            if (error) *error = std::string("shader ") + name + ": sceShaccCgCompileProgram returned null";
            return false;
        }
        if (!out->programData || out->programSize == 0) {
            std::string msg = std::string("shader ") + name + ": compile failed";
            if (out->diagnosticCount > 0 && out->diagnostics && out->diagnostics[0].message)
                msg += std::string(": ") + out->diagnostics[0].message;
            sceShaccCgDestroyCompileOutput(out);
            if (error) *error = msg;
            return false;
        }
        bytes.assign(out->programData, out->programData + out->programSize);
        writeCacheFile(path, bytes.data(), bytes.size());
        sceShaccCgDestroyCompileOutput(out);
    }
    if (bytes.empty()) { if (error) *error = std::string("shader ") + name + ": empty program"; return false; }
    Shader s;
    s.bytes = std::move(bytes);
    s.size = s.bytes.size();
    s.host = std::malloc(s.size + 16);
    if (!s.host) { if (error) *error = "out of memory for shader"; return false; }
    void* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(s.host) + 15u) & ~std::uintptr_t(15u));
    std::memcpy(aligned, s.bytes.data(), s.size);
    s.program = static_cast<const SceGxmProgram*>(aligned);
    if (check("sceGxmProgramCheck", sceGxmProgramCheck(s.program)) != 0) {
        std::free(s.host);
        if (error) *error = std::string("shader ") + name + ": invalid GXP program";
        return false;
    }
    const int r = check("sceGxmShaderPatcherRegisterProgram",
                        sceGxmShaderPatcherRegisterProgram(patcher_, s.program, &s.id));
    if (r < 0) {
        std::free(s.host);
        if (error) *error = std::string("shader ") + name + ": register failed";
        return false;
    }
    shaders_.emplace(name, std::move(s));
    return true;
}

const SceGxmProgramParameter* GxmBackend::param(const SceGxmProgram* p, const char* name, std::string* error) {
    const SceGxmProgramParameter* found = sceGxmProgramFindParameterByName(p, name);
    if (!found && error) *error = std::string("shader parameter not found: ") + name;
    return found;
}

bool GxmBackend::buildVertexProgram(const char* shaderName, const char* const* inputs, const int* comps,
                                    const int* offsets, int inputCount, int stride,
                                    SceGxmVertexProgram** out, std::string* error) {
    auto it = shaders_.find(shaderName);
    if (it == shaders_.end()) { if (error) *error = std::string("shader not loaded: ") + shaderName; return false; }
    const SceGxmProgram* raw = sceGxmShaderPatcherGetProgramFromId(it->second.id);
    SceGxmVertexAttribute attrs[4]{};
    for (int i = 0; i < inputCount; ++i) {
        const SceGxmProgramParameter* p = sceGxmProgramFindParameterByName(raw, inputs[i]);
        if (!p) {
            if (error) *error = std::string("vertex input not found: ") + shaderName + "." + inputs[i];
            return false;
        }
        attrs[i].streamIndex = 0;
        attrs[i].offset = static_cast<uint16_t>(offsets[i]);
        attrs[i].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
        attrs[i].componentCount = static_cast<uint8_t>(comps[i]);
        attrs[i].regIndex = static_cast<uint16_t>(sceGxmProgramParameterGetResourceIndex(p));
    }
    SceGxmVertexStream stream{};
    stream.stride = static_cast<uint16_t>(stride);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    const int r = check("sceGxmShaderPatcherCreateVertexProgram",
                        sceGxmShaderPatcherCreateVertexProgram(patcher_, it->second.id, attrs,
                                                               static_cast<unsigned>(inputCount),
                                                               &stream, 1, out));
    if (r < 0) {
        if (error) *error = std::string("create vertex program failed: ") + shaderName;
        return false;
    }
    return true;
}

bool GxmBackend::buildFragmentProgram(const char* shaderName, const char* vertexShader,
                                      const SceGxmBlendInfo* blend, SceGxmFragmentProgram** out,
                                      std::string* error) {
    auto fit = shaders_.find(shaderName), vit = shaders_.find(vertexShader);
    if (fit == shaders_.end() || vit == shaders_.end()) {
        if (error) *error = std::string("shader not loaded: ") + shaderName;
        return false;
    }
    const SceGxmProgram* vraw = sceGxmShaderPatcherGetProgramFromId(vit->second.id);
    const int r = check("sceGxmShaderPatcherCreateFragmentProgram",
                        sceGxmShaderPatcherCreateFragmentProgram(patcher_, fit->second.id,
                                                                 SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                                 SCE_GXM_MULTISAMPLE_NONE, blend, vraw, out));
    if (r < 0) {
        if (error) *error = std::string("create fragment program failed: ") + shaderName;
        return false;
    }
    return true;
}

bool GxmBackend::buildPipelines(std::string* error) {
    SceGxmBlendInfo opaque{};
    opaque.colorMask = SCE_GXM_COLOR_MASK_ALL;
    opaque.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    opaque.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    opaque.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
    opaque.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
    opaque.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    opaque.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    SceGxmBlendInfo alpha{};
    alpha.colorMask = SCE_GXM_COLOR_MASK_ALL;
    alpha.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    alpha.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    alpha.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    alpha.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    alpha.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    alpha.alphaDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    SceGxmBlendInfo additive{};
    additive.colorMask = SCE_GXM_COLOR_MASK_ALL;
    additive.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    additive.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    additive.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    additive.colorDst = SCE_GXM_BLEND_FACTOR_ONE;
    additive.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    additive.alphaDst = SCE_GXM_BLEND_FACTOR_ONE;
    SceGxmBlendInfo modulate{};
    modulate.colorMask = SCE_GXM_COLOR_MASK_ALL;
    modulate.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    modulate.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    modulate.colorSrc = SCE_GXM_BLEND_FACTOR_DST_COLOR;
    modulate.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
    modulate.alphaSrc = SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    modulate.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    SceGxmBlendInfo premul{};
    premul.colorMask = SCE_GXM_COLOR_MASK_ALL;
    premul.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    premul.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    premul.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
    premul.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    premul.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    premul.alphaDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

    SceGxmBlendInfo invert{};           // solid quads: target + c (1 - 2 target)
    invert.colorMask = SCE_GXM_COLOR_MASK_ALL;
    invert.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    invert.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    invert.colorSrc = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    invert.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    invert.alphaSrc = SCE_GXM_BLEND_FACTOR_ZERO;
    invert.alphaDst = SCE_GXM_BLEND_FACTOR_ONE;
    SceGxmBlendInfo subtract = invert, gain = invert;       // target - c; target + c target (R083)
    subtract.colorFunc = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    subtract.colorSrc = subtract.colorDst = SCE_GXM_BLEND_FACTOR_ONE;
    gain.colorSrc = SCE_GXM_BLEND_FACTOR_DST_COLOR;
    gain.colorDst = SCE_GXM_BLEND_FACTOR_ONE;
    SceGxmBlendInfo fade = invert;                          // target * alpha
    fade.colorSrc = SCE_GXM_BLEND_FACTOR_ZERO;
    fade.colorDst = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;

    auto program = [&](const char* name) { return sceGxmShaderPatcherGetProgramFromId(shaders_[name].id); };
    bool ok = true;
    auto uniform = [&](const SceGxmProgram* p, const char* name) {
        const SceGxmProgramParameter* found = param(p, name, error);
        if (!found) ok = false;
        return found;
    };
    auto fragment = [&](const char* name, const char* vertex, const SceGxmBlendInfo& blend, SceGxmFragmentProgram*& out) {
        ok = ok && buildFragmentProgram(name, vertex, &blend, &out, error);
    };
    // scene
    {
        const char* inputs[] = {"aPosition", "aTexcoord", "aNormal"};
        const int comps[] = {3, 2, 3};
        const int offsets[] = {0, 12, 20};
        if (!buildVertexProgram("scene_v", inputs, comps, offsets, 3, int(sizeof(SceneVertex)), &scene_.vp, error)) return false;
        const SceGxmProgram *vp = program("scene_v"), *fp = program("scene_f"), *mask = program("scenemask_f");
        scene_.m0 = uniform(vp, "u_m0"); scene_.m1 = uniform(vp, "u_m1");
        scene_.m2 = uniform(vp, "u_m2"); scene_.m3 = uniform(vp, "u_m3");
        scene_.n0 = uniform(vp, "u_n0"); scene_.n1 = uniform(vp, "u_n1"); scene_.n2 = uniform(vp, "u_n2");
        scene_.uTint = uniform(fp, "u_tint");
        scene_.uMaskTint = uniform(mask, "u_tint"); scene_.uClip = uniform(mask, "u_clip");
        fragment("scene_f", "scene_v", opaque, scene_.fp);
        fragment("scenemask_f", "scene_v", opaque, scene_.fpMask);
        fragment("scene_f", "scene_v", alpha, scene_.fpTrans);
        fragment("scene_f", "scene_v", additive, scene_.fpAdd);
        if (!buildVertexProgram("scenespot_v", inputs, comps, offsets, 3, int(sizeof(SceneVertex)), &sceneSpot_.vp, error)) return false;
        const SceGxmProgram *svp = program("scenespot_v"), *sfp = program("scenespot_f");
        const char* const rowNames[4] = {"u_m0", "u_m1", "u_m2", "u_m3"};
        const char* const normalNames[3] = {"u_n0", "u_n1", "u_n2"};
        const char* const spotNames[3] = {"u_s0", "u_s1", "u_s2"};
        for (int k = 0; k < 4; ++k) sceneSpot_.m[k] = uniform(svp, rowNames[k]);
        for (int k = 0; k < 3; ++k) { sceneSpot_.n[k] = uniform(svp, normalNames[k]); sceneSpot_.s[k] = uniform(svp, spotNames[k]); }
        sceneSpot_.uTint = uniform(sfp, "u_tint"); sceneSpot_.uCone = uniform(sfp, "u_cone"); sceneSpot_.uLamp = uniform(sfp, "u_lamp");
        fragment("scenespot_f", "scenespot_v", opaque, sceneSpot_.fp);
    }
    // sprite
    {
        const char* inputs[] = {"aPosition", "aTexcoord", "aColor"};
        const int comps[] = {3, 2, 4};
        const int offsets[] = {0, 12, 20};
        if (!buildVertexProgram("sprite_v", inputs, comps, offsets, 3, int(sizeof(SpriteVertex)), &sprite_.vp, error)) return false;
        if (!buildVertexProgram("spritemesh_v", inputs, comps, offsets, 2, int(sizeof(SceneVertex)), &spriteMesh_.vp, error)) return false;
        for (SpritePipe* s : {&sprite_, &spriteMesh_}) {
            const char* const name = s == &sprite_ ? "sprite_v" : "spritemesh_v";
            const SceGxmProgram *vp = program(name), *fp = program("sprite_f");
            s->m0 = uniform(vp, "u_m0"); s->m1 = uniform(vp, "u_m1");
            s->m2 = uniform(vp, "u_m2"); s->m3 = uniform(vp, "u_m3");
            if (s == &spriteMesh_) s->uColor = uniform(vp, "u_color");
            s->uChroma = uniform(fp, "u_chroma"); s->uClip = uniform(fp, "u_clip");
            s->uColorAdj = uniform(fp, "u_colorAdj");
            s->uPlainAdj = uniform(program("spriteplain_f"), "u_colorAdj");
            fragment("sprite_f", name, alpha, s->fp);
            fragment("sprite_f", name, additive, s->fpAdd);
            fragment("spriteplain_f", name, alpha, s->plain);
            fragment("spriteplain_f", name, additive, s->plainAdd);
        }
    }
    // ui: one vertex program, fragment programs per kind of quad and blend mode (R040, R080)
    {
        const char* inputs[] = {"aPosition", "aTexcoord", "aColor"};
        const int comps[] = {2, 2, 4};
        const int offsets[] = {0, 8, 16};
        if (!buildVertexProgram("ui_v", inputs, comps, offsets, 3, int(sizeof(UiVertex)), &ui_.vp, error)) return false;
        const SceGxmProgram *fp = program("ui_f"), *round = program("uiround_f");
        ui_.uVp = uniform(program("ui_v"), "u_vp");
        ui_.uChroma = uniform(fp, "u_chroma"); ui_.uClip = uniform(fp, "u_clip");
        ui_.uRound = uniform(fp, "u_round"); ui_.uOutline = uniform(fp, "u_outline");
        ui_.rRound = uniform(round, "u_round"); ui_.rOutline = uniform(round, "u_outline");
        const SceGxmBlendInfo* const blends[UiBlends] = {&alpha, &additive, &modulate, &premul, &invert, &subtract, &gain};
        for (int k = 0; k < UiBlends; ++k) {
            if (k < UiInv) fragment("ui_f", "ui_v", *blends[k], ui_.full[k]);
            fragment(k == UiPre ? "uipre_f" : "uiplain_f", "ui_v", *blends[k], ui_.plain[k]);
            if (k == UiAlpha || k == UiAdd) fragment("uiround_f", "ui_v", *blends[k], ui_.round[k]);
        }
    }
    // clear
    {
        const char* inputs[] = {"aPosition"};
        const int comps[] = {2};
        const int offsets[] = {0};
        if (!buildVertexProgram("clear_v", inputs, comps, offsets, 1, 8, &clear_.vp, error)) return false;
        clear_.uColor = uniform(program("clear_f"), "u_clear_color");
        fragment("clear_f", "clear_v", opaque, clear_.fp);
    }
    // full-screen passes
    {
        const char* inputs[] = {"aPosition", "aTexcoord"};
        const int comps[] = {2, 2};
        const int offsets[] = {0, 8};
        const struct { const char* name; SceGxmVertexProgram** out; } vertex[] = {
            {"fullscreen_v", &post_.vp}, {"drunk_v", &post_.drunkVp},
            {"radial_v", &post_.radialVp}, {"blur_v", &post_.blurVp}};
        for (const auto& v : vertex)
            if (!buildVertexProgram(v.name, inputs, comps, offsets, 2, 16, v.out, error)) return false;
        if (!buildVertexProgram("vignette_v", inputs, comps, offsets, 1, 16, &post_.vignetteVp, error)) return false;
        post_.vK = uniform(program("vignette_v"), "u_k"); post_.vDark = uniform(program("vignette_f"), "u_dark");
        post_.dWave = uniform(program("drunk_v"), "u_wave"); post_.dSize = uniform(program("drunk_v"), "u_size");
        post_.rCenter = uniform(program("radial_v"), "u_center");
        post_.bOff = uniform(program("blur_v"), "u_off");
        const SceGxmProgram* tone = program("tone_f");
        const char* const curve[6] = {"u_p0", "u_p1", "u_p2", "u_p3", "u_p4", "u_p5"};
        for (int k = 0; k < 6; ++k) post_.tCurve[k] = uniform(tone, curve[k]);
        post_.tLens = uniform(tone, "u_lens");
        fragment("copy_f", "fullscreen_v", opaque, post_.copy);
        fragment("tone_f", "fullscreen_v", opaque, post_.tone);
        fragment("vignette_f", "vignette_v", fade, post_.vignette);
        fragment("drunk_f", "drunk_v", opaque, post_.drunk);
        fragment("radial_f", "radial_v", opaque, post_.radial);
        fragment("blur_f", "blur_v", opaque, post_.blur);
    }
    return ok;
}

// A colour target with its two texture descriptors. The surface keeps the rows of its render
// target (R059: a 540-row surface in a 544-row target showed black on the console).
bool GxmBackend::initTarget(ColorTarget& t, int w, int h, int surfaceH, SceGxmRenderTarget* render, const void* quad,
                            const char* name) {
    const int stride = int(alignUp<unsigned>(unsigned(w), 64));
    t.w = w; t.h = h; t.render = render; t.quad = quad; t.name = name;
    t.data = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                         SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                         4u * std::size_t(stride) * std::size_t(surfaceH), &t.uid, name);
    if (!t.data) return false;
    if (check("sceGxmColorSurfaceInit",
              sceGxmColorSurfaceInit(&t.surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                     SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                     unsigned(w), unsigned(surfaceH), unsigned(stride), t.data)) < 0) return false;
    return initTextureStruct(t.tex, t.data, w, h, false, false, stride * 4) &&
           initTextureStruct(t.smooth, t.data, w, h, true, false, stride * 4);
}

bool GxmBackend::initPipe() {
    // Context ring buffers (like the VitaSDK hello_gxm samples).
    hostMem_ = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    if (!hostMem_) return false;
    SceUID vdmUid = -1, vertUid = -1, fragUid = -1, fragUsseUid = -1;
    void* vdm = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, SCE_GXM_MEMORY_ATTRIB_READ,
                            SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, &vdmUid, "pv_vdm");
    void* vert = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, SCE_GXM_MEMORY_ATTRIB_READ,
                             SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, &vertUid, "pv_vring");
    void* frag = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, SCE_GXM_MEMORY_ATTRIB_READ,
                             SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, &fragUid, "pv_fring");
    unsigned int fragUsseOffset = 0;
    void* fragUsse = gpuUsseAllocMap(false, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE,
                                     &fragUsseUid, &fragUsseOffset, "pv_fusse");
    if (!vdm || !vert || !frag || !fragUsse) return false;
    SceGxmContextParams cp{};
    cp.hostMem = hostMem_;
    cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem = vdm;
    cp.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem = vert;
    cp.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem = frag;
    cp.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferMem = fragUsse;
    cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferOffset = fragUsseOffset;
    if (check("sceGxmCreateContext", sceGxmCreateContext(&cp, &ctx_)) < 0) return false;

    const struct { int w, h; SceGxmRenderTarget** out; } sizes[] = {
        {kWidth, kHeight, &renderTarget_}, {kWidth / 2, kHeight / 2, &halfTarget_}, {kWidth / 4, kHeight / 4, &quarterTarget_}};
    for (const auto& size : sizes) {
        SceGxmRenderTargetParams rtp{};
        rtp.flags = 0;
        rtp.width = std::uint16_t(size.w);
        rtp.height = std::uint16_t(size.h);
        rtp.scenesPerFrame = 8;
        rtp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rtp.multisampleLocations = 0;
        rtp.driverMemBlock = static_cast<SceUID>(-1);
        if (check("sceGxmCreateRenderTarget", sceGxmCreateRenderTarget(&rtp, size.out)) < 0) return false;
    }

    // Quads of the passes. R060: GXM pixel centres fall on integer window coordinates, so a quad
    // spanning the whole target maps pixel x to u = x/width, exactly on a texel boundary. Sample
    // ((x+0.5)/width) by moving the UV range by half a pixel of the target.
    constexpr int kQuadSizes[3][2] = {{kWidth, kContentHeight}, {kWidth / 2, kContentHeight / 2}, {kWidth / 4, kContentHeight / 4}};
    fullscreenVerts_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                                   3 * 6 * 4 * sizeof(float), &fullscreenVertsUid_, "pv_fsq");
    if (!fullscreenVerts_) return false;
    const void* quads[3];
    for (int k = 0; k < 3; ++k) {
        const float u0 = 0.5f / float(kQuadSizes[k][0]), v0 = 0.5f / float(kQuadSizes[k][1]);
        const float u1 = 1.0f + u0, v1 = 1.0f + v0;
        const float quad[6][4] = {
            {-1, 1, u0, v0}, {1, 1, u1, v0}, {-1, -1, u0, v1},
            {1, 1, u1, v0}, {1, -1, u1, v1}, {-1, -1, u0, v1},
        };
        float* at = static_cast<float*>(fullscreenVerts_) + 24 * k;
        std::memcpy(at, quad, sizeof(quad));
        quads[k] = at;
    }

    // Depth/stencil surface (S8D24: 4 bytes per sample).
    const unsigned dsW = alignUp<unsigned>(kWidth, SCE_GXM_TILE_SIZEX);
    const unsigned dsH = alignUp<unsigned>(kHeight, SCE_GXM_TILE_SIZEY);
    depthMem_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                            SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                            std::size_t(dsW) * dsH * 4, &depthUid_, "pv_depth");
    if (!depthMem_) return false;
    if (check("sceGxmDepthStencilSurfaceInit",
              sceGxmDepthStencilSurfaceInit(&depth_, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dsW,
                                            depthMem_, nullptr)) < 0)
        return false;
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&depth_, 1.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(&depth_, 0);

    // Display buffers (double buffering) and two offscreen color targets for post effects.
    for (int i = 0; i < 2; ++i) {
        disp_[i].data = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                    SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                    4u * kStride * kHeight, &disp_[i].uid, "pv_disp");
        if (!disp_[i].data) return false;
        if (check("sceGxmColorSurfaceInit",
                  sceGxmColorSurfaceInit(&disp_[i].surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                                         SCE_GXM_COLOR_SURFACE_LINEAR,
                                         SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                         SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kWidth, kHeight,
                                         kStride, disp_[i].data)) < 0) return false;
        if (check("sceGxmSyncObjectCreate", sceGxmSyncObjectCreate(&disp_[i].sync)) < 0) return false;
    }
    // R055: offscreen targets hold the 960x540 content canvas (same canvas as the CPU backend);
    // presentation centers it in the 960x544 display (2 black rows top and bottom).
    for (int i = 0; i < 2; ++i) {
        if (!initTarget(rt_[i], kWidth, kContentHeight, kHeight, renderTarget_, quads[0], i ? "rt1" : "rt0") ||
            !initTarget(half_[i], kWidth / 2, kContentHeight / 2, kHeight / 2, halfTarget_, quads[1], "half") ||
            !initTarget(quarter_[i], kWidth / 4, kContentHeight / 4, kHeight / 4, quarterTarget_, quads[2], "quarter"))
            return false;
    }
    if (!initTarget(cache_, kWidth, kContentHeight, kHeight, renderTarget_, quads[0], "cache") ||
        !initTarget(room_, kWidth, kContentHeight, kHeight, renderTarget_, quads[0], "room") ||
        !initTarget(small_, kWidth / 2, kContentHeight / 2, kHeight / 2, halfTarget_, quads[1], "small") ||
        !initTarget(graded_, kWidth, kContentHeight, kHeight, renderTarget_, quads[0], "graded") ||
        !initTarget(sharp_, kWidth, kContentHeight, kHeight, renderTarget_, quads[0], "sharp")) return false;
    backdropReady_ = false;

    // Shader patcher fixed memory blocks.
    patcherBuffer_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                 SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                 256 * 1024, &patcherBufferUid_, "pv_shbuf");
    patcherVertexUsse_ = gpuUsseAllocMap(true, 64 * 1024, &patcherVertexUsseUid_,
                                         &patcherVertexUsseOffset_, "pv_shvusse");
    patcherFragmentUsse_ = gpuUsseAllocMap(false, 64 * 1024, &patcherFragmentUsseUid_,
                                           &patcherFragmentUsseOffset_, "pv_shfusse");
    if (!patcherBuffer_ || !patcherVertexUsse_ || !patcherFragmentUsse_) return false;
    SceGxmShaderPatcherParams spp{};
    spp.userData = nullptr;
    spp.hostAllocCallback = patcherHostAlloc;
    spp.hostFreeCallback = patcherHostFree;
    spp.bufferAllocCallback = nullptr;
    spp.bufferFreeCallback = nullptr;
    spp.bufferMem = patcherBuffer_;
    spp.bufferMemSize = 256 * 1024;
    spp.vertexUsseAllocCallback = nullptr;
    spp.vertexUsseFreeCallback = nullptr;
    spp.vertexUsseMem = patcherVertexUsse_;
    spp.vertexUsseMemSize = 64 * 1024;
    spp.vertexUsseOffset = patcherVertexUsseOffset_;
    spp.fragmentUsseAllocCallback = nullptr;
    spp.fragmentUsseFreeCallback = nullptr;
    spp.fragmentUsseMem = patcherFragmentUsse_;
    spp.fragmentUsseMemSize = 64 * 1024;
    spp.fragmentUsseOffset = patcherFragmentUsseOffset_;
    if (check("sceGxmShaderPatcherCreate", sceGxmShaderPatcherCreate(&spp, &patcher_)) < 0)
        return false;

    // Static GPU buffers: sequential U16 indices, clear quad (NDC), fullscreen quad, 1x1 white.
    seqIndices_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                              65536 * sizeof(std::uint16_t), &seqIndicesUid_, "pv_idx");
    if (!seqIndices_) return false;
    auto* idx = static_cast<std::uint16_t*>(seqIndices_);
    for (unsigned i = 0; i < 65536; ++i) idx[i] = static_cast<std::uint16_t>(i);

    clearNdc_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                            6 * 2 * sizeof(float), &clearNdcUid_, "pv_clrq");
    if (!clearNdc_) return false;
    {
        const float quad[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
        std::memcpy(clearNdc_, quad, sizeof(quad));
    }
    {
        constexpr int columns = kWidth / 16, rows = 34;
        const float du = 0.5f / float(kWidth), dv = 0.5f / float(kContentHeight);
        std::vector<float> grid;
        grid.reserve(std::size_t(columns) * rows * 24);
        for (int y = 0; y < rows; ++y) for (int x = 0; x < columns; ++x)
            for (const auto& c : {std::pair<int, int>{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}}) {
                const float u = float(x + c.first) / float(columns), v = float(y + c.second) / float(rows);
                grid.insert(grid.end(), {u * 2 - 1, 1 - v * 2, u + du, v + dv});
            }
        SceUID uid = -1;
        gridVerts_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                                 grid.size() * sizeof(float), &uid, "pv_grid");
        if (!gridVerts_) return false;
        std::memcpy(gridVerts_, grid.data(), grid.size() * sizeof(float));
        gridCount_ = unsigned(grid.size() / 4);
    }
    // R055: 960x540 presentation quad centered in the 960x544 display (2 black rows bars).
    displayVerts_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                                6 * 4 * sizeof(float), &displayVertsUid_, "pv_dsq");
    if (!displayVerts_) return false;
    {
        // R060: destination rows 2..541, source texel centres (row-2+0.5)/540. With GXM
        // integer pixel centres the quad edges sit at window rows 2 and 542 (540 rows).
        const float yTop = 1.0f - 2.0f * 2.0f / float(kHeight);
        const float yBot = 1.0f - 2.0f * float(2 + kContentHeight) / float(kHeight);
        const float u0 = 0.5f / float(kWidth), u1 = 1.0f + u0;
        const float v0 = 0.5f / float(kContentHeight), v1 = 1.0f + v0;
        const float quad[6][4] = {
            {-1, yTop, u0, v0}, {1, yTop, u1, v0}, {-1, yBot, u0, v1},
            {1, yTop, u1, v0}, {1, yBot, u1, v1}, {-1, yBot, u0, v1},
        };
        std::memcpy(displayVerts_, quad, sizeof(quad));
    }
    // R052: 8x8 white texture (1x1 can hit minimum-dimension/alignment corner cases).
    whiteTexData_ = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                                4096, &whiteTexUid_, "pv_white");
    if (!whiteTexData_) return false;
    std::memset(whiteTexData_, 255, 2048);
    if (!initTextureStruct(whiteTex_, whiteTexData_, 8, 8, false, false)) return false;
    // R093: in place of a picture that got no memory: nothing, not a white sheet.
    void* clear = static_cast<std::uint8_t*>(whiteTexData_) + 2048;
    std::memset(clear, 0, 2048);
    if (!initTextureStruct(clearTex_, clear, 8, 8, false, false)) return false;

    // Dynamic vertex buffers (two frames in flight).
    for (int i = 0; i < 2; ++i) {
        dynSize_[i] = 4 * 1024 * 1024;
        dynMem_[i] = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                 SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
                                 dynSize_[i], &dynUid_[i], "pv_dyn");
        if (!dynMem_[i]) return false;
    }
    return true;
}

bool GxmBackend::init(std::string* error) {
    logFile_ = std::fopen("ux0:data/PukeyVita/gxm.log", "wb");
    if (std::FILE* pf = std::fopen("ux0:data/PukeyVita/perf.txt", "rb")) {
        std::fclose(pf);
        perfOn_ = true;
        perfFile_ = std::fopen("ux0:data/PukeyVita/gxmt.log", "wb");
    }
    initPhase_ = true;
    auto fail = [&](const std::string& msg) {
        if (logFile_) {
            std::fprintf(logFile_, "startGxm: failed: %s\n", msg.c_str());
            std::fflush(logFile_);
        }
        if (error) *error = msg;
        cleanup();
        return false;
    };
    compilerModule_ = sceKernelLoadStartModule("ur0:data/libshacccg.suprx", 0, nullptr, 0, nullptr, nullptr);
    compilerLoaded_ = compilerModule_ >= 0;
    if (compilerLoaded_) {
        sceShaccCgSetDefaultAllocator(shacMalloc, shacFree);
        sceShaccCgInitializeCallbackList(&callbacks_, SCE_SHACCCG_TRIVIAL);
        callbacks_.openFile = shacOpenFile;
    }
    SceGxmInitializeParams ip{};
    ip.flags = 0;
    ip.displayQueueMaxPendingCount = 1;
    ip.displayQueueCallback = displayQueueCallback;
    ip.displayQueueCallbackDataSize = sizeof(DisplayQueueData);
    ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    if (check("sceGxmInitialize", sceGxmInitialize(&ip)) < 0) {
        if (error) *error = "sceGxmInitialize failed";
        compilerLoaded_ = false;
        if (compilerModule_ >= 0) sceKernelStopUnloadModule(compilerModule_, 0, nullptr, 0, nullptr, nullptr);
        if (logFile_) {
            std::fprintf(logFile_, "startGxm: failed: sceGxmInitialize\n");
            std::fflush(logFile_);
            std::fclose(logFile_);
            logFile_ = nullptr;
        }
        return false;
    }
    gxmInitialized_ = true;
    if (!initPipe()) return fail("GXM pipe initialization failed");
    for (const ShaderDesc& desc : kShaderDescs)
        if (!loadShader(desc.name, desc.profile, desc.source, error)) return fail(error ? *error : "shader load failed");
    if (!buildPipelines(error)) return fail(error ? *error : "shader pipeline failed");
    initPhase_ = false;
    if (logFile_) {
        std::fprintf(logFile_, "safe flags=0x%x (nopost=%d no3d=%d notex=%d)\n", gSafeFlags,
                     (gSafeFlags & GxmSafeNoPost) != 0, (gSafeFlags & GxmSafeNo3d) != 0,
                     (gSafeFlags & GxmSafeNoTex) != 0);
        std::fprintf(logFile_,
                     "surfaces: display0=%p display1=%p rt0=%p rt1=%p depth=%p size=%dx%d"
                     " stride=%d srcDepthStride=%u depthSize=%ux%u\n",
                     disp_[0].data, disp_[1].data, rt_[0].data, rt_[1].data, depthMem_,
                     kWidth, kHeight, kStride,
                     alignUp<unsigned>(kWidth, SCE_GXM_TILE_SIZEX),
                     alignUp<unsigned>(kWidth, SCE_GXM_TILE_SIZEX),
                     alignUp<unsigned>(kHeight, SCE_GXM_TILE_SIZEY));
        std::fprintf(logFile_, "startGxm: ok\n");
        std::fflush(logFile_);
    }
    return true;
}

void GxmBackend::processPendingFrees() {
    if (pendingFreeTex_.empty() && pendingFreeMesh_.empty()) return;
    if (ctx_) sceGxmFinish(ctx_);
    for (auto& p : pendingFreeTex_) {
        for (int s = 0; s < p.slots; ++s) if (p.uid[s] >= 0) freeBlock(p.uid[s]);
    }
    pendingFreeTex_.clear();
    for (auto& p : pendingFreeMesh_) if (p.second >= 0) freeBlock(p.second);
    pendingFreeMesh_.clear();
}

void GxmBackend::dropTexture(std::map<std::uint64_t, std::unique_ptr<CachedTexture>>::iterator it) {
    CachedTexture* e = it->second.get();
    PendingFree pf{};
    pf.slots = e->slots;
    pf.vram = e->vram;
    pf.bytes = e->bytes;
    for (int s = 0; s < 2; ++s) { pf.data[s] = e->data[s]; pf.uid[s] = e->uid[s]; }
    (e->vram ? vramBytes_ : textureBytes_) -= e->bytes;
    pendingFreeTex_.push_back(pf);
    textures_.erase(it);
}

void GxmBackend::evictTextures(std::size_t need, bool vram) {
    // CDRAM also holds the render targets (about 16 MB) and the video decoder.
    std::size_t limit = vram ? 40ull * 1024 * 1024 : 24ull * 1024 * 1024;
    std::size_t& bytes = vram ? vramBytes_ : textureBytes_;
    // R085: less than that when the console has less. What is dropped here comes back a few frames
    // later, so some room stays; a picture without memory would be drawn white.
    constexpr std::size_t kRoom = 6u * 1024 * 1024;
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0) {
        const int left = vram ? info.size_cdram : info.size_user;
        std::size_t coming = 0;             // dropped already, not given back yet
        for (const PendingFree& p : pendingFreeTex_) if (p.vram == vram) coming += p.bytes;
        const std::size_t room = std::size_t(std::max(left, 0)) + coming;
        if (room < need + kRoom) limit = std::min(limit, bytes + room > kRoom ? bytes + room - kRoom : 0);
    }
    while (bytes + need > limit) {
        auto best = textures_.end();
        for (auto it = textures_.begin(); it != textures_.end(); ++it) {
            if (it->second->vram != vram || it->second->usedFrame == frameId_) continue;
            if (best == textures_.end() || it->second->lastUse < best->second->lastUse) best = it;
        }
        if (best == textures_.end()) break;
        dropTexture(best);
    }
    publishCaches();
}

// Place of a glyph bitmap in the atlas; false: draw it with a texture of its own.
bool GxmBackend::atlasGlyph(const gfx::TextureRef& ref, SceGxmTexture& tex, float& u0, float& v0, float& du, float& dv) {
    if ((gSafeFlags & GxmSafeNoTex) || !ref.key || ref.dynamic || ref.w > kAtlasGlyph || ref.h > kAtlasGlyph) return false;
    auto found = atlasGlyphs_.find(ref.key);
    if (found == atlasGlyphs_.end()) {
        // Shelves: rows of the page, each as tall as its tallest glyph; one empty pixel between.
        int page = -1;
        auto fits = [&](AtlasPage& p) {
            if (p.x + ref.w + 1 <= kAtlasSize && p.y + std::max(p.shelf, ref.h + 1) <= kAtlasSize) return true;
            if (p.y + p.shelf + ref.h + 1 > kAtlasSize) return false;
            p.y += p.shelf; p.x = 0; p.shelf = 0;
            return true;
        };
        for (int k = 0; k < kAtlasPages && page < 0; ++k) {
            AtlasPage& p = atlas_[k];
            if (!p.data) {
                p.data = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, SCE_GXM_MEMORY_ATTRIB_READ,
                                     std::size_t(kAtlasSize) * kAtlasSize * 4, &p.uid, "pv_glyphs");
                if (!p.data) return false;
                if (!initTextureStruct(p.tex, p.data, kAtlasSize, kAtlasSize, false, false, kAtlasSize * 4)) {
                    freeBlock(p.uid); p = AtlasPage{};
                    return false;
                }
            }
            if (fits(p)) page = k;
        }
        if (page < 0) {
            // Every page is full: start the longest unused one again. The GPU may still read
            // the pages of the two latest frames.
            for (int k = 0; k < kAtlasPages; ++k)
                if (atlas_[k].usedFrame < frameId_ - 2 && (page < 0 || atlas_[k].usedFrame < atlas_[page].usedFrame)) page = k;
            if (page < 0) return false;
            atlas_[page].x = atlas_[page].y = atlas_[page].shelf = 0;
            for (auto it = atlasGlyphs_.begin(); it != atlasGlyphs_.end();) {
                if (it->second.page == page) it = atlasGlyphs_.erase(it); else ++it;
            }
        }
        AtlasPage& p = atlas_[page];
        AtlasGlyph place;
        place.page = page;
        place.x = std::uint16_t(p.x);
        place.y = std::uint16_t(p.y);
        for (int y = 0; y < ref.h; ++y)
            std::memcpy(static_cast<std::uint8_t*>(p.data) + (std::size_t(p.y + y) * kAtlasSize + p.x) * 4,
                        ref.pixels + std::size_t(y) * ref.w * 4, std::size_t(ref.w) * 4);
        p.x += ref.w + 1;
        p.shelf = std::max(p.shelf, ref.h + 1);
        found = atlasGlyphs_.emplace(ref.key, place).first;
    }
    AtlasPage& p = atlas_[found->second.page];
    p.usedFrame = frameId_;
    tex = p.tex;
    constexpr float unit = 1.0f / float(kAtlasSize);
    u0 = found->second.x * unit; v0 = found->second.y * unit;
    du = ref.w * unit; dv = ref.h * unit;
    return true;
}
bool GxmBackend::resolveTexture(const gfx::TextureRef& ref, SceGxmTexture& out) {
    if ((gSafeFlags & GxmSafeNoTex) || !ref.pixels || ref.w <= 0 || ref.h <= 0 || ref.key == 0) {
        out = whiteTex_;
        return true;
    }
    // R074: hardware video frames live in memory mapped for GXM and written by sceAvcdec;
    // sample them in place instead of copying into a new GPU texture.
    std::uint32_t externalStride = 0;
    if (pv::video::externalFrameTexture(ref.pixels, &externalStride)) {
        if (usedExternal_.end() == std::find(usedExternal_.begin(), usedExternal_.end(), ref.key))
            usedExternal_.push_back(ref.key);
        ExternalTexture& e = externalTextures_[ref.key];
        const bool changed = !e.valid || e.data != ref.pixels || e.w != ref.w || e.h != ref.h ||
                             e.stride != externalStride || e.bilinear != ref.bilinear ||
                             e.wrap != ref.wrap;
        if (changed) {
            if (!initTextureStruct(e.tex, const_cast<std::uint8_t*>(ref.pixels), ref.w, ref.h,
                                   ref.bilinear, ref.wrap, int(externalStride))) {
                e.valid = false;
                out = whiteTex_;
                return true;
            }
            e.data = ref.pixels;
            e.w = ref.w;
            e.h = ref.h;
            e.stride = externalStride;
            e.bilinear = ref.bilinear;
            e.wrap = ref.wrap;
            e.valid = true;
        }
        out = e.tex;
        return true;
    }
    if (ref.w > 4096 || ref.h > 4096) {
        if (logFile_ && (logFrames_ < 2 || initPhase_)) {
            std::fprintf(logFile_, "frame %u texture skip key=0x%llx %dx%d: size out of range\n",
                         logFrames_, static_cast<unsigned long long>(ref.key), ref.w, ref.h);
            std::fflush(logFile_);
        }
        out = whiteTex_;
        return true;
    }

    // R052: packed DXT1/DXT5 textures are decoded to RGBA8 on the CPU. GXM UBC1/UBC3
    // require a power-of-two swizzled layout, not LINEAR_STRIDED, so the R040 path produced
    // invalid texture descriptors and crashed the GPU once R050 made textures visible.
    pv::io::PackedTexture packed;
    const bool isPacked = pv::io::packedTexture(ref.pixels, packed) &&
                          int(packed.width) == ref.w && int(packed.height) == ref.h;
    const bool dynamic = ref.dynamic && !isPacked;
    const unsigned strideBytes = textureRowBytes(ref.w);
    const std::size_t one = std::size_t(strideBytes) * std::size_t(ref.h);
    auto it = textures_.find(ref.key);
    if (it != textures_.end()) {
        CachedTexture* e = it->second.get();
        if (e->w != ref.w || e->h != ref.h || e->format != 0) {
            dropTexture(it);
            publishCaches();
        } else {
            e->lastUse = ++useClock_;
            e->usedFrame = frameId_;
            if (dynamic && e->uploadedFrame != frameId_ && !(ref.revision && ref.revision == e->revision)) {
                pv::watchdog::Scope uploadScope("gxm/upload");
                const int next = e->slots > 1 ? (e->cur + 1) % e->slots : 0;
                copyTextureRows(e->data[next], ref.pixels, ref.w, ref.h, strideBytes);
                e->cur = next;
                e->uploadedFrame = frameId_;
                e->revision = ref.revision;
                e->src = ref.pixels;
            }
            e->dynamic = e->dynamic || dynamic;
            // R069: reuse the SceGxmTexture descriptor built at upload instead of re-running
            // InitLinearStrided/Validate for every cached texture on every draw.
            if (e->bilinear != ref.bilinear || e->wrap != ref.wrap) {
                e->bilinear = ref.bilinear;
                e->wrap = ref.wrap;
                bool ok = true;
                for (int s = 0; s < e->slots; ++s)
                    if (!initTextureStruct(e->tex[s], e->data[s], ref.w, ref.h, e->bilinear, e->wrap,
                                           int(strideBytes))) { ok = false; break; }
                if (!ok) {
                    if (logFile_ && logFrames_ < 2) {
                        char line[160];
                        const int n = std::snprintf(line, sizeof(line),
                                                    "frame %u texture invalid key=0x%llx %dx%d\n",
                                                    logFrames_, static_cast<unsigned long long>(ref.key),
                                                    ref.w, ref.h);
                        appendLog(line, n);
                    }
                    out = whiteTex_;
                    return true;
                }
            }
            out = e->tex[e->cur];
            return true;
        }
    }
    std::vector<std::uint8_t> decoded;
    const std::uint8_t* pixels = ref.pixels;
    if (isPacked) {
        decoded.resize(std::size_t(ref.w) * std::size_t(ref.h) * 4);
        const char* fmt = packed.format == 1 ? "PF_DXT1" : packed.format == 3 ? "PF_DXT5" : nullptr;
        if (!fmt || !pv::io::decode(fmt, packed.data, packed.bytes, unsigned(ref.w), unsigned(ref.h),
                                    decoded.data())) {
            if (logFile_) {
                std::fprintf(logFile_, "frame %u texture decode failed key=0x%llx %dx%d packedFmt=%u\n",
                             logFrames_, static_cast<unsigned long long>(ref.key), ref.w, ref.h,
                             unsigned(packed.format));
                std::fflush(logFile_);
            }
            out = whiteTex_;
            return true;
        }
        pixels = decoded.data();
    }
    const auto uploadStart = perfOn_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    pv::watchdog::Scope uploadScope("gxm/upload");
    const int slots = dynamic ? 2 : 1;
    bool vram = one >= kVramTexture;
    auto blockBytes = [&] { return (vram ? alignUp<std::size_t>(one, kVramGranule) : alignUp<std::size_t>(one, 4096)) * std::size_t(slots); };
    evictTextures(blockBytes(), vram);
    std::unique_ptr<CachedTexture> e(new CachedTexture());
    e->usedFrame = frameId_;
    e->w = ref.w; e->h = ref.h; e->slots = slots; e->cur = 0;
    e->lastUse = ++useClock_; e->src = ref.pixels; e->dynamic = dynamic; e->format = 0;
    e->bilinear = ref.bilinear; e->wrap = ref.wrap;
    e->uploadedFrame = dynamic ? frameId_ : -1;
    e->revision = ref.revision;
    bool ok = true;
    for (int s = 0; s < slots; ++s) {
        if (vram) {
            e->data[s] = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, SCE_GXM_MEMORY_ATTRIB_READ,
                                     one, &e->uid[s], "pv_texv");
            if (!e->data[s] && s == 0) { vram = false; evictTextures(blockBytes(), false); }   // CDRAM is full
        }
        if (!vram)
            e->data[s] = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                                     one, &e->uid[s], "pv_tex");
        if (!e->data[s]) { ok = false; break; }
        if (s == 0) copyTextureRows(e->data[s], pixels, ref.w, ref.h, strideBytes);
        if (!initTextureStruct(e->tex[s], e->data[s], ref.w, ref.h, ref.bilinear, ref.wrap,
                               int(strideBytes))) {
            ok = false;
            break;
        }
    }
    if (!ok) {
        for (int s = 0; s < slots; ++s) if (e->uid[s] >= 0) { freeBlock(e->uid[s]); e->uid[s] = -1; }
        if (logFile_ && logFrames_ < 2) {
            std::fprintf(logFile_, "frame %u texture upload failed key=0x%llx %dx%d\n",
                         logFrames_, static_cast<unsigned long long>(ref.key), ref.w, ref.h);
            std::fflush(logFile_);
        }
        out = clearTex_;
        return true;
    }
    e->vram = vram;
    e->bytes = blockBytes();
    const std::size_t uploadedBytes = e->bytes;
    (vram ? vramBytes_ : textureBytes_) += uploadedBytes;
    out = e->tex[0];
    textures_.emplace(ref.key, std::move(e));
    publishCaches();
    if (perfOn_) {
        ++perfUploads_;
        perfUploadBytes_ += uploadedBytes;
        perfUploadNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - uploadStart).count();
    }
    return true;
}

bool GxmBackend::meshFor(const pv::io::StaticMeshData& mesh, int meshKey, CachedMesh** out) {
    if (meshKey < 0) return false;
    if (std::find(usedMeshes_.begin(), usedMeshes_.end(), meshKey) == usedMeshes_.end())
        usedMeshes_.push_back(meshKey);
    auto it = meshes_.find(meshKey);
    if (it != meshes_.end()) {
        CachedMesh& m = it->second;
        if (m.src == &mesh && m.srcIndices == mesh.indices.size() && m.vertexCount == mesh.indices.size()) {
            m.lastUse = ++useClock_;
            *out = &m;
            return true;
        }
        pendingFreeMesh_.emplace_back(m.verts, m.uid);
        meshBytes_ -= m.bytes;
        meshes_.erase(it);
        publishCaches();
    }
    constexpr std::size_t kLimit = 32ull * 1024 * 1024;
    // R081: every vertex once, with the mean normal of its triangles (the cooked mesh repeats the
    // vertices of hard edges, so those stay hard). Before, each triangle had three of its own: the
    // room asked the GPU for 25 MB of vertices per frame.
    std::vector<SceneVertex>& verts = meshVerts_;
    std::vector<std::uint16_t>& idx = meshIndices_;
    std::vector<MeshPart> parts;
    const std::size_t total = mesh.indices.size() - mesh.indices.size() % 3, sourceVerts = mesh.positions.size() / 3;
    meshNormals_.assign(sourceVerts * 3, 0.0f);
    for (std::size_t i = 0; i < total; i += 3) {
        const std::uint32_t* const ids = &mesh.indices[i];
        const float* p0 = &mesh.positions[3 * std::size_t(ids[0])];
        const float* p1 = &mesh.positions[3 * std::size_t(ids[1])];
        const float* p2 = &mesh.positions[3 * std::size_t(ids[2])];
        const float ax = p1[0] - p0[0], ay = p1[1] - p0[1], az = p1[2] - p0[2];
        const float bx = p2[0] - p0[0], by = p2[1] - p0[1], bz = p2[2] - p0[2];
        const float n[3] = {ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx};   // twice the area
        for (int k = 0; k < 3; ++k) for (int c = 0; c < 3; ++c) meshNormals_[3 * std::size_t(ids[k]) + std::size_t(c)] += n[c];
    }
    auto vertexOf = [&](std::uint32_t vi) {
        SceneVertex v;
        v.x = mesh.positions[3 * std::size_t(vi)];
        v.y = mesh.positions[3 * std::size_t(vi) + 1];
        v.z = mesh.positions[3 * std::size_t(vi) + 2];
        const bool uv = mesh.uvs.size() > 2 * std::size_t(vi) + 1;
        v.u = uv ? mesh.uvs[2 * std::size_t(vi)] : 0;
        v.v = uv ? mesh.uvs[2 * std::size_t(vi) + 1] : 0;
        const float* n = &meshNormals_[3 * std::size_t(vi)];
        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (length > 1e-12f) { v.nx = n[0] / length; v.ny = n[1] / length; v.nz = n[2] / length; }
        else { v.nx = v.ny = 0; v.nz = 1; }
        return v;
    };
    verts.clear();
    idx.resize(total);
    if (sourceVerts <= 65536) {
        verts.reserve(sourceVerts);
        for (std::size_t v = 0; v < sourceVerts; ++v) verts.push_back(vertexOf(std::uint32_t(v)));
        for (std::size_t i = 0; i < total; ++i) idx[i] = std::uint16_t(mesh.indices[i]);
        parts.push_back({0, std::uint32_t(total), 0});
    } else {
        std::vector<std::uint32_t> place(sourceVerts, ~0u);
        MeshPart part;
        for (std::size_t i = 0; i < total; i += 3) {
            if (verts.size() - part.base > 65536 - 3) {
                part.count = std::uint32_t(i) - part.first;
                parts.push_back(part);
                part = {std::uint32_t(i), 0, std::uint32_t(verts.size())};
            }
            for (int k = 0; k < 3; ++k) {
                const std::uint32_t vi = mesh.indices[i + std::size_t(k)];
                if (place[vi] == ~0u || place[vi] < part.base) { place[vi] = std::uint32_t(verts.size()); verts.push_back(vertexOf(vi)); }
                idx[i + std::size_t(k)] = std::uint16_t(place[vi] - part.base);
            }
        }
        part.count = std::uint32_t(total) - part.first;
        parts.push_back(part);
    }
    const std::size_t vertexBytes = verts.size() * sizeof(SceneVertex);
    const std::size_t need = vertexBytes + idx.size() * sizeof(std::uint16_t);
    while (meshBytes_ + need > kLimit && !meshes_.empty()) {
        auto best = meshes_.end();
        for (auto mit = meshes_.begin(); mit != meshes_.end(); ++mit) {
            if (std::find(usedMeshes_.begin(), usedMeshes_.end(), mit->first) != usedMeshes_.end()) continue;
            if (best == meshes_.end() || mit->second.lastUse < best->second.lastUse) best = mit;
        }
        if (best == meshes_.end()) break;
        pendingFreeMesh_.emplace_back(best->second.verts, best->second.uid);
        meshBytes_ -= best->second.bytes;
        meshes_.erase(best);
    }
    publishCaches();
    CachedMesh m;
    m.uid = -1;
    m.vertexCount = static_cast<std::uint32_t>(mesh.indices.size());
    m.bytes = need;
    m.lastUse = ++useClock_;
    m.src = &mesh;
    m.srcIndices = mesh.indices.size();
    if (need > 0) {
        m.verts = gpuAllocMap(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_MEMORY_ATTRIB_READ,
                              need, &m.uid, "pv_mesh");
        if (!m.verts) return false;
        std::memcpy(m.verts, verts.data(), vertexBytes);
        std::memcpy(static_cast<char*>(m.verts) + vertexBytes, idx.data(), idx.size() * sizeof(std::uint16_t));
        m.indices = reinterpret_cast<const std::uint16_t*>(static_cast<char*>(m.verts) + vertexBytes);
        m.parts = std::move(parts);
        meshBytes_ += need;
    }
    auto ins = meshes_.emplace(meshKey, m);
    *out = &ins.first->second;
    publishCaches();
    return true;
}

// Reserve the default uniform buffer ONCE per draw and stage, then write every parameter
// into that same buffer. Reserving again per parameter drops the earlier parameters (R050).
void GxmBackend::setVp(const SceGxmVertexProgram* vp) {
    flushUi();
    if (vp == curVp_) return;
    curVp_ = vp;
    curVuCount_ = 0;
    sceGxmSetVertexProgram(ctx_, vp);
}
void GxmBackend::setFp(const SceGxmFragmentProgram* fp) {
    flushUi();
    if (fp == curFp_) return;
    curFp_ = fp;
    curFuCount_ = 0;
    sceGxmSetFragmentProgram(ctx_, fp);
}
void GxmBackend::setCull(SceGxmCullMode mode) {
    flushUi();
    if (int(mode) == curCull_) return;
    curCull_ = int(mode);
    sceGxmSetCullMode(ctx_, mode);
}
// A default uniform buffer stays bound until its program changes or another one is reserved, so
// a draw with the same values as the previous one does not reserve and fill it again.
void GxmBackend::setVertexUniforms(const Uniform* us, int count) {
    if (count <= 0) return;
    bool same = count == curVuCount_;
    for (int i = 0; same && i < count; ++i) same = !std::memcmp(curVu_[i], us[i].v, sizeof(curVu_[i]));
    if (same) return;
    curVuCount_ = 0;
    void* buffer = nullptr;
    if (check("sceGxmReserveVertexDefaultUniformBuffer",
              sceGxmReserveVertexDefaultUniformBuffer(ctx_, &buffer)) < 0 || !buffer) return;
    for (int i = 0; i < count; ++i)
        if (us[i].p) sceGxmSetUniformDataF(buffer, us[i].p, 0, 4, us[i].v);
    if (count > 8) return;
    for (int i = 0; i < count; ++i) std::memcpy(curVu_[i], us[i].v, sizeof(curVu_[i]));
    curVuCount_ = count;
}
void GxmBackend::setFragmentUniforms(const Uniform* us, int count) {
    if (count <= 0) return;
    bool same = count == curFuCount_;
    for (int i = 0; same && i < count; ++i) same = !std::memcmp(curFu_[i], us[i].v, sizeof(curFu_[i]));
    if (same) return;
    curFuCount_ = 0;
    void* buffer = nullptr;
    if (check("sceGxmReserveFragmentDefaultUniformBuffer",
              sceGxmReserveFragmentDefaultUniformBuffer(ctx_, &buffer)) < 0 || !buffer) return;
    for (int i = 0; i < count; ++i)
        if (us[i].p) sceGxmSetUniformDataF(buffer, us[i].p, 0, 4, us[i].v);
    if (count > 8) return;
    for (int i = 0; i < count; ++i) std::memcpy(curFu_[i], us[i].v, sizeof(curFu_[i]));
    curFuCount_ = count;
}
void GxmBackend::bindFragmentTexture(unsigned index, const SceGxmTexture& tex) {
    if (index == 0) {
        if (curTexValid_ && !std::memcmp(&curTex_, &tex, sizeof(tex))) return;
        curTex_ = tex;
        curTexValid_ = true;
    }
    check("sceGxmSetFragmentTexture", sceGxmSetFragmentTexture(ctx_, index, &tex));
}
void GxmBackend::setDepth(bool test, bool write) {
    flushUi();
    const int state = (test ? 2 : 0) | (write ? 1 : 0);
    if (state == curDepth_) return;
    curDepth_ = state;
    sceGxmSetFrontDepthFunc(ctx_, test ? SCE_GXM_DEPTH_FUNC_LESS : SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx_, write ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
}
// Draws the collected UI quads: all of them share the state set by the first one.
void GxmBackend::flushUi() {
    if (!uiCount_) return;
    const unsigned count = uiCount_;
    uiCount_ = 0;                       // first: the draw below must not come back here
    drawKind_ = "ui";
    drawStream_ = uiStream_;
    drawTex_ = uiKey_.tex;
    drawUsesTex_ = true;
    sceGxmSetVertexStream(ctx_, 0, uiStream_);
    drawIndices(count);
}
bool GxmBackend::beginScene(SceGxmColorSurface* color, SceGxmSyncObject* sync, bool depthAttached) {
    targetName_ = "unknown";
    targetData_ = nullptr;
    targetW_ = kWidth;
    targetH_ = kHeight;
    SceGxmRenderTarget* render = renderTarget_;
    for (int i = 0; i < 2; ++i)
        if (color == &disp_[i].surf) { targetName_ = i ? "disp1" : "disp0"; targetData_ = disp_[i].data; }
    for (const ColorTarget* t : {&rt_[0], &rt_[1], &cache_, &room_, &small_, &graded_, &sharp_, &half_[0], &half_[1], &quarter_[0], &quarter_[1]})
        if (color == &t->surf) { targetName_ = t->name; targetData_ = t->data; targetW_ = t->w; targetH_ = t->h; render = t->render; }
    SceGxmDepthStencilSurface disabled{};
    SceGxmDepthStencilSurface* ds = nullptr;
    if (depthAttached) ds = &depth_;
    else { sceGxmDepthStencilSurfaceInitDisabled(&disabled); ds = &disabled; }
    if (check("sceGxmBeginScene",
              sceGxmBeginScene(ctx_, 0, render, nullptr, nullptr, sync, color, ds)) < 0)
        return false;
    curVp_ = nullptr; curFp_ = nullptr;
    curCull_ = curDepth_ = -1;
    curTexValid_ = false;
    curVuCount_ = curFuCount_ = 0;
    sceGxmSetDefaultRegionClipAndViewport(ctx_, unsigned(targetW_), unsigned(targetH_));
    sceGxmSetViewportEnable(ctx_, SCE_GXM_VIEWPORT_ENABLED);
    setCull(SCE_GXM_CULL_NONE);
    sceGxmSetTwoSidedEnable(ctx_, SCE_GXM_TWO_SIDED_DISABLED);
    sceGxmSetFrontStencilFunc(ctx_, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0);
    sceGxmSetFrontDepthBias(ctx_, 0, 0);
    return true;
}
void GxmBackend::endScene() {
    flushUi();
    check("sceGxmEndScene", sceGxmEndScene(ctx_, nullptr, nullptr));
    if (probing_) probe(targetName_);
}
// GPU time of one frame, scene by scene: every scene is finished before the next one starts.
void GxmBackend::probe(const char* name) {
    const long long written = pv::watchdog::detail::nowNs();
    sceGxmFinish(ctx_);
    const long long now = pv::watchdog::detail::nowNs();
    int k = 0;
    while (k < probeCount_ && std::strcmp(probes_[k].name, name)) ++k;
    if (k == probeCount_ && k < int(std::size(probes_))) probes_[probeCount_++] = {name, 0, 0};
    if (k < probeCount_) { probes_[k].ns += now - probeAt_; probes_[k].cpu += written - probeAt_; }
    probeAt_ = now;
}
void GxmBackend::probeBegin(bool force) {
    const long long now = pv::watchdog::detail::nowNs();
    probing_ = force || now >= probeNext_;
    if (!probing_) return;
    probeNext_ = now + 10000000000ll;
    probeCount_ = 0;
    sceGxmFinish(ctx_);                 // the previous frame is not part of this one
    probeAt_ = pv::watchdog::detail::nowNs();
}
void GxmBackend::probeEnd() {
    if (!probing_) return;
    probing_ = false;
    char part[96];
    long long total = 0;
    std::string line;
    for (int k = 0; k < probeCount_; ++k) {
        total += probes_[k].ns;
        std::snprintf(part, sizeof(part), " %s=%.1f(cpu %.1f)", probes_[k].name, double(probes_[k].ns) / 1e6, double(probes_[k].cpu) / 1e6);
        line += part;
    }
    std::snprintf(part, sizeof(part), "gpu frame=%d ms=%.1f draws=%u triangles=%u:", frameId_, double(total) / 1e6,
                  frameDraws_, frameTris_);
    pv::vlog::post("perf.log", part + line);
}
void GxmBackend::drawIndices(unsigned count) {
    ++frameDraws_;
    frameTris_ += count / 3;
    check("sceGxmDraw",
          sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                     seqIndices_, count));
    logDrawLine(drawStream_, count);
}
void GxmBackend::drawChunks(const void* base, unsigned count, unsigned stride) {
    const char* p = static_cast<const char*>(base);
    while (count > 0) {
        unsigned chunk = std::min<unsigned>(count, 65535u);
        chunk -= chunk % 3;
        if (chunk == 0) break;
        drawStream_ = p;
        sceGxmSetVertexStream(ctx_, 0, p);
        drawIndices(chunk);
        p += std::size_t(chunk) * stride;
        count -= chunk;
    }
}
void GxmBackend::drawMesh(const CachedMesh& m, unsigned first, unsigned count) {
    const unsigned end = first + count - count % 3;
    for (const MeshPart& part : m.parts) {
        const unsigned from = std::max(first, part.first), to = std::min(end, part.first + part.count);
        if (from >= to) continue;
        drawStream_ = static_cast<const SceneVertex*>(m.verts) + part.base;
        sceGxmSetVertexStream(ctx_, 0, drawStream_);
        ++frameDraws_;
        frameTris_ += (to - from) / 3;
        check("sceGxmDraw", sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, m.indices + from, to - from));
        logDrawLine(drawStream_, to - from);
    }
}
void* GxmBackend::dynAlloc(std::size_t bytes) {
    if (bytes > dynSize_[dynCur_]) return nullptr;
    bytes = alignUp<std::size_t>(bytes, 16);
    if (dynOffset_ + bytes > dynSize_[dynCur_]) {
        if (logFile_ && logFrames_ < 2) {
            std::fprintf(logFile_, "frame %u error dynAlloc overflow need=%zu used=%zu size=%zu\n",
                         logFrames_, bytes, dynOffset_, dynSize_[dynCur_]);
            std::fflush(logFile_);
        }
        return nullptr;
    }
    void* p = static_cast<char*>(dynMem_[dynCur_]) + dynOffset_;
    dynOffset_ += bytes;
    return p;
}

void GxmBackend::drawClear(const gfx::Command& cmd, bool depthAttached) {
    setVp(clear_.vp);
    setFp(clear_.fp);
    const Uniform uColor = makeUniform(clear_.uColor,
                                       cmd.clearColor[0] / 255.0f, cmd.clearColor[1] / 255.0f,
                                       cmd.clearColor[2] / 255.0f, cmd.clearColor[3] / 255.0f);
    setFragmentUniforms(&uColor, 1);
    const bool clearDepth = depthAttached && cmd.resetDepth;
    setDepth(false, clearDepth);   // depth func ALWAYS (inside setDepth test=false)
    drawKind_ = "clear";
    drawStream_ = clearNdc_;
    drawUsesTex_ = false;
    sceGxmSetVertexStream(ctx_, 0, clearNdc_);
    drawIndices(6);
}

namespace {
// Everything of the 3D picture is filtered, as in the game: it costs the GPU nothing (R081).
void smoothFilter(SceGxmTexture& tex) {
    sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
}
}
void GxmBackend::drawSceneBatch(const gfx::Draw3D& d, const gfx::Frame& frame) {
    if (!d.mesh) return;
    CachedMesh* gm = nullptr;
    if (!meshFor(*d.mesh, d.meshKey, &gm) || !gm || !gm->verts) return;
    if (d.indexFirst >= gm->vertexCount) return;
    const unsigned count = std::min(d.indexCount, gm->vertexCount - d.indexFirst);
    if (count < 3) return;
    Mat4 vp, model, clip;
    viewProjMatrix(frame.camera, frame.width, frame.height, vp);
    modelMatrix(d.matrix, model);
    matMultiply(clip, vp, model);
    float rows[4][4];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) rows[i][j] = static_cast<float>(clip.m[i][j]);
    double nr[3][3];
    normalRows(frame.camera, d.matrix, nr);
    const Uniform vu[7] = {
        makeUniform(scene_.m0, rows[0][0], rows[0][1], rows[0][2], rows[0][3]),
        makeUniform(scene_.m1, rows[1][0], rows[1][1], rows[1][2], rows[1][3]),
        makeUniform(scene_.m2, rows[2][0], rows[2][1], rows[2][2], rows[2][3]),
        makeUniform(scene_.m3, rows[3][0], rows[3][1], rows[3][2], rows[3][3]),
        makeUniform(scene_.n0, static_cast<float>(nr[0][0]), static_cast<float>(nr[0][1]),
                    static_cast<float>(nr[0][2]), d.flat ? 1.0f : 0.0f),
        makeUniform(scene_.n1, static_cast<float>(nr[1][0]), static_cast<float>(nr[1][1]),
                    static_cast<float>(nr[1][2]), 0.0f),
        makeUniform(scene_.n2, static_cast<float>(nr[2][0]), static_cast<float>(nr[2][1]),
                    static_cast<float>(nr[2][2]), 0.0f),
    };
    SceGxmTexture tex = whiteTex_;
    float tint[4] = {d.baseColor[0] / 255.0f, d.baseColor[1] / 255.0f, d.baseColor[2] / 255.0f, 1.0f};
    if (d.texture.pixels && d.texture.w > 0 && d.texture.h > 0) {
        if (!resolveTexture(d.texture, tex)) return;
        smoothFilter(tex);
        tint[0] = tint[1] = tint[2] = 1.0f;
    }
    for (int k = 0; k < 3; ++k) tint[k] *= d.brightness * d.light[k];
    // CPU culls back faces (positive screen area); back faces are clockwise on the Vita screen.
    setCull(d.twoSided ? SCE_GXM_CULL_NONE : SCE_GXM_CULL_CW);
    if (d.spot && d.blend == gfx::MaterialBlend::Opaque && frame.spot.outer > 0.0f) {
        const gfx::Spot3D& l = frame.spot;
        setVp(sceneSpot_.vp);
        setFp(sceneSpot_.fp);
        Uniform su[10];
        for (int k = 0; k < 4; ++k) su[k] = makeUniform(sceneSpot_.m[k], rows[k][0], rows[k][1], rows[k][2], rows[k][3]);
        const float lamp[3] = {l.x, l.y, l.z};
        for (int k = 0; k < 3; ++k) {
            su[4 + k] = vu[4 + k];
            su[4 + k].p = sceneSpot_.n[k];
            su[7 + k] = makeUniform(sceneSpot_.s[k], static_cast<float>(d.matrix[k]), static_cast<float>(d.matrix[3 + k]),
                                    static_cast<float>(d.matrix[6 + k]), static_cast<float>(d.matrix[9 + k] - lamp[k]));
        }
        setVertexUniforms(su, 10);
        const float edge = 1.0f / (l.outer - l.inner), dark = d.spot == 2 && l.shadow > 0.0f ? 4.0f / l.shadow : 0.0f;
        const Uniform sf[3] = {
            makeUniform(sceneSpot_.uTint, tint[0], tint[1], tint[2], tint[3]),
            makeUniform(sceneSpot_.uCone, -edge, dark, l.outer * edge, dark > 0.0f ? -4.0f : 1.0f),
            makeUniform(sceneSpot_.uLamp, l.color[0], l.color[1], l.color[2], l.haze),
        };
        setFragmentUniforms(sf, 3);
        bindFragmentTexture(0, tex);
        setDepth(true, d.depthWrite);
        drawKind_ = "scene_spot";
        drawTex_ = tex;
        drawUsesTex_ = true;
        drawMesh(*gm, d.indexFirst, count);
        return;
    }
    setVp(scene_.vp);
    const bool masked = d.blend == gfx::MaterialBlend::Masked;
    setFp(masked ? scene_.fpMask : d.blend == gfx::MaterialBlend::Translucent ? scene_.fpTrans
          : d.blend == gfx::MaterialBlend::Additive ? scene_.fpAdd : scene_.fp);
    // The default uniform buffer size comes from the active program: set both programs first.
    setVertexUniforms(vu, 7);
    const Uniform fu[2] = {
        makeUniform(masked ? scene_.uMaskTint : scene_.uTint, tint[0], tint[1], tint[2], tint[3]),
        makeUniform(scene_.uClip, d.alphaClip > 0.0f ? d.alphaClip : 0.3333f, 0.0f, 0.0f, 0.0f),
    };
    setFragmentUniforms(fu, masked ? 2 : 1);
    bindFragmentTexture(0, tex);
    setDepth(true, d.depthWrite && d.blend != gfx::MaterialBlend::Translucent &&
                    d.blend != gfx::MaterialBlend::Additive);
    drawKind_ = d.blend == gfx::MaterialBlend::Opaque ? "scene"
              : d.blend == gfx::MaterialBlend::Masked ? "scene_mask"
              : d.blend == gfx::MaterialBlend::Translucent ? "scene_trans" : "scene_add";
    drawTex_ = tex;
    drawUsesTex_ = true;
    drawMesh(*gm, d.indexFirst, count);
}

void GxmBackend::drawSpriteBatch(const gfx::Draw3D& d, const gfx::Frame& frame) {
    CachedMesh* gm = nullptr;
    if (d.mesh) {
        if (!meshFor(*d.mesh, d.meshKey, &gm) || !gm || !gm->verts || gm->vertexCount < 3) return;
    } else if (d.vertices.empty()) return;
    const gfx::Vertex3D* const source = gm ? nullptr : d.vertices.data();
    const std::size_t sourceCount = gm ? gm->vertexCount : d.vertices.size();
    const std::size_t wanted = d.indices.empty() ? sourceCount : d.indices.size();
    const std::size_t total = wanted - (wanted % 3);
    if (total == 0) return;
    SceGxmTexture tex = whiteTex_;
    if (d.texture.pixels && d.texture.w > 0 && d.texture.h > 0) {
        if (!resolveTexture(d.texture, tex)) return;
        smoothFilter(tex);
    }
    Mat4 vp;
    viewProjMatrix(frame.camera, frame.width, frame.height, vp);
    if (gm) {
        Mat4 model, clip;
        modelMatrix(d.matrix, model);
        matMultiply(clip, vp, model);
        vp = clip;
    }
    float rows[4][4];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) rows[i][j] = static_cast<float>(vp.m[i][j]);
    const SpritePipe& pipe = gm ? spriteMesh_ : sprite_;
    const Uniform vu[5] = {
        makeUniform(pipe.m0, rows[0][0], rows[0][1], rows[0][2], rows[0][3]),
        makeUniform(pipe.m1, rows[1][0], rows[1][1], rows[1][2], rows[1][3]),
        makeUniform(pipe.m2, rows[2][0], rows[2][1], rows[2][2], rows[2][3]),
        makeUniform(pipe.m3, rows[3][0], rows[3][1], rows[3][2], rows[3][3]),
        makeUniform(pipe.uColor, d.tint[0], d.tint[1], d.tint[2], d.tint[3]),
    };
    const int vuCount = gm ? 5 : 4;
    setCull(SCE_GXM_CULL_NONE);
    setVp(pipe.vp);
    const bool add = d.blend == gfx::MaterialBlend::Additive, masked = d.blend == gfx::MaterialBlend::Masked;
    if (!d.chromaKey && !masked) {
        setFp(add ? pipe.plainAdd : pipe.plain);
        setVertexUniforms(vu, vuCount);
        const Uniform fu = makeUniform(pipe.uPlainAdj, d.desaturate, d.brightness, 0.0f, 0.0f);
        setFragmentUniforms(&fu, 1);
    } else {
        setFp(add ? pipe.fpAdd : pipe.fp);
        setVertexUniforms(vu, vuCount);
        const Uniform fu[3] = {
            makeUniform(pipe.uChroma, d.chromaKey ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f),
            makeUniform(pipe.uClip, masked ? (d.alphaClip > 0.0f ? d.alphaClip : 0.3333f) : 0.0f, 0.0f, 0.0f, 0.0f),
            makeUniform(pipe.uColorAdj, d.desaturate, d.brightness, 0.0f, 0.0f),
        };
        setFragmentUniforms(fu, 3);
    }
    bindFragmentTexture(0, tex);
    setDepth(false, false);
    drawKind_ = d.blend == gfx::MaterialBlend::Additive ? "sprite_add" : "sprite";
    drawTex_ = tex;
    drawUsesTex_ = true;
    if (gm) { drawMesh(*gm, 0, unsigned(total)); return; }
    constexpr std::size_t kChunkVertices = 4095; // multiple of 3
    for (std::size_t off = 0; off < total; off += kChunkVertices) {
        const unsigned n = static_cast<unsigned>(std::min(kChunkVertices, total - off));
        void* gpu = dynAlloc(std::size_t(n) * sizeof(SpriteVertex));
        if (!gpu) break;
        // Converted in cached memory and copied as one block: single writes to the uncached GPU
        // memory made this step three times slower (measured in Vita3K, R078).
        spriteVerts_.resize(n);
        SpriteVertex* out = spriteVerts_.data();
        for (unsigned k = 0; k < n; ++k) {
            const std::size_t at = d.indices.empty() ? off + k : std::size_t(d.indices[off + k]);
            const gfx::Vertex3D& p = source[at < sourceCount ? at : 0];
            SpriteVertex v;
            v.x = static_cast<float>(p.x); v.y = static_cast<float>(p.y); v.z = static_cast<float>(p.z);
            v.u = static_cast<float>(p.u); v.v = static_cast<float>(p.v);
            v.r = static_cast<float>(p.r); v.g = static_cast<float>(p.g);
            v.b = static_cast<float>(p.b); v.a = static_cast<float>(p.a);
            out[k] = v;
        }
        std::memcpy(gpu, out, std::size_t(n) * sizeof(SpriteVertex));
        drawStream_ = gpu;
        sceGxmSetVertexStream(ctx_, 0, gpu);
        drawIndices(n);
    }
}

void GxmBackend::drawUiQuad(const gfx::Quad2D& q, int frameW, int frameH) {
    (void)frameW;
    if (q.kind == gfx::QuadKind::CanvasBox) return;
    const float qx0 = q.x0 * q.scale, qy0 = q.y0 * q.scale;
    const float qx1 = q.x1 * q.scale, qy1 = q.y1 * q.scale;
    if (qx1 <= qx0 || qy1 <= qy0) return;
    // Per-quad clip rectangle (R050): the CPU backend clips in canvas pixels; the GXM
    // backend had no clipping at all. Clip the axis-aligned quad and interpolate UVs so
    // textures and the RoundedBox SDF keep their full-quad coordinates.
    // A turned quad keeps its full rectangle: its clip would be slanted too.
    const float cx0 = q.turned ? qx0 : std::max(qx0, float(q.clipX0));
    const float cy0 = q.turned ? qy0 : std::max(qy0, float(q.clipY0));
    const float cx1 = q.turned ? qx1 : std::min(qx1, float(q.clipX1));
    const float cy1 = q.turned ? qy1 : std::min(qy1, float(q.clipY1));
    if (cx1 <= cx0 || cy1 <= cy0) return;
    auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
    const float tx0 = (cx0 - qx0) / (qx1 - qx0), tx1 = (cx1 - qx0) / (qx1 - qx0);
    const float ty0 = (cy0 - qy0) / (qy1 - qy0), ty1 = (cy1 - qy0) / (qy1 - qy0);
    const float u0c = mix(q.u0, q.u1, tx0), u1c = mix(q.u0, q.u1, tx1);
    const float v0c = mix(q.v0, q.v1, ty0), v1c = mix(q.v0, q.v1, ty1);
    const float x0 = cx0, y0 = cy0, x1 = cx1, y1 = cy1;
    SceGxmTexture tex = whiteTex_;
    float r, g, b, a;
    float us = 1.0f, vs = 1.0f, uo = 0.0f, vo = 0.0f;       // place of the texture in its atlas page
    if (q.kind == gfx::QuadKind::Glyph) {
        if (q.texture.pixels && q.texture.w > 0 && q.texture.h > 0) {
            if (q.wrapU || q.wrapV || q.texture.chromaKey || !atlasGlyph(q.texture, tex, uo, vo, us, vs)) {
                gfx::TextureRef ref = q.texture;
                ref.bilinear = false; ref.wrap = q.wrapU || q.wrapV;
                if (!resolveTexture(ref, tex)) return;
            }
            if (q.turned) {             // slanted text needs filtering
                sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
                sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
            }
        }
        r = q.color[0] / 255.0f; g = q.color[1] / 255.0f; b = q.color[2] / 255.0f; a = q.color[3] / 255.0f;
    } else {
        if (q.kind == gfx::QuadKind::Image && q.texture.pixels && q.texture.w > 0 && q.texture.h > 0) {
            gfx::TextureRef ref = q.texture;
            ref.bilinear = true; ref.wrap = q.wrapU || q.wrapV;
            if (!resolveTexture(ref, tex)) return;
        }
        r = srgbByte(q.r); g = srgbByte(q.g); b = srgbByte(q.b);
        a = std::max(0.0f, std::min(1.0f, q.a));
    }
    UiVertex v[6]{};
    const float px[4] = {x0, x1, x0, x1};
    const float py[4] = {y0, y0, y1, y1};
    const float uu[4] = {uo + u0c * us, uo + u1c * us, uo + u0c * us, uo + u1c * us};
    const float vv[4] = {vo + v0c * vs, vo + v0c * vs, vo + v1c * vs, vo + v1c * vs};
    const int order[6] = {0, 1, 2, 1, 3, 2};
    for (int k = 0; k < 6; ++k) {
        const int i = order[k];
        v[k].x = px[i]; v[k].y = py[i]; v[k].u = uu[i]; v[k].v = vv[i];
        v[k].r = r; v[k].g = g; v[k].b = b; v[k].a = a;
    }
    if (q.turned) for (UiVertex& p : v) {
        const float x = p.x, y = p.y;
        p.x = q.turn[0] * x + q.turn[1] * y + q.turn[2];
        p.y = q.turn[3] * x + q.turn[4] * y + q.turn[5];
    }
    void* gpu = dynAlloc(sizeof(v));
    if (!gpu) return;
    std::memcpy(gpu, v, sizeof(v));
    const int targetW = kWidth, targetH = targetH_ > 0 ? targetH_ : kHeight;
    const float fh = frameH > 0 ? float(frameH) : float(kContentHeight);
    const float offY = (float(targetH) - fh) * 0.5f;
    const float vp[4] = {2.0f / float(targetW), -2.0f / float(targetH), -1.0f,
                         1.0f - 2.0f * offY / float(targetH)};
    const UiBlend mode = q.blend == gfx::MaterialBlend::Additive ? UiAdd : q.blend == gfx::MaterialBlend::Modulate ? UiMod
                       : q.blend == gfx::MaterialBlend::AlphaComposite ? UiPre
                       : q.blend == gfx::MaterialBlend::Invert ? UiInv : q.blend == gfx::MaterialBlend::Subtract ? UiSub
                       : q.blend == gfx::MaterialBlend::Gain ? UiGain : UiAlpha;
    const bool rounded = mode < UiInv && (q.radius > 0.0f || q.outlineWidth > 0.0f);
    const bool full = mode < UiInv && (q.texture.chromaKey || q.alphaClip > 0.0f || (rounded && !ui_.round[mode]));
    const SceGxmFragmentProgram* fp = full ? ui_.full[mode] : rounded ? ui_.round[mode] : ui_.plain[mode];
    const float rpx = std::min(q.radius * q.scale, std::min(x1 - x0, y1 - y0) * 0.5f);
    const Uniform round = makeUniform(full ? ui_.uRound : ui_.rRound, rounded ? x1 - x0 : 0.0f, rounded ? y1 - y0 : 0.0f,
                                      rpx, q.outlineWidth * q.scale);
    const Uniform outline = makeUniform(full ? ui_.uOutline : ui_.rOutline, q.outline[0] / 255.0f, q.outline[1] / 255.0f,
                                        q.outline[2] / 255.0f, q.outline[3] / 255.0f);
    Uniform fu[4];
    int fn = 0;
    if (full) {
        fu[fn++] = makeUniform(ui_.uChroma, q.texture.chromaKey ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
        fu[fn++] = makeUniform(ui_.uClip, q.alphaClip, mode == UiPre ? 1.0f : 0.0f, 0.0f, 0.0f);
    }
    if (full || rounded) { fu[fn++] = round; fu[fn++] = outline; }
    UiKey key;
    std::memset(&key, 0, sizeof(key));
    key.fp = fp;
    std::memcpy(key.vp, vp, sizeof(vp));
    for (int k = 0; k < fn; ++k) std::memcpy(key.fu[k], fu[k].v, sizeof(key.fu[k]));
    key.tex = tex;
    // The next quad of the same run: same state, vertices right behind the previous ones.
    if (uiCount_ && uiCount_ + 6 <= 65532 && static_cast<char*>(gpu) == uiStream_ + std::size_t(uiCount_) * sizeof(UiVertex) &&
        !std::memcmp(&key, &uiKey_, sizeof(key))) {
        uiCount_ += 6;
        return;
    }
    setCull(SCE_GXM_CULL_NONE);         // draws the previous run first
    setVp(ui_.vp);
    setFp(fp);
    const Uniform vu = makeUniform(ui_.uVp, vp[0], vp[1], vp[2], vp[3]);
    setVertexUniforms(&vu, 1);
    setFragmentUniforms(fu, fn);
    bindFragmentTexture(0, tex);
    setDepth(false, false);
    uiKey_ = key;
    uiStream_ = static_cast<char*>(gpu);
    uiCount_ = 6;
}
GxmBackend::Uniform GxmBackend::makeUniform(const SceGxmProgramParameter* p, float a, float b, float c, float d) {
    Uniform u{};
    u.p = p;
    u.v[0] = a; u.v[1] = b; u.v[2] = c; u.v[3] = d;
    return u;
}

void GxmBackend::drawQuad(const void* verts, const SceGxmTexture& tex, const char* kind) {
    bindFragmentTexture(0, tex);
    setDepth(false, false);
    drawKind_ = kind;
    drawStream_ = verts;
    drawTex_ = tex;
    drawUsesTex_ = true;
    sceGxmSetVertexStream(ctx_, 0, verts);
    drawIndices(6);
}
bool GxmBackend::pass(ColorTarget& dst, const SceGxmTexture& src, const SceGxmVertexProgram* vp,
                      const SceGxmFragmentProgram* fp, const Uniform* vu, int vn, const Uniform* fu, int fn) {
    if (!beginScene(&dst.surf, nullptr, false)) return false;
    setVp(vp);
    setFp(fp);
    setVertexUniforms(vu, vn);
    setFragmentUniforms(fu, fn);
    drawQuad(dst.quad, src, "post");
    endScene();
    return true;
}
bool GxmBackend::postPass(int& cur, const SceGxmVertexProgram* vp, const SceGxmFragmentProgram* fp, const Uniform* vu, int vn) {
    if (!pass(rt_[1 - cur], rt_[cur].smooth, vp, fp, vu, vn, nullptr, 0)) return false;
    cur = 1 - cur;
    return true;
}
// Box blur of a full-size picture. A window of 2r+1 pixels is at most eight pixels of a picture
// reduced two or four times: two passes with four samples each (R080; before, 33 samples for
// every pixel of the screen, twice). The result is a small target for bilinear sampling.
// halved: the picture has half the size already.
const GxmBackend::ColorTarget* GxmBackend::blurred(const SceGxmTexture& src, int radius, bool halved) {
    ColorTarget* t = half_;
    const SceGxmTexture* from = halved ? &src : &half_[0].smooth;
    if (!halved && !pass(half_[0], src, post_.vp, post_.copy, nullptr, 0, nullptr, 0)) return nullptr;
    int scale = 2;
    if (radius > 7) {
        if (!pass(quarter_[0], *from, post_.vp, post_.copy, nullptr, 0, nullptr, 0)) return nullptr;
        t = quarter_;
        from = &quarter_[0].smooth;
        scale = 4;
    }
    const float step = float(2 * radius + 1) / float(scale) / 8.0f;
    const Uniform h = makeUniform(post_.bOff, step / float(t->w), 0.0f, 0.0f, 0.0f);
    const Uniform v = makeUniform(post_.bOff, 0.0f, step / float(t->h), 0.0f, 0.0f);
    if (!pass(t[1], *from, post_.blurVp, post_.blur, &h, 1, nullptr, 0) ||
        !pass(t[0], t[1].smooth, post_.blurVp, post_.blur, &v, 1, nullptr, 0)) return nullptr;
    return t;
}
// Vignette position: intensity * p, p reaches sqrt(2) in the corners whatever the aspect.
GxmBackend::Uniform GxmBackend::lensUniform(const SceGxmProgramParameter* p, double intensity) {
    const float k = float(std::max(0.0, std::min(2.0, intensity)));
    const float w2 = float(kWidth) * kWidth, h2 = float(kContentHeight) * kContentHeight;
    return makeUniform(p, k * std::sqrt(2.0f * w2 / (w2 + h2)), k * std::sqrt(2.0f * h2 / (w2 + h2)), 0.0f, 0.0f);
}
// The 3D background, from the cache unless its commands, depth of field or grading changed.
const GxmBackend::ColorTarget* GxmBackend::background(const gfx::Frame& scene, const gfx::Backdrop& b) {
    const bool dof = b.dof > 0.001;
    const int radius = std::min(8, std::max(1, int(b.dof * 8.0 * kWidth / 960.0)));
    const bool reduced = dof && radius >= 4;
    ColorTarget& room = reduced ? small_ : room_;
    if (!b.scene || roomKey_ != b.scene || roomSplit_ != dof || roomSmall_ != reduced) {
        if (!beginScene(&room.surf, nullptr, true)) return nullptr;
        for (const auto& cmd : scene.commands) {
            if (cmd.kind == gfx::CmdKind::Clear) drawClear(cmd, true);
            else if (cmd.kind == gfx::CmdKind::Draw && !(dof && cmd.draw.nearby)) drawSceneBatch(cmd.draw, scene);
        }
        endScene();
        roomKey_ = b.scene;
        roomSplit_ = dof;
        roomSmall_ = reduced;
        gradedKey_ = 0;
    }
    if (!dof && !b.tone.active) return &room;
    if (gradedKey_ && gradedKey_ == b.grade && gradedDof_ == b.dof && gradedAt_) return gradedAt_;
    const SceGxmTexture* src = &room.tex;
    if (dof) {
        framePassMask_ |= 1u << 2;
        const ColorTarget* soft = blurred(room.smooth, radius, reduced);
        if (!soft) return &room;
        // What is nearer than the focus goes over the blurred room, sharp (R083).
        if (!beginScene(&sharp_.surf, nullptr, true)) return &room;
        setVp(post_.vp);
        setFp(post_.copy);
        drawQuad(sharp_.quad, soft->smooth, "post");
        for (const auto& cmd : scene.commands)
            if (cmd.kind == gfx::CmdKind::Draw && cmd.draw.nearby) drawSceneBatch(cmd.draw, scene);
        endScene();
        src = &sharp_.tex;
    }
    bool done;
    if (b.tone.active) {
        framePassMask_ |= 1u << 8;
        float curve[3][6];
        for (int c = 0; c < 3; ++c) gfx::toneCurve(b.tone, c, curve[c]);
        Uniform fu[7];
        for (int k = 0; k < 6; ++k) fu[k] = makeUniform(post_.tCurve[k], curve[0][k], curve[1][k], curve[2][k], 0.0f);
        fu[6] = lensUniform(post_.tLens, b.tone.vignette);
        done = pass(graded_, *src, post_.vp, post_.tone, nullptr, 0, fu, 7);
    } else {
        done = pass(graded_, *src, post_.vp, post_.copy, nullptr, 0, nullptr, 0);
    }
    if (!done) return &room;
    gradedKey_ = b.grade;
    gradedDof_ = b.dof;
    gradedAt_ = &graded_;
    return &graded_;
}
void GxmBackend::drawBackground(const ColorTarget& t, const gfx::Backdrop& b) {
    setVp(post_.vp);
    setFp(post_.copy);
    // Camera shake: the cached picture is moved instead of drawing the room again; the cells keep
    // the perspective of a turned camera.
    constexpr int columns = 16, rows = 9;
    float* gpu = b.moved ? static_cast<float*>(dynAlloc(columns * rows * 6 * 4 * sizeof(float))) : nullptr;
    if (!gpu) { drawQuad(rt_[0].quad, t.w < kWidth ? t.smooth : t.tex, "background"); return; }
    const float du = 0.5f / float(kWidth), dv = 0.5f / float(kContentHeight);
    float* out = gpu;
    for (int y = 0; y < rows; ++y) for (int x = 0; x < columns; ++x)
        for (const auto& c : {std::pair<int, int>{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}}) {
            const double sx = double(x + c.first) / columns, sy = double(y + c.second) / rows;
            float u, v;
            gfx::backdropPlace(b, sx, sy, u, v);
            const float vertex[4] = {float(sx * 2 - 1), float(1 - sy * 2), u + du, v + dv};
            std::memcpy(out, vertex, sizeof(vertex));
            out += 4;
        }
    bindFragmentTexture(0, t.smooth);
    setDepth(false, false);
    drawKind_ = "background";
    drawTex_ = t.smooth;
    drawUsesTex_ = true;
    drawChunks(gpu, columns * rows * 6, 16);
}
void GxmBackend::drawVignette(const gfx::ScreenEffects& fx) {
    setCull(SCE_GXM_CULL_NONE);
    setVp(post_.vignetteVp);
    setFp(post_.vignette);
    const Uniform vu = lensUniform(post_.vK, fx.vignette);
    const Uniform fu = makeUniform(post_.vDark, 0.87f * float(fx.dark), 0.0f, 0.0f, 0.0f);
    setVertexUniforms(&vu, 1);
    setFragmentUniforms(&fu, 1);
    drawQuad(rt_[0].quad, whiteTex_, "vignette");
}
void GxmBackend::drawDrunk(int& cur, const gfx::ScreenEffects& fx) {
    if (!beginScene(&rt_[1 - cur].surf, nullptr, false)) return;
    const float amount = float(std::min(10.0, 1.0 + 1.6 * fx.drunkLevel));
    setVp(post_.drunkVp);
    setFp(post_.drunk);
    // The waves repeat after 2 pi of the common step 0.1: a long session keeps the sines exact.
    const double turn = 2.0 * 3.14159265358979323846 / 0.1;
    const Uniform vu[2] = {
        makeUniform(post_.dWave, float(std::fmod(fx.time, turn)), amount, std::floor(amount * 0.6f) / float(kWidth), 0.0f),
        makeUniform(post_.dSize, float(kWidth), float(kContentHeight), 1.0f / float(kWidth), 1.0f / float(kContentHeight)),
    };
    setVertexUniforms(vu, 2);
    bindFragmentTexture(0, rt_[cur].smooth);
    setDepth(false, false);
    drawKind_ = "drunk";
    drawTex_ = rt_[cur].smooth;
    drawUsesTex_ = true;
    drawChunks(gridVerts_, gridCount_, 16);
    endScene();
    cur = 1 - cur;
}

// R055: clear the whole 960x544 display surface black; the 960x540 content is then drawn
// centered by drawCenteredQuad (2 black rows at top and bottom, as the CPU display path).
void GxmBackend::clearDisplayBlack() {
    setVp(clear_.vp);
    setFp(clear_.fp);
    const Uniform uColor = makeUniform(clear_.uColor, 0.0f, 0.0f, 0.0f, 1.0f);
    setFragmentUniforms(&uColor, 1);
    setDepth(false, false);
    drawKind_ = "display_clear";
    drawStream_ = clearNdc_;
    drawTex_ = whiteTex_;
    drawUsesTex_ = false;
    sceGxmSetVertexStream(ctx_, 0, clearNdc_);
    drawIndices(6);
}

void GxmBackend::drawCenteredQuad(const SceGxmTexture& tex) {
    setVp(post_.vp);
    bindFragmentTexture(0, tex);
    setDepth(false, false);
    drawStream_ = displayVerts_;
    drawTex_ = tex;
    drawUsesTex_ = true;
    sceGxmSetVertexStream(ctx_, 0, displayVerts_);
    drawIndices(6);
}

bool GxmBackend::copyToDisplay(int src) {
    if (!beginScene(&disp_[back_].surf, disp_[back_].sync, false)) return false;
    clearDisplayBlack();
    setFp(post_.copy);
    drawKind_ = "copy_disp";
    drawCenteredQuad(rt_[src].tex);
    endScene();
    return true;
}

bool GxmBackend::render(const gfx::Frame* scene, const gfx::Frame& rest) {
    if (!ctx_) return false;
    ++frameId_;
    beginFrameDiag(-1);
    processPendingFrees();
    // Drop external texture descriptors not referenced by the previous frame (the memory
    // itself belongs to the video decoder).
    for (auto it = externalTextures_.begin(); it != externalTextures_.end();) {
        if (std::find(usedExternal_.begin(), usedExternal_.end(), it->first) == usedExternal_.end())
            it = externalTextures_.erase(it);
        else ++it;
    }
    usedExternal_.clear();
    usedMeshes_.clear();
    dynCur_ ^= 1;
    dynOffset_ = 0;

    const bool safeNoPost = (gSafeFlags & GxmSafeNoPost) != 0;
    const bool safeNo3d = (gSafeFlags & GxmSafeNo3d) != 0;
    // R055: render the 960x540 content canvas offscreen and center it into the 960x544 display at
    // present time; the CPU backend uses the same canvas. gxmsafe.txt=nopost draws directly.
    if (!safeNoPost) { framePassMask_ |= 1u << 7; probeBegin(scene && roomKey_ != rest.backdrop.scene); }
    const int backdropMode = pv::game::pauseBackdrop::frameMode();
    // R066: any frame without the pause backdrop (menu closed, settings on top) drops the
    // cached image so the next pause captures the current background again.
    if (backdropMode == 0) backdropReady_ = false;
    const auto perfT0 = std::chrono::steady_clock::now();
    const ColorTarget* room = scene && !safeNo3d && !safeNoPost ? background(*scene, rest.backdrop) : nullptr;
    const auto perfT1 = std::chrono::steady_clock::now();
    int cur = 0;
    if (safeNoPost ? !beginScene(&disp_[back_].surf, disp_[back_].sync, true) : !beginScene(&rt_[0].surf, nullptr, true)) return false;
    if (room) drawBackground(*room, rest.backdrop);
    else if (backdropMode == 2 && backdropReady_ && !safeNoPost) {
        // The cached blurred backdrop instead of the scene and the UI behind the pause menu.
        setVp(post_.vp);
        setFp(post_.copy);
        drawQuad(cache_.quad, cache_.tex, "backdrop");
    }
    auto overlay = [&](const float color[4], double opacity, const gfx::TextureRef* tile, const float uv[4]) {
        gfx::Quad2D q;
        q.kind = gfx::QuadKind::Glyph;                  // colour bytes as they are
        q.x1 = float(kWidth); q.y1 = float(kContentHeight);
        q.clipX1 = kWidth; q.clipY1 = kContentHeight;
        for (int k = 0; k < 3; ++k) q.color[k] = std::uint8_t(std::max(0.0f, std::min(1.0f, color[k])) * 255.0f + 0.5f);
        q.color[3] = std::uint8_t(std::max(0.0, std::min(1.0, opacity)) * 255.0 + 0.5);
        if (tile) { q.texture = *tile; q.wrapU = q.wrapV = true; q.u0 = uv[0]; q.v0 = uv[1]; q.u1 = uv[2]; q.v1 = uv[3]; }
        drawUiQuad(q, rest.width, rest.height);
    };
    auto process = [&](const gfx::Frame& owner, const gfx::Command& cmd) {
        switch (cmd.kind) {
        case gfx::CmdKind::Clear:
            drawClear(cmd, true);
            break;
        case gfx::CmdKind::Draw:
            if (safeNo3d) break;
            ++perfResolves_;
            if (cmd.draw.lambert) drawSceneBatch(cmd.draw, owner);
            else drawSpriteBatch(cmd.draw, owner);
            break;
        case gfx::CmdKind::Quad:
            if (cmd.quad.backgroundBlur) {
                if (safeNoPost) break;
                const auto& q = cmd.quad;
                const int bw = owner.width > 0 ? owner.width : kWidth;
                const int bh = owner.height > 0 ? owner.height : kContentHeight;
                const int px0 = std::max(0, int(std::floor(q.x0 * q.scale)));
                const int py0 = std::max(0, int(std::floor(q.y0 * q.scale)));
                const int px1 = std::min(bw, int(std::ceil(q.x1 * q.scale)));
                const int py1 = std::min(bh, int(std::ceil(q.y1 * q.scale)));
                if (px1 <= px0 || py1 <= py0) break;
                int r = gfx::blurRadius(q.blurStrength * q.scale * q.blurOpacity);
                r = std::min(std::min(r, 16), std::min((px1 - px0 - 1) / 2, (py1 - py0 - 1) / 2));
                if (r <= 0) break;
                const bool whole = px0 <= 0 && py0 <= 0 && px1 >= bw && py1 >= bh;
                endScene();
                const ColorTarget* soft = blurred(rt_[cur].smooth, r);
                if (soft && whole && backdropMode == 1 && !backdropReady_ &&
                    pass(cache_, soft->smooth, post_.vp, post_.copy, nullptr, 0, nullptr, 0)) {
                    backdropReady_ = true;
                    pv::game::pauseBackdrop::setReady(true);
                }
                beginScene(&rt_[cur].surf, nullptr, true);
                if (!soft) break;
                setVp(post_.vp);
                setFp(post_.copy);
                if (whole) { drawQuad(rt_[cur].quad, soft->smooth, "blur"); break; }
                if (void* gpu = dynAlloc(6 * 4 * sizeof(float))) {
                    float quad[6][4];
                    const int order[6] = {0, 1, 2, 1, 3, 2};
                    for (int k = 0; k < 6; ++k) {
                        const float x = float(order[k] & 1 ? px1 : px0), y = float(order[k] & 2 ? py1 : py0);
                        quad[k][0] = x * 2.0f / float(kWidth) - 1.0f;
                        quad[k][1] = 1.0f - y * 2.0f / float(kContentHeight);
                        quad[k][2] = (x + 0.5f) / float(kWidth);
                        quad[k][3] = (y + 0.5f) / float(kContentHeight);
                    }
                    std::memcpy(gpu, quad, sizeof(quad));
                    drawQuad(gpu, soft->smooth, "blur");
                }
                break;
            }
            drawUiQuad(cmd.quad, owner.width, owner.height);
            break;
        case gfx::CmdKind::Effects: {
            if (safeNoPost) break;
            const auto& fx = cmd.fx;
            const bool drunk = fx.drunkEnabled && fx.drunkLevel > 0, radial = fx.radial > 0.001;
            if (drunk || radial) {
                endScene();
                if (drunk) { framePassMask_ |= 1u << 0; drawDrunk(cur, fx); }
                if (radial) {
                    framePassMask_ |= 1u << 1;
                    const Uniform vu = makeUniform(post_.rCenter, float(fx.radialCenterX), float(fx.radialCenterY),
                                                   float(std::min(1.0, fx.radial)) * 0.18f / 4.0f, 0.0f);
                    postPass(cur, post_.radialVp, post_.radial, &vu, 1);
                }
                beginScene(&rt_[cur].surf, nullptr, true);
            }
            if (fx.vignette > 0.001 || fx.dark > 0.001) { framePassMask_ |= 1u << 3; drawVignette(fx); }
            break;
        }
        case gfx::CmdKind::WhiteOut: {
            const float color[4] = {float(cmd.whiteOut.r), float(cmd.whiteOut.g), float(cmd.whiteOut.b), 1.0f};
            if (cmd.whiteOut.opacity > 0.001) { framePassMask_ |= 1u << 5; overlay(color, cmd.whiteOut.opacity, nullptr, nullptr); }
            break;
        }
        case gfx::CmdKind::Noise: {
            if (cmd.noise.opacity <= 0.001) break;
            framePassMask_ |= 1u << 6;
            constexpr int size = 128;
            static std::vector<std::uint8_t> tile;
            if (tile.empty()) {
                tile.resize(size * size * 4, 255);
                std::uint32_t seed = 0x9E3779B9u;
                for (int k = 0; k < size * size; ++k) {
                    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
                    tile[std::size_t(k) * 4] = tile[std::size_t(k) * 4 + 1] = tile[std::size_t(k) * 4 + 2] = std::uint8_t(seed >> 24);
                }
            }
            gfx::TextureRef ref;
            ref.key = 0x4E4F495345000001ull;
            ref.pixels = tile.data();
            ref.w = ref.h = size;
            // Grains of two pixels, another part of the tile for every frame of the noise.
            const std::uint32_t step = std::uint32_t(std::int64_t(cmd.noise.time * std::max(1.0, cmd.noise.fps))) * 2654435761u;
            const float u = float((step >> 8) & 127u) / size, v = float((step >> 20) & 127u) / size;
            const float uv[4] = {u, v, u + kWidth * 0.5f / size, v + kContentHeight * 0.5f / size};
            const float white[4] = {1, 1, 1, 1};
            overlay(white, std::min(1.0, cmd.noise.opacity) * 0.45, &ref, uv);
            break;
        }
        case gfx::CmdKind::HandFallback:
            break;
        }
    };
    if (scene && safeNoPost) for (const auto& cmd : scene->commands) process(*scene, cmd);
    for (const auto& cmd : rest.commands) process(rest, cmd);
    const auto perfT2 = std::chrono::steady_clock::now();
    endScene();
    probeEnd();
    if (!safeNoPost) copyToDisplay(cur);
    const auto perfT3 = std::chrono::steady_clock::now();
    if (perfOn_) {
        perfSceneNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(perfT1 - perfT0).count();
        perfRestNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(perfT2 - perfT1).count();
        perfFinishNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(perfT3 - perfT2).count();
    }
    if (perfOn_ && perfFile_) {
        ++perfFrames_;
        if ((perfFrames_ % 30) == 0) {
            std::fprintf(perfFile_,
                         "frame %u draws=%u sceneMs=%.2f restMs=%.2f finishMs=%.2f uploads=%u uploadKB=%u uploadMs=%.2f cacheKB=%u passes=0x%x\n",
                         frameId_, frameDraws_, double(perfSceneNs_) / 1e6 / 30.0,
                         double(perfRestNs_) / 1e6 / 30.0, double(perfFinishNs_) / 1e6 / 30.0,
                         perfUploads_, unsigned(perfUploadBytes_ / 1024), double(perfUploadNs_) / 1e6,
                         unsigned((textureBytes_ + vramBytes_) / 1024), framePassMask_);
            std::fflush(perfFile_);
            perfUploads_ = 0;
            perfUploadBytes_ = 0;
            perfUploadNs_ = 0;
            perfSceneNs_ = perfRestNs_ = perfFinishNs_ = 0;
        }
    }
    return true;
}

void GxmBackend::present() {
    if (!ctx_) return;
    const long long waitStart = pv::watchdog::detail::nowNs();
    check("sceGxmPadHeartbeat", sceGxmPadHeartbeat(&disp_[back_].surf, disp_[back_].sync));
    DisplayQueueData data{disp_[back_].data};
    check("sceGxmDisplayQueueAddEntry",
          sceGxmDisplayQueueAddEntry(disp_[front_].sync, disp_[back_].sync, &data));
    pv::watchdog::addWait("gxm/present", pv::watchdog::detail::nowNs() - waitStart);
    endFrameDiag();
    front_ = back_;
    back_ ^= 1U;
}

void GxmBackend::drawTestFrame(int step) {
    if (!ctx_) return;
    ++frameId_;
    beginFrameDiag(step);
    static std::uint8_t testPixels[16 * 16 * 4];
    static bool testPixelsReady = false;
    if (!testPixelsReady) {
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            std::uint8_t* p = &testPixels[(y * 16 + x) * 4];
            const bool light = (((x / 4) + (y / 4)) & 1) != 0;
            p[0] = light ? 255 : 40; p[1] = light ? 255 : 40; p[2] = light ? 255 : 220; p[3] = 255;
        }
        testPixelsReady = true;
    }
    // Step background colours: A red, B green, C blue, D yellow.
    static const std::uint8_t backgrounds[4][4] = {
        {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}};
    gfx::Command clear{};
    clear.kind = gfx::CmdKind::Clear;
    clear.clearColor[0] = backgrounds[step][0];
    clear.clearColor[1] = backgrounds[step][1];
    clear.clearColor[2] = backgrounds[step][2];
    clear.clearColor[3] = backgrounds[step][3];
    clear.resetDepth = false;
    gfx::Quad2D rect;
    rect.kind = step >= 2 ? gfx::QuadKind::Image : gfx::QuadKind::Solid;
    rect.x0 = 280.0f; rect.y0 = 142.0f; rect.x1 = 680.0f; rect.y1 = 402.0f;
    rect.scale = 1.0f;
    rect.r = rect.g = rect.b = rect.a = 1.0f;
    rect.blend = gfx::MaterialBlend::Translucent;
    if (step >= 2) {
        rect.texture.key = 0x5453455400000001ull;
        rect.texture.pixels = testPixels;
        rect.texture.w = 16; rect.texture.h = 16;
        rect.texture.bilinear = true;
        rect.texture.wrap = false;
    }
    if (step == 3) {
        // D: clear + textured rectangle into rt_[0], then copy rt_[0] -> display.
        if (!beginScene(&rt_[0].surf, nullptr, false)) return;
        drawClear(clear, false);
        drawUiQuad(rect, kWidth, kContentHeight);
        endScene();
        copyToDisplay(0);
    } else {
        if (!beginScene(&disp_[back_].surf, disp_[back_].sync, false)) return;
        drawClear(clear, false);
        if (step >= 1) drawUiQuad(rect, kWidth, kHeight);
        endScene();
    }
}

} // namespace

void gxmSetSafeMode(unsigned flags) { gSafeFlags = flags; }

void gxmTestFrame(gfx::Backend* backend, int step) {
    if (!backend) return;
    if (step < 0) step = 0;
    if (step > 3) step = 3;
    static_cast<GxmBackend*>(backend)->drawTestFrame(step);
}

gfx::Backend* startGxm(std::string* error) {
    GxmBackend* b = new GxmBackend();
    if (!b->init(error)) {
        delete b;
        return nullptr;
    }
    pv::game::pauseBackdrop::setSupported((gSafeFlags & GxmSafeNoPost) == 0);
    pv::game::pauseBackdrop::setReady(false);
    return b;
}
void stopGxm() {
    pv::game::pauseBackdrop::setSupported(false);
    pv::game::pauseBackdrop::setReady(false);
}
bool gxmShaderCacheWritable() { return true; }

} // namespace pv::platform
