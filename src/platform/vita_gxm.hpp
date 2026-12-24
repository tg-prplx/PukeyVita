#pragma once
// Vita GXM rendering backend (R035): initializes sceGxm, loads libshacccg.suprx (or the
// cached .gxp shaders), compiles the Cg shaders at run time, and executes gfx::Frame command
// lists on the GPU. If anything fails, startGxm returns nullptr with a reason and vita.cpp
// keeps using the CPU reference backend.
#include "core/gfx.hpp"
#include <string>

namespace pv::platform {
// Safe mode flags from ux0:data/PukeyVita/gxmsafe.txt (R052).
enum GxmSafeFlag : unsigned {
    GxmSafeNoPost = 1u << 0,   // skip post effects/overlay, draw directly into display
    GxmSafeNo3d   = 1u << 1,   // skip 3D meshes and sprite batches
    GxmSafeNoTex  = 1u << 2,   // replace every texture with whiteTex
};
void gxmSetSafeMode(unsigned flags);
gfx::Backend* startGxm(std::string* error = nullptr);
void stopGxm();
bool gxmShaderCacheWritable();
// Diagnostic display test (R050): 0=A clear display red, 1=B + white UI rectangle,
// 2=C + textured rectangle, 3=D same as C through an offscreen target copied to display.
void gxmTestFrame(gfx::Backend* backend, int step);
}
