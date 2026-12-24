// The use of a trick card and the black around its movie (R087).
// BCS_AbilityTask_PlayCardUseAnim (activation 0x144D40890, tick 0x144D42A06, pose 0x144D40BB0):
// 0.3 s the card is squashed, then rises by 115 and dissolves while everything beside it drops by
// 120 and fades; 0.15 s of rest; the black starts (phase CardUse) and OnFinished.
// BCS_TrickMovieFadeSubsystem (0x144DFD060..0x144DFF1A0): a black image over the viewport (ZOrder
// 10000), linear. Times are the defaults of its console variables bcs.TrickMovieFade.*.
#include "core/maingame.hpp"
#include "core/media.hpp"
#include "core/umg.hpp"
#include <algorithm>
#include <cmath>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;

namespace {
constexpr double kOut=0.25, kCardUseOut=0.15, kIn=0.3;                   // Out, CardUseOut, In
constexpr double kMaxHold=0.3, kCardUseMaxHold=0.15, kFirstFrame=1, kMaxBlack=3;
constexpr double kPose=0.3, kRest=0.15;
double clamp01(double v) { return std::max(0.0,std::min(1.0,v)); }
void put(Widget& w,const char* name,Value v) {
    v.name=name;
    w.values[name]=std::move(v);
    w.touch(false);
}
void moved(Widget& w,const Value& base,double dy,double sx,double sy) {
    Value t=base;
    if (t.kind!=Kind::structure) { t=Value{}; t.kind=Kind::structure; t.type="WidgetTransform"; }
    auto pair=[&t](const char* name,double x,double y,double mx,double my) {
        Value* f=nullptr;
        for (auto& e:t.items) if (e.name==name) f=&e;
        double px=mx!=1 || my!=1 ? 1 : 0, py=px;
        if (name[0]=='S') px=py=1;
        if (f) { if (const Value* v=f->field("X")) px=number(*v); if (const Value* v=f->field("Y")) py=number(*v); }
        Value out;
        out.kind=Kind::structure; out.type="Vector2D"; out.name=name;
        Value a=makeFloat(px*mx+x), b=makeFloat(py*my+y);
        a.name="X"; b.name="Y";
        out.items={a,b};
        if (f) *f=std::move(out); else t.items.push_back(std::move(out));
    };
    pair("Translation",0,dy,1,1);
    pair("Scale",0,0,sx,sy);
    put(w,"RenderTransform",std::move(t));
}
}

void MainGame::cardUseStart(Instance* task) {
    CardUse use;
    use.task=task;
    const auto from=task->values.find("@cards"), what=task->values.find("@card");
    Widget* cards=from!=task->values.end() ? dynamic_cast<Widget*>(vm->instance(from->second)) : nullptr;
    Instance* item=what!=task->values.end() ? vm->instance(what->second) : nullptr;
    auto add=[&](Widget* w,int kind) {
        for (auto& p:use.parts) if (p.widget==w) return;
        CardUse::Part p;
        p.widget=w;
        p.kind=kind;
        if (const Value* v=screen->get(*w,"RenderOpacity")) p.opacity=number(*v);
        if (const Value* v=screen->get(*w,"RenderTransform")) p.transform=*v;
        use.parts.push_back(std::move(p));
    };
    std::vector<Widget*> open;
    Widget* card=nullptr;
    if (cards && item) open.push_back(cards);
    for (std::size_t i=0;i<open.size() && !card;++i) {
        Widget* w=open[i];
        if (const Value* hidden=screen->get(*w,"Visibility")) if (integer(*hidden)==1 || integer(*hidden)==2) continue;
        if (const auto data=w->values.find("SkillData");w!=cards && data!=w->values.end() && vm->instance(data->second)==item) { card=w; break; }
        if (w->tree) open.push_back(w->tree.get());
        if (w->native=="WidgetSwitcher") {
            if (std::size_t(w->activeIndex)<w->children.size()) open.push_back(w->children[std::size_t(w->activeIndex)].get());
        } else for (auto& c:w->children) open.push_back(c.get());
    }
    if (card) {
        add(card,0);
        for (Widget* w=card;w && w!=cards && w->parent;w=w->parent)
            if (w->parent->native!="WidgetSwitcher") for (auto& c:w->parent->children)
                if (c.get()!=w) add(c.get(),c->cls.find("WB_Common_Frame")!=std::string::npos ? 2 : 1);
        Value pivot;
        pivot.kind=Kind::structure; pivot.type="Vector2D";
        Value a=makeFloat(0.5), b=makeFloat(0.5);
        a.name="X"; b.name="Y";
        pivot.items={a,b};
        put(*card,"RenderTransformPivot",pivot);
    }
    if (vm->trace) vm->trace(std::string("card use ")+(card ? card->cls : std::string("(no card)"))+", parts "+std::to_string(use.parts.size()));
    cardUses.push_back(std::move(use));
}
// The pose of the card at a time of 0..0.3 s (0x144D40BB0).
void MainGame::cardUsePose(CardUse& use) {
    const double t=use.time, squash=0.0478571;
    double y, sx, sy, seen=1;
    if (t<squash) {
        const double k=std::pow(clamp01(t*20.8955),3);
        y=9*k; sx=1+0.09*k; sy=1-0.09*k;
    } else {
        const double rest=1-clamp01((t-squash)*4.947), k=1-rest*rest, gone=1-clamp01((t-squash)*3.96601);
        y=9-115*k; sx=1.09-0.18*k; sy=0.91+0.14*k;
        seen=gone*gone;
    }
    const double d=clamp01(t*7), drop=d*d*d;
    for (auto& p:use.parts) {
        if (p.kind==0) moved(*p.widget,p.transform,y,sx,sy);
        else if (p.kind==1) moved(*p.widget,p.transform,120*drop,1,1);
        put(*p.widget,"RenderOpacity",makeFloat(p.opacity*(p.kind==0 ? seen : p.kind==1 ? 1-drop : 1-d)));
    }
    screen->touchLayout();
}

