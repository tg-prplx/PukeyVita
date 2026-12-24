#include "core/chobi.hpp"
#include "core/help.hpp"
#include "core/audio.hpp"
#include "core/media.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::ui::Widget;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
Value objectValue(int object) { Value v; v.kind=Kind::object; v.object=object; return v; }
Value nameValue(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }
void putField(pv::io::Instance* w,const char* name,Value v) {
    if (!w) return;
    v.name=name;
    w->values[name]=std::move(v);
}
void putValue(Widget* w,const char* name,Value v) { putField(w,name,std::move(v)); }
Value& structField(Value& v,const char* name) {
    if (v.kind==Kind::unknown) v.kind=Kind::structure;
    for (auto& f:v.items) if (f.name==name) return f;
    Value f;
    f.name=name;
    v.items.push_back(std::move(f));
    return v.items.back();
}
void setRenderTransform(pv::ui::Widget* w,const pv::ui::Screen& screen,double tx,double ty,
                        bool scale,double sx,double sy) {
    if (!w) return;
    auto it=w->values.find("RenderTransform");
    if (it==w->values.end()) {
        Value v;
        if (const Value* t=screen.get(*w,"RenderTransform")) v=*t;
        if (v.kind==Kind::unknown) v.kind=Kind::structure;
        v.name="RenderTransform";
        it=w->values.emplace("RenderTransform",std::move(v)).first;
    }
    Value& rt=it->second;
    if (rt.kind==Kind::unknown) rt.kind=Kind::structure;
    Value& tr=structField(rt,"Translation");
    tr.kind=Kind::structure; tr.name="Translation";
    Value& txv=structField(tr,"X"); txv=pv::vm::makeFloat(tx); txv.name="X";
    Value& tyv=structField(tr,"Y"); tyv=pv::vm::makeFloat(ty); tyv.name="Y";
    if (scale) {
        Value& sc=structField(rt,"Scale");
        sc.kind=Kind::structure; sc.name="Scale";
        Value& sxv=structField(sc,"X"); sxv=pv::vm::makeFloat(sx); sxv.name="X";
        Value& syv=structField(sc,"Y"); syv=pv::vm::makeFloat(sy); syv.name="Y";
    }
}
void setTextValue(Widget* w,const std::string& s) {
    if (!w) return;
    Value v=pv::vm::makeString(s);
    v.name="Text";
    w->values["Text"]=std::move(v);
}
void setVisibilityValue(Widget* w,int vis) {
    if (!w) return;
    Value v=pv::vm::makeInt(vis);
    v.kind=Kind::byte;
    v.name="Visibility";
    w->values["Visibility"]=std::move(v);
}
}
// ---- Helpers of the ChobiScript commands (R035) ------------------------------------------
pv::ui::Widget* Chobi::viewportClass(int classObject) const {
    if (classObject<0 || !screen || !vm) return nullptr;
    const auto& all=vm->objects.all;
    if (std::size_t(classObject)>=all.size()) return nullptr;
    const std::string& cname=all[std::size_t(classObject)].name;
    for (auto& v:screen->viewport) {
        Widget* w=v.second;
        if (!w) continue;
        if (w->classObject==classObject || w->cls==cname || vm->objects.isA(w->cls,cname.c_str())) return w;
    }
    return nullptr;
}
pv::ui::Widget* Chobi::findDescendant(pv::ui::Widget* root,const char* cls) const {
    if (!root || !vm) return nullptr;
    if (root->cls==cls || vm->objects.isA(root->cls,cls)) return root;
    if (root->tree) if (Widget* f=findDescendant(root->tree.get(),cls)) return f;
    for (auto& c:root->children) if (Widget* f=findDescendant(c.get(),cls)) return f;
    return nullptr;
}
int Chobi::resolveClass(const std::string& path) const {
    if (path.empty() || !vm) return -1;
    Value v;
    v.s=path;
    return vm->resolve(v);
}
pv::vm::Instance* Chobi::progressSubsystem() {
    return vm ? vm->wrap(std::string("BCS_PlayerProgressSubsystem")) : nullptr;
}
bool Chobi::addProgressName(const char* field,const std::string& name) {
    Instance* p=progressSubsystem();
    if (!p || name.empty()) return false;
    Value& arr=p->values[field];
    if (arr.kind!=Kind::array) { arr=Value{}; arr.kind=Kind::array; arr.name=field; }
    for (auto& e:arr.items) if (e.s==name) return false;
    arr.items.push_back(nameValue(name));
    return true;
}
pv::vm::Instance* Chobi::rewardObject() {
    if (!vm) return nullptr;
    Instance* s=vm->wrap(std::string("BCS_SearchModeSubsystem"));
    if (!s) return nullptr;
    for (const char* k:{"@soulActor","CurrentInteractingObject"}) {
        auto it=s->values.find(k);
        if (it==s->values.end()) continue;
        if (Instance* o=vm->instance(it->second)) if (!o->destroyed) return o;
    }
    return nullptr;
}
std::string Chobi::dialogueTextFor(const char* field) {
    Instance* r=rewardObject();
    if (!r) return {};
    const Value* data=nullptr;
    auto it=r->values.find("InteractPointData");
    if (it!=r->values.end() && it->second.kind!=Kind::unknown) data=&it->second;
    if (!data && r->object>=0) data=vm->objects.property(r->object,"InteractPointData");
    if (!data) return {};
    const Value* t=data->field(field);
    if (!t) return {};
    std::string out;
    if (vm->objects.localize(*t,vm->language,out)) return out;
    if (t->kind==Kind::str || t->kind==Kind::name) return t->s;
    return {};
}
pv::ui::Widget* Chobi::comicWidget() {
    int cls=resolveClass(settings.count("ComicWidgetClass") ? settings["ComicWidgetClass"] : std::string());
    if (Widget* w=viewportClass(cls)) return w;
    if (comic && screen) {
        for (auto& v:screen->viewport) if (v.second==comic) return comic;
        return comic;
    }
    return nullptr;
}
void Chobi::applyImageMove() {
    if (!screen) return;
    setRenderTransform(imageMove.first,*screen,comicX,comicY,true,comicScale,comicScale);
    setRenderTransform(imageMove.second,*screen,comicX,comicY,true,comicScale,comicScale);
}
void Chobi::updateImageMove(double dt) {
    if (!imageMove.active) return;
    imageMove.time+=dt;
    double t=imageMove.length>0 ? std::min(1.0,imageMove.time/imageMove.length) : 1.0;
    if (imageMove.smooth) t=t*t*(3.0-2.0*t);
    comicX=imageMove.fx+(imageMove.tx-imageMove.fx)*t;
    comicY=imageMove.fy+(imageMove.ty-imageMove.fy)*t;
    comicScale=imageMove.fs+(imageMove.ts-imageMove.fs)*t;
    applyImageMove();
    if (t>=1.0) imageMove.active=false;
}
// ShowTipsList (x64 0x144D88D80): the script waits until the list (tips.cpp) is closed.
void Chobi::showTipsListWidget(Run& r,int command) {
    if (!screen || !vm || !showTips) return;
    int cls=asset(command,"WidgetClass");
    if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/Tips/WB_TipsList.WB_TipsList_C");
    int dialog=settings.count("TutorialDialogWidgetClass") ? resolveClass(settings["TutorialDialogWidgetClass"]) : -1;
    if (dialog<0) dialog=resolveClass("/Game/Bacchus/Art/UI/Common/WB_TutorialDialog.WB_TutorialDialog_C");
    r.window=showTips(cls,dialog);
}
// ShowSoulResult (x64 0x144D8A870): WB_SoulResult with the numbers of the player and the souls of
// this search, or WB_SoulTrickResult when the soul changed tricks. The script waits for OK.
void Chobi::showSoulResultWidget(Run& r,int command) {
    (void)command;
    if (!screen || !vm) return;
    int cls=resolveClass(settings.count("SoulResultWidgetClass") ? settings["SoulResultWidgetClass"] : std::string());
    int trickCls=resolveClass(settings.count("SoulTrickResultWidgetClass") ? settings["SoulTrickResultWidgetClass"] : std::string());
    if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/SeachMode/WB_SoulResult.WB_SoulResult_C");
    if (trickCls<0) trickCls=resolveClass("/Game/Bacchus/Art/UI/SeachMode/WB_SoulTrickResult.WB_SoulTrickResult_C");
    Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
    auto fieldOf=[&](Instance* i,const char* n)->const Value* {
        if (!i) return nullptr;
        auto it=i->values.find(n);
        if (it!=i->values.end() && it->second.kind!=Kind::unknown) return &it->second;
        if (i->object>=0) return vm->objects.property(i->object,n);
        return nullptr;
    };
    bool trick=false;                                   // 0x144D8A9AD: the changes belong to the last soul
    if (const Value* lac=fieldOf(soul,"LastAcquireTrickChanges")) {
        const Value* changes=lac->field("Changes");
        const Value* id=lac->field("SoulID");
        const Value* recent=fieldOf(soul,"RecentAcquiredSoulIDs");
        trick=changes && !changes->items.empty() && id && recent && !recent->items.empty() && recent->items.back().s==id->s;
    }
    int useCls=trick ? (trickCls>=0 ? trickCls : cls) : (cls>=0 ? cls : trickCls);
    if (soulWidget) {
        screen->removeFromViewport(*soulWidget);
        soulWidget=nullptr;
    }
    Widget* w=useCls>=0 ? screen->createWidget(useCls) : nullptr;
    if (!w) {
        if (vm->trace) vm->trace("chobi ShowSoulResult: no widget class");
        return;
    }
    screen->addToViewport(*w,0);
    soulWidget=w;
    r.window=soulResult && soulResult(*w,trick);
    if (!r.window) { screen->removeFromViewport(*w); soulWidget=nullptr; }
}
// ShowInputGuide / HideInputGuide (x64 0x144D87AE0 / 0x144D7F9A0): one WB_InteractInputButton;
// KeyGlyph.Action + OnShowGuide(Text) plays the BP reveal, HideOnMove is stored for the input
// driver; HideInputGuide runs OnHideGuide.
void Chobi::showInputGuideWidget(int command) {
    if (!screen || !vm) return;
    int cls=settings.count("InputGuideWidgetClass") ? resolveClass(settings["InputGuideWidgetClass"]) : -1;
    if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/SeachMode/WB_InteractInputButton.WB_InteractInputButton_C");
    if (cls<0) return;
    Widget* w=viewportClass(cls);
    if (!w) {
        w=screen->createWidget(cls);
        if (!w) return;
        screen->addToViewport(*w,0);
    }
    guideWidget=w;
    putValue(w,"@hideOnMove",makeBool(vm->objects.property(command,"HideOnMove") &&
                                          truth(*vm->objects.property(command,"HideOnMove"))));
    int action=4;                       // not stored: the default of the class, Move (R081, reference 07)
    if (const Value* a=vm->objects.property(command,"Action")) if (a->kind!=Kind::unknown) action=int(integer(*a));
    const Value* text=vm->objects.property(command,"Text");
    std::string localized;
    if (text) vm->objects.localize(*text,vm->language,localized);
    Widget* glyph=screen->find(*w,"KeyGlyph");
    if (!glyph) glyph=findDescendant(w,"BCS_ButtonGuideGlyph");
    if (glyph) {
        Value av=makeInt(action);
        av.kind=Kind::byte;
        putValue(glyph,"Action",av);
        screen->refreshGlyph(*glyph);
    }
    Value textValue;
    if (text) textValue=*text;
    else textValue.kind=Kind::text;
    vm->event(w,"OnShowGuide",{textValue});
    if (Widget* label=screen->find(*w,"TextBlock_55")) {
        Value tv=textValue;
        tv.name="Text";
        label->values["Text"]=std::move(tv);
    }
    if (vm->trace) vm->trace("chobi input guide "+std::to_string(action)+(localized.empty()?"":" "+localized));
}
void Chobi::hideInputGuideWidget() {
    if (!screen || !vm) return;
    Widget* w=guideWidget;
    if (!w) {
        int cls=settings.count("InputGuideWidgetClass") ? resolveClass(settings["InputGuideWidgetClass"]) : -1;
        if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/SeachMode/WB_InteractInputButton.WB_InteractInputButton_C");
        w=viewportClass(cls);
    }
    if (!w) return;
    putValue(w,"@hideOnMove",makeBool(false));
    vm->event(w,"OnHideGuide");
    guideWidget=nullptr;
    if (vm->trace) vm->trace("chobi input guide hidden");
}
void Chobi::playerWalked() {
    if (!guideWidget) return;
    auto hide=guideWidget->values.find("@hideOnMove");
    if (hide!=guideWidget->values.end() && truth(hide->second)) hideInputGuideWidget();
}
// ShowTutorial (x64 0x144D8BCD0): widget class BCS_ChobiSettings.TutorialDialogWidgetClass
// (WB_TutorialDialog_C), SetDialogInfo(Title, Text, ButtonText) (0x144D9BB50), bind the OK
// confirmation and wait until it is confirmed (next/accept). The texts are FText values in
// Title / Text / ButtonText; the dialog's children are Text_Title, Text_Body and OkButton.
void Chobi::showTutorialWidget(Run& r,int command) {
    if (!screen || !vm) return;
    int cls=asset(command,"Widget");
    if (cls<0) cls=settings.count("TutorialDialogWidgetClass") ? resolveClass(settings["TutorialDialogWidgetClass"]) : -1;
    if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/Common/WB_TutorialDialog.WB_TutorialDialog_C");
    if (cls<0) {
        if (vm->trace) vm->trace("chobi ShowTutorial: no widget class");
        r.waitInput=false;
        return;
    }
    auto textOf=[&](const char* name)->std::string {
        const Value* v=vm->objects.property(command,name);
        return v && v->kind!=Kind::unknown ? screen->text(*v) : std::string();
    };
    std::string title=textOf("Title"),body=textOf("Text");
    if (body.empty()) body=textOf("Message");
    if (!r.memo.empty()) {
        // ShowRabbitMemo (x64 0x144D74860) puts SYS_MEMO_<last three characters of the tip ID>_TITLE
        // and _TEXT of DA_LocalizeTextData_Item in these fields (0x144E36AB0, 0x144E36850).
        Value text;
        text.kind=Kind::text;
        text.type="DA_LocalizeTextData_Item";
        const std::string key="SYS_MEMO_"+r.memo.substr(r.memo.size()>3 ? r.memo.size()-3 : 0);
        text.s=key+"_TITLE";
        title=screen->text(text);
        text.s=key+"_TEXT";
        body=screen->text(text);
    }
    Widget* w=openTutorialDialog(*vm,*screen,cls,title,body,textOf("ButtonText"),20000);
    if (!w) {
        if (vm->trace) vm->trace("chobi ShowTutorial: createWidget failed");
        r.waitInput=false;
        return;
    }
    const Value* limit=vm->objects.property(command,"MaxWaitSeconds");
    r.maxWait=limit && limit->kind!=Kind::unknown ? number(*limit) : 0;
    r.waitWidget=w;
    r.waitTutorial=true;
    r.waitInput=true;
    r.waitReveal=false;
    r.wait=0;
    if (vm->trace) vm->trace("chobi tutorial "+title+(body.empty() ? "" : " | "+body));
}
void Chobi::closeMemo(Run& r) {
    if (r.memo.empty()) return;
    const std::string memo=std::move(r.memo);
    r.memo.clear();
    if (rabbitMemoRead) rabbitMemoRead(memo);
}
// Image overlay used by ShowScreenImage / ShowGlowImage / fullscreen movie / Fam cut-in:
// BCS_ChobiSettings.ImageWidgetClass (WB_ShowImageCommand_C) with Texture set before Construct
// (SetBrushFromTexture), full-screen root scaled by Height (percent of 1080) and centred at
// Position (percent of 1920x1080). Rotation (Angle) is not applied by the CPU UMG renderer.
pv::ui::Widget* Chobi::showImageWidget(int textureObject,double posX,double posY,
                                       double height,double fadeSeconds) {
    if (!screen || !vm) return nullptr;
    int cls=settings.count("ImageWidgetClass") ? resolveClass(settings["ImageWidgetClass"]) : -1;
    if (cls<0) cls=resolveClass("/Game/Bacchus/Art/UI/Common/WB_ShowImageCommand.WB_ShowImageCommand_C");
    if (cls<0) return nullptr;
    Widget* w=screen->createWidget(cls);
    if (!w) return nullptr;
    if (textureObject>=0) {
        Value tv=objectValue(textureObject);
        tv.name="Texture";
        w->values["Texture"]=tv;
    }
    screen->addToViewport(*w,15);
    setVisibilityValue(w,0);
    const double scale=height>2.0 ? height/100.0 : (height>0 ? height : 1.0);
    const double dx=posX/100.0*1920.0-960.0;
    const double dy=posY/100.0*1080.0-540.0;
    Value rt; rt.kind=Kind::structure; rt.name="RenderTransform";
    Value sc; sc.kind=Kind::structure; sc.name="Scale";
    Value sx=makeFloat(scale); sx.name="X";
    Value sy=makeFloat(scale); sy.name="Y";
    sc.items.push_back(std::move(sx)); sc.items.push_back(std::move(sy));
    Value tr; tr.kind=Kind::structure; tr.name="Translation";
    Value tx=makeFloat(dx); tx.name="X";
    Value ty=makeFloat(dy); ty.name="Y";
    tr.items.push_back(std::move(tx)); tr.items.push_back(std::move(ty));
    rt.items.push_back(std::move(sc)); rt.items.push_back(std::move(tr));
    w->values["RenderTransform"]=std::move(rt);
    if (fadeSeconds>0) {
        putValue(w,"RenderOpacity",makeFloat(0.0));
        fade(w,"RenderOpacity",1.0,fadeSeconds);
    } else putValue(w,"RenderOpacity",makeFloat(1.0));
    return w;
}
Instance* Chobi::dialogues() { return vm->wrap(std::string("BCS_DialogueSubsystem")); }   // as GetWorldSubsystem
// BCS_DialogueSubsystem: the current line is broadcast to the dialogue text widgets
// (WB_MainGame_DialogueText binds OnChangedCurrentDialogueText).
bool Chobi::waitsForNext() const {
    for (auto& r:runs) if (r.waitInput) return true;
    return false;
}
void Chobi::dialogue(const Value* text) {
    Instance* d=dialogues();
    ++dialogueId;
    Value t;
    if (text) t=*text;
    else t.kind=Kind::text;
    t.name="CurrentDialogueText";
    d->values["CurrentDialogueText"]=t;
    auto it=d->values.find("OnChangedCurrentDialogueText");
    if (it!=d->values.end()) {
        Value a=t;
        a.name.clear();
        vm->broadcast(it->second,{&a});
    }
}
std::vector<int> Chobi::commandsOf(const Value* list) const {
    std::vector<int> out;
    if (list) for (auto& v:list->items) out.push_back(v.object);
    return out;
}
// CBS_AssetSource_Asset {Path} of a command (InstancedStruct): the object, loaded if needed.
int Chobi::asset(int command,const char* property) {
    const Value* v=vm->objects.property(command,property);
    const Value* path=v ? v->field("Path") : nullptr;
    if (!path || path->s.empty()) return -1;
    Value ref;
    ref.s=path->s;
    return vm->resolve(ref);
}
void Chobi::fade(Widget* w,const char* prop,double to,double seconds) {
    if (!w) return;
    const Value* now=screen->get(*w,prop);
    const double from=now ? number(*now) : 1.0;
    for (auto& f:fades) if (f.w==w && f.prop==prop) f.length=-1;   // replaced
    fades.push_back({w,prop,from,to,0,seconds});
}
void Chobi::attach(Machine& m,pv::ui::Screen& s) {
    vm=&m;
    screen=&s;
    s.scriptAnswered=[this](bool yes) {
        for (auto& r:runs) if (r.waitConfirm) { r.waitConfirm=false; r.resultIndex=yes ? 1 : 2; }
        if (vm->trace) vm->trace(std::string("chobi answer ")+(yes ? "yes" : "no"));
    };
    m.natives["CBS_AsyncAction_RunScript.RunScriptAsync"]=[this](Call& c) {
        auto a=std::make_unique<Instance>();
        a->cls="CBS_AsyncAction_RunScript";
        Value v=arg(c,1);
        v.name="Asset";
        a->values["Asset"]=v;
        Value args=arg(c,4);                                    // (Context, Asset, OptionalObject, ContextClass, Args)
        args.name="Args";
        a->values["Args"]=std::move(args);
        c.result=makeObject(a.get());
        actions.push_back(std::move(a));
    };
    m.natives["CBS_AsyncAction_RunScript.Activate"]=[this](Call& c) {
        if (!c.self) return;
        Run r;
        r.action=c.self;
        if (auto args=c.self->values.find("Args");args!=c.self->values.end()) r.args=args->second;
        auto v=c.self->values.find("Asset");
        const int object=v!=c.self->values.end() ? vm->resolve(v->second) : -1;
        Frame root;
        if (object>=0) root.commands=commandsOf(vm->objects.property(object,"Commands"));
        r.stack.push_back(root);
        if (vm->trace) vm->trace("chobi run "+(object>=0 ? vm->objects.all[std::size_t(object)].name : std::string("?"))+
                                 " commands "+std::to_string(root.commands.size()));
        queued.push_back(r);
    };
    // SendChobiEvent(WorldContext, Tag): the script that waits for the tag goes on (R084).
    m.natives["BCS_ChobiLibrary.SendChobiEvent"]=[this](Call& c) {
        const Value* tag=c.args.size()>1 ? c.args[1] : nullptr;
        const Value* name=tag ? tag->field("TagName") : nullptr;
        const std::string text=name ? name->s : tag ? tag->s : std::string();
        if (!sendEvent(text) && vm->trace) vm->trace("chobi event "+text+", nobody waits");
    };
    m.natives["BCS_DialogueSubsystem.IsWaitingForNext"]=[this](Call& c) { c.result=makeBool(waitsForNext()); };
    auto revealed=[this](Call&) {
        for (auto& r:runs) if (r.waitReveal) {
            r.waitReveal=false;
            // An Auto line finishes when both the text animation and the voice are done, then
            // waits WaitTimeAfterFinishTextAnimation (FinishIfReady 0x144D7E990, DECISIONS 109).
            // The voice runs on while a frame is late and the game counts 0.1 s at most: without the
            // length of the voice a short line was cleared as soon as it was written (R092).
            const double voice=r.waitInput ? 0.0 : std::max(pv::audio::voiceRemaining(),r.voiceEnd-r.time);
            r.wait=r.waitInput ? 0 : voice+r.after;
            if (vm->trace) vm->trace(voice>0 ? "chobi text revealed, voice "+std::to_string(voice) : std::string("chobi text revealed"));
        }
    };
    m.natives["BCS_DialogueSubsystem.NotifyDialogueTextRevealed"]=revealed;
    m.natives["BCS_DialogueSubsystem.BroadcastFinishDialogueTextAnimation"]=revealed;
    m.natives["CBS_ScriptLibrary.IsAnyScriptRunning"]=[this](Call& c) { c.result=makeBool(running()); };
    // CBS_Command: Execute of the base class does nothing visible; FinishExecute ends the command.
    m.natives["CBS_Command.Execute"]=[](Call&) {};
    m.natives["CBS_Command.FinishExecute"]=[](Call& c) { if (c.self) c.self->values["@finished"]=makeBool(true); };
    m.tickers.push_back([this](double dt) { if (!vm->paused) tick(dt); });
}
// Conditions: CBS_Condition_ResultIndex compares the context's ResultIndex; progress flags of
// the game module (BCS_ChobiCondition_*) are false for a new game without save data.
bool Chobi::condition(Run& r,int object) {
    if (object<0) return false;
    const auto& o=vm->objects;
    const std::string& cls=o.all[std::size_t(object)].cls;
    bool value=false;
    if (cls=="CBS_Condition_ResultIndex") {
        // Value absent: the class default, assumed 1 (choices are numbered from 1: the cases
        // after a two-way WaitChoice test Value 1 (absent) and 2). Op: 0 ==, 1 !=, 2 <, 3 <=,
        // 4 >, 5 >= (assumed order of ECBS_CompareOp).
        const Value* want=o.property(object,"Value");
        const Value* op=o.property(object,"Op");
        const std::int64_t w=want ? integer(*want) : 1, v=r.resultIndex;
        switch (op ? integer(*op) : 0) {
        case 1: value=v!=w; break;
        case 2: value=v<w; break;
        case 3: value=v<=w; break;
        case 4: value=v>w; break;
        case 5: value=v>=w; break;
        default: value=v==w; break;
        }
    } else if (cls=="CBS_Condition_ArgInt" || cls=="CBS_Condition_ArgBool" || cls=="CBS_Condition_ArgTag") {
        // Arguments of the script (R083): a missing key counts as 0 / false / no tag, the
        // comparison is made all the same (ArgInt 0x14448F3D0).
        const Value* key=o.property(object,"Key");
        const Value* map=r.args.field(cls=="CBS_Condition_ArgInt" ? "Ints" : cls=="CBS_Condition_ArgBool" ? "Bools" : "Tags");
        const Value* found=nullptr;
        if (key && map) for (auto& e:map->items) if (e.items.size()==2 && e.items[0].s==key->s) { found=&e.items[1]; break; }
        if (cls=="CBS_Condition_ArgInt") {
            const Value* want=o.property(object,"Value");
            const Value* op=o.property(object,"Op");
            const std::int64_t w=want ? integer(*want) : 0, v=found ? integer(*found) : 0;
            switch (op ? integer(*op) : 0) {
            case 1: value=v!=w; break;
            case 2: value=v<w; break;
            case 3: value=v<=w; break;
            case 4: value=v>w; break;
            case 5: value=v>=w; break;
            default: value=v==w; break;
            }
        } else if (cls=="CBS_Condition_ArgBool") value=found && truth(*found);
        else if (const Value* want=o.property(object,"Tag");want && found) {
            const Value* a=want->field("TagName");
            const Value* b=found->field("TagName");
            value=a && b && a->s==b->s;
        }
        if (vm->trace) vm->trace("chobi condition "+cls+" "+(key ? key->s : std::string("?"))+(found ? "" : " (not given)")+" = "+(value ? "true" : "false"));
    } else if (gameCondition && gameCondition(cls,object,value)) {
        if (vm->trace) vm->trace("chobi condition "+cls+" = "+(value ? "true" : "false"));
    } else if (vm->trace) vm->trace("chobi condition "+cls+" = false (assumed)");
    const Value* negate=o.property(object,"bNegate");
    return negate && truth(*negate) ? !value : value;
}
bool Chobi::step(Run& r) {
    Frame& fr=r.stack.back();
    if (fr.pc>=fr.commands.size()) {
        if (r.stack.size()>1) { r.stack.pop_back(); return true; }
        return true;
    }
    const int cmd=fr.commands[fr.pc++];
    const auto& o=vm->objects;
    const std::string cls=cmd>=0 ? o.all[std::size_t(cmd)].cls : std::string();
    auto prop=[&](const char* n) { return o.property(cmd,n); };
    auto num=[&](const char* n,double otherwise) { const Value* v=prop(n); return v ? number(*v) : otherwise; };
    auto flag=[&](const char* n,bool otherwise) { const Value* v=prop(n); return v ? truth(*v) : otherwise; };
    if (cls=="CBS_Command_Comment" || cls=="CBS_Command_Label" || cls=="CBS_Command_Log") return true;
    if (cls=="BCS_ChobiCommand_MarkTipAcquired") {
        const Value* id=prop("ID");
        const std::string name=id ? id->s : std::string();
        bool added=false;
        if (!name.empty()) {
            const std::string key="BCS_PlayerProgressSubsystem.MarkTipAcquired";
            auto it=vm->natives.find(key);
            if (it!=vm->natives.end()) {
                Value a; a.kind=Kind::name; a.s=name;
                std::vector<Value*> args{&a};
                Value result;
                Call c{*vm,nullptr,args,result,"MarkTipAcquired",&key};
                it->second(c);
                added=truth(result);
            } else added=addProgressName("@acquiredTipIDs",name);
        }
        if (vm->trace) vm->trace("chobi mark tip "+name+(added ? " acquired" : " already"));
        return true;
    }
    if (cls=="BCS_ChobiCommand_MarkPaintingSeen") {
        const Value* id=prop("PaintingID");
        const std::string name=id ? id->s : std::string();
        if (challengeMode && challengeMode()) return true;                  // 0x144E0D7FE
        const bool added=addProgressName("SeenPaintingIDs",name);
        if (vm->trace) vm->trace("chobi mark painting "+name+(added ? " seen" : " already"));
        if (added && paintingSeen) paintingSeen();
        if (added && saveGame) saveGame();              // 0x144D730B1
        return true;
    }
    if (cls=="BCS_ChobiCommand_SetVoiceEffect") {
        const Value* p=prop("Profile");
        const std::string profile=p ? p->s : std::string();
        const double fade=num("Fade",0);
        pv::audio::setVoiceEffect(profile,fade);
        if (vm->trace) vm->trace("chobi voice effect "+profile+" fade "+std::to_string(fade));
        return true;
    }
    if (cls=="BCS_ChobiCommand_ClearVoiceEffect") {
        const double fade=num("Fade",0);
        pv::audio::clearVoiceEffect(fade);
        if (vm->trace) vm->trace("chobi voice effect cleared fade "+std::to_string(fade));
        return true;
    }
    if (cls=="CBS_Command_Random") {
        // Test hook only (DECISIONS 112): blind-timed regressions recorded before Random existed.
        static const bool skipRandom=std::getenv("PV_CHOBI_RANDOM_SKIP")!=nullptr;
        if (skipRandom) { if (vm->trace) vm->trace("chobi random skipped (PV_CHOBI_RANDOM_SKIP)"); return true; }
        struct Choice { int object; double weight; };
        std::vector<Choice> valid;
        double total=0;
        if (const Value* list=prop("Candidates")) {
            for (auto& e:list->items) {
                int cand=e.object;
                if (cand<0) continue;
                double w=1.0;
                if (const Value* wv=o.property(cand,"Weight"))
                    if (wv->kind!=Kind::unknown) w=number(*wv);
                if (!(w>0) || !std::isfinite(w)) continue;
                valid.push_back({cand,w});
                total+=w;
            }
        }
        if (valid.empty() || !(total>0)) {
            if (vm->trace) vm->trace("chobi random no candidate");
            return true;
        }
        scriptRandom^=scriptRandom<<13;
        scriptRandom^=scriptRandom>>7;
        scriptRandom^=scriptRandom<<17;
        const double roll=double((scriptRandom>>32)&0x7fff)/32768.0;
        double target=roll*total;
        int chosen=valid.back().object;
        double acc=0;
        for (auto& c:valid) {
            acc+=c.weight;
            if (acc>target) { chosen=c.object; break; }
        }
        // SelectedCandidate (x64 0x144488E9E0): the chosen CBS_Command_Weight; its Commands run.
        Value chosenValue=objectValue(chosen);
        const Value* cmds=o.property(chosen,"Commands");
        Frame branch;
        branch.commands=commandsOf(cmds);
        if (vm->trace) vm->trace("chobi random "+std::to_string(valid.size())+" choices "+
                                 std::to_string(cmds ? cmds->items.size() : 0)+" commands");
        if (!branch.commands.empty()) r.stack.push_back(std::move(branch));
        return true;
    }
    if (cls=="CBS_Command_If") {
        bool all=true;
        if (const Value* list=prop("Conditions")) for (auto& c:list->items) all=all && condition(r,c.object);
        Frame branch;
        branch.commands=commandsOf(prop(all ? "ThenCommands" : "ElseCommands"));
        if (!branch.commands.empty()) r.stack.push_back(branch);
        return true;
    }
    // CBS_Command_Switch below
    if (cls=="CBS_Command_Switch") {
        // The first case whose conditions all hold (a case without conditions is the default).
        if (const Value* cases=prop("Cases")) for (auto& c:cases->items) {
            if (c.object<0) continue;
            bool all=true;
            if (const Value* list=o.property(c.object,"Conditions")) for (auto& k:list->items) all=all && condition(r,k.object);
            if (!all) continue;
            Frame branch;
            branch.commands=commandsOf(o.property(c.object,"Commands"));
            if (!branch.commands.empty()) r.stack.push_back(branch);
            break;
        }
        return true;
    }
    if (cls=="BCS_ChobiCommand_WaitChoice" || cls=="BCS_ChobiCommand_WaitChoiceWithHelp") {
        // The choice widget of the original (BCS_ChobiCommand_WaitChoice, x64 0x144D8CF40):
        // Widget.Path (InstancedStruct) or ChoiceWidgetClass; WB_ChoiseSimple for script lists
        // (native BCS_ChoiceListWidget), WB_Choise for two-button choices (BP ChobiSetChoices).
        // Up/down navigate the UINav components, confirm selects (ResultIndex 1-based). The
        // dialogue-line fallback is only used when the widget cannot be created.
        r.choices.clear();
        r.choice=0;
        r.choiceTexts.clear();
        r.choiceHelp.clear();
        r.choiceButtons.clear();
        r.choiceWidget=nullptr;
        r.choiceBP=false;
        r.choiceTimeout=0;
        if (const Value* list=prop("Choices")) {
            for (auto& c:list->items) {
                std::string s;
                vm->objects.localize(c,vm->language,s);
                r.choices.push_back(s.empty() ? c.s : s);
                Value t=c;
                t.name.clear();
                r.choiceTexts.push_back(std::move(t));
            }
        }
        if (const Value* help=prop("Help")) for (auto& h:help->items) r.choiceHelp.push_back(int(integer(h)));
        if (r.choices.empty()) return true;
        if (!showChoiceWidget(r,cmd)) {
            if (vm->trace) vm->trace("choice fallback");
            showChoices(r);
        }
        const double maxWait=num("MaxWaitSeconds",0.0);
        r.choiceTimeout=maxWait>0 ? maxWait : 0;
        r.waitInput=true;
        return false;
    }
    if (cls=="CBS_Command_Jump") {
        // TargetPath [{Section, Index}]: Section None is the root command list of the current
        // script asset (pg: in a RunScript sub-script this is its own root frame, not the caller's:
        // CS_EVENT_120_00 jumps to root index 34 from inside CS_Serach_ConfirmFinishSearch).
        const Value* path=prop("TargetPath");
        if (path && !path->items.empty()) {
            const Value* index=path->items.back().field("Index");
            std::size_t root=0;
            for (std::size_t k=r.stack.size();k-->0;) if (r.stack[k].root) { root=k; break; }
            r.stack.resize(root+1);
            r.stack[root].pc=index ? std::size_t(integer(*index)) : r.stack[root].pc;
        }
        return true;
    }
    if (cls=="CBS_Command_RunScript") {
        const int script=asset(cmd,"Script");
        Frame sub;
        sub.root=true;                              // pg: Jump target of a RunScript sub-script
        if (script>=0) sub.commands=commandsOf(o.property(script,"Commands"));
        if (vm->trace) vm->trace("chobi script "+(script>=0 ? o.all[std::size_t(script)].name : std::string("?")));
        if (!sub.commands.empty()) r.stack.push_back(sub);
        return true;
    }
    if (cls=="BCS_ChobiCommand_ChoiceDialogue" || cls=="BCS_ChobiCommand_AcceptDialogue") {
        // ChoiceDialogue/AcceptDialogue (r035_soul.md 2): show the interacting reward's
        // RewardChoiceDescriptionMain / RewardAcceptDescriptionMain line with its Voice asset,
        // wait for next (the line stays through the choices / until @Dialogue "").
        const char* field=cls=="BCS_ChobiCommand_AcceptDialogue" ? "RewardAcceptDescriptionMain" : "RewardChoiceDescriptionMain";
        Value text;
        bool has=false;
        if (Instance* reward=rewardObject()) {
            const Value* data=nullptr;
            auto it=reward->values.find("InteractPointData");
            if (it!=reward->values.end() && it->second.kind!=Kind::unknown) data=&it->second;
            if (!data && reward->object>=0) data=o.property(reward->object,"InteractPointData");
            if (data) if (const Value* t=data->field(field)) if (t->kind!=Kind::unknown) {
                text=*t;
                has=true;
            }
        }
        if (!has) {
            const std::string loc=dialogueTextFor(field);
            if (!loc.empty()) {
                text=makeString(loc);
                has=true;
            }
        }
        std::string shown;
        if (has) {
            if (!vm->objects.localize(text,vm->language,shown)) shown=text.s;
            dialogue(&text);
        } else dialogue(nullptr);
        if (vm->trace) vm->trace("chobi dialogue "+shown);
        pv::audio::dialogueVoice(*vm,cmd,"");
        r.voiceEnd=r.time+pv::audio::lineLength();
        r.keepDialogue=true;
        if (!has) return true;
        r.waitReveal=true;
        r.wait=20;
        r.after=num("WaitTimeAfterFinishTextAnimation",0.0);
        r.waitInput=!flag("Auto",false);
        return false;
    }
    // VoiceSyncDialogue only tells the lines of one long voice from others: it runs as DialogueNoVoice.
    if (cls=="BCS_ChobiCommand_Dialogue" || cls=="BCS_ChobiCommand_DialogueNoVoice" ||
        cls=="BCS_ChobiCommand_VoiceSyncDialogue" || cls=="CBS_Command_Dialogue") {
        const Value* text=prop("Text");
        // Text tables of events are outside the start closure: /Game/Bacchus/Text/<table>.
        if (text && !text->type.empty() && text->type!="-" && !o.table(text->type)) {
            const std::string table=text->type;
            vm->require("/Game/Bacchus/Text/"+table);
            text=vm->objects.property(cmd,"Text");                // objects may have moved
        }
        std::string s;
        if (text) vm->objects.localize(*text,vm->language,s);
        dialogue(text);
        r.spoke=true;
        if (vm->trace) vm->trace("chobi dialogue "+s);
        if (s.empty()) return true;                       // @Dialogue "": the line is cleared
        r.voiceEnd=0;
        if (cls=="BCS_ChobiCommand_Dialogue") {
            pv::audio::dialogueVoice(*vm,cmd,text ? text->s : std::string());
            r.voiceEnd=r.time+pv::audio::lineLength();
        }
        // The dialogue widget reveals the text and reports it (NotifyDialogueTextRevealed);
        // an auto line then waits WaitTimeAfterFinishTextAnimation (0 by default, 0x144D7BEE0),
        // others wait for input. MaxWaitSeconds at most without a report.
        r.waitReveal=true;
        r.wait=std::max(1.0,num("MaxWaitSeconds",30));
        r.after=num("WaitTimeAfterFinishTextAnimation",0.0);
        r.waitInput=!flag("Auto",false);
        return false;
    }
    if (cls=="CBS_Command_Wait") {
        r.wait=num("Seconds",0);
        return false;
    }
    // Until the script has run for Seconds (0x144D7A730): subtitles placed on the time of a voice.
    if (cls=="BCS_ChobiCommand_WaitScriptTime") {
        r.wait=std::max(0.0,num("Seconds",0)-r.time);
        return r.wait<=0;
    }
    if (cls=="BCS_ChobiCommand_AddGlass") {
        // A glass with this drink goes on the board (MainGame) and becomes a choice of the
        // next WaitSelectGlass.
        const Value* id=prop("DrinkID");
        if (id && id->kind!=Kind::unknown) r.glassChoices.push_back(int(integer(*id)));
        if (gameCommand && !blindInput()) gameCommand(cls,cmd);
        return true;
    }
    if (cls=="BCS_ChobiCommand_WaitSelectGlass") {
        // The glasses of a match are chosen in GA_MainGameState_SelectGlassPlayer; here only
        // those the script itself put on the board, even a single one (reference 10).
        if (r.glassChoices.empty() || (blindInput() && r.glassChoices.size()<2)) return true;
        r.glassChoice=0;
        if (const char* env=std::getenv("PV_PG_FINAL_CONTINUE"); env && env[0] && env[0]!='0') r.glassChoice=1;
        r.waitingGlass=true;
        if (glassHover) glassHover(r.glassChoices[std::size_t(r.glassChoice)]);
        if (vm->trace) vm->trace("chobi glass select wait "+std::to_string(r.glassChoices.size()));
        return false;
    }
    if (cls=="BCS_ChobiCommand_WaitNext") { r.waitInput=true; return false; }
    if (cls=="BCS_ChobiCommand_WaitEvent") {
        const Value* tag=prop("Tag");
        const Value* name=tag ? tag->field("TagName") : nullptr;
        waitingFor=name ? name->s : std::string("?");
        r.blocked=true;
        if (vm->trace) vm->trace("chobi waits for event "+waitingFor);
        return false;
    }
    // Comic (BCS_ChobiSettings.ComicWidgetClass): WB_ComicEvent shows full-screen images.
    if (cls=="BCS_ChobiCommand_StartComic" || cls=="BCS_ChobiCommand_StartComicNoSkip") {
        if (!comic) {
            Value path;
            path.s=settings["ComicWidgetClass"];
            const int object=vm->resolve(path);
            comic=object>=0 ? screen->createWidget(object) : nullptr;
            if (comic) screen->addToViewport(*comic,0);
            comicPositionSet=false;
            comicDialogueSlotSaved=false;
            comicDialogueShadowSaved=false;
            imageMove=ImageMove{};
            comicX=comicY=0; comicScale=1;
        }
        if (comic) vm->event(comic,"ChobiPlayIn");
        return true;
    }
    if (cls=="BCS_ChobiCommand_SetComicDialoguePosition") {
        // x64 0x144D842F0/0x144D97590: WB_ComicEvent.WB_MainGame_DialogueText moved to
        // Position (percent of the viewport; X=Y=50 is the centre), DialogueShadow hidden;
        // Reset restores both and clears the custom position.
        Widget* w=comicWidget();
        if (!w) { if (vm->trace) vm->trace("chobi comic position: no comic"); return true; }
        Widget* dialogueW=screen->find(*w,"WB_MainGame_DialogueText");
        if (!dialogueW) dialogueW=findDescendant(w,"WB_MainGame_DialogueText_C");
        Widget* shadow=screen->find(*w,"DialogueShadow");
        const bool reset=flag("Reset",false);
        if (reset) {
            if (dialogueW && dialogueW->slotInstance.values.count("@origLayoutData")) {
                Value& ld=dialogueW->slotInstance.values["LayoutData"];
                ld=dialogueW->slotInstance.values["@origLayoutData"];
                ld.name="LayoutData";
                dialogueW->slotInstance.values.erase("@origLayoutData");
            }
            if (shadow && shadow->values.count("@origVisibility")) {
                int vis=int(integer(shadow->values["@origVisibility"]));
                setVisibilityValue(shadow,vis);
                shadow->values.erase("@origVisibility");
            }
            comicPositionSet=false;
            if (vm->trace) vm->trace("chobi comic dialogue position reset");
            return true;
        }
        if (dialogueW) {
            Value pos;
            if (const Value* p=prop("Position")) pos=*p;
            const double x=pos.field("X") ? number(*pos.field("X")) : 50.0;
            const double y=pos.field("Y") ? number(*pos.field("Y")) : 50.0;
            if (!dialogueW->slotInstance.values.count("@origLayoutData")) {
                auto ownSlot=[&](const char* name)->Value* {
                    auto it=dialogueW->slotInstance.values.find(name);
                    if (it!=dialogueW->slotInstance.values.end()) return &it->second;
                    return nullptr;
                };
                Value orig;
                if (const Value* ld=ownSlot("LayoutData")) orig=*ld;
                else if (dialogueW->slotInstance.object>=0)
                    if (const Value* ld2=o.property(dialogueW->slotInstance.object,"LayoutData")) orig=*ld2;
                if (orig.kind==Kind::unknown) orig.kind=Kind::structure;
                orig.name="@origLayoutData";
                dialogueW->slotInstance.values["@origLayoutData"]=std::move(orig);
            }
            Value ld;
            ld.kind=Kind::structure;
            ld.name="LayoutData";
            Value anchors;
            anchors.kind=Kind::structure;
            anchors.name="Anchors";
            for (const char* side:{"Minimum","Maximum"}) {
                Value s;
                s.kind=Kind::structure;
                s.name=side;
                Value fx; fx.kind=Kind::float64; fx.f=x/100.0; fx.name="X";
                Value fy; fy.kind=Kind::float64; fy.f=y/100.0; fy.name="Y";
                s.items.push_back(std::move(fx));
                s.items.push_back(std::move(fy));
                anchors.items.push_back(std::move(s));
            }
            Value align;
            align.kind=Kind::structure;
            align.name="Alignment";
            Value ax; ax.kind=Kind::float64; ax.f=0.5; ax.name="X";
            Value ay; ay.kind=Kind::float64; ay.f=0.5; ay.name="Y";
            align.items.push_back(std::move(ax));
            align.items.push_back(std::move(ay));
            Value offsets;
            offsets.kind=Kind::structure;
            offsets.name="Offsets";
            for (const char* side:{"Left","Top","Right","Bottom"}) {
                Value f; f.kind=Kind::float64; f.f=0.0; f.name=side;
                offsets.items.push_back(std::move(f));
            }
            ld.items.push_back(std::move(anchors));
            ld.items.push_back(std::move(align));
            ld.items.push_back(std::move(offsets));
            dialogueW->slotInstance.values["LayoutData"]=std::move(ld);
            if (shadow) {
                if (!shadow->values.count("@origVisibility")) {
                    const Value* vv=screen->get(*shadow,"Visibility");
                    int vis=vv && vv->kind!=Kind::unknown ? int(integer(*vv)) : 0;
                    Value sv=makeInt(vis);
                    sv.name="@origVisibility";
                    shadow->values["@origVisibility"]=std::move(sv);
                }
                setVisibilityValue(shadow,2);
            }
            comicPositionSet=true;
            if (vm->trace) vm->trace("chobi comic dialogue position "+std::to_string(x)+" "+std::to_string(y));
        }
        return true;
    }
    // ShowComicChromaKey / ShowComicFlipbook / ShowComicImageOverlay: chroma-keyed movie or
    // flipbook images shown inside the comic frame (CS_EVENT_090_00, END02/03/10, EVENT_200_00).
    // The chroma material itself is approximated by displaying the texture through
    // ChobiChangeImageTexture; flipbook/image overlays are ImageWidget-class widgets above the
    // comic (removed by EndComic).
    if (cls=="BCS_ChobiCommand_ShowComicChromaKey") {
        const int tex=asset(cmd,"Image");
        if (comic && tex>=0) vm->event(comic,"ChobiChangeImageTexture",{objectValue(tex),makeBool(true)});
        if (vm->trace) vm->trace("chobi comic chroma key texture="+std::to_string(tex));
        return true;
    }
    if (cls=="BCS_ChobiCommand_ShowComicFlipbook" || cls=="BCS_ChobiCommand_ShowComicImageOverlay") {
        int texture=-1;
        if (cls=="BCS_ChobiCommand_ShowComicFlipbook") {
            // Resolve the flipbook asset and its first sprite texture.
            if (const Value* fv=prop("Flipbook")) {
                const Value* path=fv->field("Path");
                if (path && !path->s.empty()) {
                    Value ref; ref.s=path->s;
                    const int fbObj=vm->resolve(ref);
                    if (fbObj>=0) {
                        const Value* frames=vm->objects.property(fbObj,"KeyFrames");
                        if (frames && !frames->items.empty()) {
                            const Value* sp=frames->items.front().field("Sprite");
                            int sprite=sp ? sp->object : -1;
                            if (sprite<0 && sp && !sp->s.empty()) { Value image; image.s=sp->s; sprite=vm->resolve(image); }
                            if (sprite>=0) if (const Value* tv=vm->objects.property(sprite,"BakedSourceTexture")) {
                                Value image; image.s=tv->s;
                                texture=tv->object>=0 ? tv->object : tv->s.empty() ? -1 : vm->resolve(image);
                            }
                        }
                    }
                }
            }
        } else texture=asset(cmd,"Image");
        const Value* center=prop("Center");
        const double cx=center && center->field("X") ? number(*center->field("X")) : 50.0;
        const double cy=center && center->field("Y") ? number(*center->field("Y")) : 50.0;
        const double height=num("Height",100.0);
        const double fadeS=num("FadeSeconds",0.0);
        Widget* w=showImageWidget(texture,cx,cy,height,fadeS);
        if (w) comicOverlays.push_back(w);
        if (vm->trace) vm->trace(std::string("chobi ")+(cls=="BCS_ChobiCommand_ShowComicFlipbook" ? "comic flipbook " : "comic image overlay ")+
                                 std::to_string(texture)+" at "+std::to_string(cx)+","+std::to_string(cy)+" h="+std::to_string(height));
        return true;
    }
    if (cls=="BCS_ChobiCommand_MoveComicImage") {
        // x64 0x144D80020/0x144D95900: Image/ImageFull RenderTransform offset (percent of
        // layout) and scale, optional Ease and Duration; Wait holds the script for Duration.
        Widget* w=comicWidget();
        const Value* off=prop("Offset");
        const double ox=off && off->field("X") ? number(*off->field("X")) : 0.0;
        const double oy=off && off->field("Y") ? number(*off->field("Y")) : 0.0;
        const double scale=num("Scale",1.0);
        const double duration=num("Duration",0.0);
        const Value* easeV=prop("Ease");
        const bool smooth=!easeV || easeV->kind==Kind::unknown || integer(*easeV)!=0;
        const double tx=ox*19.2, ty=oy*10.8;
        if (w) {
            Widget* a=screen->find(*w,"Image");
            Widget* b=screen->find(*w,"ImageFull");
            imageMove.first=a;
            imageMove.second=b;
            imageMove.fx=comicX; imageMove.fy=comicY; imageMove.fs=comicScale;
            imageMove.tx=tx; imageMove.ty=ty; imageMove.ts=scale;
            imageMove.time=0;
            imageMove.length=duration>0 ? duration : 0;
            imageMove.smooth=smooth;
            imageMove.active=duration>0;
            if (duration<=0) {
                comicX=tx; comicY=ty; comicScale=scale;
                applyImageMove();
            }
        }
        if (vm->trace) vm->trace("chobi comic move "+std::to_string(ox)+" "+std::to_string(oy)+" scale "+std::to_string(scale)+" duration "+std::to_string(duration));
        if (flag("Wait",false) && duration>0) {
            r.wait=duration;
            return false;
        }
        return true;
    }
    if (cls=="BCS_ChobiCommand_ChangeComicImage") {
        const int texture=asset(cmd,"Image");
        if (comic && texture>=0) vm->event(comic,"ChobiChangeImageTexture",{objectValue(texture),makeBool(flag("FullMode",false))});
        if (flag("Wait",false)) r.wait=num("Duration",0);
        return !flag("Wait",false);
    }
    if (cls=="BCS_ChobiCommand_ComicBlackOut" || cls=="BCS_ChobiCommand_HideComicBlackOut") {
        // The comic image is darkened to black over Duration (native inner black image).
        const bool out=cls=="BCS_ChobiCommand_ComicBlackOut";
        if (comic && comic->tree)
            for (const char* name:{"Image","ImageFull"}) fade(screen->find(*comic->tree,name),"RenderOpacity",out ? 0.0 : 1.0,num("Duration",0.3));
        if (!flag("Wait",out)) return true;                     // Wait: true for ComicBlackOut, false for Hide
        r.wait=num("Duration",0.3);
        return r.wait<=0;
    }
    // ShowItemGet (r035_keys.md 7.3.5): BCS_ChobiSettings.ItemGetWidgetClass (WB_ItemGet) on screen,
    // SetItemInfo(Title, Text, Image) into Text_Heading, Text_Sub and Image_Item, then the script
    // waits for OK (OnConfirmed; here the confirm key) or MaxWaitSeconds (when > 0) and the widget
    // goes away. The fade-in guard of 0.2 s is not reproduced.
    if (cls=="BCS_ChobiCommand_ShowItemGet") {
        Value path;
        path.s=settings["ItemGetWidgetClass"];
        const int object=path.s.empty() ? -1 : vm->resolve(path);
        if (itemGet) { screen->removeFromViewport(*itemGet); itemGet=nullptr; }
        itemGet=object>=0 ? screen->createWidget(object) : nullptr;
        if (!itemGet) { if (vm->trace) vm->trace("chobi ShowItemGet: no widget class"); return true; }
        screen->addToViewport(*itemGet,50);
        auto call=[this](Widget* w,const char* key,std::vector<Value> values) {
            auto it=vm->natives.find(key);
            if (!w || it==vm->natives.end()) return;
            std::vector<Value*> refs;
            for (auto& v:values) refs.push_back(&v);
            Value result;
            const std::string k=key;
            Call c{*vm,w,refs,result,k.substr(k.find('.')+1),&k};
            it->second(c);
        };
        for (auto [field,name]:{std::pair<const char*,const char*>{"Title","Text_Heading"},{"Text","Text_Sub"}}) {
            const Value* t=prop(field);
            if (t) { Value v=*t; v.name.clear(); call(screen->find(*itemGet,name),"TextBlock.SetText",{v}); }
        }
        const int texture=asset(cmd,"Image");
        if (texture>=0) call(screen->find(*itemGet,"Image_Item"),"Image.SetBrushFromTexture",{objectValue(texture),makeBool(false)});
        r.maxWait=num("MaxWaitSeconds",0);
        if (vm->trace) vm->trace("chobi item get shown");
        r.waitInput=true;
        return false;
    }
    // ShowLevelUp (r035_levelup.md 5.3): BCS_ChobiSettings.LevelUpWidgetClass (WB_GameOver) in
    // "level up only" mode at ZOrder 0. Its Construct adds the battle's experience (AddBattleXP of
    // GetRunAlcoholConsumed) and runs the gauge; at the end NotifyGrowthFinished shows the OK dialog
    // (LevelUpOkWidgetClass, WB_LevelUpOk, ZOrder 20001); OK fades the screen out over FadeSeconds
    // (default 0.5) and the script goes on. The level help (help.cpp) holds the dialog back while it
    // is open; MaxWaitSeconds (when > 0) confirms the dialog.
    if (cls=="BCS_ChobiCommand_ShowLevelUp") {
        if (growthDialog) screen->removeFromViewport(*growthDialog);
        if (growth) screen->removeFromViewport(*growth);
        growthDialog=nullptr;
        growthLeft=-1;
        Value path;
        path.s=settings["LevelUpWidgetClass"];
        const int object=path.s.empty() ? -1 : vm->resolve(path);
        growth=object>=0 ? screen->createWidget(object) : nullptr;
        if (!growth) { if (vm->trace) vm->trace("chobi ShowLevelUp: no widget class"); return true; }
        const Value* f=prop("FadeSeconds");
        growthFade=f && f->kind!=Kind::unknown ? number(*f) : 0.5;
        growth->values["@levelUpOnly"]=makeBool(true);
        screen->addToViewport(*growth,0);
        r.growth=true;
        r.maxWait=num("MaxWaitSeconds",0);
        growthEnded=false;
        if (vm->trace) vm->trace("chobi growth show");
        return false;
    }
    if (cls=="BCS_ChobiCommand_EndComic") {
        if (comic) { vm->event(comic,"ChobiPlayOut"); screen->removeFromViewport(*comic); comic=nullptr; }
        if (screen) for (Widget* w:comicOverlays) if (w) screen->removeFromViewport(*w);
        comicOverlays.clear();
        comicPositionSet=false;
        comicDialogueSlotSaved=false;
        comicDialogueShadowSaved=false;
        imageMove=ImageMove{};
        comicX=comicY=0; comicScale=1;
        return true;
    }
    if (cls=="BCS_ChobiCommand_ShowMainGameHud") {
        const int object=asset(cmd,"Widget");
        Widget* hud=object>=0 ? screen->createWidget(object) : nullptr;
        if (hud) {
            screen->addToViewport(*hud,int(num("ZOrder",0)));
            const Value* init=prop("InitFunction");
            if (init && !init->s.empty() && init->s!="None") vm->event(hud,init->s);
        }
        return true;
    }
    if (cls=="BCS_ChobiCommand_StartMainGame") {
        // The main game is a state machine of Blueprint gameplay abilities; it starts with
        // GA_MainGameState_Start (DECISIONS 44: the class default object is the instance).
        // EventScene=true: the board for a story scene, without the states (assumption).
        if (flag("EventScene",false)) return true;
        if (startMainGame) startMainGame();
        return true;
    }
    if (cls=="BCS_ChobiCommand_EndMainGame") {
        if (endMainGame) endMainGame();
        return true;
    }
    // Progression commands (endings, growth screen, retry from search): handled by maingame_progress.cpp.
    if (progressCommand && cls.rfind("BCS_ChobiCommand_",0)==0) {
        const int mode=progressCommand(cls,cmd);
        if (mode>0) {
            r.wait=commandWait;
            commandWait=0;
            return r.wait<=0;
        }
        if (mode<0) { r.growth=true; return false; }    // terminal: the run stays alive, no return
    }
    // Frame widget of comics/trick reactions (WB_Common_Frame, BCS_ChobiSettings.FrameWidgetClass):
    // ShowFrame creates it and plays ChobiPlayIn; HideFrame (x64 0x144D7F600) finds the widget,
    // plays ChobiPlayOut and removes it from the player screen (0x144CF5680 RemoveFromParent).
    if (cls=="BCS_ChobiCommand_ShowFrame" || cls=="BCS_ChobiCommand_HideFrame") {
        int frameCls=settings.count("FrameWidgetClass") ? resolveClass(settings["FrameWidgetClass"]) : -1;
        if (frameCls<0) frameCls=resolveClass("/Game/Bacchus/Art/UI/Common/WB_Common_Frame.WB_Common_Frame_C");
        Widget* w=frameCls>=0 ? viewportClass(frameCls) : nullptr;
        if (!w && screen) for (auto& v:screen->viewport) {
            if (v.second && (v.second->cls=="WB_Common_Frame_C" || v.second->cls.find("Common_Frame")!=std::string::npos)) { w=v.second; break; }
        }
        if (cls=="BCS_ChobiCommand_ShowFrame") {
            if (!w && frameCls>=0 && screen) {
                w=screen->createWidget(frameCls);
                if (w) { screen->addToViewport(*w,0); vm->event(w,"ChobiPlayIn"); }
            }
            if (vm->trace) vm->trace(w ? "chobi ShowFrame" : "chobi ShowFrame (no widget class)");
            return true;
        }
        bool removed=false;
        if (w && screen) { vm->event(w,"ChobiPlayOut"); screen->removeFromViewport(*w); removed=true; }
        else if (screen && comic) {
            // A WB_Common_Frame nested in the comic (WB_ComicEvent tree) is collapsed in place.
            if (Widget* inner=findDescendant(comic,"WB_Common_Frame_C")) {
                vm->event(inner,"ChobiPlayOut");
                setVisibilityValue(inner,1);
                removed=true;
            }
        }
        if (vm->trace) vm->trace(std::string("chobi HideFrame")+(removed ? "" : " (none)"));
        return true;
    }
    // Overkill bonus banner (WB_OverkillBonus, BCS_ChobiSettings.OverkillBonusWidgetClass):
    // ShowOverkillBonus creates it with Text in BonusText; HideOverkillBonus (x64 0x144D8A590)
    // closes and removes it.
    if (cls=="BCS_ChobiCommand_ShowOverkillBonus" || cls=="BCS_ChobiCommand_HideOverkillBonus") {
        int bonusCls=settings.count("OverkillBonusWidgetClass") ? resolveClass(settings["OverkillBonusWidgetClass"]) : -1;
        if (bonusCls<0) bonusCls=resolveClass("/Game/Bacchus/Art/UI/MainGame/WB_OverkillBonus.WB_OverkillBonus_C");
        Widget* w=overkillWidget;
        if (!w && bonusCls>=0) w=viewportClass(bonusCls);
        if (cls=="BCS_ChobiCommand_ShowOverkillBonus") {
            if (w && screen) { screen->removeFromViewport(*w); w=nullptr; }
            if (!w && bonusCls>=0 && screen) {
                w=screen->createWidget(bonusCls);
                if (w) {
                    const Value* tv=prop("Text");
                    const std::string text=tv ? screen->text(*tv) : std::string();
                    Widget* label=screen->find(*w,"BonusText");
                    if (!label) label=findDescendant(w,"TextBlock");
                    if (label) setTextValue(label,text);
                    screen->addToViewport(*w,0);
                    setVisibilityValue(w,0);
                }
            }
            overkillWidget=w;
            if (vm->trace) vm->trace(std::string("chobi overkill bonus show")+(w ? "" : " (no widget class)"));
            return true;
        }
        if (w && screen) { screen->removeFromViewport(*w); if (overkillWidget==w) overkillWidget=nullptr; }
        if (vm->trace) vm->trace(std::string("chobi overkill bonus hide")+(w ? "" : " (none)"));
        return true;
    }
    // Tutorial dialog (BCS_TutorialDialogWidget from BCS_ChobiSettings.TutorialDialogWidgetClass,
    // x64 0x144D8BCD0): SetDialogInfo(Title, Text, ButtonText), wait for confirm (OK).
    if (cls=="BCS_ChobiCommand_ShowTutorial") {
        showTutorialWidget(r,cmd);
        return !r.waitInput;
    }
    // WaitConfirm (x64 0x144D8D600): a question with YES and NO, the answer is ResultIndex. The first
    // one is asked before the opening scenes of a second game ("Skip the event scenes?").
    if (cls=="BCS_ChobiCommand_WaitConfirm") {
        r.resultIndex=2;
        Value window;
        window.object=asset(cmd,"Widget");
        const Value* message=prop("Message");
        if (!screen || window.object<0 || !message || !screen->openConfirm(nullptr,window,*message,makeString("script"),20000)) {
            if (vm->trace) vm->trace("chobi WaitConfirm: no window");
            return true;
        }
        r.waitConfirm=true;
        if (vm->trace) vm->trace("chobi question "+screen->text(*message));
        return false;
    }
    // The memo of the found rabbit in the same window; it is acquired when the window closes
    // (0x144D74A10). Without a memo the script goes on.
    if (cls=="BCS_ChobiCommand_ShowRabbitMemo") {
        r.memo=rabbitMemo ? rabbitMemo() : std::string();
        if (vm->trace) vm->trace("rabbit memo show"+(r.memo.empty() ? std::string() : " "+r.memo));
        if (r.memo.empty()) return true;
        showTutorialWidget(r,cmd);
        if (!r.waitWidget) closeMemo(r);
        return !r.waitInput;
    }
    // Level/round banner (CS_Search_Continue, x64 0x144D88A80 -> 0x144E75630): widget class
    // BCS_MainGameRuleDataAsset.LevelRoundBannerClass (WB_MainGame_RountTurnCount_C), fill the
    // labels, play FadeIn, remove after DisplaySeconds.
    if (cls=="BCS_ChobiCommand_ShowLevelRoundBanner") {
        int bannerCls=-1;
        {
            Value rv;
            rv.s="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule.DA_MainGameRule";
            const int ruleObj=vm->resolve(rv);
            if (ruleObj>=0) {
                const Value* cp=vm->objects.property(ruleObj,"LevelRoundBannerClass");
                if (cp) {
                    if (cp->object>=0) bannerCls=cp->object;
                    else if (!cp->s.empty()) bannerCls=resolveClass(cp->s);
                }
            }
        }
        if (bannerCls<0) bannerCls=resolveClass("/Game/Bacchus/Art/UI/MainGame/Round/WB_MainGame_RountTurnCount.WB_MainGame_RountTurnCount_C");
        if (roundBanner && screen) { screen->removeFromViewport(*roundBanner); roundBanner=nullptr; }
        Widget* w=bannerCls>=0 && screen ? screen->createWidget(bannerCls) : nullptr;
        if (w) {
            screen->addToViewport(*w,0);
            setVisibilityValue(w,0);
            Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
            const Value* tv=sub ? vm->get(sub,"CurrentTurn") : nullptr;
            const std::int64_t turn=tv ? integer(*tv) : 0;
            std::int64_t roundNo=1;
            auto rn=vm->natives.find("BCS_MainGameSubsystem.GetCurrentRoundNumber");
            if (rn!=vm->natives.end()) {
                std::vector<Value*> noargs;
                Value result;
                Call c{*vm,sub,noargs,result,"GetCurrentRoundNumber",&rn->first};
                rn->second(c);
                if (result.kind!=Kind::unknown) roundNo=integer(result);
            }
            std::string levelText;
            auto gl=vm->natives.find("BCS_LevelRoundBannerWidget.GetLevelLabelText");
            if (gl!=vm->natives.end()) {
                std::vector<Value*> noargs;
                Value result;
                Call c{*vm,w,noargs,result,"GetLevelLabelText",&gl->first};
                gl->second(c);
                if (result.kind!=Kind::unknown) levelText=screen->text(result);
            }
            if (levelText.empty()) levelText="Level "+std::to_string(1);
            Value fmtV;
            fmtV.kind=Kind::text;
            fmtV.type="DA_LocalizeTextData_UI";
            fmtV.s="SYS_05BTN_TURN_010";
            std::string fmt;
            if (!vm->objects.localize(fmtV,vm->language,fmt) && !vm->objects.localize(fmtV,"en",fmt)) fmt="{0}";
            const std::string roundText=fmt.find("{0}")!=std::string::npos
                ? fmt.replace(fmt.find("{0}"),3,std::to_string(roundNo)) : fmt;
            if (Widget* t=screen->find(*w,"TextBlock_Level")) setTextValue(t,levelText);
            if (Widget* t=screen->find(*w,"TextBlock_Round")) setTextValue(t,roundText);
            if (Widget* t=screen->find(*w,"TextBlock_Turn_Count")) setTextValue(t,std::to_string(turn+1));
            if (Widget* t=screen->find(*w,"TextBlock_Turn")) {
                Value turnV;
                turnV.kind=Kind::text;
                turnV.type="DA_LocalizeTextData_UI";
                turnV.s="SYS_05BTN_TURN_020";
                const std::string s=screen->text(turnV);
                if (!s.empty()) setTextValue(t,s);
            }
            vm->event(w,"FadeIn");
            const Value* ds=screen->get(*w,"DisplaySeconds");
            double display=ds && ds->kind!=Kind::unknown ? number(*ds) : 2.0;
            if (display<=0) display=2.0;
            roundBanner=w;
            roundBannerLeft=display;
        }
        if (vm->trace) vm->trace(std::string("chobi level round banner show")+(w ? "" : " (no widget class)"));
        return true;
    }
    // WhiteOut / HideWhiteOut (x64 0x144D8F300 / 0x144D7FEF0): full-screen colour overlay above
    // the UI (Color R,G,B,A 0..255), blended over Duration; Wait blocks the script for WhiteOut.
    if (cls=="BCS_ChobiCommand_WhiteOut" || cls=="BCS_ChobiCommand_HideWhiteOut") {
        const double duration=num("Duration",0);
        if (cls=="BCS_ChobiCommand_WhiteOut") {
            const Value* color=prop("Color");
            auto cf=[&](const char* n,double def) {
                const Value* f=color ? color->field(n) : nullptr;
                return f && f->kind!=Kind::unknown ? number(*f) : def;
            };
            const double absent=color ? 0 : 255;                // FColor::White by default (0x144D8EEF2)
            whiteOutColor[0]=float(cf("R",absent)/255.0);
            whiteOutColor[1]=float(cf("G",absent)/255.0);
            whiteOutColor[2]=float(cf("B",absent)/255.0);
            whiteOutColor[3]=float(cf("A",255)/255.0);
            whiteOutFrom=whiteOutOpacity;
            whiteOutTo=whiteOutColor[3];
        } else {
            whiteOutFrom=whiteOutOpacity;
            whiteOutTo=0;
        }
        whiteOutTime=0;
        whiteOutDuration=std::max(0.0,duration);
        if (whiteOutDuration<=0) whiteOutOpacity=whiteOutTo;
        if (vm->trace) vm->trace(std::string("chobi ")+(cls=="BCS_ChobiCommand_WhiteOut" ? "WhiteOut" : "HideWhiteOut")+
                                 " duration="+std::to_string(duration)+" alpha="+std::to_string(whiteOutTo));
        if (cls=="BCS_ChobiCommand_WhiteOut" && flag("Wait",false) && whiteOutDuration>0) {
            r.wait=whiteOutDuration;
            return false;
        }
        return true;
    }
    // Player is inside Fam's room (x64 0x144E20140 sets BCS_SearchModeSubsystem+0x210); used by
    // CS_Search_FamRoomExit / CS_EVENT_090_00 / CS_EVENT_END07_01. Stored on the search subsystem.
    if (cls=="BCS_ChobiCommand_SetPlayerInFamRoom") {
        const bool inRoom=flag("bInRoom",false);
        if (Instance* s=vm->wrap(std::string("BCS_SearchModeSubsystem"))) {
            Value v=makeBool(inRoom);
            v.name="bPlayerInFamRoom";
            s->values["bPlayerInFamRoom"]=v;
            s->values["@playerInFamRoom"]=makeBool(inRoom);
        }
        if (vm->trace) vm->trace(std::string("chobi player in fam room ")+(inRoom ? "1" : "0"));
        return true;
    }
    if (cls=="BCS_ChobiCommand_PlayStaffRoll") {
        if (!playRoll || !playRoll(asset(cmd,"Data"),num("FadeSeconds",0.5),flag("KeepOnEnd",false))) return true;
        r.roll=flag("Wait",true);
        r.maxWait=num("MaxWaitSeconds",0);
        return !r.roll;
    }
    // Commands of the game module handled by the main game (maingame*.cpp).
    if (gameCommand && cmd>=0 && gameCommand(cls,cmd)) {
        r.wait=commandWait;
        commandWait=0;
        return r.wait<=0;
    }
    if (cls=="BCS_ChobiCommand_RestartMainGame") {
        if (restartMainGame) restartMainGame();
        return true;
    }
    // StartSearchMode (x64 0x144D74E90): BCS_SearchModeSubsystem.Start(Win +0x98, EventScene +0x99);
    // Win is true unless stored (CS_EVENT_000_00 writes Win=true, the asset keeps only EventScene).
    if (cls=="BCS_ChobiCommand_StartSearchMode") {
        if (startSearchMode) startSearchMode(flag("Win",true),flag("EventScene",false));
        return true;
    }
    if (cls=="BCS_ChobiCommand_EnablePlayerControl" || cls=="BCS_ChobiCommand_DisablePlayerControl") {
        if (playerControl) playerControl(cls=="BCS_ChobiCommand_EnablePlayerControl");
        return true;
    }
    if (cls=="BCS_ChobiCommand_SetPlayerLocation" || cls=="BCS_ChobiCommand_SetPlayerRotation") {
        const Value* v=prop(cls=="BCS_ChobiCommand_SetPlayerLocation" ? "Location" : "Rotation");
        auto f=[&](const char* n) { const Value* x=v ? v->field(n) : nullptr; return x ? number(*x) : 0.0; };
        if (cls=="BCS_ChobiCommand_SetPlayerLocation") { player[0]=f("X"); player[1]=f("Y"); player[2]=f("Z"); }
        else player[3]=f("Yaw");
        playerEye=65; playerPitch=-25; playerFov=60;
        playerMoved=true;
        return true;
    }
    // Camera offset (BCS_GameplayCamerasPlayerCameraManager.CameraPositionOffset, applied in camera
    // space by the rigs, r035_camera.md): blended over Duration, Ease Linear/Smooth.
    if (cls=="BCS_ChobiCommand_SetCameraOffset" || cls=="BCS_ChobiCommand_ResetCameraOffset") {
        const bool reset=cls=="BCS_ChobiCommand_ResetCameraOffset";
        for (int i=0;i<6;++i) { camFrom[i]=camOffset[i]; camTo[i]=reset ? 0.0 : camOffset[i]; }
        if (!reset) {
            auto field=[&](const char* p,const char* n) { const Value* v=prop(p); const Value* x=v ? v->field(n) : nullptr; return x ? number(*x) : 0.0; };
            if (flag("OverrideLocation",true)) { camTo[0]=field("Location","X"); camTo[1]=field("Location","Y"); camTo[2]=field("Location","Z"); }
            if (flag("OverrideRotation",false)) { camTo[3]=field("Rotation","Pitch"); camTo[4]=field("Rotation","Yaw"); camTo[5]=field("Rotation","Roll"); }
        }
        camTime=0;
        camLength=num("Duration",0);
        const Value* e=prop("Ease");
        camSmooth=e && (e->s.find("Smooth")!=std::string::npos || (e->s.empty() && number(*e)==1));
        if (camLength<=0) { for (int i=0;i<6;++i) camOffset[i]=camTo[i]; playerMoved=true; }
        if (vm->trace) vm->trace("camera offset "+std::to_string(camTo[0])+" "+std::to_string(camTo[1])+" "+std::to_string(camTo[2])+" in "+std::to_string(camLength)+" s");
        if (flag("Wait",false) && camLength>0) { r.wait=camLength; return false; }
        return true;
    }
    if (cls=="BCS_ChobiCommand_SetCameraFOV") {
        camFov=num("FOV",0);
        playerMoved=true;
        return true;
    }    if (cls=="BCS_ChobiCommand_WarpPlayer") {
        const Value* p=prop("Point");
        if (warpPlayer && p) warpPlayer(p->s);
        return true;
    }
    if (cls=="BCS_ChobiCommand_FadeIn" || cls=="BCS_ChobiCommand_FadeOut") {
        const bool in=cls=="BCS_ChobiCommand_FadeIn";
        cameraFade(in ? 1 : 0,in ? 0 : 1,num("Duration",0));
        if (flag("Wait",true)) { r.wait=num("Duration",0); return false; }
        return true;
    }
    if (cls.find("PlaySE")!=std::string::npos || cls.find("BGM")!=std::string::npos || cls=="BCS_ChobiCommand_StopSE") {
        pv::audio::chobiCommand(*vm,cls,cmd);
        return true;
    }
    // Commands written in Blueprint (BP_ChobiCommand_*, R025): the class overrides Execute (a
    // native event of CBS_Command); it runs on an instance over the command object and the
    // script waits for CBS_Command.FinishExecute, which may come later (Delay).
    if (cmd>=0 && vm->find(o.all[std::size_t(cmd)].classObject,"Execute")) {
        Instance* c=vm->wrap(cmd);
        if (c) {
            c->values.erase("@finished");
            if (vm->trace) vm->trace("chobi blueprint "+cls);
            vm->event(c,"Execute");
            if (c->values.count("@finished")) return true;
            r.pending=c;
            return false;
        }
    }
    if (cls=="BCS_ChobiCommand_ShowInputGuide") {
        showInputGuideWidget(cmd);
        return true;
    }
    if (cls=="BCS_ChobiCommand_HideInputGuide") {
        hideInputGuideWidget();
        return true;
    }
    if (cls=="BCS_ChobiCommand_ShowTipsList") {
        showTipsListWidget(r,cmd);
        return !r.window;
    }
    if (cls=="BCS_ChobiCommand_ShowSoulResult") {
        showSoulResultWidget(r,cmd);
        return !r.window;
    }
    if (cls=="BCS_ChobiCommand_PlaySkillMovie") {
        const double duration=pv::vm::Media::skillMovie(*vm,cmd,settings);
        if (vm->trace) vm->trace("chobi skill movie wait "+std::to_string(duration));
        if (duration>0) {
            r.wait=duration;
            r.waitMovie=true;
            return false;
        }
        return true;
    }
    // PlayFullscreenMovie / WaitFullscreenMovie / HideFullscreenMovie (BCS_ChobiFullscreenMovie
    // Subsystem; Movie is a FileMediaSource asset): plays on the comic MediaPlayer/MediaTexture
    // and shows MT_Comic_Movie in an ImageWidgetClass widget over the viewport.
    if (cls=="BCS_ChobiCommand_PlayFullscreenMovie") {
        const int source=asset(cmd,"Movie");
        double duration=0;
        if (source>=0) duration=pv::vm::Media::playFullscreen(*vm,source,settings);
        if (fullscreenMovieWidget && screen) { screen->removeFromViewport(*fullscreenMovieWidget); fullscreenMovieWidget=nullptr; }
        const int texture=pv::vm::Media::comicTextureObject(*vm,settings);
        fullscreenMovieWidget=showImageWidget(texture,50.0,50.0,100.0,0.0);
        fullscreenKeepOnEnd=flag("KeepOnEnd",false);
        if (vm->trace) vm->trace("chobi fullscreen movie duration="+std::to_string(duration)+
                                 (flag("ChromaKey",false) ? " chroma" : "")+
                                 (fullscreenKeepOnEnd ? " keep" : "")+
                                 (fullscreenMovieWidget ? "" : " (no widget)"));
        if (flag("Wait",false) && duration>0) {
            r.wait=duration;
            return false;
        }
        return true;
    }
    if (cls=="BCS_ChobiCommand_WaitFullscreenMovie") {
        const double left=pv::vm::Media::fullscreenRemaining(*vm,settings);
        const double maxWait=num("MaxWaitSeconds",0.0);
        if (left>0.001) {
            double wait=maxWait>0 ? std::min(left,maxWait) : left;
            if (vm->trace) vm->trace("chobi wait fullscreen movie "+std::to_string(left)+" s");
            if (wait>0) { r.wait=wait; return false; }
        }
        if (vm->trace) vm->trace("chobi wait fullscreen movie done");
        return true;
    }
    if (cls=="BCS_ChobiCommand_HideFullscreenMovie") {
        if (fullscreenMovieWidget && screen) {
            screen->removeFromViewport(*fullscreenMovieWidget);
            fullscreenMovieWidget=nullptr;
        }
        pv::vm::Media::stopFullscreen(*vm,settings);
        if (vm->trace) vm->trace("chobi hide fullscreen movie");
        return true;
    }
    // ShowScreenImage / HideScreenImage and ShowGlowImage / HideGlowImages: button/key image
    // overlays at Position (percent), Height (percent of 1080), Angle (not rendered; see report).
    if (cls=="BCS_ChobiCommand_ShowScreenImage" || cls=="BCS_ChobiCommand_ShowGlowImage") {
        const int tex=asset(cmd,"Image");
        const Value* pos=prop("Position");
        const double px=pos && pos->field("X") ? number(*pos->field("X")) : 50.0;
        const double py=pos && pos->field("Y") ? number(*pos->field("Y")) : 50.0;
        const double height=num("Height",50.0);
        const double fadeS=num("FadeSeconds",0.0);
        Widget* w=showImageWidget(tex,px,py,height,fadeS);
        if (const double angle=num("Angle",0);w && angle!=0) {
            Value a=makeFloat(angle);
            a.name="Angle";
            w->values["RenderTransform"].items.push_back(std::move(a));
        }
        if (cls=="BCS_ChobiCommand_ShowGlowImage") {
            if (w) glowImageViews.push_back(w);
        } else {
            if (screenImageView && screen) screen->removeFromViewport(*screenImageView);
            screenImageView=w;
        }
        if (vm->trace) vm->trace(std::string("chobi ")+(cls=="BCS_ChobiCommand_ShowGlowImage" ? "glow image " : "screen image ")+
                                 std::to_string(tex)+" at "+std::to_string(px)+","+std::to_string(py)+" h="+std::to_string(height)+
                                 (w ? "" : " (no widget)"));
        return true;
    }
    if (cls=="BCS_ChobiCommand_HideScreenImage" || cls=="BCS_ChobiCommand_HideGlowImages") {
        const double seconds=num("FadeSeconds",0);
        std::vector<Widget*> gone;
        if (cls=="BCS_ChobiCommand_HideGlowImages") gone.swap(glowImageViews);
        else if (screenImageView) { gone.push_back(screenImageView); screenImageView=nullptr; }
        for (Widget* w:gone) { fade(w,"RenderOpacity",0,seconds); leave(w,seconds); }
        if (vm->trace) vm->trace(cls=="BCS_ChobiCommand_HideScreenImage" ? "chobi hide screen image" : "chobi hide glow images");
        return true;
    }
    // WaitMovieTime (Seconds, MaxWaitSeconds): waits until the comic movie reaches Seconds
    // (CS_EVENT_END03/END04 loops, after PlayMovie/PlayMovie with ChangeComicImage).
    if (cls=="BCS_ChobiCommand_WaitMovieTime") {
        const double target=num("Seconds",0.0);
        const double maxWait=num("MaxWaitSeconds",0.0);
        const double cur=pv::vm::Media::comicMovieTime(*vm,settings);
        double need=target-cur;
        if (need>0.001) {
            if (maxWait>0) need=std::min(need,maxWait);
            if (vm->trace) vm->trace("chobi wait movie time "+std::to_string(target)+" from "+std::to_string(cur)+
                                    " ("+std::to_string(need)+" s)");
            if (need>0) { r.wait=need; return false; }
        }
        if (vm->trace) vm->trace("chobi wait movie time "+std::to_string(target)+" reached");
        return true;
    }
    // ShowNoise / HideNoise: monochrome full-screen film noise (Opacity, Fps, FadeSeconds),
    // drawn over the UI by Game::render from the Chobi noise fields.
    if (cls=="BCS_ChobiCommand_ShowNoise") {
        noiseFps=num("Fps",30.0)>0 ? num("Fps",30.0) : 30.0;
        noiseFrom=noiseOpacity;
        noiseTo=num("Opacity",0.3);
        const double duration=std::max(0.0,num("FadeSeconds",0.0));
        noiseTime=0; noiseDuration=duration;
        if (duration<=0) noiseOpacity=noiseTo;
        if (vm->trace) vm->trace("chobi noise show opacity="+std::to_string(noiseTo)+" fps="+std::to_string(noiseFps));
        return true;
    }
    if (cls=="BCS_ChobiCommand_HideNoise") {
        noiseFrom=noiseOpacity;
        noiseTo=0;
        const double duration=std::max(0.0,num("FadeSeconds",0.0));
        noiseTime=0; noiseDuration=duration;
        if (duration<=0) noiseOpacity=0;
        if (vm->trace) vm->trace("chobi noise hide");
        return true;
    }
    if (pv::vm::Media::chobiCommand(*vm,cls,cmd,settings)) return true;
    ++skipped[cls];
    if (vm->trace) vm->trace("chobi skip "+cls);
    return true;
}
void Chobi::cameraFade(double from,double to,double seconds,bool hold) {
    cameraBlack=cameraFrom=from;
    cameraTo=to;
    cameraFadeTime=0;
    cameraFadeLength=seconds;
    cameraHold=hold;
    view3D=true;
    if (seconds<=0) { cameraFadeLength=0; cameraBlack=hold ? to : 0; view3D=cameraBlack<1; }
}
void Chobi::peek(bool on) {
    if (peeking==on) return;
    peeking=on;
    for (int i=0;i<6;++i) {
        if (on) peekKeep[i]=camLength>0 ? camTo[i] : camOffset[i];
        camFrom[i]=camOffset[i];
        camTo[i]=on ? 0.0 : peekKeep[i];
    }
    camTime=0; camLength=0.3; camSmooth=true;
}
void Chobi::resetCamera() {
    peeking=false;
    for (int i=0;i<6;++i) camOffset[i]=camFrom[i]=camTo[i]=0;
    camLength=0; camFov=0;
    playerMoved=true;
}

