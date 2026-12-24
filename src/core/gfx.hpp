#pragma once
// Rendering command list shared by the CPU reference rasterizer (gfx_cpu.cpp) and the
// Vita GXM backend (src/platform/vita_gxm.cpp). R035.
//
// A frame is a flat, ordered list of commands:
//   * Clear          - colour/depth reset (scene background or black frame)
//   * Draw (3D)      - scene mesh batches (pos/uv + model matrix, lambert shading, depth test)
//                      or sprite batches (world-space triangles, texture x vertex colour,
//                      alpha blend, no depth test, optional chroma key)
//   * Quad (2D)      - UMG/canvas solid/image/glyph quads with tint, alpha, clip
//   * ScreenEffects  - vignette / drunk distortion / radial blur / depth-of-field blur
//   * HandFallback   - CPU fallback hands overlay when WB_PlayerAnimation is unavailable
//
// The CPU backend reproduces the exact algorithms of the former direct rasterizers, so PC
// frames before and after the abstraction are byte-identical. The GXM backend executes the
// same list on the Vita GPU (textures, shaders, post-process passes, display queue).
#include "core/mesh.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace pv::gfx {

// Box radius (two passes) of a UBackgroundBlur. BlurStrength is the sigma of a Gaussian cut off at
// 1.5 sigma (SBackgroundBlur::ComputeEffectiveKernelSize), its real spread is 0.74 of that; two
// boxes of 2r+1 pixels have the variance ((2r+1)^2-1)/6 (R083).
inline int blurRadius(float sigma) {
    const float spread = 0.74f * std::max(0.5f, sigma);
    return std::max(1, int(std::lround((std::sqrt(6.0f * spread * spread + 1.0f) - 1.0f) * 0.5f)));
}

// What darkens the edges of the 3D picture (R083, measured on references 09, 10 and 14).
// The vignette of UE stands before the film curve: with q = 1 + (intensity p)^2 (mask q^-2) the
// picture y becomes y / (y + (1-y) q^2.4). The frame is multiplied by the value for y = 0.6; the
// cached backdrop is prepared with vignetteLift so that it ends up exactly.
inline double vignetteFade(double q) { return 1.0 / (0.6 + 0.4 * std::pow(q, 2.4)); }
inline double vignetteLift(double y, double q) {
    const double k = std::pow(q, 2.4);
    return y * (0.6 + 0.4 * k) / std::max(1e-6, y + (1.0 - y) * k);
}
// The dark blendable of the match (DA_PPDark_MainGame) stands after the curve and multiplies the
// picture; r is the distance from the middle, 1 at the edges of the screen.
inline double darkFade(double r, double strength) {
    const double t = std::max(0.0, std::min(1.0, (r - 0.68) * 2.5));
    return 1.0 - 0.87 * strength * t * t * (3.0 - 2.0 * t);
}
// RGBA8 texture reference. key == 0 means "no texture" (solid colour).
struct TextureRef {
    std::uint64_t key = 0;              // stable GPU cache key (0 = none)
    const std::uint8_t* pixels = nullptr; // RGBA8, valid while the frame is executed
    int w = 0, h = 0;
    bool wrap = true;                   // repeat (3D) vs clamp
    bool dynamic = false;               // contents change every frame (video/media): re-upload
    bool bilinear = false;              // 2D filter (3D CPU always nearest)
    bool chromaKey = false;             // green screen key (sprite / 2D image)
    std::uint32_t revision = 0;         // dynamic: upload only when it changes; 0 = every frame
};

inline std::uint64_t texKey(int object, int slice = 0, int limit = 0) {
    return (std::uint64_t(std::uint32_t(object + 1)) << 32) |
           (std::uint64_t(std::uint32_t(slice) & 0xffffu) << 16) |
           std::uint64_t(std::uint32_t(limit) & 0xffffu);
}
inline std::uint64_t glyphKey(std::uint64_t serial) {
    // R055: do not force bit 0 (it made consecutive serials 2k and 2k+1 collide and the
    // GXM texture cache returned the wrong glyph bitmap; the CPU path uses pixels directly).
    return 0x8000000000000000ull | (serial & 0x0fffffffffffffffull);
}
inline std::uint64_t dynamicKey(const void* p) {
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
    return 0xd000000000000000ull | (std::uint64_t(v) & 0x0fffffffffffffffull);
}

// Camera state recorded for the 3D commands (same values as scene.cpp / maingame_draw.cpp).
struct Camera3D {
    double x = 0, y = 0, z = 0;
    double r[3] = {1, 0, 0}, u[3] = {0, 1, 0}, f[3] = {0, 0, 1};
    double focal = 1, nearZ = 5;
    int width = 0, height = 0;
    bool valid = false;
};
// Builds the camera basis/focal used by both the scene and actor rasterizers (UE angles).
Camera3D makeCamera3D(double x, double y, double z, double yaw, double pitch, double roll,
                      double fov, int width, int height);

