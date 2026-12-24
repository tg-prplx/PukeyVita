#include "collect.hpp"
#include "chobi.hpp"
#include "game.hpp"
#include "memstat.hpp"
#include "settings.hpp"
#include "umg.hpp"
#include "vm.hpp"
#include "watchdog.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>

namespace pv::vm {
using pv::io::Instance;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;

void Marker::value(Value& v) {
    if (v.instance) add(v.instance);
    if (v.items.empty()) return;
    const bool plain=v.kind==Kind::structure || v.kind==Kind::array || v.kind==Kind::map || v.kind==Kind::set;
    if (!plain && v.items.front().kind==Kind::delegate) {
        // A delegate does not keep a window alive, as in the engine. Other objects made by native code
        // may be known to their delegate only, so they stay until they are destroyed.
        for (auto& b:v.items) if (b.instance && !b.instance->destroyed && !dynamic_cast<Widget*>(b.instance)) add(b.instance);
        lists.push_back(&v);
        return;
    }
    for (auto& x:v.items) value(x);
}
void Marker::run() {
    while (!todo.empty()) {
        Instance* i=todo.back();
        todo.pop_back();
        ++reached;
        add(i->outer);
        if (i->destroyed) {                     // nobody reads it; what it held may go
            i->values.clear();
            i->frame.clear();
            continue;
        }
        for (auto& [name,v]:i->values) value(v);
        for (auto& [name,v]:i->frame) value(v);
        if (auto* w=dynamic_cast<Widget*>(i)) {
            add(w->parent);
            add(w->tree.get());
            for (auto& c:w->children) add(c.get());
            for (auto& [name,v]:w->slotInstance.values) value(v);
        }
    }
}
void Marker::unbind() {
    for (Value* l:lists)
        l->items.erase(std::remove_if(l->items.begin(),l->items.end(),
            [this](const Value& b) { return b.instance && (b.instance->destroyed || !kept(b.instance)); }),l->items.end());
    lists.clear();
}
void Machine::mark(Marker& m) {
    timers.erase(std::remove_if(timers.begin(),timers.end(),[](const Timer& t) { return t.target && t.target->destroyed; }),timers.end());
    latent.erase(std::remove_if(latent.begin(),latent.end(),[](const Latent& l) { return l.target && l.target->destroyed; }),latent.end());
    for (auto& [k,i]:wrapped) m.add(i.get());
    for (auto& [k,i]:named) m.add(i.get());
    for (auto& t:timers) m.add(t.target);
    for (auto& l:latent) m.add(l.target);
}
void Media::mark(Marker& m) { for (auto& [player,s]:players) m.add(player); }
}

namespace pv::ui {
void Screen::mark(pv::vm::Marker& m) {
    for (auto& v:viewport) m.add(v.second);
    m.add(notice);
    m.add(navCurrent);
    // An animation that never ends does not keep its window.
    for (auto& p:players) if (!p.done && p.loops) m.add(p.owner);
}
void Screen::sweep(pv::vm::Marker& m,std::vector<std::unique_ptr<pv::io::Instance>>& dead) {
    players.erase(std::remove_if(players.begin(),players.end(),[&](const Player& p) { return !m.kept(p.owner); }),players.end());
    for (auto& p:players) if (p.proxy && !m.kept(p.proxy)) p.proxy=nullptr;
    m.sweep(created,dead);
    m.sweep(proxies,dead);
    m.sweep(dynamic,dead);
    fontCache.clear();                          // found by the address of a font value
}
}