void Chobi::tick(double dt) {
    pv::watchdog::Scope chobiScope("update/chobi");
    for (auto& q:queued) runs.push_back(std::move(q));
    queued.clear();
    for (std::size_t k=0;k<fades.size();) {
        Fade& f=fades[k];
        if (f.length<0) { fades.erase(fades.begin()+std::ptrdiff_t(k)); continue; }
        f.time+=dt;
        const double t=f.length>0 ? std::min(1.0,f.time/f.length) : 1.0;
        Value& v=f.w->values[f.prop];
        v=makeFloat(f.from+(f.to-f.from)*t);
        v.name=f.prop;
        if (t>=1) fades.erase(fades.begin()+std::ptrdiff_t(k));
        else ++k;
    }
    if (cameraFadeLength>0) {
        cameraFadeTime+=dt;
        const double t=std::min(1.0,cameraFadeTime/cameraFadeLength);
        cameraBlack=cameraFrom+(cameraTo-cameraFrom)*t;
        if (t>=1) { cameraFadeLength=0; if (!cameraHold) cameraBlack=0; view3D=cameraBlack<1; }
    }
    if (camLength>0) {
        camTime+=dt;
        double t=std::min(1.0,camTime/camLength);
        if (camSmooth) t=t*t*(3-2*t);
        for (int i=0;i<6;++i) camOffset[i]=camFrom[i]+(camTo[i]-camFrom[i])*t;
        if (camTime>=camLength) camLength=0;
        playerMoved=true;
    }
    updateImageMove(dt);
    if (growthEnded && !(helpOpen && helpOpen())) { growthEnded=false; growthFinished(growth); }
    if (growth && growthLeft>=0 && (growthLeft-=dt)<=0) {
        screen->removeFromViewport(*growth);
        growth=nullptr;
        growthLeft=-1;
        for (auto& r:runs) r.growth=false;
        if (vm->trace) vm->trace("chobi growth closed");
    }
    if (whiteOutDuration>0) {
        whiteOutTime+=dt;
        const double t=std::min(1.0,whiteOutTime/whiteOutDuration);
        whiteOutOpacity=whiteOutFrom+(whiteOutTo-whiteOutFrom)*t;
        if (whiteOutTime>=whiteOutDuration) { whiteOutOpacity=whiteOutTo; whiteOutDuration=0; }
    }
    if (noiseDuration>0) {
        noiseTime+=dt;
        const double t=std::min(1.0,noiseTime/noiseDuration);
        noiseOpacity=noiseFrom+(noiseTo-noiseFrom)*t;
        if (noiseTime>=noiseDuration) { noiseOpacity=noiseTo; noiseDuration=0; }
    }
    if (fullscreenMovieWidget && !fullscreenKeepOnEnd && vm &&
        pv::vm::Media::fullscreenRemaining(*vm,settings)<=0.0 && screen) {
        screen->removeFromViewport(*fullscreenMovieWidget);
        fullscreenMovieWidget=nullptr;
        if (vm->trace) vm->trace("chobi fullscreen movie ended");
    }
    if (roundBanner && roundBannerLeft>0 && (roundBannerLeft-=dt)<=0 && screen) {
        vm->event(roundBanner,"FadeOut");
        screen->removeFromViewport(*roundBanner);
        roundBanner=nullptr;
        roundBannerLeft=0;
        if (vm->trace) vm->trace("chobi level round banner hide");
    }
    inputLock=std::max(0.0,inputLock-dt);
    for (std::size_t k=0;k<leaving.size();) {
        if ((leaving[k].second-=dt)>0) { ++k; continue; }
        for (auto& v:screen->viewport) if (v.second==leaving[k].first) { screen->removeFromViewport(*leaving[k].first); break; }
        leaving.erase(leaving.begin()+std::ptrdiff_t(k));
    }
    for (std::size_t k=0;k<runs.size();) {
        Run& r=runs[k];
        if (!r.started) {
            r.started=true;
            auto it=r.action->values.find("OnStarted");
            if (it!=r.action->values.end()) {
                const Value delegate=it->second;
                Value self=makeObject(r.action);                // CBS_ScriptInstance
                vm->broadcast(delegate,{&self});
            }
        }
        r.time+=dt;
        if (r.pending) {
            if (!r.pending->values.count("@finished")) { ++k; continue; }
            r.pending=nullptr;
        }
        if (r.wait>0) r.wait-=dt;
        if (r.waitMovie && r.wait<=0) r.waitMovie=false;
        if (r.choiceTimeout>0 && !r.choices.empty()) {
            r.choiceTimeout-=dt;
            if (r.choiceTimeout<=0) {
                // MaxWaitSeconds elapsed without a selection: ResultIndex stays as it was.
                closeChoiceWidget(r);
                r.choices.clear();
                r.waitInput=false;
                if (vm->trace) {
                    vm->trace("choice decided 0");
                    vm->trace("chobi choice 0");
                }
                dialogue(nullptr);
                ++k;
                continue;
            }
        }
        if (r.maxWait>0 && ((r.waitInput && (itemGet || r.waitTutorial)) || (r.growth && growthDialog)) && (r.maxWait-=dt)<=0) {
            r.maxWait=0;
            next();                                             // nobody pressed OK in time
        }
        if (r.waitReveal && r.wait<=0) r.waitReveal=false;      // no report from a widget
        if (r.roll && !(rollPlaying && rollPlaying() && !(r.maxWait>0 && (r.maxWait-=dt)<=0))) { r.roll=false; r.maxWait=0; }
        if (r.window && !(windowOpen && windowOpen())) { r.window=false; soulWidget=nullptr; }
        if (r.wait>0 || r.waitInput || r.blocked || r.growth || r.waitingGlass || r.roll || r.window || r.waitConfirm) { ++k; continue; }
        bool go=true;
        auto finished=[&] { return r.stack.size()==1 && r.stack[0].pc>=r.stack[0].commands.size(); };
        for (int guard=0;go && !finished() && guard<512;++guard) go=step(r);
        if (finished() && r.wait<=0 && !r.waitInput && !r.blocked && !r.waitingGlass && !r.roll && !r.window && !r.waitConfirm && !r.pending) {
            if (r.waitWidget && screen) { screen->removeFromViewport(*r.waitWidget); r.waitWidget=nullptr; r.waitTutorial=false; }
            if (!r.keepDialogue && (!r.aside || r.spoke)) dialogue(nullptr);
            Instance* action=r.action;
            runs.erase(runs.begin()+std::ptrdiff_t(k));
            auto it=action->values.find("OnCompleted");
            if (it!=action->values.end()) {
                const Value delegate=it->second;
                Value self=makeObject(action);
                vm->broadcast(delegate,{&self});
            }
            continue;
        }
        ++k;
    }
}
void Chobi::reset() {
    if (screen) {
        auto drop=[&](Widget*& w) {
            if (!w) return;
            bool present=false;
            for (auto& v:screen->viewport) present|=v.second==w;
            if (present) screen->removeFromViewport(*w);
            w=nullptr;
        };
        drop(comic);
        drop(itemGet);
        drop(growth);
        drop(growthDialog);
        drop(guideWidget);
        drop(soulWidget);
        drop(skillWidget);
        drop(overkillWidget);
        drop(roundBanner);
        drop(fullscreenMovieWidget);
        drop(screenImageView);
        for (Widget*& w:glowImageViews) drop(w);
        for (auto& l:leaving) drop(l.first);
        for (Widget* w:comicOverlays) if (w) screen->removeFromViewport(*w);
        comicOverlays.clear();
    } else {
        comic=itemGet=growth=growthDialog=guideWidget=soulWidget=skillWidget=overkillWidget=roundBanner=nullptr;
        fullscreenMovieWidget=screenImageView=nullptr;
    glowImageViews.clear();
    leaving.clear();
    commandWait=inputLock=0;
        comicOverlays.clear();
    }
    for (auto& r:runs) closeChoiceWidget(r);
    runs.clear();
    queued.clear();
    growthLeft=-1;
    roundBannerLeft=0;
    whiteOutOpacity=whiteOutFrom=whiteOutTo=whiteOutTime=whiteOutDuration=0;
    noiseOpacity=noiseFrom=noiseTo=noiseTime=noiseDuration=0;
    fullscreenKeepOnEnd=false;
    cameraFade(1,1,0);
    skillTimer=0;
    imageMove=ImageMove{};
    comicX=comicY=0; comicScale=1;
    comicPositionSet=false;
    comicDialogueSlotSaved=false;
    comicDialogueShadowSaved=false;
}
void Chobi::showChoices(Run& r) {
    Value t;
    t.kind=Kind::str;
    for (std::size_t k=0;k<r.choices.size();++k) t.s+=(k ? "      " : "")+std::string(int(k)==r.choice ? "> " : "")+r.choices[k];
    dialogue(&t);
}
int Chobi::choiceIndex(Run& r,int fallback) {
    if (r.choiceWidget)
        for (std::size_t k=0;k<r.choiceButtons.size();++k)
            if (r.choiceButtons[k] && r.choiceButtons[k]==screen->navCurrent) return int(k);
    if (fallback<0 || fallback>=int(r.choices.size())) return 0;
    return fallback;
}
void Chobi::focusChoice(Run& r,int index) {
    if (index<0 || index>=int(r.choices.size())) return;
    r.choice=index;
    if (!r.choiceWidget) { showChoices(r); return; }
    if (index<int(r.choiceButtons.size()) && r.choiceButtons[std::size_t(index)])
        screen->navigateTo(r.choiceButtons[std::size_t(index)]);
}
void Chobi::closeChoiceWidget(Run& r) {
    if (r.choiceWidget) {
        for (auto* b:r.choiceButtons) if (screen && screen->navCurrent==b) screen->navCurrent=nullptr;
        if (screen) screen->removeFromViewport(*r.choiceWidget);
        r.choiceWidget=nullptr;
    }
    r.choiceButtons.clear();
    r.choiceBP=false;
}
// BCS_ChobiCommand_WaitChoice / WaitChoiceWithHelp (x64 0x144D8CF40): create the class from
// Widget.Path (InstancedStruct) or BCS_ChobiSettings.ChoiceWidgetClass, call ChobiSetChoices
// (BP UFUNCTION through the VM, or the native BCS_ChoiceListWidget SetChoices reproduced
// here), add it to the screen at ZOrder 0. The dialogue line above it stays.
bool Chobi::showChoiceWidget(Run& r,int cmd) {
    const auto& o=vm->objects;
    int wobj=asset(cmd,"Widget");
    if (wobj<0) {
        Value path;
        path.s=settings["ChoiceWidgetClass"];
        if (!path.s.empty()) wobj=vm->resolve(path);
    }
    if (wobj<0) return false;
    Widget* w=screen->createWidget(wobj);
    if (!w) return false;
    const bool bp=vm->find(w->classObject,"ChobiSetChoices")!=nullptr;
    const std::string nc=vm->nativeClass(w->classObject);
    const bool list=nc=="BCS_ChoiceListWidget" || o.isA(nc,"BCS_ChoiceListWidget");
    if (!bp && !list) return false;
    if (bp) {
        // WB_Choise: ChobiSetChoices(InChoices) sets Text_Left/Text_Right, UseMoney=false and
        // the OnPressedLeft/Right handlers; OnChoiceSelected(1/2) comes from its BP. It runs
        // before AddToViewport so Construct builds the texts from the choice values (as in UE,
        // where Construct runs when the widget is added to the screen, not in CreateWidget).
        Value arr;
        arr.kind=Kind::array;
        arr.items=r.choiceTexts;
        vm->event(w,"ChobiSetChoices",{arr});
        screen->addToViewport(*w,0);
        Widget* left=screen->find(*w,"NavButtonLeft");
        Widget* right=screen->find(*w,"NavButtonRight");
        r.choiceButtons.clear();
        if (left) r.choiceButtons.push_back(left);
        if (right) r.choiceButtons.push_back(right);
        if (r.choiceButtons.size()<r.choices.size()) {
            auto comps=screen->navComponents(*w);
            if (comps.size()>=r.choices.size())
                r.choiceButtons.assign(comps.begin(),comps.begin()+std::ptrdiff_t(std::min(comps.size(),r.choices.size())));
        }
        r.choiceBP=true;
    } else {
        screen->addToViewport(*w,0);
        // WB_ChoiseSimple: the native list (Screen::fillChoices).
        if (!screen->fillChoices(*w,std::vector<Value>(r.choiceTexts.begin(),r.choiceTexts.begin()+std::ptrdiff_t(std::min(r.choiceTexts.size(),r.choices.size()))),
                                 r.choiceHelp,r.choiceButtons)) { screen->removeFromViewport(*w); r.choiceButtons.clear(); return false; }
    }
    r.choiceWidget=w;
    if (vm->trace) vm->trace("choice widget "+w->cls+" "+std::to_string(r.choices.size()));
    screen->navigate(0);                        // the line spoken before the choice stays (reference 11)
    return true;
}
bool Chobi::pointChoice(const Widget* component) {
    for (auto& r:runs) for (std::size_t k=0;k<r.choiceButtons.size() && k<r.choices.size();++k) {
        if (!component || r.choiceButtons[k]!=component) continue;
        if (r.choice!=int(k)) focusChoice(r,int(k));
        return true;
    }
    return false;
}
bool Chobi::pointGlass(int drink) {
    for (auto& r:runs) if (r.waitingGlass) for (std::size_t k=0;k<r.glassChoices.size();++k) {
        if (r.glassChoices[k]!=drink) continue;
        if (r.glassChoice!=int(k)) {
            r.glassChoice=int(k);
            if (glassHover) glassHover(drink);
        }
        return true;
    }
    return false;
}
bool Chobi::choose(int step) {
    // A modal command widget (ShowTipsList / ShowSoulResult) closes on a directional key; the
    // key still moves the search focus (the blind regression inputs feed down before accept).
    // ShowTutorial waits for confirm only.
    for (auto& r:runs) if (r.waitWidget && r.waitInput) {
        if (r.waitTutorial) continue;
        Widget* w=r.waitWidget;
        if (screen) screen->removeFromViewport(*w);
        if (soulWidget==w) soulWidget=nullptr;
        r.waitWidget=nullptr;
        r.waitInput=false;
        r.waitReveal=false;
        r.wait=0;
        if (vm && vm->trace) vm->trace("chobi wait widget closed by move");
        return false;
    }
    // pg: PV_PG_AUTO_SEARCH test driver: keep the story choice the long run needs selected under
    // blind down/accept inputs: "Challenge Femme" (FamTalk), EVE_120 CLOSE (with the Goddess
    // Fragment) or CONTINUE, EVE_220 CONTINUE/first option.
    if (const char* env=std::getenv("PV_PG_AUTO_SEARCH"); env && env[0] && env[0]!='0') {
        auto loc=[this](const char* table,const char* key)->std::string {
            Value v;
            v.kind=Kind::text;
            v.type=table;
            v.s=key;
            std::string s;
            if (vm) vm->objects.localize(v,vm->language,s);
            return s;
        };
        auto pick=[this](Run& r,const std::string& text)->bool {
            if (text.empty()) return false;
            for (std::size_t k=0;k<r.choices.size();++k) if (r.choices[k]==text) {
                focusChoice(r,int(k));
                return true;
            }
            return false;
        };
        struct Want { const char* table; const char* key; };
        static const Want order[]={
            {"DA_LocalizeTextData_Event","EVE_120_CHOICE_CLOSE"},
            {"DA_LocalizeTextData_Event","EVE_120_CHOICE_CONTINUE"},
            {"DA_LocalizeTextData_Event","EVE_220_CHOICE_CONTINUE"},
            {"DA_LocalizeTextData_Event","EVE_220_025"},
            {"DA_LocalizeTextData_Event","EVE_240_CHOICE_YES"},
            {"DA_LocalizeTextData_UI","SYS_05BTN_CHO_000"}
        };
        for (auto& r:runs) if (!r.choices.empty()) {
            for (auto& w:order) if (pick(r,loc(w.table,w.key))) return true;
        }
    }
    for (auto& r:runs) if (r.waitingGlass) {
        const char* env=std::getenv("PV_PG_FINAL_CLOSE");
        const char* cont=std::getenv("PV_PG_FINAL_CONTINUE");
        if (!(env && env[0] && env[0]!='0') && !(cont && cont[0] && cont[0]!='0')) {
            const int n=int(r.glassChoices.size());
            if (n>0) r.glassChoice=((r.glassChoice+step)%n+n)%n;
            if (n>1 && glassHover) glassHover(r.glassChoices[std::size_t(r.glassChoice)]);
        }
        if (vm->trace && !r.glassChoices.empty())
            vm->trace("chobi glass select "+std::to_string(r.glassChoices[std::size_t(r.glassChoice)]));
        return true;
    }
    for (auto& r:runs) if (!r.choices.empty()) {
        if (r.choiceWidget) {
            bool ours=false;
            for (auto* b:r.choiceButtons) ours|=b && b==screen->navCurrent;
            if (!ours) screen->navigate(0);
            screen->navigate(step);
            r.choice=choiceIndex(r,r.choice);
            return true;
        }
        const int n=int(r.choices.size());
        r.choice=((r.choice+step)%n+n)%n;
        showChoices(r);
        return true;
    }
    return false;
}
void Chobi::growthFinished(Widget* w) {
    if (!w || w!=growth || growthDialog || growthLeft>=0) return;
    growthEnded=helpOpen && helpOpen();
    if (growthEnded) return;
    const Value* cls=vm->get(w,"LevelUpOkWidgetClass");
    int object=cls ? vm->resolve(*cls) : -1;
    if (object<0) { Value path; path.s=settings["TutorialDialogWidgetClass"]; object=path.s.empty() ? -1 : vm->resolve(path); }
    growthDialog=object>=0 ? screen->createWidget(object) : nullptr;
    if (growthDialog) screen->addToViewport(*growthDialog,20001);
    else { fade(growth,"RenderOpacity",0,growthFade); growthLeft=growthFade; }
    if (vm->trace) vm->trace(growthDialog ? "chobi growth dialog" : "chobi growth finished without dialog");
}
void Chobi::leave(Widget* w,double seconds) {
    if (!w || !screen) return;
    if (seconds<=0) { screen->removeFromViewport(*w); return; }
    leaving.push_back({w,seconds});
}
bool Chobi::next() {
    if (inputLock>0) return true;                               // LockInput (0x144D70BD0)
    for (auto& r:runs) if (r.waitMovie) {
        r.waitMovie=false;
        r.wait=0;
        if (vm->trace) vm->trace("chobi skill movie skipped");
        return true;
    }
    if (growthDialog) {
        screen->removeFromViewport(*growthDialog);
        growthDialog=nullptr;
        fade(growth,"RenderOpacity",0,growthFade);
        growthLeft=growthFade;
        if (vm->trace) vm->trace("chobi growth ok");
        return true;
    }
    for (auto& r:runs) if (r.waitingGlass) {
        r.waitingGlass=false;
        r.resultIndex=r.glassChoices.empty() ? 0 : r.glassChoices[std::size_t(r.glassChoice)];
        if (glassHover) glassHover(-1);
        if (vm->trace) vm->trace("chobi glass chosen "+std::to_string(r.resultIndex));
        r.glassChoices.clear();
        return true;
    }
    for (auto& r:runs) if (!r.choices.empty()) {
        if (r.choiceWidget) {
            r.choice=choiceIndex(r,r.choice);
            bool focused=false;
            for (auto* b:r.choiceButtons) focused|=b && b==screen->navCurrent;
            if (focused && !screen->viewport.empty() && screen->viewport.back().second==r.choiceWidget)
                screen->accept();           // OnPressed of the chosen UINav component (widget BP)
            closeChoiceWidget(r);
            r.resultIndex=r.choice+1;
            if (vm->trace) {
                vm->trace("choice decided "+std::to_string(r.resultIndex));
                vm->trace("chobi choice "+std::to_string(r.resultIndex));
            }
        } else {
            r.resultIndex=r.choice+1;
            if (vm->trace) {
                vm->trace("choice decided "+std::to_string(r.resultIndex));
                vm->trace("chobi choice "+std::to_string(r.resultIndex));
            }
        }
        r.choices.clear();
        r.waitInput=false;
        dialogue(nullptr);
        return true;
    }
    for (auto& r:runs) if (r.waitInput || r.waitReveal) {
        // During the reveal a key completes the text (OnRequestCompleteDialogueTextReveal).
        if (r.waitReveal) {
            Instance* d=dialogues();
            auto it=d->values.find("OnRequestCompleteDialogueTextReveal");
            if (it!=d->values.end()) { vm->broadcast(it->second); return true; }
        }
        r.waitInput=false;
        r.waitReveal=false;
        r.wait=0;
        if (r.waitWidget && screen) {
            screen->removeFromViewport(*r.waitWidget);
            r.waitWidget=nullptr;
            if (r.waitTutorial && vm->trace) vm->trace("chobi tutorial ok");
            r.waitTutorial=false;
            closeMemo(r);
        }
        if (itemGet) { screen->removeFromViewport(*itemGet); itemGet=nullptr; if (vm->trace) vm->trace("chobi item get confirmed"); }
        return true;
    }
    return false;
}
bool Chobi::sendEvent(const std::string& tag) {
    bool any=false;
    for (auto& r:runs) if (r.blocked && waitingFor==tag) { r.blocked=false; any=true; }
    if (any) {
        if (vm->trace) vm->trace("chobi event "+tag);
        waitingFor.clear();
    }
    return any;
}
Value Chobi::intArg(const char* key,std::int64_t value) {
    Value pair, map, args;
    pair.kind=args.kind=Kind::structure;
    map.kind=Kind::map;
    map.name="Ints";
    Value name;
    name.kind=Kind::name;
    name.s=key;
    pair.items={std::move(name),makeInt(value)};
    map.items.push_back(std::move(pair));
    args.type="CBS_ScriptArgs";
    args.items.push_back(std::move(map));
    return args;
}
bool Chobi::alive(const Instance* script) const {
    for (const auto* list:{&runs,&queued}) for (const auto& r:*list) if (r.action==script) return true;
    return false;
}
Instance* Chobi::start(int script,Value args,bool aside) {
    if (script<0) return nullptr;
    auto a=std::make_unique<Instance>();
    a->cls="CBS_ScriptRun";
    Run r;
    r.action=a.get();
    r.args=std::move(args);
    r.aside=aside;
    Frame root;
    root.root=true;                                 // pg
    root.commands=commandsOf(vm->objects.property(script,"Commands"));
    r.stack.push_back(root);
    if (vm->trace) vm->trace("chobi run "+vm->objects.all[std::size_t(script)].name+" commands "+std::to_string(root.commands.size()));
    queued.push_back(r);
    actions.push_back(std::move(a));
    return queued.back().action;
}
}