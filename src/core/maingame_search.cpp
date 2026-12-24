// Search mode (R033/R035): after a match the player walks the bar (BP_Player_Search, Character:
// MaxWalkSpeed 105, capsule half-height 90 / agent radius 34, eye 64+25, FOV 80) with the left
// stick, looks with the right stick and checks the interact point under the camera trace
// (DT_TargetPreset_Interact: 100 cm, swept radius 5, Interactable channel; GA BP creates the
// WB_InteractInputButton hint and handles Bacchus.Input.Interact). The pad up/down cycles the
// enabled points nearest first as a test driver while the stick has not been used (DECISIONS 57,
// R035). Native parts reproduced from the x64 code (build/code/r033_search_x64.md): BCS_
// SearchModeSubsystem (Start 0x144E20160, search count 0x144E20E10, ReduceSearchCount
// 0x144E1B940, ActivateInteractPointsByWin/Lose 0x144E16200 / 0x144E15D50), the interact point
// data of a point asset (0x144E139B0) and AdvanceClearedRoundIndex (0x144E05C80). Souls, rabbits,
// key item displays, paintings and the search save state are not reproduced yet.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value list(std::vector<Value> items) { Value v; v.kind=Kind::array; for (auto& e:items) e.name.clear(); v.items=std::move(items); return v; }
Value field(const char* n,Value v) { v.name=n; return v; }
bool given(const Value* v) { return v && v->kind!=Kind::unknown; }
// A native function of the machine called from here (as a Blueprint call would).
void invoke(Machine& m,Instance* self,const std::string& key,std::vector<Value> values) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    Value result;
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
}
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
const char* const pointDir="/Game/Bacchus/Gameplay/MainGame/InteractPoint/";
constexpr double walkPi=3.14159265358979323846;
constexpr double walkDeg=walkPi/180.0;
// Search player (BP_Player_Search CDO, r033_search.md / r033_camera): capsule from the Player
// Search class (half-height 90, agent radius 34), walk speed 105 cm/s (MaxWalkSpeed), eye 64
// (BaseEyeHeight) + boom 25 = 89, FOV 80, turn rate 2.5 deg/frame at 60 Hz (PlayerController
// InputYawScale) * CameraRotationSpeedRate (default 1, assumption).
constexpr double walkRadius=34.0, walkHalfHeight=90.0, walkSpeed=105.0, walkEyeWin=89.0,
                 walkEyeLose=49.0, walkTurnRate=150.0;
constexpr double walkTraceHeight=80.0;      // DefaultSourceOffset: from the middle of the player, not from the eyes
constexpr double walkTraceLength=100.0, walkTraceRadius=5.0, walkPitchMin=-89.9, walkPitchMax=89.9;
constexpr double walkAutoPitchMin=-35.0, walkAutoPitchMax=15.0;
double fieldNum(const Value& v,const char* name,double otherwise) {
    const Value* f=v.field(name);
    if (!f) return otherwise;
    return f->kind==Kind::float64 || f->kind==Kind::float32 ? f->f : double(f->i);
}
// Local-to-world matrix of a SceneComponent: rows X, Y, Z (scaled) and translation, UE axes.
void componentMatrix(const Objects& o,int component,double m[12]) {
    auto field=[&](const char* prop,const char* name,double otherwise) {
        const Value* v=o.property(component,prop);
        const Value* f=v ? v->field(name) : nullptr;
        if (!f) return otherwise;
        return f->kind==Kind::float64 || f->kind==Kind::float32 ? f->f : double(f->i);
    };
    const double p=field("RelativeRotation","Pitch",0)*walkDeg, y=field("RelativeRotation","Yaw",0)*walkDeg,
                 r=field("RelativeRotation","Roll",0)*walkDeg;
    const double sp=std::sin(p), cp=std::cos(p), sy=std::sin(y), cy=std::cos(y), sr=std::sin(r), cr=std::cos(r);
    const double sx=field("RelativeScale3D","X",1), syy=field("RelativeScale3D","Y",1), sz=field("RelativeScale3D","Z",1);
    const double rows[9]={cp*cy,cp*sy,sp, sr*sp*cy-cr*sy,sr*sp*sy+cr*cy,-sr*cp,
                          -(cr*sp*cy+sr*sy),cy*sr-cr*sp*sy,cr*cp};
    for (int k=0;k<3;++k) { m[k]=rows[k]*sx; m[3+k]=rows[3+k]*syy; m[6+k]=rows[6+k]*sz; }
    m[9]=field("RelativeLocation","X",0); m[10]=field("RelativeLocation","Y",0); m[11]=field("RelativeLocation","Z",0);
}
// child (relative to parent) then parent: world = child * parent.
void composeMatrix(const double c[12],const double p[12],double out[12]) {
    double r[12];
    for (int row=0;row<4;++row) {
        const double x=c[3*row], y=c[3*row+1], z=c[3*row+2];
        for (int k=0;k<3;++k) r[3*row+k]=x*p[k]+y*p[3+k]+z*p[6+k]+(row==3 ? p[9+k] : 0);
    }
    std::memcpy(out,r,sizeof(r));
}
void transformPoint(const double m[12],double x,double y,double z,double out[3]) {
    out[0]=x*m[0]+y*m[3]+z*m[6]+m[9];
    out[1]=x*m[1]+y*m[4]+z*m[7]+m[10];
    out[2]=x*m[2]+y*m[5]+z*m[8]+m[11];
}
// World AABB of an interact object's Box/InteractBox component (reward actors attach Box to the
// root; rabbits use InteractBox as the root). Missing BoxExtent falls back to the class defaults
// (BP_InteractObject_Rabbit 55x55x100, UBoxComponent 32^3; assumption for the native default).
bool interactBox(const Objects& o,Instance* a,double lo[3],double hi[3]) {
    if (!a || a->object<0) return false;
    const Value* root=o.property(a->object,"RootComponent");
    if (!root || root->object<0) return false;
    const int rootObj=root->object;
    double rootM[12];
    componentMatrix(o,rootObj,rootM);
    int boxObj=rootObj;
    for (const char* prop:{"Box","InteractBox","Blocker","Trigger"}) {
        const Value* v=o.property(a->object,prop);
        if (v && v->object>=0) { boxObj=v->object; break; }
    }
    double m[12];
    if (boxObj!=rootObj) {
        double boxM[12];
        componentMatrix(o,boxObj,boxM);
        composeMatrix(boxM,rootM,m);
    } else std::memcpy(m,rootM,sizeof(m));
    const Value* ext=o.property(boxObj,"BoxExtent");
    double ex=ext ? fieldNum(*ext,"X",32.0) : 32.0;
    double ey=ext ? fieldNum(*ext,"Y",32.0) : 32.0;
    double ez=ext ? fieldNum(*ext,"Z",32.0) : 32.0;
    if (!ext && a->cls.find("Rabbit")!=std::string::npos) { ex=55.0; ey=55.0; ez=100.0; }
    for (int k=0;k<3;++k) { lo[k]=1e30; hi[k]=-1e30; }
    for (int sx=-1;sx<=1;sx+=2) for (int sy=-1;sy<=1;sy+=2) for (int sz=-1;sz<=1;sz+=2) {
        double p[3];
        transformPoint(m,sx*ex,sy*ey,sz*ez,p);
        for (int k=0;k<3;++k) { lo[k]=std::min(lo[k],p[k]); hi[k]=std::max(hi[k],p[k]); }
    }
    return true;
}
// Slab test of the ray against a box expanded by the swept radius (Minkowski box approximation).
bool rayBox(const double origin[3],const double dir[3],const double lo[3],const double hi[3],double radius,double& t) {
    double tmin=0.0, tmax=1e30;
    for (int k=0;k<3;++k) {
        const double a=lo[k]-radius, b=hi[k]+radius;
        if (std::fabs(dir[k])<1e-9) {
            if (origin[k]<a || origin[k]>b) return false;
            continue;
        }
        double t1=(a-origin[k])/dir[k], t2=(b-origin[k])/dir[k];
        if (t1>t2) std::swap(t1,t2);
        tmin=std::max(tmin,t1);
        tmax=std::min(tmax,t2);
        if (tmin>tmax) return false;
    }
    t=tmin;
    return tmax>=0.0;
}
// BCS_InteractPointDataAsset assets of the game (InteractPointCache: AssetRegistry scan in 0x144E17E70).
const char* const pointAssets[]={"DA_InteractPoint_BackRoomDoor","DA_InteractPoint_BarPainting","DA_InteractPoint_BookPile",
    "DA_InteractPoint_DoorToBar","DA_InteractPoint_DoorToToilet","DA_InteractPoint_FamRoomDocuments",
    "DA_InteractPoint_FamRoomDoorInside","DA_InteractPoint_FamRoomMemo","DA_InteractPoint_FamRoomPainting",
    "DA_InteractPoint_KeyGoddessFragment","DA_InteractPoint_KeyGold","DA_InteractPoint_KeySilver",
    "DA_InteractPoint_Stool","DA_InteractPoint_ToiletPainting"};
}