// ---- The black ------------------------------------------------------------------------------
void MainGame::trickFadeStart(double target,const std::string& phase,double seconds) {
    TrickFade& f=trickFade;
    f.from=f.alpha;
    f.target=target;
    f.length=std::max(0.0,seconds);
    f.time=0;
    f.phase=phase;
    f.moving=true;
    if (f.length<=0) f.alpha=target;
    if (vm->trace) vm->trace("trick fade "+phase+" to "+std::to_string(int(target))+" in "+std::to_string(f.length)+" s");
}
void MainGame::trickFadeOut(const std::string& phase,double seconds) {
    TrickFade& f=trickFade;
    if (f.alpha>=1 || (f.moving && f.target==1)) return;
    if (phase=="CardUse") f.cardUse=true;
    trickFadeStart(1,phase,seconds<0 ? kOut : seconds);
}
void MainGame::trickFadeIn(const std::string& phase) {
    TrickFade& f=trickFade;
    if (f.cardUse && f.moving && f.target==1 && f.alpha<1) { f.queued=phase; return; }
    if ((f.alpha<=0 && !f.moving) || (f.moving && f.target==0)) return;
    trickFadeStart(0,phase,kIn);
}
// CollapseWidgetWhenBlack: at once unless the screen is on its way to the black after a card.
bool MainGame::trickFadeCollapses(Instance* w) {
    TrickFade& f=trickFade;
    if (!f.cardUse || !f.moving || f.target!=1 || f.alpha>=1) return false;
    f.collapse.push_back(w);
    return true;
}
void MainGame::tickTrickFade(double dt) {
    for (std::size_t i=0;i<cardUses.size();) {
        CardUse& use=cardUses[i];
        const double before=use.time;
        use.time=std::min(kPose,use.time+dt);
        if (before<kPose) cardUsePose(use);
        if (use.time>=kPose) use.rest+=before<kPose ? 0 : dt;
        if (use.rest<kRest) { ++i; continue; }
        Instance* task=use.task;
        cardUses.erase(cardUses.begin()+std::ptrdiff_t(i));
        trickFadeOut("CardUse",kCardUseOut);
        finishTask(task,"OnFinished");
    }
    TrickFade& f=trickFade;
    if (f.moving) {
        f.time+=dt;
        f.alpha=f.length>0 ? f.from+(f.target-f.from)*std::min(1.0,f.time/f.length) : f.target;
        if (f.time>=f.length) {
            f.moving=false;
            f.black=0;
            if (f.alpha>=1) {
                f.cardUse=false;
                const auto list=f.collapse;
                f.collapse.clear();
                for (Instance* w:list) if (auto* shown=dynamic_cast<Widget*>(w)) { put(*shown,"Visibility",makeInt(1)); screen->touchLayout(); }
                if (!f.queued.empty()) { const std::string phase=f.queued; f.queued.clear(); trickFadeIn(phase); }
            }
        }
    } else if (f.alpha>=1) f.black+=dt;
    // The movie of the trick on the screen: its first frame opens the black, the last quarter of a
    // second of its Finish animation closes it, its removal opens it again.
    Widget* movie=nullptr;
    if (screen) for (auto& v:screen->viewport) if (v.second && v.second->cls=="WB_MainGame_RunSkill_C") movie=v.second;
    if (movie!=f.movie) {
        f.movie=movie;
        f.shown=0;
        f.opened=f.finishing=false;
        if (!movie) trickFadeIn("MovieClosed");
    }
    if (movie) {
        f.shown+=dt;
        if (f.alpha>=1 && !f.opened && !f.finishing) {
            Media* media=Media::find(*vm);
            const Value* own=vm->get(movie,"MediaPlayer");
            Instance* player=own ? vm->instance(*own) : nullptr;
            const auto at=media && player ? media->players.find(player) : std::map<Instance*,Media::State>::iterator{};
            const bool frame=media && player && at!=media->players.end() && at->second.playing && at->second.time>0;
            const double hold=f.phase=="CardUse" ? kCardUseMaxHold : kMaxHold;
            if (frame || f.black>=hold || f.shown>=kFirstFrame) {
                f.opened=true;
                trickFadeIn(frame ? "MovieFirstFrame" : f.black>=hold ? "MaxHold" : "FirstFrameTimeout");
            }
        }
        const Value* own=vm->get(movie,"Finish");
        const int finish=own ? vm->resolve(*own) : -1;
        if (finish>=0 && !f.finishing) for (auto& p:screen->players)
            if (p.owner==movie && p.animation==finish && !p.done) {
                const double left=(p.end-p.time)/std::max(0.001,p.speed);
                if (left<=kOut) { f.finishing=true; trickFadeOut("MovieFinish",std::max(left,0.05)); }
            }
    }
    if (f.alpha>=1 && !f.moving && f.black>=kMaxBlack) trickFadeIn("Timeout");
    // TrickMovieFadeOut waits for the black.
    if (f.alpha>=1 || !f.moving) {
        const auto waiting=fadeTasks;
        fadeTasks.clear();
        for (Instance* task:waiting) finishTask(task,"OnFinished");
    }
}
// Tick of WB_SharedDialogue: the shade BK behind the words during the search.
void MainGame::dialogueShade() {
    Widget* owner=nullptr;
    if (screen) for (auto& v:screen->viewport) if (v.second && v.second->cls=="WB_SharedDialogue_C") owner=v.second;
    if (owner!=shadeOwner) {
        shadeOwner=owner;
        shadeText=owner ? screen->find(*owner,"WB_MainGame_DialogueText") : nullptr;
        shade=owner ? screen->find(*owner,"BK") : nullptr;
    }
    if (!shade || !shadeText) return;
    const auto shown=shadeText->values.find("IsShow");
    const bool words=shown!=shadeText->values.end() && truth(shown->second)
        && truth(*vm->get(vm->wrap(std::string("BCS_SearchModeSubsystem")),"bIsGamePhase"));
    const Value* shownNow=screen->get(*shade,"Visibility");
    const int want=words ? 4 : 1;
    if (shownNow && integer(*shownNow)==want) return;
    put(*shade,"Visibility",makeInt(want));
    screen->touchLayout();
    if (vm->trace) vm->trace(std::string("dialogue shade ")+(words ? "on" : "off"));
}
// Fires the last event of a task and ends it.
void MainGame::finishTask(Instance* task,const char* event) {
    Task* t=taskOf(task);
    if (!t) return;
    Task copy=*t;
    for (std::size_t i=0;i<pending.size();++i) if (pending[i].task==task) { pending.erase(pending.begin()+std::ptrdiff_t(i)); break; }
    fire(copy,Stage{0,event,{}});
}
}