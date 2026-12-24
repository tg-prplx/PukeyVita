#include "core/game.hpp"
#include "core/collision.hpp"
#include "core/gfx.hpp"
#include "core/game_pause.hpp"
#include "core/settings.hpp"
#include "core/umg_pause.hpp"
#include "core/watchdog.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>


namespace pv::game {
using namespace pv::io;
namespace pauseBackdrop {
namespace { bool gSupported=false, gReady=false; int gMode=0; }
bool supported() { return gSupported; }
bool ready() { return gReady; }
void setSupported(bool value) { gSupported=value; }
void setReady(bool value) { gReady=value; }
int frameMode() { return gMode; }
void setFrameMode(int mode) { gMode=mode; }
}
Game::Game(Mount& source,const std::string& language,const std::string& save) : machine(source),screen(source,language),media(source),mount(source) {
    machine.language=language;
    screen.attach(machine);
    media.attach(machine);
    chobi.attach(machine,screen);
    mainGame.savePath=save;
    mainGame.attach(machine,screen,chobi);
    mainGame.textureSize=[this](int texture,int& width,int& height) {
        pv::io::Texture t;
        pv::io::U w=0, h=0;
        std::vector<pv::io::Byte> small;
        if (mount.texture(texture,16,t,w,h,small,0)!=pv::io::Status::ok) return false;
        width=int(t.width); height=int(t.height);
        return true;
    };
    help.attach(machine,screen,mainGame,chobi);
    handCheck.attach(machine,screen);
    roll.attach(machine,screen);
    chobi.playRoll=[this](int data,double fade,bool keep) { return roll.play(data,fade,keep); };
    chobi.rollPlaying=[this] { return roll.playing(); };
    screen.openedDialog=[this](pv::ui::Widget& w) { roll.open(w); };
    gameMenu.attach(machine,screen,mainGame,chobi);
    gameMenu.travel=[this](const std::string& path,const std::string& how) { open(path,how); };
    tips.attach(machine,screen,mainGame);
    chobi.showTips=[this](int cls,int dialog) { return tips.show(cls,dialog); };
    souls.attach(machine,screen,mainGame);
    chobi.soulResult=[this](pv::ui::Widget& w,bool trick) {
        if (trick) gameMenu.openResult(w); else souls.show(w);
        return true;
    };
    chobi.windowOpen=[this] { return tips.open() || souls.open() || gameMenu.resultOpen(); };
    gameMenu.quit=[this] { quit=true; if (machine.trace) machine.trace("quit game"); };
    screen.answered=[this](pv::ui::Widget&,const std::string& request,bool yes) { if (yes) gameMenu.answered(request); };
    machine.natives["KismetSystemLibrary.QuitGame"]=[this](pv::vm::Call&) { quit=true; };
    // [/Script/Bacchus.BCS_ChobiSettings] of the game's DefaultGame.ini: widget classes.
    std::vector<Byte> ini;
    if (source.pakFile("PUKEY_GODDESS_SHOT_TRICK/Config/DefaultGame.ini",ini)==Status::ok) {
        std::string text(ini.begin(),ini.end()),section;
        for (std::size_t p=0;p<text.size();) {
            std::size_t e=text.find('\n',p);
            if (e==std::string::npos) e=text.size();
            std::string line=text.substr(p,e-p);
            p=e+1;
            while (!line.empty() && (line.back()=='\r' || line.back()==' ')) line.pop_back();
            if (!line.empty() && line[0]=='[') { section=line; continue; }
            const std::size_t eq=line.find('=');
            if (section=="[/Script/Bacchus.BCS_CoinFlipAssetSettings]" && eq!=std::string::npos)
                mainGame.coinFlip[line.substr(0,eq)]=line.substr(eq+1);
            if (section=="[/Script/Bacchus.BCS_ChobiSettings]" && eq!=std::string::npos && line[0]!='+')
                chobi.settings[line.substr(0,eq)]=line.substr(eq+1);
        }
    }
    // GameplayStatics.OpenLevel(Context, LevelName, bAbsolute, Options) and the soft pointer form.
    auto travel=[this](pv::vm::Call& c) {
        const Value* where=c.args.size()>1 ? c.args[1] : nullptr;
        const Value* opts=c.args.size()>3 ? c.args[3] : nullptr;
        std::string path=where ? where->s : std::string();
        if (where && where->object>=0) path=machine.objects.all[std::size_t(where->object)].package;
        open(path,opts ? pv::vm::string(machine.objects,*opts) : std::string());
    };
    machine.natives["GameplayStatics.OpenLevelBySoftObjectPtr"]=travel;
    machine.natives["GameplayStatics.OpenLevel"]=travel;
    // Options of the last travel ("From=NewGame?"): GameplayStatics.ParseOption and friends.
    auto text=[this](pv::vm::Call& c,std::size_t i,const std::string& otherwise) {
        return i<c.args.size() && c.args[i] ? pv::vm::string(machine.objects,*c.args[i]) : otherwise;
    };
    machine.natives["GameplayStatics.ParseOption"]=[this,text](pv::vm::Call& c) {
        const std::string all=text(c,0,options), key=text(c,1,"");
        std::string out;
        for (std::size_t p=0;p<all.size();) {
            std::size_t e=all.find('?',p);
            if (e==std::string::npos) e=all.size();
            const std::string item=all.substr(p,e-p);
            const auto eq=item.find('=');
            if (item.substr(0,eq)==key) { out=eq==std::string::npos ? std::string() : item.substr(eq+1); break; }
            p=e+1;
        }
        c.result=pv::vm::makeString(out);
    };
    // Streaming sublevels: BP_Drinker_Player and BP_Player_Search switch the light and the fog
    // with the game phase through the level objects or by loading a level (R078).
    machine.natives["GameplayStatics.GetStreamingLevel"]=[this,text](pv::vm::Call& c) {
        const std::string name=text(c,1,"");
        pv::vm::Instance* s=machine.wrap("/Streaming/"+name);
        s->cls="LevelStreaming";
        s->values["@level"]=pv::vm::makeString(name);
        c.result=pv::vm::makeObject(s);
    };
    machine.natives["LevelStreaming.SetShouldBeVisible"]=[this](pv::vm::Call& c) {
        if (!c.self || c.args.empty() || !c.args[0]) return;
        c.self->values["bShouldBeVisible"]=*c.args[0];
        showSubLevel(c.self->values["@level"].s,pv::vm::truth(*c.args[0]));
    };
    // (Context, Level, bMakeVisibleAfterLoad, bShouldBlockOnLoad, LatentInfo) and
    // (Context, Level, LatentInfo, bShouldBlockOnUnload): done at once, the graph goes on next tick.
    auto stream=[this,text](pv::vm::Call& c,bool load) {
        const std::string path=text(c,1,"");
        const Value* visible=c.args.size()>2 ? c.args[2] : nullptr;
        if (!load || !visible || pv::vm::truth(*visible)) showSubLevel(path.substr(path.find_last_of("./")+1),load);
        const std::size_t at=load ? 4 : 2;
        if (c.args.size()<=at || !c.args[at]) return;
        const Value& info=*c.args[at];
        pv::vm::Machine::Latent l;
        l.at=machine.now;
        const Value* link=info.field("Linkage");
        const Value* function=info.field("ExecutionFunction");
        const Value* target=info.field("CallbackTarget");
        l.linkage=link ? pv::vm::integer(*link) : -1;
        l.function=function ? function->s : std::string();
        l.target=target && target->instance ? target->instance : c.self;
        machine.latent.push_back(l);
    };
    for (const char* n:{"LoadStreamLevel","LoadStreamLevelBySoftObjectPtr"})
        machine.natives[std::string("GameplayStatics.")+n]=[stream](pv::vm::Call& c) { stream(c,true); };
    for (const char* n:{"UnloadStreamLevel","UnloadStreamLevelBySoftObjectPtr"})
        machine.natives[std::string("GameplayStatics.")+n]=[stream](pv::vm::Call& c) { stream(c,false); };
    machine.natives["LevelStreaming.SetShouldBeLoaded"]=[](pv::vm::Call& c) { if (c.self && !c.args.empty() && c.args[0]) c.self->values["bShouldBeLoaded"]=*c.args[0]; };
    machine.natives["GameplayStatics.HasOption"]=[this,text](pv::vm::Call& c) {
        const std::string all=text(c,0,options), key=text(c,1,"");
        c.result=pv::vm::makeBool(!key.empty() && ("?"+all).find("?"+key)!=std::string::npos);
    };
}
bool Game::start() { return enter("/Game/Bacchus/Maps/Boot"); }
// splitmix64: near numbers (a clock) give far seeds; a xorshift state is never zero.
void Game::reseed(std::uint64_t entropy) {
    auto next=[&entropy] {
        std::uint64_t z=entropy+=0x9E3779B97F4A7C15ull;
        z=(z^(z>>30))*0xBF58476D1CE4E5B9ull;
        z=(z^(z>>27))*0x94D049BB133111EBull;
        z^=z>>31;
        return z ? z : 1;
    };
    machine.seed=next();
    chobi.scriptRandom=next();
}
void Game::open(const std::string& path,const std::string& travelOptions) {
    pending=path.substr(0,path.find('.'));
    pendingOptions=travelOptions;
    if (machine.trace) machine.trace("open level "+pending+" options "+travelOptions);
}
// Enters a map: its package and closure are loaded, the viewport, timers, latent actions and
// scripts of the previous world end, then the Blueprint actors of the persistent level get
// ReceiveBeginPlay in level order (the level script actor among them).
bool Game::enter(const std::string& package) {
    pv::watchdog::Scope loadScope("load/level");
    pv::watchdog::setPackage(package.c_str());
    mount.resetCounters();
    if (!machine.require(package)) return false;
    for (auto& v:std::vector<std::pair<int,pv::ui::Widget*>>(screen.viewport)) screen.removeFromViewport(*v.second);
    screen.navCurrent=nullptr;
    statusWidget=statusFocus=nullptr; statusHidden.clear();
    handCheck.reset();
    machine.latent.clear();
    machine.timers.clear();
    chobi.reset();
    machine.resetWorld();
    mainGame.clearWorld();
    help.reset();
    roll.reset();
    gameMenu.reset();
    tips.reset();
    souls.reset();
    map=package;
    level=nullptr;
    actors.clear();
    collect(true);
    const Objects& o=machine.objects;
    const std::string leaf=package.substr(package.rfind('/')+1);
    for (std::size_t k=0;k<o.all.size();++k) {
        const Object& ob=o.all[k];
        if (ob.package!=package || ob.classObject<0 || ob.outer<0 || ob.name.rfind("Default__",0)==0) continue;
        if (o.all[std::size_t(ob.outer)].cls!="Level") continue;
        Instance* a=machine.wrap(int(k));
        actors.push_back(a);
        if (ob.cls==leaf+"_C") level=a;
    }
    // AGameModeBase::OptionsString of the new world (GetGameMode returns the GameMode object).
    Value& opts=machine.wrap(std::string("GameMode"))->values["OptionsString"];
    opts=pv::vm::makeString(options);
    opts.name="OptionsString";
    loadScene(package);
    mount.logStats("level-packages-beginplay");
    if (machine.trace) machine.trace("enter "+package+" actors "+std::to_string(actors.size())+(level ? " with level script" : ""));
    for (Instance* a:actors) machine.event(a,"ReceiveBeginPlay");
    mount.logStats("level-enter");
    return level!=nullptr;
}
bool Game::update(double dt) {
    pv::watchdog::beginUpdate();
    pv::watchdog::Scope updateScope("update");
    pv::watchdog::setVmCall("","");
    pv::audio::mixer().collect();
    time+=dt;
    collect();
    if (!pending.empty()) {
        const std::string next=pending;
        pending.clear();
        options=pendingOptions;
        enter(next);
    }
    if (canWalk()) mainGame.searchStick(stickLx,stickLy,stickRx,stickRy);
    else mainGame.searchStick(0,0,0,0);                         // the pause and other windows keep the player still
    pv::scene::Camera shot;
    const bool cut=mainGame.sequenceCamera(shot);               // PlaySequence has its own camera (R083)
    const bool moved=chobi.playerMoved || cut;
    bool cameraSettled=false;
    if (moved) {
        chobi.playerMoved=false;
        // SetCameraOffset: X forward along the yaw, Y right, Z up (r035_camera.md).
        const double* o=chobi.camOffset;
        const double yaw=chobi.player[3]*3.14159265358979323846/180;
        const double fx=std::cos(yaw), fy=std::sin(yaw);
        camera={chobi.player[0]+o[0]*fx-o[1]*fy,chobi.player[1]+o[0]*fy+o[1]*fx,chobi.player[2]+chobi.playerEye+o[2],
                chobi.player[3]+o[4],chobi.playerPitch+o[3],mainGame.cameraRoll+o[5],chobi.camFov>0 ? chobi.camFov : chobi.playerFov};
        if (cut) camera=shot;
        if (pv::gfx::backend() || cut) {
            background.clear();
            backgroundW=0;
        } else {
            // CPU: pan/zoom the cached backdrop while the camera moves, then refresh it once
            // when the move ends (a half-second rig transition used to rebuild 1.16M triangles
            // at every frame).
            backgroundStale=true;
        }
    } else if (!pv::gfx::backend() && backgroundStale) {
        backgroundStale=false;
        backgroundW=0;
        cameraSettled=true;
    }
    machine.paused=pv::settings::gameMenu(machine)!=nullptr && !gameMenu.leaving();
    bool changed=screen.tick(dt) || moved || cameraSettled || mainGame.bookChanged || mainGame.selfMoving();
    // A playing movie advances its frame with wall time; the Boot map has no ReceiveTick, so
    // Media::tick's single call counter increment did not pass the +1 filter below and the
    // OP was never painted (its decoder then decoded only the last frame). Repaint while any
    // player plays.
    changed|=media.active();
    // Skip (R061): the original SkipButton broadcasts OnSkipRequested to the event script; the
    // Blueprint handler is absent in the cooked comic, so hold the request and advance the
    // waiting dialogue/comic commands until the button disappears.
    if (skipping) {
        if (!findVisible("WB_Common_SkipButton_C")) skipping=false;
        else changed|=chobi.next();
    }
    if (level) {
        auto on=level->values.find("bActorTickEnabled");
        if (!machine.paused && (on==level->values.end() || pv::vm::truth(on->second))) {
            pv::watchdog::Scope tickScope("vm/event");
            machine.event(level,"ReceiveTick",{pv::vm::makeFloat(dt)});
        }
    }
    // UINav selects a component as soon as a navigable widget is on top.
    if (!screen.viewport.empty()) {
        pv::ui::Widget* before=screen.navCurrent;
        {
            pv::watchdog::Scope navScope("umg/nav");
            screen.navigate(0);
        }
        changed|=before!=screen.navCurrent;
    }
    // Ticking itself calls ReceiveTick; other calls (events, latent continuations) change state.
    changed|=machine.calls>lastCalls+1;
    lastCalls=machine.calls;
    handCheck.tick();
    help.tick(dt);
    roll.tick(dt);
    gameMenu.tick(dt);
    souls.tick(dt);
    // ChobiScript ShowSubLevel/HideSubLevel and camera shake change the 3D picture.
    if (subLevelVersion!=mainGame.subLevelVersion) {
        subLevelVersion=mainGame.subLevelVersion;
        {
            pv::watchdog::Scope sceneScope("load/scene");
            syncSubLevels();
        }
        changed=true;
    }
    pv::watchdog::endUpdate();
    return changed;
}
bool Game::canWalk() { return walking() && !pv::settings::uiOpen(machine) && mainGame.walkActive(); }
void Game::anyKey() {
    if (!level) return;
    // BCS_BootNoticeWidget: a key during the logo movie skips it (OnLogoMovieFinished(true)).
    for (auto it=screen.viewport.rbegin();it!=screen.viewport.rend();++it) {
        pv::ui::Widget* w=it->second;
        auto logo=w->values.find("@logoPlayer");
        if (logo==w->values.end() || !logo->second.instance) continue;
        Instance* player=logo->second.instance;
        auto state=media.players.find(player);
        if (state==media.players.end() || !state->second.playing) continue;
        state->second.playing=false;
        player->values.erase("OnEndReached");
        w->values.erase("@logoPlayer");
        machine.event(w,"OnLogoMovieFinished",{pv::vm::makeBool(true)});
        return;
    }
    Value key;
    key.kind=Kind::structure;
    key.type="Key";
    Value name;
    name.name="KeyName";
    name.kind=Kind::name;
    name.s="AnyKey";
    key.items.push_back(name);
    machine.event(level,"InpActEvt_AnyKey_K2Node_InputKeyEvent_0",{key});
}
void Game::move(int step) {
    if (help.open()) return;
    if (tips.move(0,step)) return;
    if (souls.open() || gameMenu.resultOpen()) { direction(0,step); return; }
    if (chobi.choose(step)) return;
    if (mainGame.move(step)) return;
    if (!screen.navigate(step)) anyKey();
}
void Game::accept() {
    if (gameMenu.leaving() || help.confirm() || roll.playing()) return;
    if (statusWidget) {
        if (!help.acceptProxy() && !handCheck.accept()) closeStatus();
        return;
    }
    // The settings and pause menus own their input while they are open.
    if (pv::settings::uiOpen(machine)) {
        if (!gameMenu.accept()) screen.accept();
        return;
    }
    if (help.onHandButton()) { boardButton(true); return; }
    if (help.acceptProxy()) return;
    if (tips.open()) { tips.accept(); return; }
    if (souls.open()) { souls.accept(); return; }
    if (gameMenu.resultOpen()) { gameMenu.accept(); return; }
    if (chobi.waitingConfirm()) { screen.accept(); return; }
    if (chobi.next()) return;
    if (eventByConfirm && !chobi.waitingFor.empty() && chobi.sendEvent(chobi.waitingFor)) return;
    if (mainGame.accept()) return;
    if (!screen.accept()) anyKey();
}
void Game::action(Action a) {
    if (gameMenu.leaving()) return;
    // A help window takes only its OK (confirm or back).
    if (help.open()) { if (a==Action::Confirm || a==Action::Back) help.confirm(); return; }
    switch (a) {
    case Action::Up: direction(0,-1); return;
    case Action::Down: direction(0,1); return;
    case Action::Left: direction(-1,0); return;
    case Action::Right: direction(1,0); return;
    case Action::Confirm: accept(); return;
    case Action::Back: back(); return;
    case Action::PrevTab: pv::settings::tabStep(machine,-1); return;
    case Action::NextTab: pv::settings::tabStep(machine,1); return;
    case Action::Pause: pause(); return;
    case Action::Skip: skip(); return;
    case Action::ViewHand: boardButton(true); return;
    case Action::ViewStatus: boardButton(false); return;
    }
}
void Game::direction(int dx,int dy) {
    if (statusWidget) {
        if (!handCheck.steer(dx,dy)) pv::ui::navigate2D(screen,dx,dy);
        return;
    }
    if (gameMenu.ranksOpen()) return;
    if (pv::settings::uiOpen(machine)) {
        if (!pv::settings::gridMove(machine,dx,dy)) pv::ui::navigate2D(screen,dx,dy);
        return;
    }
    if (roll.dialogOpen()) { roll.scroll(dy*80.0); return; }
    if (tips.move(dx,dy)) return;
    if (souls.open() || gameMenu.resultOpen() || chobi.waitingConfirm()) { pv::ui::navigate2D(screen,dx,dy); return; }
    const int step=(dx<0 || dy<0) ? -1 : 1;
    if (chobi.choose(step)) return;
    if (mainGame.move(step) || help.steer(dx,dy)) return;
    if (!pv::ui::navigate2D(screen,dx,dy)) anyKey();
}
// The widget under the pointer (layout units), the topmost first: a button of the board and the
// menus, or a component of the top screen.
Game::Target Game::targetAt(double x,double y,pv::ui::Widget*& hit) {
    using pv::ui::Widget;
    hit=nullptr;
    if (screen.viewport.empty()) return Target::None;
    std::vector<Widget*> components;
    if (screen.viewport.back().second) components=screen.navComponents(*screen.viewport.back().second);
    auto inside=[&](const Widget& w) {
        return w.rect.w>0 && w.rect.h>0 && x>=w.rect.x && y>=w.rect.y && x<w.rect.x+w.rect.w && y<w.rect.y+w.rect.h;
    };
    Target found=Target::None;
    std::function<bool(Widget&)> walk=[&](Widget& w) {
        const Value* v=screen.get(w,"Visibility");
        const std::int64_t vis=v && v->kind!=Kind::unknown ? pv::vm::integer(*v) : 0;
        if (vis==1 || vis==2 || vis==3) return false;      // collapsed, hidden, hit-test invisible
        if (inside(w)) {
            Target t=Target::None;
            if (std::find(components.begin(),components.end(),&w)!=components.end()) t=Target::Component;
            else if (w.cls=="WB_MainGame_HandCheckButton_C") t=Target::Hand;
            else if (w.cls=="WB_MainGame_StatusCheckButton_C") t=Target::Status;
            else if (w.cls=="WB_GameMenu_OpenButton_C") t=Target::Menu;
            else if (w.cls=="WB_Common_SkipButton_C") t=Target::Skip;
            else if (w.native=="UserWidget" && w.classObject>=0 &&
                     machine.objects.isA(machine.nativeClass(w.classObject),"BCS_HelpOpenButton")) t=Target::Help;
            if (t!=Target::None) { found=t; hit=&w; return true; }
        }
        for (auto c=w.children.rbegin();c!=w.children.rend();++c) if (*c && walk(**c)) return true;
        return w.tree && walk(*w.tree);
    };
    for (auto v=screen.viewport.rbegin();v!=screen.viewport.rend();++v)
        if (v->second && walk(*v->second)) return found;
    return Target::None;
}
void Game::pointer(double x,double y,bool press) {
    if (gameMenu.leaving()) return;
    if (help.open()) { if (press) help.confirm(); return; }
    if (gameMenu.ranksOpen()) { if (press) gameMenu.accept(); return; }
    if (pv::settings::pointer(machine,x*1920/canvasW,y*1080/canvasH,press)) return;
    pv::ui::Widget* hit=nullptr;
    const Target target=targetAt(x*1920/canvasW,y*1080/canvasH,hit);
    if (target==Target::Component) {
        if (!chobi.pointChoice(hit) && screen.navCurrent!=hit) screen.navigateTo(hit);
        if (press) accept();
        return;
    }
    if (statusWidget) { if (press && !handCheck.open()) closeStatus(); return; }
    mainGame.pointBottle(target==Target::None ? help.bottleAt(x*1920/canvasW,y*1080/canvasH) : nullptr);
    if (target!=Target::None) {
        if (!press) return;
        if (target==Target::Help) help.openFrom(*hit);
        else if (target==Target::Menu) pause();
        else if (target==Target::Skip) skip();
        else boardButton(target==Target::Hand);
        return;
    }
    const bool script=chobi.waitingGlassSelect(), match=mainGame.glassSelecting();
    if (script || match) {
        // The glass and its number: 26 units between neighbours, 45 high.
        const MainGame::GlassSpot* best=nullptr;
        double nearest=13;
        for (const auto& s:mainGame.glassSpots) {
            const double dx=std::fabs(x-s.x)/s.scale, up=(s.y-y)/s.scale;
            if (dx<nearest && up>-12 && up<48) { nearest=dx; best=&s; }
        }
        if (!best || best->glass->destroyed) return;
        bool on=match && mainGame.pointGlass(best->glass);
        if (script) {
            const Value* drink=machine.get(best->glass,"DrinkData");
            pv::io::Instance* data=drink ? machine.instance(*drink) : nullptr;
            const Value* id=data ? machine.get(data,"DrinkID") : nullptr;
            on=id && chobi.pointGlass(int(pv::vm::integer(*id)));
        }
        if (press && on) accept();
        return;
    }
    if (!press || chobi.waitingChoice() || chobi.waitingConfirm()) return;
    // Next line, any key, an interact point; a menu waits for one of its own components.
    if (chobi.waitingInput() || chobi.waitingModal() || mainGame.fxInSearch() || screen.viewport.empty() ||
        !screen.viewport.back().second || screen.navComponents(*screen.viewport.back().second).empty()) accept();
}
void Game::escape() {
    if (gameMenu.leaving()) return;
    if (help.open() || statusWidget || pv::settings::uiOpen(machine) || chobi.windowOpen()) action(Action::Back);
    else if (!screen.closeDialog(false)) pause();
}
void Game::wheel(int steps) { if (roll.dialogOpen()) roll.scroll(-steps*160.0); }
void Game::hold(const Action* direction,double dt) {
    constexpr double first=0.4, next=0.06;
    const int now=direction ? int(*direction) : -1;
    if (now!=held) { held=now; heldLeft=first; return; }
    if (now<0 || !(roll.dialogOpen() || pv::settings::adjusting(machine))) { heldLeft=first; return; }
    for (heldLeft-=dt;heldLeft<=0;heldLeft+=next) action(*direction);
}
void Game::back() {
    if (statusWidget) { closeStatus(); return; }
    if (gameMenu.back() || pv::settings::back(machine) || screen.closeDialog(false)) return;
    if (tips.open()) { tips.back(); return; }
    if (souls.open()) { souls.close(); return; }
    if (chobi.next()) return;
}
void Game::pause() {
    if (statusWidget || chobi.windowOpen() || gameMenu.leaving() || gameMenu.back()) return;
    if (!pv::settings::uiOpen(machine) && !help.menuAllowed()) return;
    pv::settings::pause(machine);
}
void Game::skip() {
    if (roll.playing()) { roll.skip(); return; }
    pv::ui::Widget* btn=findVisible("WB_Common_SkipButton_C");
    if (!btn) { anyKey(); return; }
    auto available=btn->values.find("@skipAvailable");
    if (available!=btn->values.end() && !pv::vm::truth(available->second)) return;
    auto pressed=btn->values.find("@skipPressed");
    if (pressed!=btn->values.end() && pv::vm::truth(pressed->second)) return;
    Value pressedValue= pv::vm::makeBool(true);
    pressedValue.name="@skipPressed";
    btn->values["@skipPressed"]=std::move(pressedValue);
    btn->touch();
    auto d=btn->values.find("OnSkipRequested");
    if (d!=btn->values.end() && !d->second.items.empty()) {
        if (machine.trace) machine.trace("skip button "+btn->cls);
        machine.broadcast(d->second);
        return;
    }
    if (machine.trace) machine.trace("skip button "+btn->cls);
    skipping=true;
}
pv::ui::Widget* Game::findVisible(const char* cls) {
    pv::ui::Widget* found=nullptr;
    auto visible=[&](const pv::ui::Widget& w) {
        const Value* v=screen.get(w,"Visibility");
        if (!v || v->kind==Kind::unknown) return true;
        const std::int64_t n=pv::vm::integer(*v);
        return n!=1 && n!=2;
    };
    std::function<void(pv::ui::Widget&,bool)> walk=[&](pv::ui::Widget& w,bool parentVisible) {
        const bool on=parentVisible && visible(w);
        if (on && w.cls==cls) found=&w;
        if (w.tree) walk(*w.tree,on);
        for (auto& c:w.children) if (c) walk(*c,on);
    };
    for (auto& v:screen.viewport) if (v.second) walk(*v.second,true);
    return found;
}
void Game::closeStatus() {
    if (!statusWidget) return;
    screen.removeFromViewport(*statusWidget);
    statusWidget=nullptr;
    handCheck.reset();
    for (auto& [w,visibility]:statusHidden) {
        if (std::none_of(screen.viewport.begin(),screen.viewport.end(),[w=w](const auto& v) { return v.second==w; })) continue;
        Value v=pv::vm::makeInt(visibility);
        v.name="Visibility";
        w->values["Visibility"]=std::move(v);
        w->touch();
    }
    statusHidden.clear();
    screen.navCurrent=nullptr;
    screen.navigateTo(statusFocus);
    statusFocus=nullptr;
    chobi.peek(false);
    if (machine.trace) machine.trace("status check closed");
}
void Game::boardButton(bool hand) {
    if (statusWidget) { closeStatus(); return; }
    pv::ui::Widget* button=findVisible(hand ? "WB_MainGame_HandCheckButton_C"
                                           : "WB_MainGame_StatusCheckButton_C");
    if (!button || (screen.statusButton && screen.statusButton(hand)!=pv::ui::Screen::ButtonState::Ready)) return;
    const Value* screenClass=screen.get(*button,"ScreenClass");
    if ((!screenClass || screenClass->kind==Kind::unknown) && button->object>=0)
        screenClass=machine.objects.property(button->object,"ScreenClass");
    int cls=screenClass ? machine.resolve(*screenClass) : -1;
    if (cls<0) cls=machine.classOf(hand ? "WB_MainGame_HandCheck_C" : "WB_MainGame_StatusCheck_C");
    if (cls<0) return;
    pv::ui::Widget* overlay=screen.createWidget(cls);
    if (!overlay) return;
    statusWidget=overlay;
    // OpenStatusCheck (x64 0x144E8D7C0): the other windows are hidden; the status looks at the whole
    // scoreboard, without the offset the choice of a glass gives the camera (0.3 s).
    statusHidden.clear();
    for (auto& entry:screen.viewport) if (pv::ui::Widget* w=entry.second) {
        const Value* now=screen.get(*w,"Visibility");
        const std::int64_t visibility=now && now->kind!=Kind::unknown ? pv::vm::integer(*now) : 0;
        if (visibility==1 || visibility==2) continue;
        statusHidden.emplace_back(w,visibility);
        Value v=pv::vm::makeInt(2);
        v.name="Visibility";
        w->values["Visibility"]=std::move(v);
        w->touch();
    }
    if (!hand) chobi.peek(true);
    statusFocus=screen.navCurrent;
    if (hand) handCheck.fill(*overlay);
    screen.addToViewport(*overlay,15000);       // over the choice of a bottle (10000), under the help (20000)
    if (hand) handCheck.shown();
    if (machine.trace) machine.trace(std::string("board button ")+button->cls+" open "+overlay->cls);
}
// Always-loaded sublevels (LevelStreamingAlwaysLoaded of the world) and the persistent level:
// their StaticMeshComponents form the scene. Camera: the BP_WarpPoint tagged OP_SitChair.
void Game::loadScene(const std::string& package) {
    if (scene) lastScene=std::move(scene);
    background.clear();
    backgroundW=0;
    sceneFrame.reset(0,0);
    std::vector<std::string> packages{package};
    for (std::size_t k=0;k<machine.objects.all.size();++k) {
        const Object& ob=machine.objects.all[k];
        if (ob.package!=package || ob.cls!="LevelStreamingAlwaysLoaded") continue;
        const Value* world=machine.objects.property(int(k),"WorldAsset");
        if (world && !world->s.empty()) packages.push_back(world->s.substr(0,world->s.find('.')));
    }
    if (packages.size()<2) return;
    for (std::size_t k=1;k<packages.size();++k) machine.require(packages[k]);
    mainGame.spawn(packages);
    mount.logStats("level-packages");
    // R067: preload what the main-game board and Change frame need while the loading screen is
    // still shown, instead of decoding textures/packages in the first gameplay frames.
    if (package.find("Sandbox/MainGame/LV_Sandbox_MainGame")!=std::string::npos) mainGame.preload(mount);
    mount.logStats("level-preload");
    loadedSubLevels.clear();
    subLevelVersion=mainGame.subLevelVersion;
    // The bar again, after a lost match or the title: its meshes and the walls stay as they are. On the
    // console they took five of the seventeen seconds (R087).
    const bool again=lastScene && scenePackages==packages;
    auto s=again ? std::move(lastScene) : std::make_unique<pv::scene::Scene>();
    lastScene.reset();
    scenePackages=packages;
    if (again) s->rewind(packages);
    else s->load(mount,packages);
    mount.logStats("level-scene");
    if (s->draws.empty()) return;
    // The counter: the widest mesh under the glasses (0, -140, 141); its far edge hides Fam.
    mainGame.counter={};
    double widest=0;
    for (const auto& d:s->draws) {
        const double* b=s->meshes[std::size_t(d.mesh)]->bounds;
        double c[3], e[3];
        for (int k=0;k<3;++k) {
            c[k]=b[0]*d.m[k]+b[1]*d.m[3+k]+b[2]*d.m[6+k]+d.m[9+k];
            e[k]=std::fabs(b[3]*d.m[k])+std::fabs(b[4]*d.m[3+k])+std::fabs(b[5]*d.m[6+k]);
        }
        const double top=c[2]+e[2];
        if (std::fabs(c[0])>e[0] || std::fabs(c[1]+140)>e[1] || top<95 || top>141 || e[0]<=widest || e[1]>150) continue;
        widest=e[0];
        mainGame.counter={true,c[1]-e[1],top};
        if (machine.trace) machine.trace("counter "+(d.owner>=0 ? machine.objects.all[std::size_t(d.owner)].name : std::string("?"))+
            " y "+std::to_string(c[1]-e[1])+".."+std::to_string(c[1]+e[1])+" top "+std::to_string(top)+" half width "+std::to_string(e[0]));
    }
    if (!again) mainGame.setWalkCollision(pv::collision::buildScene(*s));
    // Seated player pose of the main game (CS_Serach_ConfirmFinishSearch: SetPlayerLocation
    // (0, 0, 95), SetPlayerRotation yaw -90); the eye 65 cm above the pawn and pitch -25 are
    // assumptions (DECISIONS 41). ChobiScript moves it.
    chobi.playerMoved=true;
    if (machine.trace) {
        machine.trace("scene draws "+std::to_string(s->draws.size())+" triangles "+std::to_string(s->triangles));
        for (const auto& [why,n]:s->failures) machine.trace("scene mesh failed "+std::to_string(n)+": "+why);
    }
    scene=std::move(s);
}
namespace {
// Camera shake on the CPU backend: the 3D background was cached at the base camera; shift
// the blurred/graded backdrop by the small yaw/pitch delta (foreground actors still project
// with the shaken camera). Far shelves have no perceptible parallax; this avoids re-rastering
// 1.16M triangles (73 ms) plus DOF/tone (70 ms) on every shake frame.
void copyScaledBackdrop(Byte* dst,const std::vector<Byte>& src,int sw,int sh,int width,int height) {
    for (int y=0;y<height;++y) {
        const int sy=std::max(0,std::min(sh-1,y*sh/height));
        const Byte* srow=src.data()+std::size_t(sy)*std::size_t(sw)*4;
        Byte* drow=dst+std::size_t(y)*std::size_t(width)*4;
        for (int x=0;x<width;++x) {
            const int sx=std::max(0,std::min(sw-1,x*sw/width));
            std::memcpy(drow+std::size_t(x)*4,srow+std::size_t(sx)*4,4);
        }
    }
}
void enlargeSmooth(Byte* dst,const std::vector<Byte>& src,int sw,int sh,int width,int height) {
    for (int y=0;y<height;++y) {
        const double fy=std::max(0.0,(y+0.5)*sh/height-0.5);
        const int y0=std::min(sh-1,int(fy)), y1=std::min(sh-1,y0+1);
        const int ay=int((fy-y0)*256);
        for (int x=0;x<width;++x) {
            const double fx=std::max(0.0,(x+0.5)*sw/width-0.5);
            const int x0=std::min(sw-1,int(fx)), x1=std::min(sw-1,x0+1);
            const int ax=int((fx-x0)*256);
            const Byte* a=&src[(std::size_t(y0)*sw+x0)*4]; const Byte* b=&src[(std::size_t(y0)*sw+x1)*4];
            const Byte* c=&src[(std::size_t(y1)*sw+x0)*4]; const Byte* d=&src[(std::size_t(y1)*sw+x1)*4];
            for (int k=0;k<4;++k)
                *dst++=Byte(((a[k]*(256-ax)+b[k]*ax)*(256-ay)+(c[k]*(256-ax)+d[k]*ax)*ay)>>16);
        }
    }
}
double sceneDepth(const pv::scene::Scene* scene,const pv::scene::Camera& cam) {
    if (!scene || scene->draws.empty()) return 250.0;
    const double yaw=cam.yaw*3.14159265358979323846/180.0;
    const double pitch=cam.pitch*3.14159265358979323846/180.0;
    const double fx=std::cos(pitch)*std::cos(yaw), fy=std::cos(pitch)*std::sin(yaw), fz=std::sin(pitch);
    double sum=0;
    int count=0;
    for (const auto& d:scene->draws) {
        const double depth=(d.m[9]-cam.x)*fx+(d.m[10]-cam.y)*fy+(d.m[11]-cam.z)*fz;
        if (depth>30) { sum+=depth; ++count; }
    }
    return count ? std::max(60.0,std::min(2000.0,sum/count)) : 250.0;
}
void copyCameraBackdrop(Byte* dst,const std::vector<Byte>& src,int sw,int sh,int width,int height,
                        const pv::scene::Camera& base,const pv::scene::Camera& cam,double depth) {
    constexpr double deg=3.14159265358979323846/180.0;
    const double yaw=base.yaw*deg, pitch=base.pitch*deg, roll=base.roll*deg;
    const double cy=std::cos(yaw), sy=std::sin(yaw), cp=std::cos(pitch), sp=std::sin(pitch);
    const double cr=std::cos(roll), sr=std::sin(roll);
    const double f[3]={cp*cy,cp*sy,sp};
    const double r0[3]={-sy,cy,0}, u0[3]={-sp*cy,-sp*sy,cp};
    const double r[3]={cr*r0[0]-sr*u0[0],cr*r0[1]-sr*u0[1],cr*r0[2]-sr*u0[2]};
    const double u[3]={sr*r0[0]+cr*u0[0],sr*r0[1]+cr*u0[1],sr*r0[2]+cr*u0[2]};
    const double dx=cam.x-base.x, dy=cam.y-base.y, dz=cam.z-base.z;
    const double dR=dx*r[0]+dy*r[1]+dz*r[2];
    const double dU=dx*u[0]+dy*u[1]+dz*u[2];
    const double dF=dx*f[0]+dy*f[1]+dz*f[2];
    const double focalCam=(width*0.5)/std::tan(cam.fov*deg*0.5);
    const double focalBase=(width*0.5)/std::tan(base.fov*deg*0.5);
    const double denom=std::max(depth*0.25,depth-dF);
    const double scale=(denom/depth)*(focalBase/focalCam);
    const double xoff=focalCam*(dR/depth+(cam.yaw-base.yaw)*deg);
    const double yoff=-focalCam*(dU/depth+(cam.pitch-base.pitch)*deg);
    const double cx=width*0.5, cyc=height*0.5;
    const double sxScale=double(sw)/width, syScale=double(sh)/height;
    for (int y=0;y<height;++y) {
        const double syFull=cyc+(double(y)-cyc)*scale+yoff;
        const int syy=std::max(0,std::min(sh-1,int(std::floor(syFull*syScale))));
        const Byte* srow=src.data()+std::size_t(syy)*std::size_t(sw)*4;
        Byte* drow=dst+std::size_t(y)*std::size_t(width)*4;
        for (int x=0;x<width;++x) {
            const double sxFull=cx+(double(x)-cx)*scale+xoff;
            const int sxx=std::max(0,std::min(sw-1,int(std::floor(sxFull*sxScale))));
            std::memcpy(drow+std::size_t(x)*4,srow+std::size_t(sxx)*4,4);
        }
    }
}
}
void Game::render(Byte* rgba,int width,int height,float scale) {
    pv::watchdog::beginRender();
    if (width>0 && height>0) { canvasW=width; canvasH=height; }
#ifdef __vita__
    // Diagnostic mode (R065): perf.txt optionally carries a slow-frame threshold in ms.
    {
        static bool perfChecked=false;
        if (!perfChecked) {
            perfChecked=true;
            if (std::FILE* f=std::fopen("ux0:data/PukeyVita/perf.txt","rb")) {
                double ms=30.0;
                if (std::fscanf(f,"%lf",&ms)!=1 || ms<=0) ms=30.0;
                std::fclose(f);
                pv::watchdog::setSlowThresholdMs(ms);
            }
        }
    }
#endif
    {
    pv::watchdog::Scope renderScope("render");
    const auto clockStart=std::chrono::steady_clock::now();
    {
        pv::watchdog::Scope toneScope("render/tone");
        syncTone();
    }
    pv::gfx::Backend* gpu=pv::gfx::backend();
    pv::ui::Widget* const menu=pv::settings::gameMenu(machine);
    const bool pauseMenu=menu!=nullptr;
    const bool backdropSupported=gpu && pauseBackdrop::supported();
    static bool pauseFrozen=false;
    if (!pauseMenu || !backdropSupported) {
        if (pauseBackdrop::ready()) pauseBackdrop::setReady(false);
        if (pauseFrozen) {
            pauseFrozen=false;
            screen.touchLayout();      // skipped background widgets lay out again on return
        }
    }
    const bool frozen=backdropSupported && pauseMenu && pauseBackdrop::ready();
    if (frozen) {
        pauseFrozen=true;
        pv::ui::pauseui::setOverlayTop(menu);
        screen.layoutViewport(1920,1080);
        if (screen.layoutChanged) screen.layoutViewport(1920,1080);
    } else {
        screen.layoutViewport(1920,1080);
        if (screen.layoutChanged) screen.layoutViewport(1920,1080);   // auto-wrapped text
    }
    [[maybe_unused]] const std::size_t bytes=std::size_t(width)*height*4;     // CPU backend only
    const bool hasScene=scene && chobi.view3D;
    if (frozen) {
        // R066: the blurred backdrop is already in the GXM cache; build only the pause menu
        // above its full-screen BackgroundBlur and the windows over it (no scene, actors,
        // video decode or background layout/paint).
        frame.reset(width,height);
        {
            pv::gfx::Scope scope(frame);
            screen.drawViewport(rgba,width,height,scale);
            pv::ui::pauseui::setOverlayTop(nullptr);
            if (chobi.whiteOutOpacity>0.001)
                frame.addWhiteOut(chobi.whiteOutOpacity,chobi.whiteOutColor[0],chobi.whiteOutColor[1],chobi.whiteOutColor[2]);
            if (chobi.noiseOpacity>0.001)
                frame.addNoise(chobi.noiseOpacity,machine.now,chobi.noiseFps);
        }
        pv::gfx::appendOverlay(frame);
        const auto clockBuilt=std::chrono::steady_clock::now();
        pv::gfx::recordBuild(std::chrono::duration<double,std::micro>(clockBuilt-clockStart).count());
        double execUs=0;
        {
            pv::watchdog::Scope execScope("gfx/execute");
            const auto t0=std::chrono::steady_clock::now();
            pauseBackdrop::setFrameMode(2);
            gpu->render(nullptr,frame);
            execUs=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t0).count();
            pv::gfx::stats().lastRenderUs=execUs;
        }
        if (machine.trace) {
            char line[160];
            std::snprintf(line,sizeof(line),"gfx frame build %.1f us exec %.1f us (gxm)",
                          pv::gfx::stats().lastBuildUs,execUs);
            machine.trace(line);
        }
        pv::watchdog::endRender();
        return;
    }
    const bool dofOn=mainGame.dof>0.001;
    pv::scene::Camera cam{};
    if (hasScene) {
        // Level actors hidden in game (bHidden, SetActorHiddenInGame): their components are not
        // drawn; a change redraws the background.
        std::set<int> hidden=mainGame.hiddenActors;
        for (const auto* list:{&actors,&mainGame.actors}) for (const pv::vm::Instance* a:*list) {
            if (a->object>=0 && a->destroyed) hidden.insert(a->object);
            // HideBoard: BP_Board slides away and hides itself (maingame_scoreboard.cpp).
            if (a->object>=0 && mainGame.boardHidden && a->cls=="BP_DrinkBoard_C") hidden.insert(a->object);
        }
        if (hidden!=scene->hiddenOwners) {
            if (machine.trace) {
                std::size_t n=0;
                std::string names;
                for (const auto& d:scene->draws) if (hidden.count(d.owner)) { ++n; names+=" "+machine.objects.all[std::size_t(d.owner)].name; }
                machine.trace("scene hidden actors "+std::to_string(hidden.size())+", draws "+std::to_string(n)+names);
            }
            scene->hiddenOwners=std::move(hidden);
            backgroundW=0;
        }
        if (paintingsShown!=mainGame.paintingsVersion || paintedDraws!=scene->draws.size()) {
            paintingsShown=mainGame.paintingsVersion;
            paintedDraws=scene->draws.size();
            const auto before=std::move(scene->repainted);
            scene->repainted.clear();
            for (const auto& c:mainGame.coveredPaintings) {
                const int n=scene->repaint(c.at,150,c.pictures,c.material);
                if (machine.trace) for (const auto& d:scene->draws) if (std::fabs(d.m[9]-c.at[0])+std::fabs(d.m[10]-c.at[1])+std::fabs(d.m[11]-c.at[2])<160) {
                    std::string names;
                    for (int id:d.materials) names+=" "+(id<0 ? std::string("-") : machine.objects.all[std::size_t(id)].name+"#"+std::to_string(id));
                    machine.trace("  near "+machine.objects.all[std::size_t(d.owner)].name+" comp "+std::to_string(d.component)+" mesh "+std::to_string(d.mesh)+" at "+std::to_string(int(d.m[9]))+" "+std::to_string(int(d.m[10]))+" "+std::to_string(int(d.m[11]))+names+(scene->repainted.count(d.component) ? " COVERED" : ""));
                }
                if (machine.trace) machine.trace("painting covered: "+std::to_string(n)+" meshes");
            }
            if (before!=scene->repainted) backgroundW=0;
        }
        // Scoreboard and drink shelf are foreground actors (sharp, after the depth-of-field
        // blur): the background pass skips them, the scoreboard meshes are drawn sharp after
        // the blur, the shelf is drawn by drawActors with the runtime Timeline transform.
        boardForeground.clear(); bpBoardOwners.clear();
        for (const auto* list:{&actors,&mainGame.actors}) for (const pv::vm::Instance* a:*list) {
            if (!a || a->object<0 || a->destroyed) continue;
            if (a->cls=="BP_Board_C" || a->cls=="BP_DrinkBoard_C") boardForeground.insert(a->object);
            if (a->cls=="BP_Board_C") bpBoardOwners.insert(a->object);
        }
        if (scene->skipOwners!=boardForeground) {
            scene->skipOwners=boardForeground;
            backgroundW=0;
        }
        cam=camera;
        mainGame.applyShake(cam);
        // CPU background with strong DOF is blurred anyway: render/bake it at 1/4 resolution;
        // camera rig transitions were ~195 ms/frame at full 960x540 (vertex transform of
        // 1.16M triangles dominates, DOF hides the coarser raster).
        const bool halfRes=!gpu && mainGame.dof>0.05;
        const int sceneW=halfRes ? std::max(1,width/4) : width;
        const int sceneH=halfRes ? std::max(1,height/4) : height;
        std::map<int,std::array<double,12>> turned;
        if (mainGame.turnKeyImages(camera,turned)) backgroundW=0;
        const bool blurred=mainGame.dof>=0.5;
        const bool needScene=scene->blurred!=blurred || backgroundW!=width || backgroundH!=height ||
                             sceneFrame.width!=sceneW || sceneFrame.height!=sceneH ||
                             sceneFrame.commands.empty() || (!gpu && dofOn!=(sceneFrame.part==1));
        if (needScene) {
            pv::watchdog::Scope sceneScope("scene/draw");
            sceneFrame.reset(sceneW,sceneH);
            // Light on the furniture of the match: measured on references 09 and 14 (R083). That of the
            // first walk to the bar is 10 to 30 times weaker than that of the search (R081-EYE,
            // reference 07; the lamp over the stool is read from the level). Unlit materials keep the
            // colours of their textures (BaseM_UnLit*_RemovePostProcess).
            const bool toned=sceneTone.active;
            scene->counterLamp=boardLight || !eventLight.empty();
            scene->litScale=boardLight ? 0.37f : !eventLight.empty() ? 0.20f : toned ? 0.545f : 1.0f;
            scene->unlitScale=!eventLight.empty() ? 0.3f : toned ? 0.6f : 1.0f;
            const float pink[3]={1.0f,0.67f,0.80f};
            const float violet[3]={1.0f,0.77f,0.93f};                               // reference 07
            for (int k=0;k<3;++k) scene->litColor[k]=boardLight ? pink[k] : eventLight.empty() ? 1.0f : violet[k];
            if (eventLight.empty()) scene->spot=pv::gfx::Spot3D{};
            else scene->readSpot(machine.objects,eventLight);
            scene->turned=std::move(turned);
            // The depth of field is focused on Fam: the counter and what stands on it stay sharp.
            scene->blurred=blurred;
            scene->sharpDepth=0;
            if (const auto& c=mainGame.counter;c.valid) {
                const auto view=pv::gfx::makeCamera3D(camera.x,camera.y,camera.z,camera.yaw,camera.pitch,camera.roll,camera.fov,sceneW,sceneH);
                scene->sharpDepth=-camera.x*view.f[0]+(c.y-camera.y)*view.f[1]+(c.z-camera.z)*view.f[2]+25;
            }
            scene->render(mount,camera,sceneFrame,sceneW,sceneH);
            if (!gpu && dofOn) sceneFrame.part=1;
            ++sceneVersion;
            backgroundCamera=camera;
            backgroundDepth=sceneDepth(scene.get(),camera);
            if (!gpu) {
                background.resize(std::size_t(sceneW)*std::size_t(sceneH)*4);
                pv::gfx::cpu::execute(sceneFrame,background.data(),sceneW,sceneH);
                backgroundPixW=sceneW; backgroundPixH=sceneH;
                backgroundStale=false;
            }
            backgroundW=width; backgroundH=height;
            backdropW=0;
        }
    }
    const double sceneVignette=sceneTone.active ? double(sceneTone.vignette) : 0.0;
    const double vignette=sceneVignette+(mainGame.vignette-sceneVignette)*mainGame.vignetteWeight;
    // The backdrop is prepared for the vignette (gfx::vignetteLift); it follows once a blend of the
    // camera is over.
    if (!mainGame.vignetteMoving() && std::fabs(vignette-gradedVignette)>0.01) { gradedVignette=vignette; ++toneGeneration; }
    // SetScreenDark lifts the dark edges of the match: DarkAdd 1 takes them away (R083).
    const double dark=sceneTone.dark*std::max(0.0,std::min(1.0,1.0-sceneTone.darkAdd-mainGame.screenDark));
    const bool restFx=vignette>0.001 || (mainGame.drunkEnabled && mainGame.drunkLevel>0) ||
                      mainGame.radial>0.001 || dark>0.001;
    frame.reset(width,height);
    if (hasScene) {
        frame.camera=pv::gfx::makeCamera3D(cam.x,cam.y,cam.z,cam.yaw,cam.pitch,cam.roll,cam.fov,width,height);
        if (!gpu) {
            // Bake DOF/tone into the cached backdrop once instead of blurring/grading the
            // whole 960x540 CPU frame every time (main-game frames had gfx execute ~107 ms).
            const int bakedW=dofOn ? width : backgroundPixW, bakedH=dofOn ? height : backgroundPixH;
            if (backdropW!=width || backdropH!=height || backdropPixW!=bakedW ||
                backdropPixH!=bakedH || backdropDof!=mainGame.dof ||
                backdropToneGeneration!=toneGeneration) {
                backdrop=background;
                if (dofOn) {
                    pv::gfx::Frame blur;
                    blur.reset(backgroundPixW,backgroundPixH);
                    pv::gfx::ScreenEffects fx;
                    fx.dof=mainGame.dof;
                    blur.addEffects(fx);
                    pv::gfx::cpu::execute(blur,backdrop.data(),backgroundPixW,backgroundPixH);
                    if (bakedW!=backgroundPixW || bakedH!=backgroundPixH) {
                        std::vector<Byte> soft;
                        soft.swap(backdrop);
                        backdrop.resize(std::size_t(bakedW)*std::size_t(bakedH)*4);
                        enlargeSmooth(backdrop.data(),soft,backgroundPixW,backgroundPixH,bakedW,bakedH);
                    }
                    const auto small=sceneFrame.camera;
                    const auto& c=backgroundCamera;
                    sceneFrame.camera=pv::gfx::makeCamera3D(c.x,c.y,c.z,c.yaw,c.pitch,c.roll,c.fov,bakedW,bakedH);
                    sceneFrame.part=2;
                    pv::gfx::cpu::execute(sceneFrame,backdrop.data(),bakedW,bakedH);
                    sceneFrame.part=1;
                    sceneFrame.camera=small;
                }
                pv::gfx::Frame bake;
                bake.reset(bakedW,bakedH);
                if (sceneTone.active) {
                    pv::gfx::ScreenEffects fx;
                    fx.time=mainGame.fxClock();
                    fx.tone=sceneTone;
                    fx.tone.vignette=float(gradedVignette);
                    bake.addEffects(fx);
                }
                if (!bake.commands.empty()) {
                    pv::watchdog::Scope bakeScope("backdrop/bake");
                    pv::gfx::cpu::execute(bake,backdrop.data(),bakedW,bakedH);
                }
                backdropW=width; backdropH=height;
                backdropPixW=bakedW; backdropPixH=bakedH;
                backdropDof=mainGame.dof;
                backdropToneGeneration=toneGeneration;
            }
            const bool camChanged=cam.x!=backgroundCamera.x || cam.y!=backgroundCamera.y ||
                cam.z!=backgroundCamera.z || cam.yaw!=backgroundCamera.yaw ||
                cam.pitch!=backgroundCamera.pitch || cam.roll!=backgroundCamera.roll ||
                cam.fov!=backgroundCamera.fov;
            if (camChanged) {
                copyCameraBackdrop(rgba,backdrop,backdropPixW,backdropPixH,width,height,
                                   backgroundCamera,cam,backgroundDepth);
            } else if (backdropPixW==width && backdropPixH==height) {
                std::copy(backdrop.begin(),backdrop.end(),rgba);
            } else {
                copyScaledBackdrop(rgba,backdrop,backdropPixW,backdropPixH,width,height);
            }
        }
        {
            pv::gfx::Scope scope(frame);
            auto addRest=[&] {
                pv::gfx::ScreenEffects fx;
                fx.vignette=vignette;
                fx.radial=mainGame.radial;
                fx.radialCenterX=mainGame.radialCenterX;
                fx.radialCenterY=mainGame.radialCenterY;
                fx.dark=dark;
                fx.drunkEnabled=mainGame.drunkEnabled;
                fx.drunkLevel=mainGame.drunkLevel;
                fx.time=mainGame.fxClock();
                frame.addEffects(fx);
            };
            // Depth of field blurs only the 3D background (far bar shelves): the shelf,
            // bottles, glasses, numbers, Fam and the scoreboard stay sharp (drawn after it).
            // R051: the active PostProcessVolume grades the 3D background before the sharp
            // foreground actors (Fam, shelf, bottles, scoreboard) are drawn; vignette follows
            // after the actors in addRest. The CPU backend has baked both effects into its
            // cached backdrop, the GPU backend does the same (R080).
            if (gpu) {
                pv::gfx::Backdrop& b=frame.backdrop;
                b.scene=sceneVersion;
                b.grade=toneGeneration;
                b.dof=dofOn ? mainGame.dof : 0;
                b.tone=sceneTone;
                b.tone.vignette=float(gradedVignette);
                const auto& c=backgroundCamera;
                pv::gfx::moveBackdrop(b,pv::gfx::makeCamera3D(c.x,c.y,c.z,c.yaw,c.pitch,c.roll,c.fov,width,height),
                                      frame.camera,backgroundDepth);
            }
            // The frame of the scoreboard stands before Fam: her ear ends behind it (R081,
            // references 14 and 16). drawActors draws it at its place among the actors.
            auto drawBoard=[&] {
                pv::watchdog::Scope ownerScope("scene/draw");
                scene->moved=&mainGame.boardMoved;
                scene->hiddenParts=&mainGame.boardPartsHidden;
                scene->renderOwners(mount,cam,frame,width,height,bpBoardOwners);
                scene->moved=nullptr;
                scene->hiddenParts=nullptr;
            };
            const LookGrade levelLook=mainGame.lookGrade();
            if (levelLook.on) mainGame.drawLook(mount,frame,width,height);
            mainGame.boardScene=nullptr;
            if (!bpBoardOwners.empty()) mainGame.boardScene=drawBoard;
            {
                pv::watchdog::Scope actorsScope("scene/actors");
                mainGame.drawActors(mount,cam,rgba,width,height);
            }
            if (mainGame.boardScene) { mainGame.boardScene=nullptr; drawBoard(); }      // no actors at all
            // Vignette, radial blur, drunk wobble and screen darken apply to the whole 3D frame.
            if (restFx) addRest();
            if (levelLook.on) frame.addGrade(levelLook.drop,levelLook.gain);     // after the tone mapping (R083)
            // The room is darker while the skull glows: 0.6 of the light (DimGain) is 0.79 on the screen.
            if (const double dim=mainGame.roomDim();dim>0.003) {
                pv::gfx::Quad2D shade;
                shade.x1=float(width); shade.y1=float(height);
                shade.clipX1=width; shade.clipY1=height;
                shade.r=shade.g=shade.b=0;
                shade.a=float(1-std::pow(1-0.4*dim,1/2.2));
                frame.addQuad(std::move(shade));
            }
            if (const double negative=mainGame.negaAmount();negative>0.001) {
                const auto& n=mainGame.nega;
                frame.addNegative(negative,n.light,n.dark,n.contrast);
            }
            if (chobi.cameraBlack>0.001) {
                pv::gfx::Quad2D black;
                black.x1=float(width); black.y1=float(height);
                black.clipX1=width; black.clipY1=height;
                black.r=black.g=black.b=0;
                black.a=float(chobi.cameraBlack);
                frame.addQuad(std::move(black));
            }
        }
    } else {
        frame.addClear(0,0,0,255,true);
    }
    {
        pv::gfx::Scope scope(frame);
        screen.drawViewport(rgba,width,height,scale);
        // Player hand animation: WB_PlayerAnimation over the viewport, or a simple fallback.
        if (mainGame.playerAnimActive && width>0 && height>0) {
            if (mainGame.playerAnimWidget) {
                screen.layout(*mainGame.playerAnimWidget,1920,1080);
                screen.draw(*mainGame.playerAnimWidget,rgba,width,height,scale);
            } else {
                frame.addHandFallback(mainGame.playerAnimTime);
            }
        }
        // WhiteOut/HideWhiteOut and ShowNoise/HideNoise overlays (Chobi).
        if (chobi.whiteOutOpacity>0.001) {
            frame.addWhiteOut(chobi.whiteOutOpacity,chobi.whiteOutColor[0],chobi.whiteOutColor[1],chobi.whiteOutColor[2]);
        }
        if (chobi.noiseOpacity>0.001) {
            frame.addNoise(chobi.noiseOpacity,machine.now,chobi.noiseFps);
        }
        if (mainGame.blackout()>0.001) {             // the black around the movie of a trick
            pv::gfx::Quad2D black;
            black.x1=float(width); black.y1=float(height);
            black.clipX1=width; black.clipY1=height;
            black.r=black.g=black.b=0;
            black.a=float(mainGame.blackout());
            frame.addQuad(std::move(black));
        }
    }
    pv::gfx::appendOverlay(frame);
    const auto clockBuilt=std::chrono::steady_clock::now();
    pv::gfx::recordBuild(std::chrono::duration<double,std::micro>(clockBuilt-clockStart).count());
    double execUs=0;
    {
        pv::watchdog::Scope execScope("gfx/execute");
        if (gpu) {
            const auto t0=std::chrono::steady_clock::now();
            pauseBackdrop::setFrameMode(backdropSupported && pauseMenu && !pauseBackdrop::ready() ? 1 : 0);
            gpu->render(hasScene ? &sceneFrame : nullptr, frame);
            execUs=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t0).count();
            pv::gfx::stats().lastRenderUs=execUs;
        } else {
            const auto t0=std::chrono::steady_clock::now();
            pv::gfx::cpu::execute(frame,rgba,width,height);
            execUs=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t0).count();
            pv::gfx::recordCpu(execUs);
        }
    }
    if (machine.trace) {
        char line[160];
        std::snprintf(line,sizeof(line),"gfx frame build %.1f us exec %.1f us (%s)",
                      pv::gfx::stats().lastBuildUs,execUs,gpu ? "gxm" : "cpu");
        machine.trace(line);
    }
    }
    pv::watchdog::endRender();
}
void Game::showSubLevel(const std::string& name,bool on) {
    for (std::size_t k=0;k<machine.objects.all.size();++k) {
        const Object& ob=machine.objects.all[k];
        if (ob.package!=map || ob.cls.rfind("LevelStreaming",0)!=0) continue;
        const Value* world=machine.objects.property(int(k),"WorldAsset");
        if (!world || world->s.substr(world->s.rfind('.')+1)!=name) continue;
        const std::string package=world->s.substr(0,world->s.rfind('.'));
        const auto now=mainGame.subLevels.find(package);
        if (now!=mainGame.subLevels.end() && now->second==on) return;
        mainGame.subLevels[package]=on;
        ++mainGame.subLevelVersion;
        if (machine.trace) machine.trace("sublevel "+name+(on ? " shown" : " hidden"));
        return;
    }
    if (machine.trace) machine.trace("sublevel "+name+" unknown");
}
void Game::syncSubLevels() {
    if (!scene) return;
    bool changed=false;
    for (const auto& kv:mainGame.subLevels) {
        const std::string& pkg=kv.first;
        if (kv.second && !loadedSubLevels.count(pkg)) {
            machine.require(pkg);
            scene->loadPackage(mount,pkg);
            loadedSubLevels.insert(pkg);
            mainGame.spawnSubLevel(pkg);
            changed=true;
        }
    }
    std::set<std::string> hidden;
    for (const auto& kv:mainGame.subLevels) if (!kv.second) hidden.insert(kv.first);
    if (hidden!=scene->hiddenPackages) { scene->hiddenPackages=std::move(hidden); changed=true; }
    if (changed) backgroundW=0;
}
// R051: reads the active PostProcessVolume settings and BP_SRS_Fog_C color of the current map and
// visible sublevels, cached per map and sublevel visibility version. The volume of the match stores
// ColorSaturation 0.4, ColorGamma 0.8, VignetteIntensity 0.8 and more, but without their bOverride_
// flags: the picture has the defaults of UE (R083, confirmed on references 09, 10 and 14).
void Game::syncTone() {
    const auto& o=machine.objects;
    if (o.all.empty()) { sceneTone=pv::gfx::SceneTone{}; ++toneGeneration; return; }
    const LookGrade levelLook=mainGame.lookGrade();
    const int lookStep=levelLook.kind==3 ? 1+int((1-levelLook.tintScale)*8)+(levelLook.darkAdd>=0 ? 16 : 0) : 0;    // while it appears
    if (toneVersion==o.all.size() && toneMap==map && toneSubLevel==mainGame.subLevelVersion && toneLook==lookStep) return;
    toneLook=lookStep;
    toneVersion=o.all.size();
    toneMap=map;
    toneSubLevel=mainGame.subLevelVersion;
    boardLight=false;
    eventLight.clear();
    for (const auto& kv:mainGame.subLevels) {
        if (kv.second && kv.first.find("Light_MainGame_Backup")!=std::string::npos) boardLight=true;
        if (kv.second && kv.first.find("Light_Event000")!=std::string::npos) eventLight=kv.first.substr(0,kv.first.find('.'));
    }
    sceneTone=pv::gfx::SceneTone{};
    auto pkgOf=[](std::string p) {
        const auto dot=p.find('.');
        if (dot!=std::string::npos) p=p.substr(0,dot);
        return p;
    };
    std::set<std::string> active;
    if (!map.empty()) active.insert(pkgOf(map));
    for (const auto& kv:mainGame.subLevels) if (kv.second) active.insert(pkgOf(kv.first));
    for (std::size_t k=0;k<o.all.size();++k) {
        const auto& ob=o.all[k];
        if (ob.package!=map || ob.cls!="LevelStreamingAlwaysLoaded") continue;
        if (const Value* wa=o.property(int(k),"WorldAsset"))
            if (!wa->s.empty()) active.insert(pkgOf(wa->s));
    }
    auto fieldNum=[](const Value* v,const char* n,float def) {
        const Value* f=v ? v->field(n) : nullptr;
        if (!f) return def;
        return f->kind==Kind::float32 || f->kind==Kind::float64 ? float(f->f) : float(f->i);
    };
    auto vecNum=[&](const Value* v,const char* n,float def) {
        return fieldNum(v ? v->field(n) : nullptr,"X",def);
    };
    auto valNum=[ ](const Value* v,float def) {
        if (!v) return def;
        return v->kind==Kind::float32 || v->kind==Kind::float64 ? float(v->f) : float(v->i);
    };
    for (std::size_t k=0;k<o.all.size();++k) {
        const auto& ob=o.all[k];
        if (!active.count(ob.package)) continue;
        if (ob.cls=="PostProcessVolume") {
            const Value* unbound=o.property(int(k),"bUnbound");
            if (unbound && !pv::vm::truth(*unbound)) continue;
            const Value* s=o.property(int(k),"Settings");
            if (!s) continue;
            sceneTone.active=true;
            auto set=[&](const char* n) {
                const Value* f=s->field((std::string("bOverride_")+n).c_str());
                return f && pv::vm::truth(*f);
            };
            sceneTone.vignette=set("VignetteIntensity") ? fieldNum(s,"VignetteIntensity",0.4f) : 0.4f;
            if (set("ColorContrast")) sceneTone.contrast=vecNum(s,"ColorContrast",1.0f);
            if (const Value* wb=s->field("WeightedBlendables")) {
                if (const Value* arr=wb->field("Array")) for (auto& e:arr->items) {
                    const Value* obj=e.field("Object");
                    if (!obj || obj->object<0) continue;
                    const auto& bo=o.all[std::size_t(obj->object)];
                    if (bo.cls!="BCS_PostProcessDarkBlendable") continue;
                    const float weight=fieldNum(&e,"Weight",1.0f);
                    sceneTone.dark=std::max(sceneTone.dark,weight);
                    if (const Value* da=o.property(obj->object,"DarkAdd")) sceneTone.darkAdd=valNum(da,0.0f);
                }
            }
        } else if (ob.cls=="BP_SRS_Fog_C") {
            if (const Value* fc=o.property(int(k),"Fog Color")) {
                // The share of the fog in the picture, measured over the far shelves (R083).
                const float strength=(eventLight.empty() ? 1.0f : 0.1f)*float(levelLook.tintScale);  // almost no fog there (R081-EYE, reference 07)
                sceneTone.haze[0]=0.0121f*strength*fieldNum(fc,"R",1.0f);
                sceneTone.haze[1]=0.0092f*strength*fieldNum(fc,"G",1.0f);
                sceneTone.haze[2]=0.0097f*strength*fieldNum(fc,"B",1.0f);
            }
        }
    }
    if (levelLook.darkAdd>=0 && sceneTone.active)
        sceneTone.darkAdd+=(float(levelLook.darkAdd)-sceneTone.darkAdd)*float((1-levelLook.tintScale)/0.9);
    ++toneGeneration;
}
}