void MainGame::addPointPackages(std::vector<std::string>& out) const {
    for (const char* name:pointAssets) out.push_back(std::string(pointDir)+name);
}
Instance* MainGame::searchSubsystem() { return vm->wrap(std::string("BCS_SearchModeSubsystem")); }
Instance* MainGame::pointAsset(std::int64_t spot) {
    for (const char* name:pointAssets) {
        const std::string pkg=std::string(pointDir)+name;
        Instance* asset=vm->require(pkg) ? vm->wrap(vm->objects.find(pkg,name)) : nullptr;
        if (asset && integer(*vm->get(asset,"SpotID"))==spot) return asset;
    }
    return nullptr;
}

// Location of a level actor: RelativeLocation of its root component (props are not attached).
bool MainGame::actorLocation(Instance* a,double out[3]) const {
    if (!a || a->object<0) return false;
    const Value* root=vm->objects.property(a->object,"RootComponent");
    if (!root || root->object<0) return false;
    const Value* loc=vm->objects.property(root->object,"RelativeLocation");
    if (!loc) return false;
    auto f=[loc](const char* n) { const Value* x=loc->field(n); return x ? number(*x) : 0.0; };
    out[0]=f("X"); out[1]=f("Y"); out[2]=f("Z");
    return true;
}

double MainGame::actorYaw(Instance* a) const {
    if (!a || a->object<0) return 0;
    const Value* root=vm->objects.property(a->object,"RootComponent");
    const Value* rot=root && root->object>=0 ? vm->objects.property(root->object,"RelativeRotation") : nullptr;
    const Value* yaw=rot ? rot->field("Yaw") : nullptr;
    return yaw ? number(*yaw) : 0;
}

// Search view for the pad test driver: the camera turns to the focused point, as in the interim
// DECISIONS 59. Rig CR_FirstPerson_Search (r035_camera.md): Pawn + BaseEyeHeight 64 + boom 25 =
// 89 (lose rig _Toilet -40 = 49), FOV 80; the script height 186.15 is the pawn settled at 97.15.
// With the stick the yaw/pitch are driven by IA_Look instead (tickWalk).
void MainGame::searchLook() {
    if (!walkInit) walkReset();
    double yaw=walkYaw, pitch=walkPitch;
    double to[3];
    if (searchFocus && actorLocation(searchFocus,to)) {
        const double dx=to[0]-walkX, dy=to[1]-walkY, dz=to[2]-(walkZ+walkEye);
        const double d=std::hypot(dx,dy);
        if (d>1) {
            yaw=std::atan2(dy,dx)*180/walkPi;
            pitch=std::max(walkAutoPitchMin,std::min(walkAutoPitchMax,std::atan2(dz,d)*180/walkPi));
        }
    }
    walkYaw=yaw; walkPitch=pitch;
    walkApply();
    if (vm->trace) vm->trace("search view yaw "+std::to_string(int(std::lround(yaw)))+" pitch "+std::to_string(int(std::lround(pitch))));
}

// WarpPlayer (ChobiScript): the player to the BP_WarpPoint whose Tags hold the point, facing its yaw.
void MainGame::warpPlayer(const std::string& tag) {
    for (Instance* a:actors) {
        if (a->destroyed || a->cls!="BP_WarpPoint_C" || a->object<0) continue;
        const Value* labels=vm->objects.property(a->object,"Tags");
        bool match=false;
        if (labels) for (const Value& t:labels->items) match|=t.s==tag;
        double at[3];
        if (!match || !actorLocation(a,at)) continue;
        double* p=chobi->player;
        // The points of the bar hang between the floor and the ceiling (4 to 170 cm): the pawn is
        // pushed out of the floor or falls onto it (R084, eyes of reference 07: 183 cm). The toilet
        // of the lost search lies at -500.
        if (at[2]>-150) at[2]=walkWorld.zBase;
        p[0]=at[0]; p[1]=at[1]; p[2]=at[2]; p[3]=actorYaw(a);
        chobi->playerEye=walkEye; chobi->playerPitch=0; chobi->playerFov=80;
        if (walkInit) {
            walkX=at[0]; walkY=at[1]; walkZ=at[2]; walkYaw=p[3]; walkPitch=0;
            walkLast[0]=walkX; walkLast[1]=walkY; walkLast[2]=walkZ; walkLast[3]=walkYaw;
        }
        chobi->playerMoved=true;
        if (vm->trace) vm->trace("warp player "+tag);
        return;
    }
    if (vm->trace) vm->trace("warp point not found: "+tag);
}

// Enabled interact objects, nearest to the search player first (stands for walking, DECISIONS 57).
std::vector<Instance*> MainGame::searchPoints() {
    std::vector<Instance*> out;
    for (Instance* a:actors)
        if (!a->destroyed && vm->isA(a,"BCS_InteractObject") && a->values.count("@enabled") && truth(a->values["@enabled"])) out.push_back(a);
    double from[3]{0,0,0};
    if (walkInit) { from[0]=walkX; from[1]=walkY; }
    else for (Instance* a:actors) if (a->cls=="BP_Player_Search_C") actorLocation(a,from);
    auto distance=[this,&from](Instance* a) {
        double p[3];
        if (!actorLocation(a,p)) return 1e18;
        return std::hypot(p[0]-from[0],p[1]-from[1]);
    };
    std::stable_sort(out.begin(),out.end(),[&](Instance* a,Instance* b) { return distance(a)<distance(b); });
    return out;
}

