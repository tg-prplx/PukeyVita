// UINav navigation and component delegate bindings (R022). UINavigation is a native plugin;
// this reproduces its visible behaviour: components are navigated in tree order, the current
// one uses the button's Hovered style and TextNavigatedColor, accept fires OnPressed,
// OnReleased and OnClicked. Blueprint handlers come from the class's ComponentDelegateBinding.
#include "core/umg.hpp"
#include "core/audio.hpp"
#include <algorithm>
#include <cmath>
#include <functional>

namespace pv::ui {
using namespace pv::io;
namespace {
bool isComponent(pv::vm::Machine& m,const Objects& o,const Widget& w) {
    if (w.native!="UserWidget") return false;
    const std::string nc=m.nativeClass(w.classObject);
    return nc=="UINavComponent" || o.isA(nc,"UINavComponent");
}
// Components over a "?", a bottle or "View Hand": they are reached by direction only.
bool isProxy(const Widget& w,const Objects& o) { return w.name(o).rfind("HelpNav",0)==0 || w.values.count("@proxy"); }
}
void Screen::bindComponents(Widget& w) {
    if (!w.tree) return;
    for (int cls=w.classObject,k=0;cls>=0 && k<16;cls=machine ? machine->super(cls) : -1,++k) {
        const Value* objects=o.property(cls,"DynamicBindingObjects");
        if (!objects) continue;
        for (auto& b:objects->items) {
            if (b.object<0) continue;
            const Value* list=o.property(b.object,"ComponentDelegateBindings");
            if (!list) continue;
            for (auto& e:list->items) {
                const Value* component=e.field("ComponentPropertyName");
                const Value* delegate=e.field("DelegatePropertyName");
                const Value* function=e.field("FunctionNameToBind");
                if (!component || !delegate || !function) continue;
                Widget* target=find(*w.tree,component->s);
                if (!target) continue;
                Value& d=target->values[delegate->s];
                d.name=delegate->s;
                d.kind=Kind::inlineMulticast;
                Value bound;
                bound.kind=Kind::delegate;
                bound.instance=&w;
                bound.s=function->s;
                d.items.push_back(bound);
            }
        }
    }
}
std::vector<Widget*> Screen::navComponents(Widget& root) {
    std::vector<Widget*> out;
    if (!machine) return out;
    std::function<void(Widget&)> walk=[&](Widget& w) {
        const Value* vis=get(w,"Visibility");
        const auto v=vis ? vm::integer(*vis) : 0;
        if (v==1 || v==2) return;                              // collapsed, hidden
        const Value* enabled=get(w,"bIsEnabled");
        if (enabled && enabled->kind!=Kind::unknown && !vm::truth(*enabled)) return;
        if (&w!=&root && isComponent(*machine,o,w)) {
            if (w.values.count("@noNav")) return;              // closed for now (cards still to give up)
            if (v==3) return;                                   // pg: HitTestInvisible (WB_Choise DisablePressRight); SelfHitTestInvisible (4) stays navigable (WB_ChoiseHandItem_Right "Start Battle")
            out.push_back(&w); return;
        }
        if (w.tree) walk(*w.tree);
        if (w.native=="WidgetSwitcher") {
            if (w.activeIndex>=0 && std::size_t(w.activeIndex)<w.children.size()) walk(*w.children[std::size_t(w.activeIndex)]);
            return;
        }
        for (auto& c:w.children) walk(*c);
    };
    walk(root);
    return out;
}
namespace {
void put(Widget& w,const char* n,const Value& v) { Value& d=w.values[n]; vm::assign(d,v); d.name=n; w.touch(); }
// BCS_ButtonGuideGlyph strings in UTF-8: Keyboard, Xbox, PlayStation, Switch
// (EBCS_ButtonGuideDeviceFamily 0..3).
const std::string glyphs[6][4]={
    {"\xE2\x90\xAF","\xE2\x87\xBB","\xE2\x87\xA8","\xE2\x87\xBE"},   // Menu: U+242F U+21FB U+21E8 U+21FE
    {"\xE2\x90\xAE","\xE2\x87\x93","\xE2\x87\xA3","\xE2\x87\x92"},   // Confirm: U+242E U+21D3 U+21E3 U+21D2
    {"\xE2\x90\xA4","\xE2\x87\x8E","\xE2\x87\x8E","\xE2\x87\x8E"},   // Select: U+2424 / U+21CE
    {"\xEF\xBC\xA5","\xE2\x87\x93","\xE2\x87\xA3","\xE2\x87\x92"},   // Interact: U+FF25 / U+21D3 U+21E3 U+21D2
    {"\xEF\xBC\xB7\xEF\xBC\xA1\xEF\xBC\xB3\xEF\xBC\xA4","\xE2\x87\xB1","\xE2\x87\xB1","\xE2\x87\xB1"},   // Move: U+FF37 FF21 FF33 FF24 / U+21F1
    {"","","",""}                                                   // Back: empty
};
}
namespace {
// Look of a component: NavButton style Normal <- Hovered while navigated, NavText colour.
void navLook(Screen& screen,pv::vm::Machine& m,Widget& c,bool on) {
    Widget* button=c.tree ? screen.find(*c.tree,"NavButton") : nullptr;
    Widget* text=c.tree ? screen.find(*c.tree,"NavText") : nullptr;
    if (button) {
        auto saved=button->values.find("@NormalStyle");
        const Value* style=screen.get(*button,"WidgetStyle");
        if (on && style) {
            if (saved==button->values.end()) button->values["@NormalStyle"]=*style;
            button->touch();
            Value s=*style;
            const Value* hovered=style->field("Hovered");
            if (hovered) if (Value* normal=vm::member(s,"Normal")) { vm::assign(*normal,*hovered); normal->name="Normal"; }
            put(*button,"WidgetStyle",s);
        } else if (!on && saved!=button->values.end()) {
            Value s=saved->second;
            button->values.erase(saved);
            put(*button,"WidgetStyle",s);
        }
    }
    const Value* useColor=screen.get(c,"bUseTextColor");
    if (text && useColor && vm::truth(*useColor))
        if (const Value* color=screen.get(c,on ? "TextNavigatedColor" : "TextDefaultColor")) put(*text,"ColorAndOpacity",*color);
    m.event(&c,on ? "OnNavigatedTo" : "OnNavigatedFrom");
    auto d=c.values.find(on ? "OnNavigatedToEvent" : "OnNavigatedFromEvent");
    if (d!=c.values.end()) m.broadcast(d->second);
}
bool navSelect(Screen& screen,pv::vm::Machine& m,const std::vector<Widget*>& list,Widget* next) {
    if (!next || next==screen.navCurrent) return true;
    bool stillThere=false;
    for (auto* c:list) stillThere|=c==screen.navCurrent;
    if (screen.navCurrent && stillThere) {
        navLook(screen,m,*screen.navCurrent,false);
        pv::audio::uiSound(m,screen.get(*next,"NavigatedSlateSound"));
    }
    // Back from a window over this one: what was navigated under it is still lit.
    for (auto* c:list) if (c!=next && c!=screen.navCurrent && c->tree)
        if (const Widget* button=screen.find(*c->tree,"NavButton"); button && button->values.count("@NormalStyle")) navLook(screen,m,*c,false);
    screen.navCurrent=next;
    if (!screen.viewport.empty()) screen.viewport.back().second->values["@focus"]=vm::makeObject(next);
    navLook(screen,m,*next,true);
    // BCS_DifficultySelectDialog: the navigated card is the selected difficulty.
    const std::string nc=m.nativeClass(next->classObject);
    if (nc=="BCS_DifficultyCard" && !screen.viewport.empty()) {
        Widget& top=*screen.viewport.back().second;
        const Value* d=screen.get(*next,"Difficulty");
        Value& sel=top.values["SelectedDifficulty"];
        sel=vm::makeInt(d ? vm::integer(*d) : 0);
        sel.name="SelectedDifficulty";
        top.touch();
        screen.difficultyRefresh(top);
    }
    return true;
}
}
bool Screen::navigate(int step) {
    if (viewport.empty() || !machine) return false;
    Widget& top=*viewport.back().second;
    auto list=navComponents(top);
    if (list.empty()) { navCurrent=nullptr; top.values.erase("@focus"); return false; }
    // The proxies of the "?" buttons are reached by direction only (navigate2D); the list order
    // keeps to the choices themselves.
    for (auto* c:list) if (!step && c==navCurrent) return true;
    list.erase(std::remove_if(list.begin(),list.end(),[&](Widget* c) { return isProxy(*c,o); }),list.end());
    if (list.empty()) { navCurrent=nullptr; return false; }
    // A confirm window starts without a selection: the first direction chooses.
    if (!step && viewport.back().second->values.count("@request"))
        if (const Value* none=get(*viewport.back().second,"bStartWithoutSelection"); none && vm::truth(*none)) { navCurrent=nullptr; return false; }
    std::size_t at=list.size();
    for (std::size_t k=0;k<list.size();++k) if (list[k]==navCurrent) at=k;
    Widget* next;
    if (at==list.size()) {
        // The window keeps its focus while another one lies over it.
        const auto kept=top.values.find("@focus");
        const auto it=kept==top.values.end() ? list.end() : std::find(list.begin(),list.end(),kept->second.instance);
        next=it==list.end() ? list.front() : *it;
    } else {
        const long long n=static_cast<long long>(list.size());
        const long long i=((static_cast<long long>(at)+step)%n+n)%n;
        next=list[std::size_t(i)];
    }
    return navSelect(*this,*machine,list,next);
}
bool Screen::navigateTo(Widget* target) {
    if (!target || !machine || viewport.empty()) return false;
    auto list=navComponents(*viewport.back().second);
    bool found=false;
    for (auto* c:list) found|=c==target;
    if (!found) return false;
    return navSelect(*this,*machine,list,target);
}
// 2D navigation by the laid-out rectangles of the UINav components (the pad gives a
// direction, not a list index). Screens such as the language grid are rows and columns.
bool navigate2D(Screen& sc,int dx,int dy,bool proxies) {
    if (sc.viewport.empty() || !sc.machine) return false;
    auto list=sc.navComponents(*sc.viewport.back().second);
    if (!proxies) list.erase(std::remove_if(list.begin(),list.end(),[&](Widget* c) {
        return c!=sc.navCurrent && isProxy(*c,sc.machine->objects); }),list.end());
    if (list.empty()) { sc.navCurrent=nullptr; return false; }
    Widget* cur=sc.navCurrent;
    bool found=false, anyRect=false;
    for (Widget* w:list) {
        found|=w==cur;
        if (w && w->rect.w>0 && w->rect.h>0) anyRect=true;
    }
    if (!cur || !found) return sc.navigateTo(list.front());
    // Layout has not run yet (headless tests before the first render): fall back to tree order.
    if (!anyRect || cur->rect.w<=0 || cur->rect.h<=0) return sc.navigate(dy ? dy : dx);
    const float cx=cur->rect.x+cur->rect.w*0.5f, cy=cur->rect.y+cur->rect.h*0.5f;
    Widget* best=nullptr;
    double bestScore=1e30;
    for (Widget* w:list) {
        if (!w || w==cur) continue;
        const float wx=w->rect.x+w->rect.w*0.5f, wy=w->rect.y+w->rect.h*0.5f;
        if (dx) {
            const double along=(wx-cx)*dx;
            if (along<=0.5) continue;
            const double across=std::fabs(double(wy-cy));
            // Horizontal moves stay on the current row (a grid column does not jump to a
            // footer button that happens to be slightly to the right).
            if (across>0.75*double(std::max(cur->rect.h,w->rect.h))+8.0) continue;
            const double score=across*4.0+along;
            if (score<bestScore) { bestScore=score; best=w; }
        } else if (dy) {
            const double along=(wy-cy)*dy;
            if (along<=0.5) continue;
            const double across=std::fabs(double(wx-cx));
            const bool overlap=std::min(cur->rect.x+cur->rect.w,w->rect.x+w->rect.w)>
                               std::max(cur->rect.x,w->rect.x);
            // Prefer the column whose horizontal span overlaps the current widget.
            const double score=overlap ? along+across*0.1 : 1e6+across*3.0+along;
            if (score<bestScore) { bestScore=score; best=w; }
        }
    }
    if (!best) return false;
    return sc.navigateTo(best);
}
// BCS_ButtonGuideGlyph.RefreshGlyph: the target device family is Keyboard (0) on a PC
// without a gamepad (x64 0x144E4A650 returns Keyboard when the last input device is a
// keyboard/mouse); the reference shots show the ESC keycap, not the gamepad Options glyph.
// On PS Vita the family is PlayStation (2): Cross/Circle/Options glyphs of the PS pad.
// An empty glyph hides the widget.
void Screen::refreshGlyph(Widget& w) {
    if (w.cls!="BCS_ButtonGuideGlyph" && !o.isA(w.cls,"BCS_ButtonGuideGlyph")) return;
#ifdef __vita__
    const int family=2;
#else
    const int family=0;
#endif
    const Value* a=get(w,"Action");
    const std::int64_t action=a ? vm::integer(*a) : 0;
    std::string glyph;
    if (action>=0 && action<6) glyph=glyphs[action][family];
    put(w,"Text",vm::makeString(glyph));
    if (glyph.empty()) put(w,"Visibility",vm::makeInt(1));
}
void Screen::bacchusPreConstruct(Widget& w,const std::string& nc) {
    if (w.tree) {
        std::function<void(Widget&)> walk=[&](Widget& x) {
            refreshGlyph(x);
            if (x.tree) walk(*x.tree);
            for (auto& c:x.children) walk(*c);
        };
        walk(*w.tree);
    }
    if (nc=="BCS_SkipButton" && w.tree) {
        // BCS_SkipButton native widget setup (x64 0x144E5AFF0..0x144E5B39D): with InputMode
        // Skip (0) the LabelText gets FText::FromStringTable("DA_LocalizeTextData_UI",
        // "SYS_05BTN_EVT_000"); the cooked asset stores only the Japanese placeholder "スキップ".
        const Value* mode=get(w,"InputMode");
        if (!mode || mode->kind==Kind::unknown || vm::integer(*mode)==0) {
            if (Widget* label=find(*w.tree,"LabelText")) {
                Value t;
                t.kind=Kind::text;
                t.type="DA_LocalizeTextData_UI";
                t.s="SYS_05BTN_EVT_000";
                put(*label,"Text",t);
                if (machine && machine->trace) machine->trace("skip button text "+this->text(t));
            }
        }
        if (!w.values.count("@skipAvailable")) w.values["@skipAvailable"]=vm::makeBool(true);
        if (!w.values.count("@skipPressed")) w.values["@skipPressed"]=vm::makeBool(false);
    }
    if (nc!="BCS_DifficultyCard" || !w.tree) return;
    if (Widget* t=find(*w.tree,"Text_Title")) if (const Value* v=get(w,"TitleText")) put(*t,"Text",*v);
    if (Widget* t=find(*w.tree,"Text_Description")) if (const Value* v=get(w,"DescriptionText")) put(*t,"Text",*v);
}
// Look of the difficulty cards (the native defaults of BCS_DifficultyCard are not in the
// cooked data: colours and opacity are assumed).
void Screen::difficultyRefresh(Widget& dialog) {
    if (!dialog.tree) return;
    const Value* s=get(dialog,"SelectedDifficulty");
    const std::int64_t selected=s ? vm::integer(*s) : 0;
    for (const char* name:{"Card_Normal","Card_Hard"}) {
        Widget* card=find(*dialog.tree,name);
        if (!card || !card->tree) continue;
        const Value* d=get(*card,"Difficulty");
        const bool on=(d ? vm::integer(*d) : 0)==selected;
        if (Widget* check=find(*card->tree,"Image_Check")) put(*check,"Visibility",vm::makeInt(on ? 3 : 2));
        if (Widget* content=find(*card->tree,"CardContent")) put(*content,"RenderOpacity",vm::makeFloat(on ? 1.0 : 0.55));
        if (Widget* band=find(*card->tree,"Image_Band")) {
            Value c;
            c.kind=Kind::structure;
            c.type="LinearColor";
            const double k=on ? 1.0 : 0.45;
            for (auto [n,v]:{std::pair<const char*,double>{"R",k},{"G",k},{"B",k},{"A",1.0}}) {
                Value f=vm::makeFloat(v);
                f.name=n;
                c.items.push_back(f);
            }
            put(*band,"ColorAndOpacity",c);
        }
    }
}
// BCS_SettingConfirmDialog: YesButton and NoButton answer the dialog (native bindings).
// The difficulty dialog reports to the menu that opened it (OnDifficultySelected).
bool Screen::bacchusAccept(Widget& top,Widget& current) {
    if (top.values.count("@choices")) {
        const auto index=current.values.find("@choice");
        return index!=current.values.end() && closeDialog(true,int(vm::integer(index->second)));
    }
    const std::string nc=machine->nativeClass(top.classObject);
    if (nc!="BCS_DifficultySelectDialog" && !o.isA(nc,"BCS_SettingConfirmDialog")) return false;
    if (!top.tree) return false;
    const bool yes=find(*top.tree,"YesButton")==&current;
    if (!yes && find(*top.tree,"NoButton")!=&current && find(*top.tree,"BackButton")!=&current) return false;
    return closeDialog(yes);
}
Widget* Screen::openDialog(Instance* owner,const Value& cls,int zOrder) {
    const int object=machine ? machine->resolve(cls) : -1;
    Widget* w=object>=0 ? createWidget(object) : nullptr;
    if (!w) return nullptr;
    w->values["@owner"]=vm::makeObject(owner);
    w->values["@returnTo"]=vm::makeObject(navCurrent);
    addToViewport(*w,zOrder);
    return w;
}
// The answer goes to OnConfirmDialogResult(RequestId, bConfirmed) of the menu (x64 0x144E3B0A0).
Widget* Screen::openConfirm(Instance* owner,const Value& cls,const Value& message,const Value& request,int zOrder) {
    Widget* w=openDialog(owner,cls,zOrder);
    if (!w) return nullptr;
    w->values["@request"]=request;
    if (Widget* text=find(*w,"MessageText")) put(*text,"Text",message);
    return w;
}
void Screen::dimBehindChoice(Widget& menu,bool on) {
    if (Widget* dim=find(menu,"ChoiceDialogDim")) put(*dim,"Visibility",vm::makeInt(on ? 3 : 1));
}
bool Screen::closeDialog(bool yes,int choice) {
    if (viewport.empty() || !machine) return false;
    Widget& top=*viewport.back().second;
    const auto owner=top.values.find("@owner");
    if (owner==top.values.end()) return false;
    Instance* menu=owner->second.instance;
    const std::string nc=machine->nativeClass(top.classObject);
    const Value* s=get(top,"SelectedDifficulty");
    const std::int64_t difficulty=s ? vm::integer(*s) : 0;
    navCurrent=nullptr;
    removeFromViewport(top);
    if (const auto back=top.values.find("@returnTo"); back!=top.values.end())
        if (Widget* w=dynamic_cast<Widget*>(back->second.instance)) navigateTo(w);
    auto closed=top.values.find("OnClosed");
    if (closed!=top.values.end()) machine->broadcast(closed->second);
    if (machine->trace) machine->trace("menu dialog "+top.cls+(yes ? " yes" : " no"));
    if (!menu) {
        const auto request=top.values.find("@request");
        if (request==top.values.end()) return true;
        const auto& answer=request->second.s=="settings" ? settingsAnswered : scriptAnswered;
        if (answer) answer(yes);
        return true;
    }
    if (top.values.count("@choices")) {
        if (Widget* w=dynamic_cast<Widget*>(menu)) dimBehindChoice(*w,false);
        machine->event(menu,"OnChoiceDialogResult",{top.values["@request"],vm::makeInt(choice)});
    }
    else if (nc=="BCS_DifficultySelectDialog") { if (yes) machine->event(menu,"OnDifficultySelected",{vm::makeInt(difficulty)}); }
    else if (const auto request=top.values.find("@request"); request!=top.values.end()) {
        const bool handled=machine->event(menu,"OnConfirmDialogResult",{request->second,vm::makeBool(yes)});
        Widget* w=dynamic_cast<Widget*>(menu);
        if (!handled && answered && w) answered(*w,request->second.s,yes);
    }
    return true;
}

// BCS_ChoiceListWidget.SetChoices (WB_ChoiseSimple): one ChoiceButtonClass UINavComponent per choice in
// ChoicePanel, its text in ComponentText; with a HelpKind other than None (6) a HelpButtonClass widget
// sits next to it in a row. Native defaults (constructor 0x144E4C110): ChoiceSpacing 16,
// ChoiceHorizontalAlignment Center (2): every row is a VerticalBoxSlot with that top padding.
bool Screen::fillChoices(Widget& list,const std::vector<Value>& texts,const std::vector<int>& help,std::vector<Widget*>& buttons) {
    buttons.clear();
    Widget* panel=find(list,"ChoicePanel");
    const Value* buttonValue=get(list,"ChoiceButtonClass");
    const int buttonClass=buttonValue ? machine->resolve(*buttonValue) : -1;
    if (!panel || buttonClass<0) return false;
    const Value* helpValue=get(list,"HelpButtonClass");
    const int helpClass=helpValue ? machine->resolve(*helpValue) : -1;
    const Value* spacingValue=get(list,"ChoiceSpacing");
    const double spacing=spacingValue && spacingValue->kind!=Kind::unknown ? vm::number(*spacingValue) : 16.0;
    const Value* alignValue=get(list,"ChoiceHorizontalAlignment");
    const std::int64_t align=alignValue && alignValue->kind!=Kind::unknown ? vm::integer(*alignValue) : 2;
    auto slotAlign=[](Widget* child,const char* name,std::int64_t v) {
        if (!child) return;
        Value& slot=child->slotInstance.values[name];
        slot=vm::makeInt(v);
        slot.name=name;
    };
    auto rowSlot=[&](Widget* child) {
        if (!child) return;
        slotAlign(child,"HorizontalAlignment",align);
        Value pad;
        pad.kind=Kind::structure;
        pad.type="Margin";
        pad.name="Padding";
        for (auto [n,m]:{std::pair<const char*,double>{"Left",0.0},{"Top",spacing},{"Right",0.0},{"Bottom",0.0}}) {
            Value f=vm::makeFloat(m);
            f.name=n;
            pad.items.push_back(std::move(f));
        }
        child->slotInstance.values["Padding"]=std::move(pad);
    };
    for (std::size_t i=0;i<texts.size();++i) {
        const int helpKind=i<help.size() ? help[i] : 6;
        Widget* row=nullptr;
        if (helpKind!=6 && helpClass>=0) {
            row=createNative("HorizontalBox");
            if (row && !adopt(*panel,*row,"VerticalBoxSlot")) row=nullptr;
            rowSlot(row);
        }
        Widget* button=createWidget(buttonClass);
        if (!button) return false;
        Value text=texts[i];
        text.name="ComponentText";
        button->values["ComponentText"]=text;
        if (Widget* label=find(*button,"NavText")) { text.name="Text"; label->values["Text"]=text; }
        Widget* added=adopt(row ? *row : *panel,*button,row ? "HorizontalBoxSlot" : "VerticalBoxSlot");
        if (!added) return false;
        if (row) slotAlign(added,"VerticalAlignment",2);
        else rowSlot(added);
        buttons.push_back(added);
        Widget* mark=row ? createWidget(helpClass) : nullptr;
        if (!mark) continue;
        Value kind;
        kind.kind=Kind::byte;
        kind.i=helpKind;
        kind.name="HelpKind";
        mark->values["HelpKind"]=kind;
        mark->values["@helpKind"]=vm::makeInt(helpKind);
        slotAlign(adopt(*row,*mark,"HorizontalBoxSlot"),"VerticalAlignment",2);
    }
    return true;
}
bool Screen::accept() {
    if (!navCurrent || !machine) return false;
    Widget* c=navCurrent;
    const Widget* pressed=c->tree ? find(*c->tree,"NavButton") : nullptr;
    if (const Value* style=pressed ? get(*pressed,"WidgetStyle") : nullptr)
        for (const char* name:{"PressedSlateSound","ClickedSlateSound"}) pv::audio::uiSound(*machine,style->field(name));
    if (!viewport.empty() && bacchusAccept(*viewport.back().second,*c)) return true;
    for (const char* name:{"OnPressed","OnReleased","OnClicked"}) {
        auto d=c->values.find(name);
        if (d!=c->values.end()) machine->broadcast(d->second);
    }
    // The press reaches the component through its own NavButton (a Button): Blueprints of
    // components bind its OnPressed / OnReleased / OnClicked (R024, WB_ChoiseHandItem_Right).
    if (Widget* button=c->tree ? find(*c->tree,"NavButton") : nullptr)
        for (const char* name:{"OnPressed","OnReleased","OnClicked"}) {
            auto d=button->values.find(name);
            if (d!=button->values.end()) machine->broadcast(d->second);
        }
    return true;
}
}
