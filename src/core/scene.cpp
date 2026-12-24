#include "core/scene.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace pv::scene {
using pv::io::Value;
using pv::io::Objects;
namespace {
constexpr double degrees=3.14159265358979323846/180.0;
// How much of the light of LV_Sandbox_MainGame_Light_Event000 a mesh gets: its lamps are weak and stand
// at the counter and at the wall with the paintings, the ceiling is black. Measured on reference 07.
float walkLight(const std::string& mesh,const double at[12]) {
    if (mesh=="SM_Ceilingarch01") return 0;
    if (mesh=="SM_Door01") return 0.13f;
    if (mesh=="SM_Table01") return 2;
    if (mesh.compare(0,10,"SM_Picture")==0) return at[10]>100 ? 1.6f : 1.0f;
    if (mesh=="SM_Floor01") return 1.15f;
    if (at[11]>100 && at[11]<200 && at[10]>-200 && at[10]<-100) return 0.4f;       // on the counter
    return 1;
}
// child (relative to parent) then parent: world = child * parent.
void compose(const double c[12],const double p[12],double out[12]) {
    double r[12];
    for (int row=0;row<4;++row) {
        const double x=c[3*row], y=c[3*row+1], z=c[3*row+2];
        for (int k=0;k<3;++k) r[3*row+k]=x*p[k]+y*p[3+k]+z*p[6+k]+(row==3 ? p[9+k] : 0);
    }
    std::memcpy(out,r,sizeof(r));
}
// Material blend mode / two-sidedness / opacity mask clip along the MaterialInstance parent
// chain (R040). Defaults: opaque, single-sided, clip 0.3333 for masked materials.
struct MatInfo {
    gfx::MaterialBlend blend=gfx::MaterialBlend::Opaque;
    float alphaClip=0;
    bool twoSided=false;
    bool unlit=false;   // BaseM_UnLit*: the bottles on the shelves, not lit and not graded
};
void readMaterialInfo(const Objects& o,int material,MatInfo& mi) {
    bool blendSet=false, twoSet=false;
    int clipObject=-1;
    auto vnum=[](const Value* v,double def) {
        if (!v) return def;
        return v->kind==pv::io::Kind::float32 || v->kind==pv::io::Kind::float64 ? v->f : double(v->i);
    };
    for (int depth=0;material>=0 && depth<8 && std::size_t(material)<o.all.size();++depth) {
        if (o.all[std::size_t(material)].name.find("UnLit")!=std::string::npos) mi.unlit=true;
        const Value* ov=o.property(material,"BasePropertyOverrides");
        if (!blendSet && ov) if (const Value* v=ov->field("BlendMode")) {
            const double m=vnum(v,-1);
            if (m>=-0.5 && m<=5.5) { mi.blend=gfx::MaterialBlend(int(m+0.5)); blendSet=true; }
        }
        if (!twoSet && ov) if (const Value* v=ov->field("TwoSided")) {
            mi.twoSided=(v->kind==pv::io::Kind::boolean ? v->i!=0 : v->f!=0); twoSet=true;
        }
        if (clipObject<0 && ov) if (const Value* v=ov->field("OpacityMaskClipValue")) {
            const double c=vnum(v,0);
            if (c>0) { mi.alphaClip=float(c); clipObject=material; }
        }
        if (!blendSet) if (const Value* v=o.property(material,"BlendMode")) {
            const double m=vnum(v,-1);
            if (m>=-0.5 && m<=5.5) { mi.blend=gfx::MaterialBlend(int(m+0.5)); blendSet=true; }
        }
        if (!twoSet) if (const Value* v=o.property(material,"TwoSided")) {
            mi.twoSided=(v->kind==pv::io::Kind::boolean ? v->i!=0 : v->f!=0); twoSet=true;
        }
        const auto& ob=o.all[std::size_t(material)];
        if (ob.cls!="MaterialInstanceConstant" && ob.cls!="MaterialInstanceDynamic" && ob.cls!="MaterialInstance") break;
        const Value* parent=o.property(material,"Parent");
        if (!parent || parent->object<0) break;
        material=parent->object;
    }
    if (mi.blend==gfx::MaterialBlend::Masked) { if (mi.alphaClip<=0) mi.alphaClip=0.3333f; }
    else mi.alphaClip=0;
}
}
// The light panels behind the bottles (material bottlelight: emissive colour "Param", far above
// white). kPanel is measured on reference 09, the bleaching of bright colours is by eye; the picture
// of the room holds light up to gfx::kBackdropWhite (R083).
constexpr double kPanel=0.0415;
bool emissiveColor(const Objects& o,int material,std::uint8_t out[3]) {
    double c[3]={-1,-1,-1};
    for (int depth=0;material>=0 && depth<8 && std::size_t(material)<o.all.size();++depth) {
        if (c[0]<0) if (const Value* params=o.property(material,"VectorParameterValues"))
            for (const Value& p:params->items) {
                const Value* info=p.field("ParameterInfo");
                const Value* name=info ? info->field("Name") : nullptr;
                const Value* value=p.field("ParameterValue");
                if (!name || name->s!="Param" || !value) continue;
                const char* const channel[3]={"R","G","B"};
                for (int k=0;k<3;++k) if (const Value* v=value->field(channel[k])) c[k]=v->f;
            }
        if (o.all[std::size_t(material)].name=="bottlelight") {
            if (c[0]<0 || c[1]<0 || c[2]<0) return false;
            const double bleach=0.04*(0.2126*c[0]+0.7152*c[1]+0.0722*c[2]);
            for (int k=0;k<3;++k) out[k]=std::uint8_t(255*std::pow(std::min(1.0,(c[k]+bleach)*kPanel/gfx::kBackdropWhite),1/2.2)+0.5);
            return true;
        }
        const Value* parent=o.property(material,"Parent");
        if (!parent) return false;
        material=parent->object;
    }
    return false;
}
// /Engine/BasicShapes/Plane is not in the game's packages: a 100x100 quad in local XY facing +Z.
constexpr int kPlaneMesh=0x7ffffffe;
constexpr int kLevelKey=1<<24;                      // GPU cache key of a simplified level: far above the object numbers
constexpr double kCellPerPoint=1.5, kCellBlurred=6.0;   // cell of a simplified mesh in picture points
pv::io::StaticMeshData planeMesh() {
    pv::io::StaticMeshData p;
    p.vertices=4; p.uvChannels=1; p.lods=1;
    p.positions={-50,-50,0, 50,-50,0, 50,50,0, -50,50,0};
    p.uvs={0,0, 1,0, 1,1, 0,1};
    p.indices={0,2,1, 0,3,2};     // the front faces of the game's meshes turn the other way (R087)
    pv::io::MeshSection section;
    section.triangles=2;
    p.sections.push_back(section);
    p.bounds[3]=p.bounds[4]=50; p.bounds[6]=70.8;
    return p;
}
// /Engine/BasicShapes/Cone: 100 units high and wide, the tip up. Only the side is needed, and only
// below the lamp itself (EventSpotSource, a tenth of the height under the tip).
constexpr int kConeMesh=0x7ffffffd;
pv::io::StaticMeshData coneMesh() {
    pv::io::StaticMeshData p;
    constexpr int sides=32;
    constexpr double cut=0.0965, top=50-100*cut, tip=50*cut;
    p.vertices=sides*4; p.uvChannels=1; p.lods=1;
    for (int k=0;k<sides;++k) {
        const double a=360.0*degrees*k/sides, b=360.0*degrees*(k+1)/sides;
        for (const double v:{tip*std::cos(a),tip*std::sin(a),top, 50*std::cos(a),50*std::sin(a),-50.0,
                             50*std::cos(b),50*std::sin(b),-50.0, tip*std::cos(b),tip*std::sin(b),top}) p.positions.push_back(float(v));
        for (int q=0;q<8;++q) p.uvs.push_back(0);
        for (const int q:{0,1,2,0,2,3}) p.indices.push_back(U(k*4+q));
    }
    pv::io::MeshSection section;
    section.triangles=sides*2;
    p.sections.push_back(section);
    p.bounds[3]=p.bounds[4]=p.bounds[5]=50; p.bounds[6]=86.7;
    return p;
}
// Box of a placed mesh in the world.
void worldBox(const pv::io::StaticMeshData& mesh,const double m[12],double lo[3],double hi[3]) {
    const double* b=mesh.bounds;
    for (int k=0;k<3;++k) {
        const double c=b[0]*m[k]+b[1]*m[3+k]+b[2]*m[6+k]+m[9+k];
        const double e=b[3]*std::fabs(m[k])+b[4]*std::fabs(m[3+k])+b[5]*std::fabs(m[6+k]);
        lo[k]=c-e; hi[k]=c+e;
    }
}
void Scene::readSpot(const Objects& o,const std::string& package) {
    spot=gfx::Spot3D{};
    auto num=[](const Value* v,double def) {
        if (!v) return def;
        return v->kind==pv::io::Kind::float32 || v->kind==pv::io::Kind::float64 ? v->f : double(v->i);
    };
    for (std::size_t k=0;k<o.all.size();++k) {
        if (o.all[k].cls!="SpotLightComponent" || o.all[k].package!=package) continue;
        const double outer=num(o.property(int(k),"OuterConeAngle"),44), inner=num(o.property(int(k),"InnerConeAngle"),0);
        // The component of a SpotLight actor points down unless the level turns it.
        if (outer>10 || o.property(int(k),"RelativeRotation")) continue;
        const Value* at=o.property(int(k),"RelativeLocation");
        const Value* color=o.property(int(k),"LightColor");
        if (!at) continue;
        const double to=std::tan(outer*degrees), ti=std::tan(std::min(inner,outer*0.95)*degrees);
        spot.x=float(num(at->field("X"),0)); spot.y=float(num(at->field("Y"),0)); spot.z=float(num(at->field("Z"),0));
        spot.outer=float(to*to); spot.inner=float(ti*ti);
        const char* const channel[3]={"R","G","B"};
        // Strength and bleaching by eye (R081-EYE, reference 07).
        for (int q=0;q<3;++q) spot.color[q]=float(3.0*num(color ? color->field(channel[q]) : nullptr,255)/255);
        spot.haze=0.30f;
        // What stands in the beam throws its shadow on the floor: the seat of the stool.
        for (const auto& d:draws) {
            if (d.shaft) continue;
            double lo[3],hi[3];
            worldBox(*meshes[std::size_t(d.mesh)],d.m,lo,hi);
            const double half=(hi[0]-lo[0])/2;
            if (std::fabs((lo[0]+hi[0])/2-spot.x)>15 || std::fabs((lo[1]+hi[1])/2-spot.y)>15) continue;
            if (half>60 || hi[2]<30 || hi[2]>200) continue;
            const double t=0.95*half/(spot.z-hi[2]);
            spot.shadow=std::max(spot.shadow,float(t*t));
        }
        return;
    }
}
int Scene::baseTexture(const Objects& o,int material,int depth) {
    if (material<0 || depth>8) return -1;
    auto it=textureOf.find(material);
    if (it!=textureOf.end()) return it->second;
    int found=-1;
    // MaterialInstance: TextureParameterValues by name (BaseColor, Albedo, Diffuse, Color), then
    // the parent; Material: the first streamed texture whose name looks like a colour map.
    if (const Value* params=o.property(material,"TextureParameterValues")) {
        for (int pass=0;pass<2 && found<0;++pass)
            for (auto& p:params->items) {
                const Value* info=p.field("ParameterInfo");
                const Value* name=info ? info->field("Name") : nullptr;
                const Value* tex=p.field("ParameterValue");
                if (!name || !tex || tex->object<0) continue;
                std::string n=name->s;
                for (auto& ch:n) ch=char(std::tolower(static_cast<unsigned char>(ch)));
                const bool colour=n.find("base")!=std::string::npos || n.find("albedo")!=std::string::npos ||
                                  n.find("diffuse")!=std::string::npos || n=="color" || n=="colour" || n.find("_c")==n.size()-2;
                if (pass==0 ? colour : n.find("normal")==std::string::npos && n.find("orm")==std::string::npos) { found=tex->object; break; }
            }
    }
    if (found<0) if (const Value* parent=o.property(material,"Parent")) found=baseTexture(o,parent->object,depth+1);
    if (found<0) if (const Value* streamed=o.property(material,"TextureStreamingData")) {
        for (auto& t:streamed->items) {
            const Value* name=t.field("TextureName");
            if (!name) continue;
            const std::string& n=name->s;
            if (n.size()>2 && (n.compare(n.size()-2,2,"_C")==0 || n.compare(n.size()-2,2,"_D")==0 ||
                               n.find("BaseColor")!=std::string::npos || n.find("Albedo")!=std::string::npos)) {
                found=o.find(o.all[std::size_t(material)].package,n);
                if (found<0) for (std::size_t k=0;k<o.all.size() && found<0;++k)
                    if (o.all[k].cls=="Texture2D" && o.all[k].name==n) found=int(k);
                if (found>=0) break;
            }
        }
    }
    textureOf[material]=found;
    return found;
}
namespace {
// Walls and furniture are read at 128 texels; what the player comes up to look at, a painting or a
// key, needs more (R083).
int textureLimit(const Objects& o,int texture) {
    const std::string& name=o.all[std::size_t(texture)].name;
    return name.compare(0,13,"T_SPECIALART_")==0 || name.compare(0,8,"T_KEY_I_")==0 ? 512 : 128;
}
}
const Image* Scene::image(pv::io::Mount& mount,int texture) {
    if (texture<0) return nullptr;
    auto it=images.find(texture);
    if (it!=images.end()) return it->second.w ? &it->second : nullptr;
    Image& img=images[texture];
    pv::io::Texture t;
    U w=0,h=0;
    pv::io::Status textureStatus=pv::io::Status::ok;
    const U limit=U(textureLimit(*mount.objects(),texture));
    if (mount.textureTake(texture,limit,0,t,w,h,img.rgba,nullptr,false)<=0) {
        mount.textureForget(texture,limit);
        pv::watchdog::Scope textureScope("load/texture");
        textureStatus=mount.texture(texture,limit,t,w,h,img.rgba);
    }
    if (textureStatus!=pv::io::Status::ok) { img=Image{}; return nullptr; }
    img.w=int(w); img.h=int(h);
    return &img;
}
void Scene::loadPackage(pv::io::Mount& mount,const std::string& package) {
    pv::watchdog::Scope sceneLoadScope("load/scene");
    const Objects* objects=mount.objects();
    if (!objects) return;
    const Objects& o=*objects;
    const std::size_t known=draws.size();
    std::map<int,int> tmplCache;                // component -> its template
    std::map<std::string,int> classByName;      // class of an actor -> its Blueprint, -1 native
    for (std::size_t k=0;k<o.all.size();++k) {
        if (o.all[k].package!=package) continue;
        const std::string& cls=o.all[k].cls;
        if (cls!="StaticMeshComponent" && cls!="InstancedStaticMeshComponent" && cls!="HierarchicalInstancedStaticMeshComponent") continue;
        // Level-placed components without a template link inherit the class CDO defaults of
        // their SCS/Blueprint component (StaticMesh, transform, visibility): find the template
        // by the component variable name on the actor's CDO.
        auto tmplOf=[&](int obj)->int {
            auto it=tmplCache.find(obj);
            if (it!=tmplCache.end()) return it->second;
            int found=-1;
            const int owner=o.all[std::size_t(obj)].outer;
            if (owner>=0 && std::size_t(owner)<o.all.size()) {
                int classObj=o.all[std::size_t(owner)].classObject;
                if (classObj<0) {
                    const std::string& want=o.all[std::size_t(owner)].cls;
                    auto known=classByName.find(want);
                    if (known==classByName.end()) {
                        known=classByName.emplace(want,-1).first;
                        for (std::size_t q=0;q<o.all.size() && known->second<0;++q)
                            if (o.all[q].cls=="BlueprintGeneratedClass" && o.all[q].name==want) known->second=int(q);
                    }
                    classObj=known->second;
                }
                if (classObj>=0 && std::size_t(classObj)<o.all.size()) {
                    const pv::io::Object& co=o.all[std::size_t(classObj)];
                    const int cdo=o.find(co.package,"Default__"+co.name);
                    if (cdo>=0) if (const Value* ref=o.property(cdo,o.all[std::size_t(obj)].name.c_str())) {
                        const int target=ref->object;
                        if (target>=0 && target!=obj && o.all[std::size_t(target)].package==co.package) found=target;
                    }
                    if (found<0) {
                        // SCS node variable name -> component template (_GEN_VARIABLE).
                        if (const Value* scs=o.property(classObj,"SimpleConstructionScript")) {
                            const int scsObj=scs->object;
                            if (scsObj>=0) if (const Value* nodes=o.property(scsObj,"AllNodes")) {
                                for (auto& n:nodes->items) {
                                    if (n.object<0) continue;
                                    const Value* var=o.property(n.object,"InternalVariableName");
                                    if (!var || var->s!=o.all[std::size_t(obj)].name) continue;
                                    const Value* tm=o.property(n.object,"ComponentTemplate");
                                    if (tm && tm->object>=0) { found=tm->object; break; }
                                }
                            }
                        }
                    }
                }
            }
            tmplCache[obj]=found;
            return found;
        };
        auto propOf=[&](int obj,const char* n)->const Value* {
            if (const Value* v=o.property(obj,n)) return v;
            const int t=tmplOf(obj);
            return t>=0 ? o.property(t,n) : nullptr;
        };
        // FTransform relative to the parent as rows X, Y, Z (scaled) and T; UE FRotationMatrix(Pitch, Yaw, Roll).
        auto relMatrix=[&](int obj,double m[12]) {
            const Value* loc=propOf(obj,"RelativeLocation");
            const Value* rot=propOf(obj,"RelativeRotation");
            const Value* scl=propOf(obj,"RelativeScale3D");
            auto numOf=[&](const Value* v,const char* f,double otherwise) {
                const Value* x=v ? v->field(f) : nullptr;
                if (!x) return otherwise;
                return x->kind==pv::io::Kind::float64 || x->kind==pv::io::Kind::float32 ? x->f : double(x->i);
            };
            const double p=numOf(rot,"Pitch",0)*degrees, y=numOf(rot,"Yaw",0)*degrees, r=numOf(rot,"Roll",0)*degrees;
            const double sp=std::sin(p), cp=std::cos(p), sy=std::sin(y), cy=std::cos(y), sr=std::sin(r), cr=std::cos(r);
            const double sx=numOf(scl,"X",1), syy=numOf(scl,"Y",1), sz=numOf(scl,"Z",1);
            const double rows[9]={cp*cy,cp*sy,sp, sr*sp*cy-cr*sy,sr*sp*sy+cr*cy,-sr*cp, -(cr*sp*cy+sr*sy),cy*sr-cr*sp*sy,cr*cp};
            for (int q=0;q<3;++q) { m[q]=rows[q]*sx; m[3+q]=rows[3+q]*syy; m[6+q]=rows[6+q]*sz; }
            m[9]=numOf(loc,"X",0); m[10]=numOf(loc,"Y",0); m[11]=numOf(loc,"Z",0);
        };
        const Value* sm=propOf(int(k),"StaticMesh");
        if (!sm) continue;
        bool plane=false, shaft=false;
        if (sm->object<0) {
            // The light panels, the paintings and the keys (R083) are the engine's plane, the beam its cone.
            const Value* over=propOf(int(k),"OverrideMaterials");
            const int first=over && !over->items.empty() ? over->items[0].object : -1;
            Byte color[3];
            const int holder=o.all[k].outer;
            const std::string holderClass=holder>=0 ? o.all[std::size_t(holder)].cls : std::string();
            const bool picture=first>=0 && o.all[k].package.find("_InteractObject")!=std::string::npos &&
                (holderClass=="StaticMeshActor" || o.all[k].name=="KeyImage") && baseTexture(o,first)>=0;
            plane=sm->s.find("BasicShapes/Plane")!=std::string::npos && (picture || emissiveColor(o,first,color));
            shaft=sm->s.find("BasicShapes/Cone")!=std::string::npos && first>=0 &&
                o.all[std::size_t(first)].name.find("LightShaft")!=std::string::npos;
            if (!plane && !shaft) continue;
        }
        const int meshObject=plane ? kPlaneMesh : shaft ? kConeMesh : sm->object;
        const Value* hidden=propOf(int(k),"bHiddenInGame");
        const Value* visible=propOf(int(k),"bVisible");
        // The parts of the scoreboard that are not visible now stay: its eyes light up later (R083).
        const int actor=o.all[k].outer;
        const bool keep=actor>=0 && o.all[std::size_t(actor)].cls=="BP_Board_C";
        if (!keep && ((hidden && hidden->i) || (visible && !visible->i && visible->kind==pv::io::Kind::boolean))) continue;
        Draw d;
        d.shaft=shaft;
        d.owner=actor;
        d.component=int(k);
        d.package=o.all[k].package;
        // World transform: the component, then AttachParent components up the chain.
        relMatrix(int(k),d.m);
        int c=int(k);
        for (int guard=0;guard<16;++guard) {
            const Value* parent=propOf(c,"AttachParent");
            if (!parent || parent->object<0) break;
            double pm[12];
            relMatrix(parent->object,pm);
            compose(d.m,pm,d.m);
            c=parent->object;
        }
        auto found=meshIndex.find(meshObject);
        if ((plane || shaft) && found==meshIndex.end()) {
            meshes.push_back(std::make_shared<pv::io::StaticMeshData>(plane ? planeMesh() : coneMesh()));
            meshObjects.push_back(meshObject);
            found=meshIndex.emplace(meshObject,int(meshes.size())-1).first;
        }
        if (found==meshIndex.end()) {
            auto data=std::make_shared<pv::io::StaticMeshData>();
            std::string why;
            const int index=mount.staticMesh(sm->object,*data,&why)==pv::io::Status::ok ? int(meshes.size()) : -1;
            if (index>=0) {
                data->levels=std::make_shared<pv::io::StaticMeshData::Levels>();
                mount.later([data,levels=data->levels] { pv::io::simplifyMesh(*data,*levels); });
                meshes.push_back(std::move(data));
                meshObjects.push_back(sm->object);
            }
            else ++failures[why];
            found=meshIndex.emplace(sm->object,index).first;
        }
        if (found->second<0) continue;
        d.mesh=found->second;
        // The lamp over the counter: the mat is lighter than the room, the table is not (R081-EYE).
        if (!plane && !shaft) {
            const std::string& name=o.all[std::size_t(sm->object)].name;
            d.lamp=name=="SM_TableMat" ? 2.0f : name=="SM_Table01" ? 0.95f : 1.0f;
            d.walk=walkLight(name,d.m);
        }
        const Value* slots=plane || shaft ? nullptr : o.property(sm->object,"StaticMaterials");
        const Value* overrides=propOf(int(k),"OverrideMaterials");
        for (auto& s:meshes[std::size_t(d.mesh)]->sections) {
            int material=-1;
            if (overrides && s.material<overrides->items.size()) material=overrides->items[s.material].object;
            if (material<0 && slots && s.material<slots->items.size())
                if (const Value* mi=slots->items[s.material].field("MaterialInterface")) material=mi->object;
            d.materials.push_back(material);
        }
        triangles+=meshes[std::size_t(d.mesh)]->indices.size()/3;
        draws.push_back(std::move(d));
    }
    // R085: the pictures are prepared while something else is on the screen. The first look at the
    // room used to stand still for three seconds.
    if (pv::io::Mount::aheadPossible())
        for (std::size_t k=known;k<draws.size();++k) for (int material:draws[k].materials) {
            const int texture=draws[k].shaft ? -1 : baseTexture(o,material);
            if (texture>=0 && !images.count(texture)) mount.textureAhead(texture,U(textureLimit(o,texture)),0);
        }
}
void Scene::load(pv::io::Mount& mount,const std::vector<std::string>& packages) {
    for (const auto& p:packages) loadPackage(mount,p);
}
void Scene::rewind(const std::vector<std::string>& packages) {
    draws.erase(std::remove_if(draws.begin(),draws.end(),[&](const Draw& d) {
        return std::find(packages.begin(),packages.end(),d.package)==packages.end();
    }),draws.end());
    triangles=0;
    for (const Draw& d:draws) triangles+=meshes[std::size_t(d.mesh)]->indices.size()/3;
    moved=nullptr;
    hiddenParts=nullptr;
    turned.clear();
    repainted.clear();
    hiddenOwners.clear();
    skipOwners.clear();
    hiddenPackages.clear();
    litScale=unlitScale=1;
    std::fill(litColor,litColor+3,1.0f);
    counterLamp=false;
    sharpDepth=0;
    spot=gfx::Spot3D{};
}
namespace {
struct V { double x,y,z,u,v; };            // camera space (z forward), texture coordinates
}
int Scene::repaint(const double at[3],double reach,const std::set<int>& from,int to) {
    int n=0;
    for (auto& d:draws) {
        double lo[3],hi[3],away=0;
        worldBox(*meshes[std::size_t(d.mesh)],d.m,lo,hi);
        for (int k=0;k<3;++k) { const double x=std::max({lo[k]-at[k],at[k]-hi[k],0.0}); away+=x*x; }
        if (away>reach*reach) continue;
        for (int material:d.materials) if (from.count(material)) { repainted[d.component][material]=to; ++n; }
    }
    return n;
}
void Scene::render(pv::io::Mount& mount,const Camera& cam,gfx::Frame& out,int W,int H) {
    renderWith(mount,cam,out,W,H,nullptr);
}
void Scene::renderOwners(pv::io::Mount& mount,const Camera& cam,gfx::Frame& out,int W,int H,
                         const std::set<int>& owners) {
    renderWith(mount,cam,out,W,H,&owners);
}
void Scene::renderWith(pv::io::Mount& mount,const Camera& cam,gfx::Frame& out,int W,int H,
                       const std::set<int>* onlyOwners) {
    pv::watchdog::Scope sceneScope("scene/commands");
    const Objects& o=*mount.objects();
    out.width=W; out.height=H;
    out.camera=gfx::makeCamera3D(cam.x,cam.y,cam.z,cam.yaw,cam.pitch,cam.roll,cam.fov,W,H);
    if (!onlyOwners) out.addClear(18,14,22,255,true);
    const double* f=out.camera.f;
    const double* r=out.camera.r;
    const double* u=out.camera.u;
    const double focal=out.camera.focal, nearZ=out.camera.nearZ;
    const double tx=(W/2.0)/focal, ty=(H/2.0)/focal;   // tangents of the half angles
    culled=0;
    const bool lamp=spot.outer>0 && !onlyOwners;
    if (lamp) out.spot=spot;
    for (int pass=0;pass<2;++pass) for (auto& d:draws) {       // the beam comes after everything
        if (d.shaft!=(pass==1)) continue;
        if (onlyOwners && (!d.owner || !onlyOwners->count(d.owner))) continue;
        if (d.owner>=0 && hiddenOwners.count(d.owner)) continue;   // actor hidden in game
        if (!onlyOwners && d.owner>=0 && skipOwners.count(d.owner)) continue;   // foreground actors drawn after DOF
        if (!d.package.empty() && hiddenPackages.count(d.package)) continue;   // HideSubLevel
        const double* at=d.m;                                                  // the place of the mesh now
        if (onlyOwners) {
            if (hiddenParts && hiddenParts->count(d.component)) continue;
            if (moved) if (auto it=moved->find(d.component);it!=moved->end()) at=it->second.data();
        } else if (!turned.empty()) {
            if (auto it=turned.find(d.component);it!=turned.end()) at=it->second.data();
        }
        const auto& full=*meshes[std::size_t(d.mesh)];
        int detail=0;                                                          // level of the mesh, 0 the whole one
        // Bounding sphere against the near plane and the four side planes of the frustum.
        {
            const double* b=full.bounds;
            double c[3], scale=0;
            for (int k=0;k<3;++k) c[k]=b[0]*at[k]+b[1]*at[3+k]+b[2]*at[6+k]+at[9+k];
            for (int row=0;row<3;++row) scale=std::max(scale,std::sqrt(at[3*row]*at[3*row]+at[3*row+1]*at[3*row+1]+at[3*row+2]*at[3*row+2]));
            const double radius=b[6]*scale;
            const double dx=c[0]-cam.x, dy=c[1]-cam.y, dz=c[2]-cam.z;
            const double x=dx*r[0]+dy*r[1]+dz*r[2], y=dx*u[0]+dy*u[1]+dz*u[2], z=dx*f[0]+dy*f[1]+dz*f[2];
            const double sx=std::sqrt(1+tx*tx), sy=std::sqrt(1+ty*ty);
            if (z+radius<nearZ || (std::fabs(x)-z*tx)>radius*sx || (std::fabs(y)-z*ty)>radius*sy) { ++culled; continue; }
        }
        bool nearby=false;
        if (sharpDepth>0 && !onlyOwners && !d.shaft) {
            double lo[3],hi[3],depth=0;
            worldBox(full,at,lo,hi);
            for (int k=0;k<3;++k) depth+=((lo[k]+hi[k])/2-(k==0 ? cam.x : k==1 ? cam.y : cam.z))*f[k]+(hi[k]-lo[k])/2*std::fabs(f[k]);
            nearby=depth<sharpDepth;
        }
        if (full.levels && full.levels->ready.load(std::memory_order_acquire) && !full.levels->list.empty()) {
            double lo[3],hi[3],away=0,scale=0;
            worldBox(full,at,lo,hi);
            const double eye[3]={cam.x,cam.y,cam.z};
            for (int k=0;k<3;++k) { const double side=std::max({lo[k]-eye[k],eye[k]-hi[k],0.0}); away+=side*side; }
            for (int row=0;row<3;++row) scale=std::max(scale,std::sqrt(at[3*row]*at[3*row]+at[3*row+1]*at[3*row+1]+at[3*row+2]*at[3*row+2]));
            // Centimetres per point of a picture 960 wide; what the depth of field blurs may be coarser.
            const double cell=std::sqrt(away)/focal*W/960*(blurred && !nearby && !onlyOwners ? kCellBlurred : kCellPerPoint);
            for (auto& level:full.levels->list) if (level.cell*scale<=cell) detail=int(&level-full.levels->list.data())+1;
        }
        const auto& m=detail ? *full.levels->list[std::size_t(detail-1)].mesh : full;
        const int meshKey=d.mesh>=0 && std::size_t(d.mesh)<meshObjects.size() ? meshObjects[std::size_t(d.mesh)] : d.mesh;
        int inSpot=0;
        if (lamp && !d.shaft) {
            double lo[3],hi[3];
            worldBox(m,d.m,lo,hi);
            const double away=std::hypot(std::max({lo[0]-spot.x,spot.x-hi[0],0.0}),std::max({lo[1]-spot.y,spot.y-hi[1],0.0}));
            if (lo[2]<spot.z-10 && away<std::sqrt(double(spot.outer))*(spot.z-lo[2])) inSpot=hi[2]<30 && spot.shadow>0 ? 2 : 1;
        }
        for (std::size_t s=0;s<m.sections.size();++s) {
            const auto& sec=m.sections[s];
            if (sec.triangles==0) continue;
            if (d.shaft) {
                gfx::Draw3D beam;
                beam.lambert=true;                              // brighter in the middle than at the edges
                beam.mesh=&m; beam.meshKey=meshObjects[std::size_t(d.mesh)];
                beam.indexFirst=sec.first; beam.indexCount=sec.triangles*3;
                std::memcpy(beam.matrix,d.m,sizeof(beam.matrix));
                beam.depthTest=true; beam.depthWrite=false; beam.twoSided=false;
                beam.blend=gfx::MaterialBlend::Additive;
                beam.baseColor[0]=40; beam.baseColor[1]=37; beam.baseColor[2]=31;   // R081-EYE, reference 07
                out.addDraw(std::move(beam));
                continue;
            }
            int material=s<d.materials.size() ? d.materials[s] : -1;
            bool covered=false;
            if (!repainted.empty())
                if (auto it=repainted.find(d.component);it!=repainted.end())
                    if (auto to=it->second.find(material);to!=it->second.end()) { material=to->second; covered=true; }
            const int textureObject=covered ? -1 : baseTexture(o,material);
            const Image* img=image(mount,textureObject);
            MatInfo mi;
            readMaterialInfo(o,material,mi);
            gfx::Draw3D batch;
            batch.lambert=true;
            // The scoreboard stands in a red light of its own (measured on its wood, reference 14).
            batch.brightness=onlyOwners ? 0.59f : mi.unlit ? unlitScale : spot.outer>0 ? litScale*d.walk : counterLamp ? litScale*d.lamp : litScale;
            batch.flat=mi.unlit;
            batch.nearby=nearby;
            if (onlyOwners && !mi.unlit) {
                static const float red[3]={1.0f,0.47f,0.90f};
                std::copy(red,red+3,batch.light);
            } else if (!mi.unlit) std::copy(litColor,litColor+3,batch.light);
            batch.mesh=&m;
            batch.spot=std::uint8_t(inSpot && mi.blend==gfx::MaterialBlend::Opaque ? inSpot : 0);
            batch.meshKey=detail ? meshKey+detail*kLevelKey : meshKey;
            batch.indexFirst=sec.first;
            batch.indexCount=sec.triangles*3;
            std::memcpy(batch.matrix,at,sizeof(batch.matrix));
            batch.depthTest=true;
            batch.depthWrite=!(mi.blend==gfx::MaterialBlend::Translucent || mi.blend==gfx::MaterialBlend::Additive);
            batch.blend=mi.blend;
            batch.alphaClip=mi.alphaClip;
            batch.twoSided=mi.twoSided;
            batch.texture.wrap=true; batch.texture.bilinear=false; batch.texture.chromaKey=false;
            batch.baseColor[0]=170; batch.baseColor[1]=165; batch.baseColor[2]=160;
            // The canvas of a covered painting: Color Map Tint of MI_SPECIALART_Blank is black.
            if (covered) std::fill(batch.baseColor,batch.baseColor+3,std::uint8_t(0));
            else if (!img && emissiveColor(o,material,batch.baseColor)) {
                batch.brightness=1; batch.twoSided=true; batch.flat=true;
                std::fill(batch.light,batch.light+3,1.0f);
            }
            if (img && img->w>0 && img->h>0) {
                batch.texture.key=gfx::texKey(textureObject,0,textureLimit(o,textureObject));
                batch.texture.pixels=img->rgba.data();
                batch.texture.w=img->w; batch.texture.h=img->h;
                batch.texture.dynamic=false;
            }
            out.addDraw(std::move(batch));
        }
    }
}
void Scene::render(pv::io::Mount& mount,const Camera& cam,Byte* rgba,int W,int H) {
    gfx::Frame frame;
    frame.reset(W,H);
    render(mount,cam,frame,W,H);
    gfx::cpu::execute(frame,rgba,W,H);
}
}