bool MainGame::searchActive() {
    Instance* s=searchSubsystem();
    if (!s || !truth(*vm->get(s,"bIsGamePhase")) || !playerControl) return false;
    if (chobi && chobi->running()) return false;        // pg: a running script (ending/choice) owns input
    return true;
}
// The sticks move the player: the control is on and no script is busy. A script that waits for an
// event after EnablePlayerControl waits for this walk (CS_EVENT_000_00, the way to the bar).
bool MainGame::walkActive() {
    Instance* s=searchSubsystem();
    if (!s || !truth(*vm->get(s,"bIsGamePhase")) || !playerControl) return false;
    return !chobi || !chobi->running() || chobi->blockedOnEvent();
}
// BP_SendEventVolume (LV_Sandbox_SearchMode_Fam) stands at the bar; its Blueprint answers the
// begin-overlap of the box with SendChobiEvent(Bacchus.Event.Script.Event010.00). Standing in it when
// the level appears is not an entry (UE makes no overlap events while a level streams in).
// BP_Event000_PassageBlock is an invisible wall while its sublevel is shown.
void MainGame::walkVolumes() {
    walkWorld.walls.clear();
    for (std::size_t k=0;k<actors.size();++k) {
        Instance* a=actors[k];
        const bool volume=a->cls=="BP_SendEventVolume_C";
        if ((!volume && a->cls!="BP_Event000_PassageBlock_C") || a->destroyed || !levelShown(a)) continue;
        pv::collision::World::Wall w;
        if (!interactBox(vm->objects,a,w.lo,w.hi)) continue;
        if (!volume) { walkWorld.walls.push_back(w); continue; }
        const double dx=walkX-std::max(w.lo[0],std::min(walkX,w.hi[0])), dy=walkY-std::max(w.lo[1],std::min(walkY,w.hi[1]));
        const bool in=dx*dx+dy*dy<walkRadius*walkRadius && walkZ+walkHalfHeight>w.lo[2] && walkZ-walkHalfHeight<w.hi[2];
        auto kept=a->values.find("@inside");
        const bool was=kept==a->values.end() ? in : truth(kept->second);
        a->values["@inside"]=makeBool(in);
        if (!in || was) continue;
        if (vm->trace) vm->trace("player enters "+a->cls);
        vm->event(a,"BndEvt__BP_SendEventVolume_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",
                  {Value{},Value{},Value{},makeInt(0),makeBool(false),Value{}});
    }
}
bool MainGame::playerInside(Instance* a) {
    double lo[3],hi[3];
    if (!interactBox(vm->objects,a,lo,hi)) return false;
    const double dx=walkX-std::max(lo[0],std::min(walkX,hi[0])), dy=walkY-std::max(lo[1],std::min(walkY,hi[1]));
    return dx*dx+dy*dy<walkRadius*walkRadius && walkZ+walkHalfHeight>lo[2] && walkZ-walkHalfHeight<hi[2];
}
bool MainGame::eventVolume(double at[3]) {
    for (Instance* a:actors) {
        double lo[3],hi[3];
        if (a->destroyed || a->cls!="BP_SendEventVolume_C" || !levelShown(a) || !interactBox(vm->objects,a,lo,hi)) continue;
        for (int k=0;k<3;++k) at[k]=(lo[k]+hi[k])/2;
        return true;
    }
    return false;
}
bool MainGame::searchMove(int step) {
    if (!padFocus) return false;
    if (const char* env=std::getenv("PV_PG_AUTO_SEARCH"); env && env[0] && env[0]!='0' && !progressAutoTrigger) return false;
    if (!searchActive()) return false;
    auto list=searchPoints();
    if (list.empty()) return false;
    std::size_t at=list.size();
    for (std::size_t k=0;k<list.size();++k) if (list[k]==searchFocus) at=k;
    const std::int64_t n=std::int64_t(list.size());
    const std::size_t next=at==list.size() ? 0 : std::size_t(((std::int64_t(at)+step)%n+n)%n);
    searchFocus=list[next];
    if (vm->trace) {
        const Value* id=vm->get(searchFocus,"InteractPointID");
        vm->trace("search focus "+searchFocus->cls+" point "+std::to_string(id ? integer(*id) : -1));
    }
    searchLook();
    return true;
}
bool MainGame::searchAccept() {
    if (const char* env=std::getenv("PV_PG_AUTO_SEARCH"); env && env[0] && env[0]!='0' && !progressAutoTrigger) return false;
    if (!searchActive()) return false;
    if (!searchFocus) {
        if (gazeMode || !padFocus) { if (vm->trace) vm->trace("search interact (no focus)"); return true; }
        return searchMove(0);
    }
    if (vm->trace) vm->trace("search interact");
    sendEvent("Bacchus.Input.Interact",Value{});
    return true;
}

// BCS_SearchModeSubsystem::Start (x64 0x144E20160). No save data: never resumed (+0x1F0/+0x1F1).
void MainGame::startSearch(bool win,bool eventScene) {
    Instance* s=searchSubsystem();
    set(s,"bIsWon",makeBool(win));
    set(s,"bIsEventScene",makeBool(eventScene));
    set(s,"bBarDrinkUsed",makeBool(false));     // a new search (assumption: kept in SearchState only)
    s->values.erase("@skipNextCost");
    const bool resuming=s->values.count("@resumingSearch") && truth(s->values["@resumingSearch"]); // pg
    if (!resuming) set(s,"@resumedFromSave",makeBool(false)); // pg
    if (eventScene) set(s,"CurrentCanSearchCount",makeInt(1));
    else {
        // A normal search starts with player control (the intro event scene starts with it
        // disabled until CS_EVENT_000_00 enables it; CS_Battle_Win re-enables explicitly,
        // CS_Battle_Lose does not and control would stay off from the intro).
        playerControl=true;
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* player=vm->instance(*vm->get(sub,"Player"));
        set(s,"MainGamePlayer",makeObject(player));
        if (!win && player)
            if (Instance* status=vm->instance(*vm->get(player,"DrinkerStatus")))
                invoke(*vm,status,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{makeInt(0),makeBool(false)});
        recountSearch();
    }
    searchFocus=nullptr;
    walkInit=false; gazeMode=false;
    // The sublevel of the search is loaded anew each time, and with it the "do once" of the box.
    for (Instance* a:actors) if (a->cls=="BP_SendEventVolume_C") { a->values.erase("@inside"); a->frame.clear(); }
    stickLx=stickLy=stickRx=stickRy=0;
    walkReset();
    if (!eventScene && win) searchLook();
    if (vm->trace) vm->trace(std::string("search start, win ")+(win ? "1" : "0")+", event scene "+(eventScene ? "1" : "0"));
    startPhase(s);
    if (!resuming && !eventScene) autosave();           // 0x144E17714
}

