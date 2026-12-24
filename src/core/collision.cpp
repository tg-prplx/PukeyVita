#include "core/collision.hpp"
#include "core/scene.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pv::collision {
namespace {
constexpr double kPadHalf=90.0, kStep=15.0;
bool triRect(double ax,double ay,double bx,double by,double cx,double cy,double x0,double y0,double x1,double y1) {
    // Separating axis test of a triangle and an axis-aligned rectangle in 2D.
    if (std::max({ax,bx,cx})<=x0 || std::min({ax,bx,cx})>=x1) return false;
    if (std::max({ay,by,cy})<=y0 || std::min({ay,by,cy})>=y1) return false;
    const double px[3]={ax,bx,cx}, py[3]={ay,by,cy};
    const double rx[4]={x0,x1,x1,x0}, ry[4]={y0,y0,y1,y1};
    for (int e=0;e<3;++e) {
        const int f=(e+1)%3;
        const double ex=px[f]-px[e], ey=py[f]-py[e];
        const double nx=-ey, ny=ex;
        double tmin=1e30, tmax=-1e30, rmin=1e30, rmax=-1e30;
        for (int k=0;k<3;++k) { const double d=px[k]*nx+py[k]*ny; tmin=std::min(tmin,d); tmax=std::max(tmax,d); }
        for (int k=0;k<4;++k) { const double d=rx[k]*nx+ry[k]*ny; rmin=std::min(rmin,d); rmax=std::max(rmax,d); }
        if (tmax<=rmin || rmax<=tmin) return false;
    }
    return true;
}
bool cellCircle(double cx,double cy,double x0,double y0,double x1,double y1,double radius) {
    if (cx+radius<=x0 || cx-radius>=x1 || cy+radius<=y0 || cy-radius>=y1) return false;
    const double nx=std::max(x0,std::min(cx,x1));
    const double nyv=std::max(y0,std::min(cy,y1));
    const double dx=cx-nx, dy=cy-nyv;
    return dx*dx+dy*dy<radius*radius;
}
}
bool World::inBounds(double x,double y) const {
    return x>x0 && y>y0 && x<x0+nx*cell && y<y0+ny*cell;
}
bool World::blocked(double x,double y,double z,double radius,double halfHeight) const {
    if (solid.empty()) return false;
    for (const Wall& w:walls)
        if (z+halfHeight>w.lo[2] && z-halfHeight<w.hi[2] && cellCircle(x,y,w.lo[0],w.lo[1],w.hi[0],w.hi[1],radius)) return true;
    if (std::fabs(z-zBase)>150.0) return false;   // other floor (toilet): no grid
    if (!inBounds(x,y)) return true;
    const int ix0=std::max(0,int(std::floor((x-radius-x0)/cell)));
    const int ix1=std::min(nx-1,int(std::floor((x+radius-x0)/cell)));
    const int iy0=std::max(0,int(std::floor((y-radius-y0)/cell)));
    const int iy1=std::min(ny-1,int(std::floor((y+radius-y0)/cell)));
    for (int iy=iy0;iy<=iy1;++iy) for (int ix=ix0;ix<=ix1;++ix) {
        if (!solid[std::size_t(iy)*std::size_t(nx)+std::size_t(ix)]) continue;
        if (cellCircle(x,y,x0+ix*cell,y0+iy*cell,x0+(ix+1)*cell,y0+(iy+1)*cell,radius)) return true;
    }
    return false;
}
bool World::move(double& x,double& y,double z,double dx,double dy,double radius,double halfHeight) const {
    if (solid.empty()) return false;
    const double startX=x, startY=y;
    const double length=std::hypot(dx,dy);
    if (length<=0) return false;
    const int steps=std::max(1,int(std::ceil(length/4.0)));
    const double sx=dx/steps, sy=dy/steps;
    const bool oldBlocked=blocked(x,y,z,radius,halfHeight);
    for (int k=0;k<steps;++k) {
        const double toX=x+sx, toY=y+sy;
        if (!blocked(toX,toY,z,radius,halfHeight) || oldBlocked) { x=toX; y=toY; continue; }
        // Slide along the obstacle, also around a corner: the smallest turn that is free, and the part
        // of the step that points there (R085; the two axes alone left the player stuck at a pillar).
        for (int turn=1;turn<=34;++turn) {                      // up to 85 degrees: nearly straight at a wall
            const double angle=(turn+1)/2*5.0*3.14159265358979/180*(turn&1 ? 1 : -1);
            const double c=std::cos(angle), s=std::sin(angle);
            const double tx=(sx*c-sy*s)*c, ty=(sx*s+sy*c)*c;
            if (blocked(x+tx,y+ty,z,radius,halfHeight)) continue;
            x+=tx; y+=ty;
            break;
        }
    }
    return x!=startX || y!=startY;
}
bool World::sees(const double from[3],const double to[3],double slack) const {
    if (high.empty()) return true;
    const double d[3]={to[0]-from[0],to[1]-from[1],to[2]-from[2]};
    const double length=std::sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
    for (double t=10;t<length-slack;t+=cell*0.5) {
        const double k=t/length;
        const int x=int(std::floor((from[0]+d[0]*k-x0)/cell)), y=int(std::floor((from[1]+d[1]*k-y0)/cell));
        const int z=int(std::floor((from[2]+d[2]*k)/cell));
        if (x<0 || y<0 || z<0 || x>=nx || y>=ny || z>=nz) continue;
        const std::size_t at=(std::size_t(z)*std::size_t(ny)+std::size_t(y))*std::size_t(nx)+std::size_t(x);
        if (high[at>>3]&(1u<<(at&7))) return false;
    }
    return true;
}
// A vertex in the world and in the cells of the grid.
struct Point { double p[3]; int c[3]; };
inline int cellOf(double v) { const int i=int(v); return i-(v<i); }
inline void markCell(World& w,int x,int y,int z) {
    if (x<0 || y<0 || z<0 || x>=w.nx || y>=w.ny || z>=w.nz) return;
    const std::size_t at=(std::size_t(z)*std::size_t(w.ny)+std::size_t(y))*std::size_t(w.nx)+std::size_t(x);
    w.high[at>>3]|=(unsigned char)(1u<<(at&7));
}
// Marks the cells the triangle passes through (points of it no more than half a cell apart). Most of
// the million triangles are smaller than that: their corners are enough.
void markHigh(World& w,const Point& a,const Point& b,const Point& c) {
    markCell(w,a.c[0],a.c[1],a.c[2]);
    if (b.c[0]!=a.c[0] || b.c[1]!=a.c[1] || b.c[2]!=a.c[2]) markCell(w,b.c[0],b.c[1],b.c[2]);
    else if (c.c[0]==a.c[0] && c.c[1]==a.c[1] && c.c[2]==a.c[2]) return;
    markCell(w,c.c[0],c.c[1],c.c[2]);
    const Point* v[3]={&a,&b,&c};
    double side[3];                                          // side[k] is opposite to the corner k
    for (int k=0;k<3;++k) {
        const double* s=v[(k+1)%3]->p; const double* t=v[(k+2)%3]->p;
        side[k]=std::fabs(s[0]-t[0])+std::fabs(s[1]-t[1])+std::fabs(s[2]-t[2]);
    }
    const int apex=side[0]>=side[1] && side[0]>=side[2] ? 0 : side[1]>=side[2] ? 1 : 2;
    const double half=w.cell*0.5;
    if (side[apex]<=half) return;
    // Rows go from the corner between the two shorter sides: a long thin triangle needs one or two.
    const double* o=v[apex]->p; const double* e=v[(apex+1)%3]->p; const double* f=v[(apex+2)%3]->p;
    const int rows=std::min(400,std::max(1,int(std::ceil(side[(apex+2)%3]/half))));
    for (int i=0;i<=rows;++i) {
        const double p=double(i)/rows;
        const int n=std::min(400,std::max(1,int(std::ceil(side[(apex+1)%3]*(1-p)/half))));
        for (int j=0;j<=n;++j) {
            const double q=(1-p)*j/n, r=1-p-q;
            markCell(w,cellOf((o[0]*r+e[0]*p+f[0]*q-w.x0)/w.cell),cellOf((o[1]*r+e[1]*p+f[1]*q-w.y0)/w.cell),
                     cellOf((o[2]*r+e[2]*p+f[2]*q)/w.cell));
        }
    }
}
World buildScene(const pv::scene::Scene& scene) {
    World w;
    w.x0=-700; w.y0=-750; w.cell=12;
    w.nx=int(std::ceil(1500.0/w.cell));
    w.ny=int(std::ceil(1050.0/w.cell));
    w.zBase=94.001;
    w.solid.assign(std::size_t(w.nx)*std::size_t(w.ny),0);
    w.nz=34;
    w.high.assign((std::size_t(w.nx)*std::size_t(w.ny)*std::size_t(w.nz)+7)/8,0);
    const double bandLo=w.zBase-kPadHalf+kStep, bandHi=w.zBase+kPadHalf;
    std::vector<Point> points;
    for (const pv::scene::Draw& d:scene.draws) {
        if (d.mesh<0 || std::size_t(d.mesh)>=scene.meshes.size()) continue;
        const pv::io::StaticMeshData& mesh=*scene.meshes[std::size_t(d.mesh)];
        if (mesh.indices.size()<3 || mesh.positions.empty()) continue;
        // Draw AABB vs region and height band.
        const double* box=mesh.bounds;
        double lo[3]={1e30,1e30,1e30}, hi[3]={-1e30,-1e30,-1e30};
        const double corners[8][3]={
            {-1,-1,-1},{1,-1,-1},{-1,1,-1},{1,1,-1},{-1,-1,1},{1,-1,1},{-1,1,1},{1,1,1}};
        for (const auto& c:corners) {
            const double lx=box[0]+c[0]*box[3], ly=box[1]+c[1]*box[4], lz=box[2]+c[2]*box[5];
            const double x=lx*d.m[0]+ly*d.m[3]+lz*d.m[6]+d.m[9];
            const double y=lx*d.m[1]+ly*d.m[4]+lz*d.m[7]+d.m[10];
            const double z=lx*d.m[2]+ly*d.m[5]+lz*d.m[8]+d.m[11];
            lo[0]=std::min(lo[0],x); lo[1]=std::min(lo[1],y); lo[2]=std::min(lo[2],z);
            hi[0]=std::max(hi[0],x); hi[1]=std::max(hi[1],y); hi[2]=std::max(hi[2],z);
        }
        if (hi[0]<=w.x0 || lo[0]>=w.x0+w.nx*w.cell || hi[1]<=w.y0 || lo[1]>=w.y0+w.ny*w.cell) continue;
        // Small things do not hide what stands behind them; the beam of the lamp and the light hide nothing.
        const bool big=!d.shaft && hi[2]>0 && lo[2]<w.nz*w.cell &&
            std::max({hi[0]-lo[0],hi[1]-lo[1],hi[2]-lo[2]})>50;
        const bool band=hi[2]>bandLo && lo[2]<bandHi;
        if (!band && !big) continue;
        // Every corner is used by several triangles: it is placed once (R087, this took a third of the
        // time of the first load).
        points.resize(mesh.positions.size()/3);
        for (std::size_t k=0;k<points.size();++k) {
            const float* p=&mesh.positions[k*3];
            Point& q=points[k];
            for (int a=0;a<3;++a) q.p[a]=p[0]*d.m[a]+p[1]*d.m[3+a]+p[2]*d.m[6+a]+d.m[9+a];
            q.c[0]=cellOf((q.p[0]-w.x0)/w.cell);
            q.c[1]=cellOf((q.p[1]-w.y0)/w.cell);
            q.c[2]=cellOf(q.p[2]/w.cell);
        }
        const std::size_t n=mesh.indices.size();
        for (std::size_t t=0;t+2<n;t+=3) {
            const std::size_t i0=mesh.indices[t], i1=mesh.indices[t+1], i2=mesh.indices[t+2];
            if (i0>=points.size() || i1>=points.size() || i2>=points.size()) continue;
            const Point &a=points[i0], &b=points[i1], &c=points[i2];
            if (big) markHigh(w,a,b,c);
            if (!band || (a.p[2]<=bandLo && b.p[2]<=bandLo && c.p[2]<=bandLo) || (a.p[2]>=bandHi && b.p[2]>=bandHi && c.p[2]>=bandHi)) continue;
            // The usual small one stands in a cell that is already taken.
            if (a.c[0]==b.c[0] && a.c[0]==c.c[0] && a.c[1]==b.c[1] && a.c[1]==c.c[1] && a.c[0]>=0 && a.c[1]>=0 && a.c[0]<w.nx && a.c[1]<w.ny &&
                w.solid[std::size_t(a.c[1])*std::size_t(w.nx)+std::size_t(a.c[0])]) continue;
            const double ax=a.p[0], ay=a.p[1], bx=b.p[0], by=b.p[1], cx=c.p[0], cy=c.p[1];
            const double minx=std::min({ax,bx,cx}), maxx=std::max({ax,bx,cx});
            const double miny=std::min({ay,by,cy}), maxy=std::max({ay,by,cy});
            if (maxx<=w.x0 || minx>=w.x0+w.nx*w.cell || maxy<=w.y0 || miny>=w.y0+w.ny*w.cell) continue;
            const int gx0=std::max(0,int(std::floor((minx-w.x0)/w.cell)));
            const int gx1=std::min(w.nx-1,int(std::floor((maxx-w.x0)/w.cell)));
            const int gy0=std::max(0,int(std::floor((miny-w.y0)/w.cell)));
            const int gy1=std::min(w.ny-1,int(std::floor((maxy-w.y0)/w.cell)));
            for (int gy=gy0;gy<=gy1;++gy) for (int gx=gx0;gx<=gx1;++gx) {
                if (w.solid[std::size_t(gy)*std::size_t(w.nx)+std::size_t(gx)]) continue;
                const double x0=w.x0+gx*w.cell, y0=w.y0+gy*w.cell;
                if (triRect(ax,ay,bx,by,cx,cy,x0,y0,x0+w.cell,y0+w.cell))
                    w.solid[std::size_t(gy)*std::size_t(w.nx)+std::size_t(gx)]=1;
            }
        }
    }
    return w;
}
}
