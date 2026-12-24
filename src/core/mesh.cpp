#include "core/mesh.hpp"
#include "core/memstat.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace pv::io {
namespace {
U le32(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
float half(unsigned h) {
    const unsigned s=(h>>15)&1, e=(h>>10)&31, m=h&1023;
    float v;
    if (!e) v=float(m)/1024.0f/16384.0f;
    else if (e==31) v=65504.0f;
    else { v=1.0f+float(m)/1024.0f; for (unsigned k=15;k<e;++k) v*=2; for (unsigned k=e;k<15;++k) v/=2; }
    return s ? -v : v;
}
struct Cursor {
    const Byte* d;
    U end, p;
    bool ok=true;
    const Byte* take(U k) {
        if (!ok || k>end-p) { ok=false; return nullptr; }
        const Byte* r=d+p;
        p+=k;
        return r;
    }
    U u32() { const Byte* r=take(4); return r ? le32(r) : 0; }
    double f64() { const Byte* r=take(8); double v=0; if (r) std::memcpy(&v,r,8); return v; }
};
}
// UStaticMesh::Serialize (cooked): GUID flag, strip flags, bCooked, BodySetup, NavCollision,
// LightingGuid, Sockets[], LOD count; per LOD: strip flags, Sections[] (MaterialIndex,
// FirstIndex, NumTriangles, MinVertexIndex, MaxVertexIndex, 5 bool32), section bounds
// (FBoxSphereBounds, 7 doubles), MaxDeviation, bIsLODCookedOut, bInlined, u32, then the buffers:
// strip flags, FPositionVertexBuffer (stride, count, bulk: element size, count, data),
// FStaticMeshVertexBuffer (strip flags, NumTexCoords, NumVertices, full-precision UVs,
// high-precision tangents, tangents bulk, UV bulk), FColorVertexBuffer (strip flags, stride,
// count, bulk if count), FRawStaticIndexBuffer (b32Bit, bulk of bytes).
bool parseStaticMesh(const Byte* d,U n,U body,U size,U tail,StaticMeshData& m,std::string* why) {
    m=StaticMeshData{};
    auto fail=[&](const char* w) { if (why) *why=w; return false; };
    if (!d || body>n || size>n-body || tail>size) return fail("bounds");
    Cursor c{d,body+size,body+tail};
    if (c.u32()) c.take(16);
    c.take(2);
    if (c.u32()!=1) return fail("not cooked");
    c.u32(); c.u32();                               // BodySetup, NavCollision
    c.take(16);                                     // LightingGuid
    const U sockets=c.u32();
    if (!c.ok || sockets>4096) return fail("sockets");
    c.take(4*sockets);
    m.lods=c.u32();
    if (!c.ok || !m.lods || m.lods>8) return fail("lod count");
    c.take(2);
    const U sections=c.u32();
    if (!c.ok || !sections || sections>256) return fail("sections");
    for (U k=0;k<sections;++k) {
        MeshSection s;
        s.material=c.u32(); s.first=c.u32(); s.triangles=c.u32();
        c.take(8+20);                               // min/max vertex index, 5 flags
        m.sections.push_back(s);
    }
    for (double& b:m.bounds) b=c.f64();
    c.u32();                                        // MaxDeviation
    const U cookedOut=c.u32(), inlined=c.u32();
    c.u32();
    if (!c.ok || cookedOut || !inlined) return fail("lod 0 not inline");
    c.take(2);
    const U stride=c.u32(), vertices=c.u32(), elem=c.u32(), count=c.u32();
    if (!c.ok || stride!=12 || elem!=12 || count!=vertices || !vertices || vertices>(1u<<22)) return fail("positions");
    const Byte* pos=c.take(12*vertices);
    if (!pos) return fail("position data");
    m.vertices=vertices;
    m.positions.resize(std::size_t(vertices)*3);
    std::memcpy(m.positions.data(),pos,m.positions.size()*4);
    c.take(2);
    m.uvChannels=c.u32();
    const U uvVertices=c.u32(), fullUV=c.u32(), highTangents=c.u32();
    const U tElem=c.u32(), tCount=c.u32();
    if (!c.ok || uvVertices!=vertices || !m.uvChannels || m.uvChannels>8 || tCount!=vertices ||
        tElem!=(highTangents ? 16u : 8u)) return fail("tangents");
    c.take(tElem*tCount);
    const U uElem=c.u32(), uCount=c.u32();
    if (!c.ok || uCount!=vertices*m.uvChannels || uElem!=(fullUV ? 8u : 4u)) return fail("uv");
    const Byte* uv=c.take(uElem*uCount);
    if (!uv) return fail("uv data");
    m.uvs.resize(std::size_t(vertices)*2);
    for (U v=0;v<vertices;++v) {
        const Byte* e=uv+std::size_t(v)*m.uvChannels*uElem;
        if (fullUV) { std::memcpy(&m.uvs[2*v],e,8); }
        else { m.uvs[2*v]=half(e[0]|(e[1]<<8)); m.uvs[2*v+1]=half(e[2]|(e[3]<<8)); }
    }
    c.take(2);
    const U cStride=c.u32(), cCount=c.u32();
    if (cCount) {
        const U ce=c.u32(), cc=c.u32();
        if (!c.ok || ce!=4 || cc!=cCount) return fail("colors");
        c.take(4*cc);
    }
    (void)cStride;
    const U wide=c.u32(), iElem=c.u32(), iBytes=c.u32();
    if (!c.ok || iElem!=1 || wide>1 || iBytes%(wide ? 4 : 2)) return fail("indices");
    const Byte* ix=c.take(iBytes);
    if (!ix) return fail("index data");
    const U total=iBytes/(wide ? 4 : 2);
    m.indices.resize(total);
    for (U k=0;k<total;++k) m.indices[k]=wide ? le32(ix+4*k) : U(ix[2*k]|(ix[2*k+1]<<8));
    for (U k:m.indices) if (k>=vertices) return fail("index range");
    for (auto& s:m.sections) if (s.first>total || s.triangles*3>total-s.first) return fail("section range");
    pv::memstat::trackVector(m.positions.data(),pv::memstat::Cat::meshes,m.positions.capacity()*sizeof(float),m.vertices,"vertices");
    pv::memstat::trackVector(m.uvs.data(),pv::memstat::Cat::meshes,m.uvs.capacity()*sizeof(float),0,"uvs");
    pv::memstat::trackVector(m.indices.data(),pv::memstat::Cat::meshes,m.indices.capacity()*sizeof(U),m.indices.size(),"indices");
    pv::memstat::trackVector(m.sections.data(),pv::memstat::Cat::meshes,m.sections.capacity()*sizeof(MeshSection),0,"sections");
    return true;

}
// Vertex clustering on grids that follow the size of the mesh: a relief of ten thousand triangles is
// eighteen points wide on the screen. Scene::renderWith takes a level only from where its cell is about
// a picture point. Every level is made from the one before.
namespace {
// Numbers for 64-bit keys, in the order in which they first come.
struct Numbering {
    std::vector<std::uint64_t> keys;
    std::vector<U> slots;
    U count=0;
    void reset(std::size_t wanted) {
        std::size_t size=16;
        while (size<wanted*2) size*=2;
        keys.assign(size,0);
        slots.assign(size,~0u);
        count=0;
    }
    U operator()(std::uint64_t key) {
        const std::size_t mask=keys.size()-1;
        std::size_t at=std::size_t((key*0x9E3779B97F4A7C15ull)>>24)&mask;
        while (slots[at]!=~0u && keys[at]!=key) at=(at+1)&mask;
        if (slots[at]==~0u) { slots[at]=count++; keys[at]=key; }
        return slots[at];
    }
};
}
void simplifyMesh(const StaticMeshData& m,StaticMeshData::Levels& levels) {
    struct Done { StaticMeshData::Levels& l; ~Done() { l.ready.store(true,std::memory_order_release); } } done{levels};
    constexpr U kEnough=1500;                        // triangles: smaller meshes stay as they are
    constexpr int kParts[]={256,128,56,24};         // cells along the radius of the mesh
    if (m.triangles()<kEnough || !(m.bounds[6]>0)) return;
    const StaticMeshData* from=&m;
    Numbering places, corners;
    std::vector<U> placeOf, cornerOf, cornerPlace;  // of a vertex, of a vertex, of a new vertex
    std::vector<float> normals, middle, weight, uvWeight;
    double low[3];
    for (int k=0;k<3;++k) low[k]=m.bounds[k]-m.bounds[3+k];
    for (const int parts:kParts) {
        const float cell=float(m.bounds[6]/parts);
        const std::size_t count=from->vertices;
        normals.assign(3*count,0.0f);
        for (std::size_t i=0;i+2<from->indices.size();i+=3) {
            const U* ids=&from->indices[i];
            const float *a=&from->positions[3*std::size_t(ids[0])], *b=&from->positions[3*std::size_t(ids[1])], *c=&from->positions[3*std::size_t(ids[2])];
            const float e[3]={b[0]-a[0],b[1]-a[1],b[2]-a[2]}, f[3]={c[0]-a[0],c[1]-a[1],c[2]-a[2]};
            const float n[3]={e[1]*f[2]-e[2]*f[1],e[2]*f[0]-e[0]*f[2],e[0]*f[1]-e[1]*f[0]};
            for (int v=0;v<3;++v) for (int k=0;k<3;++k) normals[3*std::size_t(ids[v])+std::size_t(k)]+=n[k];
        }
        places.reset(count);
        corners.reset(count);
        placeOf.resize(count);
        cornerOf.resize(count);
        cornerPlace.clear(); middle.clear(); weight.clear(); uvWeight.clear();
        auto out=std::make_shared<StaticMeshData>();
        for (std::size_t v=0;v<count;++v) {
            const float *p=&from->positions[3*v], *t=&from->uvs[2*v], *n=&normals[3*v];
            std::uint64_t key=0;
            for (int k=0;k<3;++k) key=(key<<14)|(std::uint64_t(std::max(0.0,(p[k]-low[k])/cell+1))&16383);
            const U place=placeOf[v]=places(key);
            if (place==weight.size()) { weight.push_back(0); middle.insert(middle.end(),3,0.0f); }
            for (int k=0;k<3;++k) middle[3*std::size_t(place)+std::size_t(k)]+=p[k];
            ++weight[place];
            // Seams of the texture and hard edges keep vertices of their own at one common place.
            const float length=std::sqrt(n[0]*n[0]+n[1]*n[1]+n[2]*n[2])+1e-20f;
            key=place;
            for (int k=0;k<2;++k) key=(key<<14)|(std::uint64_t(std::int64_t(std::floor(t[k]*8)))&16383);
            for (int k=0;k<3;++k) key=(key<<2)|std::uint64_t(n[k]>0.5f*length ? 2 : n[k]<-0.5f*length ? 0 : 1);
            const U corner=cornerOf[v]=corners(key);
            if (corner==cornerPlace.size()) { cornerPlace.push_back(place); uvWeight.push_back(0); out->uvs.insert(out->uvs.end(),2,0.0f); }
            for (int k=0;k<2;++k) out->uvs[2*std::size_t(corner)+std::size_t(k)]+=t[k];
            ++uvWeight[corner];
        }
        for (const MeshSection& s:from->sections) {
            MeshSection now=s;
            now.first=U(out->indices.size());
            for (U i=s.first;i<s.first+3*s.triangles;i+=3) {
                const U a=from->indices[i], b=from->indices[i+1], c=from->indices[i+2];
                if (placeOf[a]==placeOf[b] || placeOf[b]==placeOf[c] || placeOf[a]==placeOf[c]) continue;
                out->indices.insert(out->indices.end(),{cornerOf[a],cornerOf[b],cornerOf[c]});
            }
            now.triangles=(U(out->indices.size())-now.first)/3;
            out->sections.push_back(now);
        }
        const U triangles=out->triangles();
        if (triangles*5>from->triangles()*3) continue;      // hardly smaller than the level before
        out->vertices=U(cornerPlace.size());
        out->positions.resize(3*cornerPlace.size());
        for (std::size_t v=0;v<cornerPlace.size();++v) {
            const std::size_t place=cornerPlace[v];
            for (std::size_t k=0;k<3;++k) out->positions[3*v+k]=middle[3*place+k]/weight[place];
            for (std::size_t k=0;k<2;++k) out->uvs[2*v+k]/=uvWeight[v];
        }
        out->uvChannels=1;
        out->lods=1;
        std::memcpy(out->bounds,m.bounds,sizeof(m.bounds));
        out->uvs.shrink_to_fit();
        out->indices.shrink_to_fit();
        from=out.get();
        levels.list.push_back({cell,std::move(out)});
        if (triangles<kEnough/2) break;
    }
}
}