// 0x144E20E10 (also OnUpdateAlcohol): Max = Current = clamp(alcohol / denominator + 1, 1, max).
void MainGame::recountSearch() {
    Instance* s=searchSubsystem();
    Instance* player=vm->instance(*vm->get(s,"MainGamePlayer"));
    Instance* status=player ? vm->instance(*vm->get(player,"DrinkerStatus")) : nullptr;
    if (!status) return;
    vm->require(ruleFor);
    Instance* rule=vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
    if (!rule) return;
    const std::int64_t alcohol=integer(*vm->get(status,"AlcoholCurrent"));
    const std::int64_t denominator=std::max<std::int64_t>(1,integer(*vm->get(rule,"SearchAvailableCountDenominator")));
    const std::int64_t most=integer(*vm->get(rule,"MaxSearchAvailableCount"));
    const std::int64_t v=std::max<std::int64_t>(1,std::min<std::int64_t>(alcohol/denominator+1,most));
    searchAlcohol=alcohol;
    const std::int64_t oldMax=integer(*vm->get(s,"MaxSearchCount")), oldCan=integer(*vm->get(s,"CurrentCanSearchCount"));
    set(s,"MaxSearchCount",makeInt(v));
    set(s,"CurrentCanSearchCount",makeInt(v));
    if (vm->trace) vm->trace("search count "+std::to_string(v)+" (alcohol "+std::to_string(alcohol)+")");
    auto send=[this,s](const char* d,std::int64_t a,std::int64_t b) {
        Value x=makeInt(a), y=makeInt(b);
        const Value delegate=*vm->get(s,d);
        vm->broadcast(delegate,{&x,&y});
    };
    if (oldMax!=v) send("OnMaxSearchCountChanged",oldMax,v);
    if (oldCan!=v) send("OnSearchCountChanged",oldCan,v);
}

// ActivateInteractPointsByWin/Lose (0x144E16200 / 0x144E15D50): every object off, then the point
// assets whose AppearOn matches (Win 0, Lose 1, Both 2) give their data to the object with the same
// InteractPointID (on a loss only objects with bCanInteractWhenLose). The data of a point asset
// (0x144E139B0): bIsSkipRewardChoiceUI set, bIsSpendSearchCost of the asset, one reward effect
// BCS_RewardEffect_RunChobiScript with the Script of the asset.
void MainGame::activatePoints(bool win) {
    Instance* s=searchSubsystem();
    std::vector<Value> objects;
    for (Instance* a:actors) if (!a->destroyed && vm->isA(a,"BCS_InteractObject")) {
        a->values["@enabled"]=makeBool(false);
        a->values.erase("@pointActive");
        a->values.erase("InteractPointData");
        objects.push_back(makeObject(a));
    }
    set(s,"InteractObjects",list(objects));
    int count=0;
    for (const char* name:pointAssets) {
        const std::string pkg=std::string(pointDir)+name;
        if (!vm->require(pkg)) continue;
        Instance* asset=vm->wrap(vm->objects.find(pkg,name));
        if (!asset) continue;
        const Value* enabled=vm->get(asset,"bIsEnabled");
        if (given(enabled) && !truth(*enabled)) continue;
        // AppearOn: not stored when it is the C++ default; DA_InteractPoint_BookPile stores Win (0)
        // and the stool appears after a win, so the default is taken as Both (assumption).
        const Value* appear=vm->get(asset,"AppearOn");
        const std::int64_t on=given(appear) ? integer(*appear) : 2;
        if (on!=2 && on!=(win ? 0 : 1)) continue;
        const std::int64_t spot=integer(*vm->get(asset,"SpotID"));
        for (Instance* a:actors) {
            if (a->destroyed || !vm->isA(a,"BCS_InteractObject") || integer(*vm->get(a,"InteractPointID"))!=spot) continue;
            if (!win && !truth(*vm->get(a,"bCanInteractWhenLose"))) continue;
            Instance* effect=make(-1,-1,"BCS_RewardEffect_RunChobiScript");
            set(effect,"Script",*vm->get(asset,"Script"));
            Value data;
            data.kind=Kind::structure;
            data.type="BCS_SearchModeInteractPointData";
            data.items.push_back(field("bIsSkipRewardChoiceUI",makeBool(true)));
            data.items.push_back(field("bIsSpendSearchCost",makeBool(truth(*vm->get(asset,"bIsSpendSearchCost")))));
            data.items.push_back(field("RewardEffects",list({makeObject(effect)})));
            data.items.push_back(field("Conditions",list({})));
            data.items.push_back(field("RequiredCoin",makeInt(0)));
            set(a,"InteractPointData",data);
            a->values["@enabled"]=makeBool(true);
            a->values["@pointActive"]=makeBool(true);   // in the active list of this search (+0xE0)
            ++count;
        }
    }
    if (vm->trace) vm->trace(std::string("search points ")+(win ? "win" : "lose")+" "+std::to_string(count));
    refreshPaintings();                         // the covered ones (maingame_challenge.cpp)
    activateSouls(win);                         // soul slots (maingame_soul.cpp)
    activateRabbits(win);                       // rabbits (maingame_rabbit.cpp)
    // ApplySoulsAndRefresh: the key displays are no longer force-hidden, then refreshed.
    s->values.erase("@keysHidden");
    refreshKeyItems();
}

// BCS_PlayerProgressSubsystem::AdvanceClearedRoundIndex (0x144E05C80).
void MainGame::advanceClearedRound() {
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    Instance* s=searchSubsystem();
    if (s && s->values.count("@resumingSearch") && truth(s->values["@resumingSearch"])) return; // pg: ResumeFromSave keeps the cleared round
    const std::int64_t current=integer(*vm->get(p,"CurrentRound")), cleared=integer(*vm->get(p,"ClearedRound"));
    if (current<=cleared) return;
    set(p,"CurrentLevelWinCount",makeInt(integer(*vm->get(p,"CurrentLevelWinCount"))+1));
    set(p,"ClearedRound",makeInt(cleared+1));
    endChallengeRound();
    if (vm->trace) vm->trace("cleared round "+std::to_string(cleared+1));
    Value a=makeInt(cleared), b=makeInt(cleared+1);
    const Value d=*vm->get(p,"OnClearRoundIndexChanged");
    vm->broadcast(d,{&a,&b});
}

// End of the search phase (0x144E18AF7): the objects are switched off, then the base EndGamePhase.
void MainGame::endSearch() {
    for (Instance* a:actors) if (vm->isA(a,"BCS_InteractObject")) a->values["@enabled"]=makeBool(false);
    searchFocus=nullptr;
    walkInit=false; gazeMode=false;
    effects.clear();
}

