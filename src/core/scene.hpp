#pragma once
#include "core/mount.hpp"
#include "core/gfx.hpp"
#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// 3D scene of a level (R022): StaticMeshComponents of the level packages with their world
// transforms, LOD 0 geometry and a base colour texture per material slot. render() is a CPU
// rasterizer with a depth buffer and perspective-correct texturing: a reference to check the
// data on PC (and a fallback); the Vita path will draw the same lists with GXM.
namespace pv::scene {
using pv::io::U;
using pv::io::Byte;
struct Camera { double x=0, y=0, z=0, yaw=0, pitch=0, roll=0, fov=90; };   // UE units and degrees
struct Image { int w=0, h=0; std::vector<Byte> rgba; };
struct Draw {
    int mesh=-1;                            // index in meshes
    double m[12]{};                         // rows X, Y, Z axes (scaled), then translation
    std::vector<int> materials;             // material object per section's slot
    int owner=-1;                           // outer of the component (the level actor)
    int component=-1;                       // the component itself
    float lamp=1;                           // under the light of the board: brighter than the room (R078-EYE)
    float walk=1;                           // the same for the light of the first walk to the bar (walkLight)
    bool shaft=false;                       // the visible beam of a lamp: added over the finished room
    std::string package;                    // level package the component belongs to (sublevel visibility)
};
class Scene {
public:
    // Collects the StaticMeshComponents whose outer chain lies in one of the packages.
    void load(pv::io::Mount& mount,const std::vector<std::string>& packages);
    void loadPackage(pv::io::Mount& mount,const std::string& package);   // adds a streamed sublevel
    // The same level is entered again: only its own packages stay, as they were loaded.
    void rewind(const std::vector<std::string>& packages);
    // Records the scene (clear + 3D mesh batches) into a rendering command list.
    void render(pv::io::Mount& mount,const Camera& camera,gfx::Frame& frame,int width,int height);
    // Records only the meshes owned by the given actors (foreground: scoreboard), no clear.
    void renderOwners(pv::io::Mount& mount,const Camera& camera,gfx::Frame& frame,int width,int height,
                      const std::set<int>& owners);
    // Legacy convenience: records into a temporary list and executes it with the CPU backend.
    void render(pv::io::Mount& mount,const Camera& camera,Byte* rgba,int width,int height);
    // By pointer: the GPU cache knows a mesh by its address, and a streamed sublevel must not move the
    // others (the whole room was uploaded again after each one, R091).
    std::vector<std::shared_ptr<pv::io::StaticMeshData>> meshes;
    std::vector<int> meshObjects;
    std::vector<Draw> draws;
    std::map<std::string,int> failures;     // reason -> count
    std::size_t triangles=0;
    std::size_t culled=0;                   // draws outside the frustum in the last render
    // The scoreboard moves and its eyes light up (R083): places and visibility of its components now.
    const std::map<int,std::array<double,12>>* moved=nullptr;
    const std::set<int>* hiddenParts=nullptr;
    std::map<int,std::array<double,12>> turned;   // components of the room turned to the camera
    // Another material for a material of a component (the covered paintings of the search).
    std::map<int,std::map<int,int>> repainted;
    // Components with one of the materials within that distance of a point: repainted with `to`.
    int repaint(const double at[3],double reach,const std::set<int>& from,int to);
    std::set<int> hiddenOwners;             // actors hidden in game (SetActorHiddenInGame): not drawn
    std::set<int> skipOwners;               // foreground actors drawn by drawActors / renderOwners, not in the background
    float litScale=1, unlitScale=1;         // brightness of lit and unlit materials
    float litColor[3]={1,1,1};              // colour of the light on the lit ones
    bool counterLamp=false;                 // Draw::lamp counts
    bool blurred=false;                     // the depth of field is strong: what lies behind may be coarser
    double sharpDepth=0;                    // what lies within this distance stays out of the depth of field
    gfx::Spot3D spot;                       // the narrow lamp of the visible light sublevel (outer 0: none)
    // Reads that lamp: a SpotLightComponent narrower than 20 degrees that points down (R081).
    void readSpot(const pv::io::Objects& o,const std::string& package);
    std::set<std::string> hiddenPackages;   // sublevels hidden by ChobiScript HideSubLevel
private:
    void renderWith(pv::io::Mount& mount,const Camera& camera,gfx::Frame& frame,int width,int height,
                    const std::set<int>* onlyOwners);
    std::map<int,int> meshIndex;            // StaticMesh object -> meshes index
    std::map<int,int> textureOf;            // material object -> texture object (-1 none)
    std::map<int,Image> images;             // texture object -> decoded (small) RGBA
    int baseTexture(const pv::io::Objects& o,int material,int depth=0);
    const Image* image(pv::io::Mount& mount,int texture);
};
}