struct Vertex3D {
    double x = 0, y = 0, z = 0;   // scene: local (mesh) space; sprite: world space
    double u = 0, v = 0;
    double r = 1, g = 1, b = 1, a = 1; // sprite tint (0..1), unused for scene
};

// Shared vertex storage: static actor meshes can be transformed once and referenced by
// several frames without copying the whole vertex array into every command list.
struct VertexList {
    std::shared_ptr<std::vector<Vertex3D>> storage;
    VertexList() = default;
    explicit VertexList(std::shared_ptr<std::vector<Vertex3D>> s) : storage(std::move(s)) {}
    VertexList(const VertexList&) = default;
    VertexList& operator=(const VertexList&) = default;
    VertexList(VertexList&&) noexcept = default;
    VertexList& operator=(VertexList&&) noexcept = default;
    std::vector<Vertex3D>& vec() {
        if (!storage) storage=std::make_shared<std::vector<Vertex3D>>();
        return *storage;
    }
    const std::vector<Vertex3D>& vec() const {
        static const std::vector<Vertex3D> empty;
        return storage ? *storage : empty;
    }
    void resize(std::size_t n) { vec().resize(n); }
    void reserve(std::size_t n) { vec().reserve(n); }
    void push_back(const Vertex3D& v) { vec().push_back(v); }
    void clear() { if (storage) storage->clear(); }
    bool empty() const { return vec().empty(); }
    std::size_t size() const { return vec().size(); }
    std::size_t capacity() const { return storage ? storage->capacity() : 0; }
    Vertex3D* data() { return vec().data(); }
    const Vertex3D* data() const { return vec().data(); }
    Vertex3D& operator[](std::size_t i) { return vec()[i]; }
    const Vertex3D& operator[](std::size_t i) const { return vec()[i]; }
    std::vector<Vertex3D>::iterator begin() { return vec().begin(); }
    std::vector<Vertex3D>::iterator end() { return vec().end(); }
    std::vector<Vertex3D>::const_iterator begin() const { return vec().begin(); }
    std::vector<Vertex3D>::const_iterator end() const { return vec().end(); }
};

enum class DepthMode : std::uint8_t { Off = 0, Test = 1, TestWrite = 2 };

// Material blend mode as serialized in the game's materials (UE EBlendMode values).
enum class MaterialBlend : std::uint8_t {
    Opaque = 0, Masked = 1, Translucent = 2, Additive = 3, Modulate = 4, AlphaComposite = 5,
    Invert = 6,                         // colour c: target + c (1 - 2 target), solid quads only (R083)
    Subtract = 7,                       // target - c, solid quads only
    Gain = 8                            // target (1 + c), solid quads only
};

// A narrow lamp that points straight down (R081). It lights the scene batches with Draw3D::spot
// set, per pixel; `outer` and `inner` are squared tangents of the half angles, `shadow` is that of
// what stands in the middle of the beam (0: nothing) and darkens the batches with spot == 2.
struct Spot3D {
    float x = 0, y = 0, z = 0;
    float outer = 0, inner = 0, shadow = 0;
    float color[3] = {0, 0, 0};          // multiplies the texture
    float haze = 0;                      // the part added over any texture: bright light bleaches
};

struct Draw3D {
    std::uint8_t spot = 0;             // scene: 1 lit by Frame::spot, 2 also under the shadow in it
    // Scene batch: mesh vertices transformed by matrix (12 doubles, rows X,Y,Z and T).
    bool lambert = false;               // per-face lambert shading (scene)
    const pv::io::StaticMeshData* mesh = nullptr;
    std::uint32_t indexFirst = 0, indexCount = 0; // range in mesh->indices
    int meshKey = -1;                   // StaticMesh object id for the GPU mesh cache
    double matrix[12] = {};             // local -> world
    // Sprite batch: world-space triangles (3 vertices per triangle, sequential) or indexed.
    VertexList vertices;
    std::vector<std::uint32_t> indices;
    TextureRef texture;
    std::uint8_t baseColor[3] = {255, 255, 255}; // scene colour when texture is absent
    bool chromaKey = false;
    bool depthTest = true, depthWrite = true, alphaBlend = false;
    MaterialBlend blend = MaterialBlend::Opaque; // scene: Opaque/Masked/Translucent/Additive
    float alphaClip = 0;                        // Masked: discard alpha below this value
    bool twoSided = true;                        // scene: false culls back faces
    // R051: foreground actor colour approximation (unlit UE sprites/Fam are paler and brighter
    // than their raw texture; applied after the texture sample in the CPU sprite rasterizer).
    float desaturate = 0, brightness = 1;
    float light[3] = {1, 1, 1};         // scene: colour of the light
    bool flat = false;                  // scene: no shading (unlit and emissive materials)
    bool nearby = false;                // scene: before the depth of field, stays sharp (R083)
    // R081: a sprite batch with `mesh` set takes its vertices from the GPU copy of the mesh, placed
    // by `matrix` and coloured with `tint`; recorded for a GPU backend only.
    float tint[4] = {1, 1, 1, 1};
};