// ---- walk (R035): search player movement, look and gaze targeting -------------------------
void MainGame::searchStick(double lx,double ly,double rx,double ry) {
    auto clamp=[](double v) { return v<-1.0 ? -1.0 : v>1.0 ? 1.0 : v; };
    stickLx=clamp(lx); stickLy=clamp(ly); stickRx=clamp(rx); stickRy=clamp(ry);
}
void MainGame::setWalkCollision(pv::collision::World world) {
    walkWorld=std::move(world);
    if (vm && vm->trace) {
        std::size_t solid=0;
        for (unsigned char c:walkWorld.solid) solid+=c!=0;
        std::uint64_t sum=14695981039346656037ull;
        for (const auto* list:{&walkWorld.solid,&walkWorld.high}) for (unsigned char c:*list) sum=(sum^c)*1099511628211ull;
        vm->trace("walk grid sum "+std::to_string(sum));
        if (const char* path=std::getenv("PV_GRID_DUMP")) if (std::FILE* f=std::fopen(path,"wb")) {
            std::fwrite(walkWorld.high.data(),1,walkWorld.high.size(),f); std::fclose(f);
        }
        vm->trace("walk collision grid "+std::to_string(walkWorld.nx)+"x"+std::to_string(walkWorld.ny)+
                  " solid "+std::to_string(solid)+(walkWorld.blocked(0,0,94.001,walkRadius,walkHalfHeight) ? " spawn blocked" : " spawn free"));
    }
}
// The search pawn (BP_Player_Search) stands at its level actor place: root component location and
// yaw. The camera rig CR_FirstPerson_Search is Pawn + BaseEyeHeight 64 + boom 25 = 89 (r035_camera.md),
// lose rig -40; FOV 80.
void MainGame::walkReset() {
    Instance* player=nullptr;
    for (Instance* a:actors) if (!a->destroyed && a->cls=="BP_Player_Search_C") { player=a; break; }
    double at[3]{0,0,94.001};
    double yaw=-90;
    if (player) {
        if (!actorLocation(player,at)) { at[0]=0; at[1]=0; at[2]=94.001; }
        yaw=actorYaw(player);
    }
    walkX=at[0]; walkY=at[1]; walkZ=at[2]; walkYaw=yaw; walkPitch=0;
    Instance* s=searchSubsystem();
    const bool rigWon=!s || truth(*vm->get(s,"bIsWon")) || truth(*vm->get(s,"bIsEventScene"));
    walkEye=rigWon ? walkEyeWin : walkEyeLose;
    walkInit=true; gazeMode=false;
    walkLast[0]=walkX; walkLast[1]=walkY; walkLast[2]=walkZ; walkLast[3]=walkYaw;
    walkLog=0.5;
    walkApply(true);
    if (vm->trace && player) vm->trace("walk init "+std::to_string(walkX)+" "+std::to_string(walkY)+" "+std::to_string(walkZ)+" yaw "+std::to_string(walkYaw));
}
void MainGame::walkApply(bool force) {
    if (!chobi) return;
    double* p=chobi->player;
    const bool changed=force || p[0]!=walkX || p[1]!=walkY || p[2]!=walkZ || p[3]!=walkYaw ||
                       chobi->playerEye!=walkEye || chobi->playerPitch!=walkPitch || chobi->playerFov!=80.0;
    p[0]=walkX; p[1]=walkY; p[2]=walkZ; p[3]=walkYaw;
    chobi->playerEye=walkEye; chobi->playerPitch=walkPitch; chobi->playerFov=80.0;
    if (changed) chobi->playerMoved=true;
    walkLast[0]=walkX; walkLast[1]=walkY; walkLast[2]=walkZ; walkLast[3]=walkYaw;
}
// BP_Player_Search, IA_Move: a step at once and then every 0.5 s while the player moves; the cue
// chooses the foot (IsRight) and the floor (Type: 0 the bar, 1 the toilet of the lost search).
void MainGame::footstep(bool won) {
    static const std::string cue="/Game/Bacchus/Audio/SE/SoundCue/SC_MainGame_Serach_FootStep";
    vm->require(cue);
    const int object=vm->objects.find(cue,"SC_MainGame_Serach_FootStep");
    if (object<0) return;
    auto run=[this](const char* key,const char* name,Instance* self,std::vector<Value*> args) {
        Value result;
        auto it=vm->natives.find(key);
        if (it!=vm->natives.end()) { Call call{*vm,self,args,result,name,&it->first}; it->second(call); return result; }
        const std::string text=key;
        Call call{*vm,self,args,result,name,&text};
        pv::vm::library(call);
        return result;
    };
    Value world=makeObject(searchSubsystem()), sound, volume=makeFloat(1);
    sound.kind=Kind::object; sound.object=object;
    const Value voice=run("BCS_AudioLibrary.PlaySE","PlaySE",nullptr,{&world,&sound,&volume});
    Instance* component=vm->instance(voice);
    stepRight=!stepRight;
    if (!component) return;
    Value right=makeString("IsRight"), type=makeString("Type"), foot=makeInt(stepRight), floor=makeInt(!won);
    right.kind=type.kind=Kind::name;
    run("AudioComponent.SetIntParameter","SetIntParameter",component,{&right,&foot});
    run("AudioComponent.SetIntParameter","SetIntParameter",component,{&type,&floor});
}
// UpdateFocusVisuals (0x144DCA0F0..0x144DCA5E2): FocusScaleSpots 16, 17 and 18, the things that lie
// in the room, rise by FocusLiftHeight in FocusScaleSeconds and sink back, 1 - (1 - t)^2.
void MainGame::tickFocusLift(double dt) {
    for (Instance* a:actors) {
        if (!a || a->destroyed || a->cls!="BP_InteractObjectReward_C") continue;
        const auto spot=integer(*vm->get(a,"InteractPointID"));
        if (spot<16 || spot>18) continue;
        const double want=truth(*vm->get(a,"bIsFocused")) ? 1 : 0;
        auto kept=[a](const char* name) { auto it=a->values.find(name); return it!=a->values.end() ? number(it->second) : 0.0; };
        double at=kept("@lift"), from=kept("@liftFrom"), time=kept("@liftTime");
        const double to=kept("@liftTo");
        if (to!=want) { from=at; time=0; }
        else if (at==want) continue;
        const double seconds=number(*vm->get(a,"FocusScaleSeconds"));
        time+=dt;
        const double t=seconds>0 ? std::min(1.0,time/seconds) : 1.0;
        at=t<1 ? from+(want-from)*(1-(1-t)*(1-t)) : want;
        a->values["@lift"]=makeFloat(at);
        a->values["@liftFrom"]=makeFloat(from);
        a->values["@liftTo"]=makeFloat(want);
        a->values["@liftTime"]=makeFloat(time);
        focusLifted=true;
    }
}
void MainGame::walkCollisionCheck(double dx,double dy) {
    walkWorld.move(walkX,walkY,walkZ,dx,dy,walkRadius,walkHalfHeight);
}
// Gaze targeting (DT_TargetPreset_Interact): a 100 cm trace along the gaze, swept radius 5.
// The interact object Box/InteractBox components are tested as world boxes; the nearest hit is
// the focus. BCS_TargetingFilterTask_InteractSide: bInteractOnlyFromFront limits the side with
// InteractFrontYawOffset (half-space + offset). BCS_TargetingFilterTask_Occluded: nothing is
// reached through a wall; the last 40 cm before the box do not count, the thing itself and what
// it stands on are there (R083).
pv::vm::Instance* MainGame::searchTarget() {
    if (!walkInit) return nullptr;
    const double cp=std::cos(walkPitch*walkDeg), sp=std::sin(walkPitch*walkDeg);
    const double cy=std::cos(walkYaw*walkDeg), sy=std::sin(walkYaw*walkDeg);
    const double origin[3]={walkX,walkY,walkZ+walkTraceHeight};
    const double dir[3]={cp*cy,cp*sy,sp};
    Instance* best=nullptr;
    double bestT=walkTraceLength+1e-6;
    for (Instance* a:actors) {
        if (a->destroyed || !vm->isA(a,"BCS_InteractObject")) continue;
        if (!a->values.count("@enabled") || !truth(a->values["@enabled"])) continue;
        double lo[3], hi[3];
        if (!interactBox(vm->objects,a,lo,hi)) continue;
        const Value* frontOnly=vm->objects.property(a->object,"bInteractOnlyFromFront");
        if (frontOnly && truth(*frontOnly)) {
            double ap[3];
            if (actorLocation(a,ap)) {
                const Value* yawV=vm->objects.property(a->object,"InteractFrontYawOffset");
                const double offset=yawV ? number(*yawV) : 0.0;
                const double ay=actorYaw(a)*walkDeg;
                const double fx=std::cos(ay), fy=std::sin(ay);
                const double vx=walkX-ap[0], vy=walkY-ap[1];
                const double len=std::hypot(vx,vy);
                if (len>0.01) {
                    const double limit=std::cos((90.0+offset)*walkDeg);
                    if ((vx*fx+vy*fy)/len<limit) continue;
                }
            }
        }
        double t=0;
        if (!rayBox(origin,dir,lo,hi,walkTraceRadius,t)) continue;
        if (t>walkTraceLength || t>=bestT) continue;
        const double at[3]={origin[0]+dir[0]*t,origin[1]+dir[1]*t,origin[2]+dir[2]*t};
        if (!walkWorld.sees(origin,at,40)) { if (vm->trace && searchFocus==a) vm->trace("search occluded "+a->cls); continue; }
        bestT=t; best=a;
    }
    return best;
}
pv::vm::Instance* MainGame::updateGazeFocus() {
    Instance* target=searchTarget();
    if (target==searchFocus) return searchFocus;
    searchFocus=target;
    if (vm->trace) {
        if (target) {
            const Value* id=vm->get(target,"InteractPointID");
            vm->trace("search focus "+target->cls+" point "+std::to_string(id ? integer(*id) : -1));
        } else vm->trace("search focus none");
    }
    return searchFocus;
}
// One frame of the search pawn: sync with script teleports, right stick look, left stick walk
// (MaxWalkSpeed 105 cm/s, capsule radius 34 half-height 90), gaze focus and the 0.5 s position trace.
void MainGame::tickWalk(double dt) {
    Instance* s=searchSubsystem();
    if (!s || !truth(*vm->get(s,"bIsGamePhase"))) {
        if (walkInit) tickApproach(false);
        walkInit=false;
        gazeMode=false;
        return;
    }
    if (!walkInit) walkReset();
    // Script commands (WarpPlayer, SetPlayerLocation/Rotation) change chobi->player directly.
    if (chobi->player[0]!=walkLast[0] || chobi->player[1]!=walkLast[1] ||
        chobi->player[2]!=walkLast[2] || chobi->player[3]!=walkLast[3]) {
        walkX=chobi->player[0]; walkY=chobi->player[1]; walkZ=chobi->player[2]; walkYaw=chobi->player[3];
        walkPitch=0;
        if (vm->trace) vm->trace("walk sync x "+std::to_string(int(std::lround(walkX)))+" y "+std::to_string(int(std::lround(walkY)))+" yaw "+std::to_string(int(std::lround(walkYaw))));
    }
    const bool won=truth(*vm->get(s,"bIsWon")) || truth(*vm->get(s,"bIsEventScene"));
    walkEye=won ? walkEyeWin : walkEyeLose;
    if (dt>0.25) dt=0.25;
    // Diagnostic: PV_WALK=<point>[,<cm>[,<side in degrees>]] stands the player before that point;
    // -1, -2...: before the doors with a message.
    static const char* stand=std::getenv("PV_WALK");
    if (stand && *stand && searchActive()) {
        int point=0; double away=95, side=0;
        std::sscanf(stand,"%d,%lf,%lf",&point,&away,&side);
        for (Instance* a:actors) {
            double lo[3],hi[3];
            if (point<0) {
                if (a->destroyed || !vm->isA(a,"BCS_ApproachMessageActor") || ++point<0 || !interactBox(vm->objects,a,lo,hi)) continue;
                gazeMode=true;
                walkX=(lo[0]+hi[0])/2+std::cos(side*walkDeg)*away; walkY=(lo[1]+hi[1])/2+std::sin(side*walkDeg)*away;
                walkYaw=side+180; walkPitch=0;
                break;
            }
            if (a->destroyed || !vm->isA(a,"BCS_InteractObject") || integer(*vm->get(a,"InteractPointID"))!=point || !interactBox(vm->objects,a,lo,hi)) continue;
            const double cx=(lo[0]+hi[0])/2, cy=(lo[1]+hi[1])/2, cz=(lo[2]+hi[2])/2, yaw=(actorYaw(a)+side)*walkDeg;
            gazeMode=true;
            for (int turn=0;turn<12;++turn) {                    // the first side the thing is seen from
                const double from=yaw+turn*30*walkDeg;
                walkX=cx+std::cos(from)*away; walkY=cy+std::sin(from)*away;
                walkYaw=std::atan2(cy-walkY,cx-walkX)/walkDeg;
                walkPitch=std::atan2(cz-(walkZ+walkTraceHeight),away)/walkDeg;
                if (searchTarget()==a) break;
            }
            break;
        }
    }
    walkVolumes();
    tickApproach(true);
    if (walkActive()) {
        if (std::fabs(stickLx)+std::fabs(stickLy)+std::fabs(stickRx)+std::fabs(stickRy)>0.001) gazeMode=true;
        if (stickRx!=0.0 || stickRy!=0.0) {
            walkYaw+=stickRx*walkTurnRate*dt;
            walkPitch+=stickRy*walkTurnRate*dt;
            walkPitch=std::max(walkPitchMin,std::min(walkPitchMax,walkPitch));
            if (walkYaw>360.0) walkYaw-=360.0;
            if (walkYaw<-360.0) walkYaw+=360.0;
        }
        double mx=stickLx, my=stickLy;
        const double len=std::hypot(mx,my);
        if (len>0.0) {
            if (len>1.0) { mx/=len; my/=len; }
            const double cy=std::cos(walkYaw*walkDeg), sy=std::sin(walkYaw*walkDeg);
            // IA_Move: X = right vector, Y = forward vector (BP_Player_Search IA_Move handler).
            const double dx=(mx*(-sy)+my*cy)*walkSpeed*dt;
            const double dy=(mx*cy+my*sy)*walkSpeed*dt;
            const double fromX=walkX, fromY=walkY;
            walkCollisionCheck(dx,dy);
            const bool moved=std::hypot(walkX-fromX,walkY-fromY)>1e-4;
            if (stepWait<=0 && moved) { footstep(won); stepWait=0.5; }
            if (moved && chobi) chobi->playerWalked();
        }
    }
    stepWait=std::max(0.0,stepWait-dt);
    tickFocusLift(dt);
    walkApply();
    if (gazeMode || !padFocus) updateGazeFocus();
    walkLog+=dt;
    if (walkLog>=0.5) {
        walkLog=0.0;
        if (vm->trace) {
            char line[160];
            std::snprintf(line,sizeof(line),"search walk pos %.1f %.1f %.1f %.1f %.1f",walkX,walkY,walkZ,walkYaw,walkPitch);
            vm->trace(line);
        }
    }
}