namespace pv::game {
using pv::io::Instance;
using pv::io::Value;
using pv::vm::Marker;

void Chobi::mark(Marker& m) {
    for (pv::ui::Widget* w:{guideWidget,soulWidget,skillWidget,overkillWidget,roundBanner,fullscreenMovieWidget,screenImageView,
                            comic,itemGet,growth,growthDialog,imageMove.first,imageMove.second}) m.add(w);
    for (auto* w:glowImageViews) m.add(w);
    for (auto* w:comicOverlays) m.add(w);
    for (auto& f:fades) m.add(f.w);
    for (auto& l:leaving) m.add(l.first);
    for (auto* list:{&runs,&queued}) for (auto& r:*list) {
        m.add(r.action);
        m.add(r.pending);
        m.add(r.choiceWidget);
        m.add(r.waitWidget);
        for (auto* w:r.choiceButtons) m.add(w);
        for (auto& v:r.choiceTexts) m.value(v);
        m.value(r.args);
    }
    m.value(comicDialogueSlot);
}
void Chobi::sweep(Marker& m,std::vector<std::unique_ptr<Instance>>& dead) { m.sweep(actions,dead); }

void MainGame::mark(Marker& m) {
    for (Instance* i:actors) m.add(i);
    for (Instance* i:{focus,searchFocus,sequence.director,playerAnimMID,trickFade.movie}) m.add(i);
    for (pv::ui::Widget* w:{deathCall,deathText,cutInWidget,playerAnimWidget,progressEndingWidget,progressGrowthWidget,saveNotice}) m.add(w);
    for (auto* list:{&afterSkillMovie,&effects,&famFailed,&trickFade.collapse,&fadeTasks,&turning}) for (Instance* i:*list) m.add(i);
    for (auto& [name,i]:namedActors) m.add(i);
    for (auto& a:abilities) if (a.active) { m.add(a.self); m.add(a.asc); }
    for (auto& t:pending) {
        m.add(t.task);
        m.add(t.owner);
        m.add(t.ability);
        for (auto& s:t.stages) for (auto& v:s.args) m.value(v);
    }
    watches.erase(std::remove_if(watches.begin(),watches.end(),
        [](const Watch& w) { return !w.delegate.instance || w.delegate.instance->destroyed; }),watches.end());
    for (auto& w:watches) if (!dynamic_cast<pv::ui::Widget*>(w.delegate.instance)) m.add(w.delegate.instance);
    for (auto& p:famPlaybacks) { m.add(p.action); m.add(p.actor); m.value(p.scriptArgs); }
    for (auto& c:curveTasks) m.add(c.task);
    for (auto& u:cardUses) { m.add(u.task); for (auto& p:u.parts) m.add(p.widget); }
    for (auto& s:famSkillStates) {
        m.add(s.ability);
        m.add(s.attachedStatus);
        m.add(s.attachedEffect);
        for (auto& [i,n]:s.savedAlcohol) m.add(i);
        for (Instance* i:s.cards) m.add(i);
    }
    for (auto& a:actorScenes) {
        m.add(a.director);
        for (auto& p:a.parts) { m.add(p.actor); m.add(p.root); m.value(p.home); }
    }
    m.value(sequence.fade);
    for (auto& s:sequence.sounds) m.value(s.sound);
    m.value(nega.sound);
    m.value(famCount.sound);
    m.value(playerCount.sound);
}
void MainGame::sweep(Marker& m,std::vector<std::unique_ptr<Instance>>& dead) {
    static Instance ended;                      // stands for the abilities that are gone: their handles stay
    ended.destroyed=true;
    for (auto& a:abilities) {
        if (!m.kept(a.self)) { a.self=&ended; a.active=false; std::vector<std::string>().swap(a.tags); }
        if (!m.kept(a.asc)) a.asc=nullptr;
    }
    auto drop=[&](std::vector<Instance*>& list) {
        list.erase(std::remove_if(list.begin(),list.end(),[&](Instance* i) { return !m.kept(i); }),list.end());
    };
    drop(books);
    watches.erase(std::remove_if(watches.begin(),watches.end(),[&](const Watch& w) { return !m.kept(w.delegate.instance); }),watches.end());
    shownBooks.erase(std::remove_if(shownBooks.begin(),shownBooks.end(),[&](const ShownBook& b) { return !m.kept(b.component); }),shownBooks.end());
    glassSpots.erase(std::remove_if(glassSpots.begin(),glassSpots.end(),[&](const GlassSpot& g) { return !m.kept(g.glass); }),glassSpots.end());
    bottleSpots.erase(std::remove_if(bottleSpots.begin(),bottleSpots.end(),[&](const BottleSpot& b) { return !m.kept(b.drink); }),bottleSpots.end());
    if (!m.kept(bottle)) bottle=nullptr;
    for (auto it=timelines.begin();it!=timelines.end();) {
        TimelineState& t=it->second;
        if (!m.kept(it->first) || (t.actor && !m.kept(t.actor))) { it=timelines.erase(it); continue; }
        if (!m.kept(t.updateTarget)) t.updateTarget=nullptr;
        if (!m.kept(t.finishedTarget)) t.finishedTarget=nullptr;
        for (auto& e:t.events) if (!m.kept(e.target)) e.target=nullptr;
        ++it;
    }
    for (auto it=targetTasks.begin();it!=targetTasks.end();)
        if (m.kept(it->first) && m.kept(it->second)) ++it; else it=targetTasks.erase(it);
    for (auto it=progressSearchTried.begin();it!=progressSearchTried.end();)
        if (m.kept(*it)) ++it; else it=progressSearchTried.erase(it);
    if (!m.kept(eyesBoard)) eyesBoard=nullptr;
    if (!m.kept(nearText.owner) || !m.kept(nearText.widget) || !m.kept(nearText.text)) nearText=Approach{};
    if (!m.kept(shadeOwner) || !m.kept(shadeText) || !m.kept(shade)) shadeOwner=shadeText=shade=nullptr;
    forgetDrawn(m);
    m.sweep(owned,dead);
}
void GameMenu::mark(Marker& m) {
    for (pv::ui::Widget* w:{curtain,list,chosen}) m.add(w);
    for (auto& c:cards) { m.add(c.widget); m.add(c.item); }
    for (auto* p:panels) m.add(p);
    shelf.mark(m);
}
void SoulShelf::mark(Marker& m) {
    m.add(window);
    m.add(described);
    for (auto& b:buttons) { m.add(b.widget); m.add(b.soul); }
}
void SoulResult::mark(Marker& m) { m.add(window); shelf.mark(m); }
void Help::mark(Marker& m) {
    for (pv::ui::Widget* w:{dialog,returnTo,lit,handCard,choice,handNav,handButton,soulNav,lastButton}) m.add(w);
    for (const Bottle& b:bottles) { m.add(b.nav); m.add(b.drink); }
    m.add(padBottle);
    m.value(litStyle);
}
void HandCheck::mark(Marker& m) {
    for (pv::ui::Widget* w:{window,dialogue,help,back,last,described,enlarged}) m.add(w);
    for (pv::ui::Widget* w:cards) m.add(w);
}
void Tips::mark(Marker& m) {
    for (pv::ui::Widget* w:{list,text,reading}) m.add(w);
    for (auto& e:entries) m.add(e.widget);
}
void StaffRoll::mark(Marker& m) {
    for (pv::ui::Widget* w:{overlay,dialog,lines}) m.add(w);
    for (auto& s:pool) m.add(s.widget);
    m.value(font);
}

// At a dark moment when enough was made since the last time, anyway when it is twice as much. The
// objects found are deleted a few in a frame.
void Game::collect(bool now) {
    static const char* const every=std::getenv("PV_GC_EVERY");      // tests: objects made between two rounds, 0 never
    static const std::size_t limit=every ? std::size_t(std::atoi(every)) : 4000;
    if (!now && !dead.empty()) {
        const auto from=std::chrono::steady_clock::now();
        while (!dead.empty()) {
            for (int k=0;k<8 && !dead.empty();++k) dead.pop_back();
            if (std::chrono::steady_clock::now()-from>std::chrono::microseconds(500)) break;
        }
    }
    const std::size_t made=screen.made+mainGame.made-madeBefore;
    if (every && !limit) return;
    if (!now && (made<limit || (made<2*limit && !every && chobi.cameraBlack<0.99 && mainGame.blackout()<0.99))) return;
    pv::watchdog::Scope scope("gc");
    const auto from=std::chrono::steady_clock::now();
    madeBefore+=made;
    Marker m(++collectRound);
    machine.mark(m);
    media.mark(m);
    screen.mark(m);
    chobi.mark(m);
    mainGame.mark(m);
    help.mark(m);
    roll.mark(m);
    gameMenu.mark(m);
    tips.mark(m);
    souls.mark(m);
    pv::settings::mark(machine,m);
    m.add(level);
    for (Instance* a:actors) m.add(a);
    m.add(statusWidget);
    m.add(statusFocus);
    handCheck.mark(m);
    for (auto& w:statusHidden) m.add(w.first);
    m.run();
    m.unbind();
    const std::size_t before=dead.size();
    mainGame.sweep(m,dead);
    chobi.sweep(m,dead);
    screen.sweep(m,dead);
    ++collections;
    collected+=dead.size()-before;
    collectTime=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-from).count();
    if (machine.trace && !every) machine.trace("collect: reached "+std::to_string(m.reached)+", gone "+std::to_string(dead.size()-before)+
        " of "+std::to_string(made)+" made, "+std::to_string(collectTime)+" ms");
}
}