enum class QuadKind : std::uint8_t { Solid = 0, Image = 1, Glyph = 2, CanvasBox = 3 };

struct Quad2D {
    QuadKind kind = QuadKind::Solid;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // layout units (UMG) or pixels (Glyph)
    float scale = 1.0f;                   // layout -> pixels
    int clipX0 = 0, clipY0 = 0, clipX1 = 0, clipY1 = 0; // pixel clip rectangle
    TextureRef texture;
    float r = 1, g = 1, b = 1, a = 1;     // UMG linear tint (Solid/Image)
    std::uint8_t color[4] = {255, 255, 255, 255}; // Glyph raw RGBA bytes
    std::uint32_t pixel = 0;              // CanvasBox colour word
    // Brush UV sub-rectangle (atlas/UVRegion/9-slice pieces), repeat sampling and material
    // blend/mask settings (R040).
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    bool wrapU = false, wrapV = false;
    MaterialBlend blend = MaterialBlend::Translucent;
    float alphaClip = 0;                  // Masked UI material: clip on texture alpha
    // DrawAs=RoundedBox (R040): corner radius in layout units, inner outline width and sRGB colour.
    float radius = 0, outlineWidth = 0;
    std::uint8_t outline[4] = {0, 0, 0, 0};
    // R055: UBackgroundBlur placeholder on the GPU backend (the CPU backend rasterizes and
    // blurs the recorded backdrop in umg.cpp directly). The GXM backend blurs the region
    // of the current render target behind the widget with the same box radius.
    bool backgroundBlur = false;
    float blurStrength = 0, blurOpacity = 1;
    // RenderTransform.Angle of a widget or its parents (R078): the finished quad is turned in
    // canvas pixels, x' = m0 x + m1 y + m2, y' = m3 x + m4 y + m5.
    bool turned = false;
    float turn[6] = {1, 0, 0, 0, 1, 0};
};

// The active PostProcessVolume and the fog of the level (R051, R083). Only settings with their
// bOverride_ flag count, so the 3D background goes through the default film curve of UE.
// The picture of the room holds linear light up to kBackdropWhite: that is SceneTone::exposure.
constexpr double kBackdropWhite = 3.0;
struct SceneTone {
    bool active = false;
    float exposure = float(kBackdropWhite), contrast = 1.0f;
    float haze[3] = {0, 0, 0};              // linear light of the fog
    float vignette = 0.0f;
    float dark = 0.0f, darkAdd = 0.0f;      // weight and DarkAdd of the dark blendable: 1 lifts it
};
// Colour of the backdrop after exposure, haze and film curve; c and the result are sRGB, 0..1.
double toneOf(const SceneTone& tone, int channel, double c);
// The same as p0 + c (p1 + c (p2 + c (p3 + c (p4 + c p5)))), for the shader.
void toneCurve(const SceneTone& tone, int channel, float p[6]);
struct ScreenEffects {
    double vignette = 0, dof = 0, radial = 0, radialCenterX = 0.5, radialCenterY = 0.5;
    double dark = 0;                        // strength of darkFade
    bool drunkEnabled = false;
    int drunkLevel = 0;
    double time = 0;
    SceneTone tone;
};
struct WhiteOut {
    double opacity = 0;
    double r = 0, g = 0, b = 0;
};
struct Noise {
    double opacity = 0;
    double time = 0;
    double fps = 30;
};

enum class CmdKind : std::uint8_t {
    Clear = 0, Draw = 1, Quad = 2, Effects = 3, HandFallback = 4, WhiteOut = 5, Noise = 6
};

struct Command {
    CmdKind kind = CmdKind::Clear;
    std::uint8_t clearColor[4] = {0, 0, 0, 255};
    bool resetDepth = false;
    Draw3D draw;
    Quad2D quad;
    ScreenEffects fx;
    WhiteOut whiteOut;
    Noise noise;
    double handTime = 0;
};

// The 3D background of a frame for the GPU backend (R080). The backend keeps the finished
// picture and draws the scene commands again only when `scene`, `grade` or `dof` change.
struct Backdrop {
    std::uint64_t scene = 0;                    // number of the scene command list, 0 = none
    std::uint64_t grade = 0;                    // number of the tone settings
    double dof = 0;
    SceneTone tone;
    bool moved = false;                         // camera shake: see moveBackdrop
    double map[3][3] = {};                      // right, up and depth in the base view, linear in x, y, 1
};