// Reward effects started by Activate: a RunChobiScript effect ends when the scripts have ended.
void MainGame::tickSearch(double dt) {
    for (std::size_t k=0;k<effects.size();) {
        Instance* e=effects[k];
        if (chobi->running()) { ++k; continue; }
        effects.erase(effects.begin()+std::ptrdiff_t(k));
        set(e,"bIsActive",makeBool(false));
        if (vm->trace) vm->trace("reward effect ended");
        Value self=makeObject(e);
        const Value d=*vm->get(e,"OnEndedDelegate");
        vm->broadcast(d,{&self});
    }
    // OnUpdateAlcohol of the player's drinker status during the search.
    Instance* s=searchSubsystem();
    if (truth(*vm->get(s,"bIsGamePhase")) && !truth(*vm->get(s,"bIsEventScene"))) {
        Instance* player=vm->instance(*vm->get(s,"MainGamePlayer"));
        Instance* status=player ? vm->instance(*vm->get(player,"DrinkerStatus")) : nullptr;
        if (status && integer(*vm->get(status,"AlcoholCurrent"))!=searchAlcohol) recountSearch();
    }
    tickWalk(dt);
}

void MainGame::attachSearch() {
    Machine& m=*vm;
    auto sub=[this] { return searchSubsystem(); };
    auto count=[this,sub] { return integer(*vm->get(sub(),"CurrentCanSearchCount")); };
    m.natives["BCS_SearchModeSubsystem.Start"]=[this](Call& call) { startSearch(truth(arg(call,0)),truth(arg(call,1))); };
    m.natives["BCS_SearchModeSubsystem.IsCanSearch"]=[count](Call& call) { call.result=makeBool(count()>0); };
    m.natives["BCS_SearchModeSubsystem.IsLoseSearch"]=[this,sub](Call& call) {
        call.result=makeBool(!truth(*vm->get(sub(),"bIsEventScene")) && !truth(*vm->get(sub(),"bIsWon")));
    };
    m.natives["BCS_SearchModeSubsystem.IsResumedFromSave"]=[this,sub](Call& call) {
        Instance* s=sub();
        call.result=makeBool(s && truth(*vm->get(s,"@resumedFromSave")));
    };
    m.natives["BCS_SearchModeSubsystem.CanResumeFromSave"]=[this](Call& call) {
        Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        auto flag=[p](const char* n) { auto it=p->values.find(n); return it!=p->values.end() && truth(it->second); };
        call.result=makeBool(flag("@retryFromSearch") && flag("@retrySnapshotValid"));
    };
    m.natives["BCS_SearchModeSubsystem.ResumeFromSave"]=[this](Call& call) {
        call.result=makeBool(resumeSearchFromSnapshot());
    };
    // ReduceSearchCount (0x144E1B940): a pending skip (+0x159 bSkipNextSearchCostReduction, set when
    // a soul was acquired; here @skipNextCost) is consumed instead; the count may reach 0 (no end of
    // the search: at 0 BP_InteractObjectReward.CanInteract refuses every point, r035_soul.md 6).
    m.natives["BCS_SearchModeSubsystem.ReduceSearchCount"]=[this,sub](Call&) {
        Instance* s=sub();
        auto skip=s->values.find("@skipNextCost");
        if (skip!=s->values.end() && truth(skip->second)) { s->values.erase(skip); if (vm->trace) vm->trace("search cost skipped"); return; }
        Value old=makeInt(integer(*vm->get(s,"CurrentCanSearchCount"))), now=makeInt(integer(old)-1);
        set(s,"CurrentCanSearchCount",now);
        if (vm->trace) vm->trace("search count left "+std::to_string(integer(now)));
        const Value d=*vm->get(s,"OnSearchCountChanged");
        vm->broadcast(d,{&old,&now});
        autosave();                                     // 0x144E1B92A
    };
    m.natives["BCS_SearchModeSubsystem.ForceEndSearch"]=[this,sub](Call&) {
        Instance* s=sub();
        Value old=makeInt(integer(*vm->get(s,"CurrentCanSearchCount"))), now=makeInt(0);
        set(s,"CurrentCanSearchCount",now);
        const Value d=*vm->get(s,"OnSearchCountChanged");
        vm->broadcast(d,{&old,&now});
        const Value e=*vm->get(s,"OnSearchExhausted");
        vm->broadcast(e);
        autosave();                                     // 0x144E1A074
    };
    m.natives["BCS_SearchModeSubsystem.ActivateInteractPointsByWin"]=[this](Call&) { activatePoints(true); advanceClearedRound(); };
    m.natives["BCS_SearchModeSubsystem.ActivateInteractPointsByLose"]=[this](Call&) { activatePoints(false); };
    m.natives["BCS_PlayerProgressSubsystem.AdvanceClearedRoundIndex"]=[this](Call&) { advanceClearedRound(); };

    // BCS_InteractObject (x64, build/code/r033_iobj.md).
    auto approach=[this](Instance* owner,const Value* text) { approachMessage(owner,text); };
    // StartFocus (0x144DCA0F0): bIsFocused, the approach message when FocusingText is not empty.
    // EndFocus (0x144DC9180): bIsFocused off, the own message cleared. The focus scale and lift of
    // FocusScaleSpots: tickFocusLift.
    m.natives["BCS_InteractObject.StartFocus"]=[this,approach](Call& call) {
        if (!call.self) return;
        set(call.self,"bIsFocused",makeBool(true));
        const Value* t=vm->get(call.self,"FocusingText");
        if (t && !t->s.empty()) approach(call.self,t);
    };
    m.natives["BCS_InteractObject.EndFocus"]=[approach](Call& call) {
        if (!call.self) return;
        set(call.self,"bIsFocused",makeBool(false));
        approach(call.self,nullptr);
    };
    // GetInteractActionText (0x144DC9560): InteractActionTextWhileFamInRoom when not empty and the
    // progress flag +0x25C (SetFamInRoom) is set.
    m.natives["BCS_InteractObject.GetInteractActionText"]=[this](Call& call) {
        if (!call.self) return;
        const Value away=*vm->get(call.self,"InteractActionTextWhileFamInRoom");
        const bool room=!away.s.empty() && truth(*vm->get(vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"@famInRoom"));
        call.result=room ? away : *vm->get(call.self,"InteractActionText");
    };
    // SetCanInteract (0x144DC9F20) is AActor::SetActorEnableCollision: the interaction trace finds
    // only objects with collision, kept as @enabled (also SetInteractEnabled 0x144D19FD0).
    m.natives["BCS_InteractObject.SetCanInteract"]=[](Call& call) { if (call.self) call.self->values["@enabled"]=makeBool(truth(arg(call,0))); };
    // CanAcceptInteractInput (0x144DC90B0) does not look at the object: the player controller says
    // whether input is open (search state, scripts, dialogue; 0x144DBBD60 not read in full). Here:
    // no ChobiScript running (assumption).
    m.natives["BCS_InteractObject.CanAcceptInteractInput"]=[this](Call& call) { call.result=makeBool(!chobi->running()); };
    // Interacted (0x144DC97E0): bIsInteracted, the approach message cleared, OnInteracted(self).
    m.natives["BCS_InteractObject.Interacted"]=[this,approach](Call& call) {
        if (!call.self) return;
        set(call.self,"bIsInteracted",makeBool(true));
        if (vm->trace) vm->trace("interacted "+call.self->cls+" point "+std::to_string(integer(*vm->get(call.self,"InteractPointID"))));
        approach(call.self,nullptr);
        Value self=makeObject(call.self);
        const Value d=*vm->get(call.self,"OnInteracted");
        vm->broadcast(d,{&self});
    };
    // BroadcastRewardAcquired/Rejected (0x144D1CB20 / 0x144D1CB60): the delegate with self.
    m.natives["BCS_InteractObjectReward.BroadcastRewardAcquired"]=[this](Call& call) {
        if (!call.self) return;
        Value self=makeObject(call.self);
        const Value d=*vm->get(call.self,"OnRewardAcquired");
        vm->broadcast(d,{&self});
    };
    m.natives["BCS_InteractObjectReward.BroadcastRewardRejected"]=[this](Call& call) {
        if (!call.self) return;
        Value self=makeObject(call.self);
        const Value d=*vm->get(call.self,"OnRewardRejected");
        vm->broadcast(d,{&self});
    };
    // RunChobiScript Activate (0x144DCCE80): nothing while its script runs; bIsActive; without a
    // script OnEnd at once (bIsActive off, OnEndedDelegate(self)); else the effect ends with its
    // script (callback 0x144DCD590, here when no script runs any more, tickSearch).
    m.natives["BCS_RewardEffect_RunChobiScript.Activate"]=[this](Call& call) {
        Instance* e=call.self;
        if (!e || std::find(effects.begin(),effects.end(),e)!=effects.end()) return;
        const int script=vm->resolve(*vm->get(e,"Script"));
        set(e,"bIsActive",makeBool(true));
        if (vm->trace) vm->trace("reward effect script "+(script>=0 ? vm->objects.all[std::size_t(script)].name : std::string("none")));
        if (script<0) {
            set(e,"bIsActive",makeBool(false));
            Value self=makeObject(e);
            const Value d=*vm->get(e,"OnEndedDelegate");
            vm->broadcast(d,{&self});
            return;
        }
        chobi->start(script);
        effects.push_back(e);
    };
    // Targeting (TargetingSystem plugin): the result of a request is the focused point. With the
    // stick used (gazeMode) the focus is chosen by the camera trace of DT_TargetPreset_Interact;
    // the pad test driver keeps its own focus otherwise (R035).
    m.natives["TargetingSubsystem.GetTargetingResultsActors"]=[this](Call& call) {
        Instance* focus=gazeMode || !padFocus ? updateGazeFocus() : searchFocus;
        std::vector<Value> found;
        if (focus && !focus->destroyed && focus->values.count("@enabled") && truth(focus->values["@enabled"]))
            found.push_back(makeObject(focus));
        if (call.args.size()>1 && call.args[1]) { const std::string n=call.args[1]->name; *call.args[1]=list(found); call.args[1]->name=n; }
    };
    chobi->startSearchMode=[this](bool win,bool eventScene) { startSearch(win,eventScene); };
    // Drink at the bar (CS_Search_BarDrink, choice 3 of CS_Search_FamTalk_Normal, r035_soul.md 5):
    // UseBarDrink sets bBarDrinkUsed (+0x212) and books a bonus for the next match; CS_Battle_Start
    // applies it with ApplyBattleStartBonus (0x144DEB4F0 via 0x144D72990, r035_xpcode.md 4): only
    // once, in the game phase and not in an event scene, both drinkers +1 alcohol, the player's
    // TotalAlcoholConsumed +1 and the run counter +1. The +1 of the Fam rule gauge is not reproduced
    // (no gauge yet). The native bodies of UseBarDrink and the flags +0x668/+0x669 are assumptions.
    chobiCommands["BCS_ChobiCommand_UseBarDrink"]=[this,sub](int) {
        set(sub(),"bBarDrinkUsed",makeBool(true));
        Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
        main->values["@startBonus"]=makeBool(true);
        if (vm->trace) vm->trace("bar drink used, bonus for the next match");
        autosave();                                     // 0x144E1F3F3
    };
    chobiConditions["BCS_ChobiCondition_BarDrinkUsed"]=[this,sub](int) { return truth(*vm->get(sub(),"bBarDrinkUsed")); };
    chobiConditions["BCS_ChobiCondition_SearchResumed"]=[this,sub](int) {
        Instance* s=sub();
        return s && truth(*vm->get(s,"@resumedFromSave"));
    };
    chobiCommands["BCS_ChobiCommand_ApplyBattleStartBonus"]=[this](int) {
        Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
        auto it=main->values.find("@startBonus");
        if (it==main->values.end() || !truth(it->second)) return;
        if (!truth(*vm->get(main,"bIsGamePhase")) || truth(*vm->get(main,"bIsEventScene"))) return;
        main->values.erase(it);
        for (const char* slot:{"Player","Bartender"}) {
            Instance* d=vm->instance(*vm->get(main,slot));
            Instance* status=d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
            if (!status) continue;
            invoke(*vm,status,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{makeInt(integer(*vm->get(status,"AlcoholCurrent"))+1),makeBool(false)});
            if (std::string(slot)=="Player") set(status,"TotalAlcoholConsumed",makeInt(integer(*vm->get(status,"TotalAlcoholConsumed"))+1));
        }
        invoke(*vm,vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"BCS_PlayerProgressSubsystem.AddRunAlcoholConsumed",{makeInt(1)});
        if (vm->trace) vm->trace("battle start bonus: both drinkers +1");
    };
    chobi->warpPlayer=[this](const std::string& tag) { warpPlayer(tag); };
    chobi->playerControl=[this](bool on) {
        playerControl=on;
        if (vm->trace) vm->trace(std::string("player control ")+(on ? "on" : "off"));
    };
}
}
