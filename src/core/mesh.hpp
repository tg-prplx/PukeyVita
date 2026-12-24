#pragma once
#include "core/texture.hpp"
#include <atomic>
#include <memory>
#include <string>
#include <vector>

// Cooked UStaticMesh render data (R022, 3D scene of the game's maps): LOD 0 vertex positions,
// first UV channel, triangle indices and sections (material slot, index range). Layout measured
// on this build (UE 5.8), see docs/LOG.md R022 stage 11.
namespace pv::io {
struct MeshSection { U material=0, first=0, triangles=0; };
struct StaticMeshData {
    U vertices=0, uvChannels=0;
    std::vector<float> positions;       // x y z per vertex, centimetres, UE axes (X fwd, Y right, Z up)
    std::vector<float> uvs;             // u v per vertex, channel 0
    std::vector<U> indices;
    std::vector<MeshSection> sections;
    double bounds[7]{};                 // origin x y z, extent x y z, sphere radius
    U lods=0;
    // The same mesh for a camera further away, from fine to coarse: what lies within `cell` units
    // is one vertex. The game's detailed meshes come without LODs (the original leaves that to Nanite).
    struct Level { float cell=0; std::shared_ptr<StaticMeshData> mesh; };
    struct Levels { std::atomic<bool> ready{false}; std::vector<Level> list; };   // list: read once ready
    std::shared_ptr<Levels> levels;
    U triangles() const { U n=0; for (auto& s:sections) n+=s.triangles; return n; }
};
void simplifyMesh(const StaticMeshData& m,StaticMeshData::Levels& out);   // any thread
// d: package bytes; body, size, tail as in Object. Only inline LOD 0 is read.
bool parseStaticMesh(const Byte* d,U n,U body,U size,U tail,StaticMeshData& out,std::string* why=nullptr);
}
