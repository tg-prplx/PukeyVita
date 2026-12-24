#pragma once
#include <vector>

// Walk collision of the search mode (R035): a 2D solid grid of the level's StaticMesh
// triangles inside the capsule body band of the bar floor. A capsule (vertical, radius, half
// height) moves on the ground with sliding; the area outside the grid is not walkable.
namespace pv::scene { class Scene; }
namespace pv::collision {
struct World {
    double x0=-700, y0=-750, cell=12;
    int nx=0, ny=0;
    double zBase=94.001;
    std::vector<unsigned char> solid;
    // The same surfaces at every height (cells of `cell` cm from the floor up), for lines of sight (R083).
    int nz=0;
    std::vector<unsigned char> high;                        // bits, x first
    // Invisible walls of the actors that are there now (R084); they hide nothing.
    struct Wall { double lo[3], hi[3]; };
    std::vector<Wall> walls;
    // False when a surface stands between the two points; the last `slack` cm before `to` do not count.
    bool sees(const double from[3],const double to[3],double slack) const;
    bool empty() const { return solid.empty(); }
    bool inBounds(double x,double y) const;
    bool blocked(double x,double y,double z,double radius,double halfHeight) const;
    // Moves x,y by dx,dy along the ground with sliding along obstacles. Returns true when moved.
    bool move(double& x,double& y,double z,double dx,double dy,double radius,double halfHeight) const;
};
World buildScene(const pv::scene::Scene& scene);
}