// Camera shake: the picture drawn with `base` is shown as `cam` sees it, for points at the mean
// depth of the scene. Sets moved and map.
void moveBackdrop(Backdrop& b, const Camera3D& base, const Camera3D& cam, double depth);
// Place in the picture (0..1) of the point x, y (0..1) of the shaken view.
void backdropPlace(const Backdrop& b, double x, double y, float& u, float& v);

struct Frame {
    int width = 0, height = 0;
    Camera3D camera;
    Backdrop backdrop;
    Spot3D spot;
    int part = 0;                       // scene: 0 everything, 1 without the nearby batches, 2 only them
    std::vector<Command> commands;
    void reset(int w, int h) {
        width = w; height = h;
        camera = Camera3D{};
        backdrop = Backdrop{};
        spot = Spot3D{};
        part = 0;
        commands.clear();
        commands.reserve(256);
    }
    void addClear(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a, bool resetDepth = true) {
        Command c; c.kind = CmdKind::Clear;
        c.clearColor[0] = r; c.clearColor[1] = g; c.clearColor[2] = b; c.clearColor[3] = a;
        c.resetDepth = resetDepth;
        commands.push_back(std::move(c));
    }
    // BCS_NegaPulse (R083): the picture goes to a negative between `dark` (its bright places) and
    // `light` (its dark places) by `amount`. The result is linear in each channel of the target.
    void addNegative(double amount, const float light[3], const float dark[3], double contrast);
    void addGrade(const double drop[3], const double gain[3]);      // (target - drop) (1 + gain), R083
    void addDraw(Draw3D&& d) {
        Command c; c.kind = CmdKind::Draw; c.draw = std::move(d);
        commands.push_back(std::move(c));
    }
    void addQuad(Quad2D&& q) {
        Command c; c.kind = CmdKind::Quad; c.quad = std::move(q);
        commands.push_back(std::move(c));
    }
    void addEffects(const ScreenEffects& e) {
        Command c; c.kind = CmdKind::Effects; c.fx = e;
        commands.push_back(std::move(c));
    }
    void addHandFallback(double time) {
        Command c; c.kind = CmdKind::HandFallback; c.handTime = time;
        commands.push_back(std::move(c));
    }
    void addWhiteOut(double opacity, double r, double g, double b) {
        Command c; c.kind = CmdKind::WhiteOut;
        c.whiteOut.opacity = opacity; c.whiteOut.r = r; c.whiteOut.g = g; c.whiteOut.b = b;
        commands.push_back(std::move(c));
    }
    void addNoise(double opacity, double time, double fps) {
        Command c; c.kind = CmdKind::Noise;
        c.noise.opacity = opacity; c.noise.time = time; c.noise.fps = fps;
        commands.push_back(std::move(c));
    }
};

// Active recording target (set by Game::render or by legacy wrappers of Scene/Screen).
Frame* current();
class Scope {
public:
    explicit Scope(Frame& frame);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    Frame* previous = nullptr;
};

// GPU backend interface (Vita). When set, Game::render records commands and hands them to
// render() instead of executing the CPU reference path.
class Backend {
public:
    virtual ~Backend() = default;
    // scene: cached scene command list (nullptr if no 3D scene); rest: actors, effects, UI.
    virtual bool render(const Frame* scene, const Frame& rest) = 0;
    virtual void present() = 0;         // display queue swap
    virtual bool overlayWanted() const { return true; }
    // Wait for GPU work queued so far (used before freeing externally sampled video memory).
    virtual void finish() {}
};
void setBackend(Backend* backend);
Backend* backend();

// Frame timing statistics (microseconds), used for the trace and the Vita overlay.
struct Stats {
    std::uint64_t frames = 0;
    double lastBuildUs = 0, lastCpuUs = 0, lastRenderUs = 0; // build list / CPU exec / GPU
    double avgBuildUs = 0, avgRenderUs = 0;
    double fps = 0;
};
Stats& stats();
void recordBuild(double us);
void recordCpu(double us);
// Completed render-build counter (R074); video uses it to delay reusing a frame buffer
// that the GPU may still be sampling.
std::uint64_t frameSerial();
// Vita FPS/timing overlay (disabled on PC so test frames stay unchanged).
void setOverlayEnabled(bool enabled);
bool overlayEnabled();
void appendOverlay(Frame& frame);

namespace cpu {
// Executes a command list into an RGBA8 buffer (width*height*4 bytes, top row first).
void execute(const Frame& frame, std::uint8_t* rgba, int width, int height);
// Executes CanvasBox commands into a 32-bit display surface with row pitch in pixels.
void fillCanvas(const Frame& frame, std::uint32_t* base, int pitch);
}

} // namespace pv::gfx
