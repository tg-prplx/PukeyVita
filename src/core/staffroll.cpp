#include "core/staffroll.hpp"
#include "core/audio.hpp"
#include <algorithm>
#include <cmath>
#include <set>

namespace pv::game {
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
using pv::vm::makeBool;
using pv::vm::makeFloat;
using pv::vm::makeInt;
using pv::vm::makeString;
using pv::vm::number;
namespace {
Value named(Value v,const char* name) { v.name=name; return v; }
void put(Widget& w,const char* name,Value v) { v.name=name; w.values[name]=std::move(v); w.touch(); }
Value structure(const char* name,std::vector<Value> items) {
    Value v;
    v.kind=Kind::structure;
    v.name=name;
    v.items=std::move(items);
    return v;
}
Value vector2(const char* name,double x,double y) {
    return structure(name,{named(makeFloat(x),"X"),named(makeFloat(y),"Y")});
}
// Slot of a canvas: anchored at the top left, positioned by its alignment point.
Value anchor(double x,double y,double w,double h,double alignX) {
    return structure("LayoutData",{
        structure("Offsets",{named(makeFloat(x),"Left"),named(makeFloat(y),"Top"),named(makeFloat(w),"Right"),named(makeFloat(h),"Bottom")}),
        structure("Anchors",{vector2("Minimum",0,0),vector2("Maximum",0,0)}),
        vector2("Alignment",alignX,0)});
}
Value stretch() {
    return structure("LayoutData",{
        structure("Offsets",{named(makeFloat(0),"Left"),named(makeFloat(0),"Top"),named(makeFloat(0),"Right"),named(makeFloat(0),"Bottom")}),
        structure("Anchors",{vector2("Minimum",0,0),vector2("Maximum",1,1)}),
        vector2("Alignment",0,0)});
}
Value color(const char* name,double r,double g,double b,double a) {
    return structure(name,{named(makeFloat(r),"R"),named(makeFloat(g),"G"),named(makeFloat(b),"B"),named(makeFloat(a),"A")});
}
double field(const Value* v,const char* name,double otherwise) {
    const Value* f=v ? v->field(name) : nullptr;
    return f && f->kind!=Kind::unknown ? number(*f) : otherwise;
}
}
void StaffRoll::attach(pv::vm::Machine& m,pv::ui::Screen& s) { vm=&m; screen=&s; }
bool StaffRoll::dialogOpen() const {
    return dialog && screen && !screen->viewport.empty() && screen->viewport.back().second==dialog;
}
// The rows of the table: a centred heading, a role with a name, a name of the section above, a gap.
// Column gap, colours of roles and the limit of gaps keep the native defaults, which are not
// stored in the assets (R078-EYE).
bool StaffRoll::load(int object) {
    content.clear();
    pool.clear();
    total=0;
    if (object<0) return false;
    auto prop=[&](const char* name) { return vm->objects.property(object,name); };
    auto num=[&](const char* name,double otherwise) { const Value* v=prop(name); return v && v->kind!=Kind::unknown ? number(*v) : otherwise; };
    const Value* face=prop("FontObject");
    font=face ? *face : Value{};
    const double spacing=num("LineSpacing",10), blank=num("BlankRowHeight",32);
    const int blanks=int(num("MaxConsecutiveBlankRows",2));
    columnGap=num("ColumnGap",40);
    speed=num("ScrollSpeed",245);
    hold=num("EndHoldSeconds",0);
    delay=num("StartDelaySeconds",0);
    const Value* skip=prop("bAllowSkip");
    skippable=!skip || pv::vm::truth(*skip);
    const Value white=color("Color",1,1,1,1), muted=color("Color",0.8,0.75,0.7,1);
    auto style=[&](const Value* v,double size,const Value& tint) {
        Style s{field(v,"FontSize",size),tint};
        if (const Value* c=v ? v->field("Color") : nullptr; c && c->kind==Kind::structure) s.color=*c;
        return s;
    };
    const Style heading=style(prop("HeadingStyle"),44,white), role=style(prop("RoleStyle"),26,muted), name=style(prop("NameStyle"),32,white);
    const Value* overrides=prop("CenterOverrides");
    std::set<std::string> nameOnly;
    if (const Value* sections=prop("NameOnlySections")) for (auto& s:sections->items) nameOnly.insert(s.s);
    const Value* tableRef=prop("RowsTable");
    const int table=tableRef ? vm->resolve(*tableRef) : -1;
    const Value* rows=table>=0 ? vm->objects.property(table,"@Rows") : nullptr;
    if (!rows || rows->items.empty()) return false;
    auto text=[](const Value& row,const char* key) { const Value* v=row.field(key); return v ? v->s : std::string(); };
    bool plainNames=false;
    int gap=0;
    for (const Value& row:rows->items) {
        const std::string left=text(row,"Left"), center=text(row,"Center"), right=text(row,"Right");
        if (left.empty() && center.empty() && right.empty()) {
            if (++gap<=blanks) total+=blank;
            continue;
        }
        gap=0;
        Line line;
        double height=0;
        if (!center.empty()) {
            const Value* special=nullptr;
            if (overrides) for (auto& o:overrides->items) if (text(o,"Text")==center) special=&o;
            plainNames=nameOnly.count(center)!=0;
            total+=field(special,"ExtraSpaceAbove",0);
            const Value* useImage=special ? special->field("bUseImage") : nullptr;
            if (useImage && pv::vm::truth(*useImage)) {
                const Value* image=special->field("Image");
                const Value* size=special->field("ImageSize");
                line.image=image ? vm->resolve(*image) : -1;
                line.imageW=field(size,"X",0);
                line.imageH=field(size,"Y",0);
                height=line.imageH;
            } else {
                const Style s=special ? style(special->field("Style"),heading.size,white) : heading;
                line.cells.push_back({center,s,0});
                height=s.size;
            }
            line.y=total;
            total+=field(special,"ExtraSpaceBelow",0);
        } else {
            line.y=total;
            if (plainNames && (left.empty() || right.empty())) line.cells.push_back({left.empty() ? right : left,name,0});
            else {
                if (!left.empty()) line.cells.push_back({left,role,-1});
                if (!right.empty()) line.cells.push_back({right,name,1});
            }
            for (auto& c:line.cells) height=std::max(height,c.style.size);
        }
        line.height=height*1.4+spacing;                // line height of the font, about 1.4 of its size
        total+=line.height;
        content.push_back(std::move(line));
    }
    return !content.empty();
}
Widget* StaffRoll::take(int line,bool image) {
    for (auto& s:pool) if (s.line<0 && s.image==image) { s.line=line; put(*s.widget,"Visibility",makeInt(3)); return s.widget; }
    Widget* w=screen->createNative(image ? "Image" : "TextBlock");
    if (!w) return nullptr;
    w=screen->adopt(*lines,*w,"CanvasPanelSlot");
    if (!w) return nullptr;
    put(*w,"Visibility",makeInt(3));
    pool.push_back({w,line,image});
    return w;
}
// Moves the canvas and hands the widgets of lines that left the view to the lines entering it.
void StaffRoll::place() {
    if (!lines) return;
    const double top=viewHeight-position;             // the first line enters from below
    put(*lines,"RenderTransform",structure("RenderTransform",{vector2("Translation",0,top)}));
    auto seen=[&](const Line& l) { return top+l.y<viewHeight+40 && top+l.y+l.height>-40; };
    bool changed=false;
    for (auto& s:pool) if (s.line>=0 && !seen(content[std::size_t(s.line)])) {
        s.line=-1;
        put(*s.widget,"Visibility",makeInt(1));
        changed=true;
    }
    auto from=std::lower_bound(content.begin(),content.end(),-top-400,[](const Line& l,double y) { return l.y<y; });
    for (auto it=from;it!=content.end() && top+it->y<viewHeight+40;++it) {
        const int index=int(it-content.begin());
        if (!seen(*it) || std::any_of(pool.begin(),pool.end(),[&](const Slot& s) { return s.line==index; })) continue;
        changed=true;
        const double middle=viewWidth/2;
        if (it->image>=0) if (Widget* w=take(index,true)) {
            Value texture;
            texture.kind=Kind::object;
            texture.object=it->image;
            put(*w,"Brush",structure("Brush",{vector2("ImageSize",it->imageW,it->imageH),named(texture,"ResourceObject")}));
            w->slotInstance.values["LayoutData"]=anchor(middle,it->y,it->imageW,it->imageH,0.5);
        }
        for (auto& c:it->cells) if (Widget* w=take(index,false)) {
            put(*w,"Text",makeString(c.text));
            put(*w,"Font",structure("Font",{named(font,"FontObject"),named(makeString("Default"),"TypefaceFontName"),named(makeFloat(c.style.size),"Size")}));
            put(*w,"ColorAndOpacity",structure("ColorAndOpacity",{named(c.style.color,"SpecifiedColor")}));
            w->slotInstance.values["bAutoSize"]=named(makeBool(true),"bAutoSize");
            w->slotInstance.values["LayoutData"]=anchor(middle+c.align*columnGap/2,it->y+(it->height-c.style.size*1.4)/2,0,0,
                                                        c.align<0 ? 1.0 : c.align>0 ? 0.0 : 0.5);
        }
    }
    if (changed) screen->touchLayout();
}
bool StaffRoll::play(int object,double fadeSeconds,bool keepOnEnd) {
    reset();
    if (!load(object)) return false;
    const Value* length=vm->objects.property(object,"TargetDurationSeconds");
    viewWidth=1920;
    viewHeight=1080;
    if (length && number(*length)>0) speed=(total+viewHeight)/number(*length);
    Widget* root=screen->createNative("CanvasPanel");
    Widget* back=screen->createNative("Image");
    Widget* canvas=screen->createNative("CanvasPanel");
    if (!root || !back || !canvas) return false;
    overlay=root;
    const Value* tint=vm->objects.property(object,"BackgroundColor");
    const Value* picture=vm->objects.property(object,"Background");
    const int texture=picture ? vm->resolve(*picture) : -1;
    back=screen->adopt(*root,*back,"CanvasPanelSlot");
    back->slotInstance.values["LayoutData"]=stretch();
    if (texture>=0) {
        Value t;
        t.kind=Kind::object;
        t.object=texture;
        put(*back,"Brush",structure("Brush",{vector2("ImageSize",1920,1080),named(t,"ResourceObject")}));
    } else put(*back,"ColorAndOpacity",tint && tint->kind==Kind::structure ? *tint : color("ColorAndOpacity",0,0,0,1));
    lines=screen->adopt(*root,*canvas,"CanvasPanelSlot");
    lines->slotInstance.values["LayoutData"]=stretch();
    const Value* music=vm->objects.property(object,"SkipBGMFadeSeconds");
    musicFade=music && music->kind!=Kind::unknown ? number(*music) : 1;
    const Value* skipClass=vm->objects.property(object,"SkipButtonClass");
    if (const int cls=skipClass && skippable ? vm->resolve(*skipClass) : -1; cls>=0) if (Widget* w=screen->createWidget(cls)) {
        button=true;
        const Value* offset=vm->objects.property(object,"SkipButtonOffset");
        w=screen->adopt(*root,*w,"CanvasPanelSlot");
        w->slotInstance.values["bAutoSize"]=named(makeBool(true),"bAutoSize");
        w->slotInstance.values["LayoutData"]=structure("LayoutData",{
            structure("Offsets",{named(makeFloat(field(offset,"X",-60)),"Left"),named(makeFloat(field(offset,"Y",40)),"Top")}),
            structure("Anchors",{vector2("Minimum",1,0),vector2("Maximum",1,0)}),vector2("Alignment",1,0)});
    }
    keep=keepOnEnd;
    fadeLength=std::max(0.0,fadeSeconds);
    screen->addToViewport(*root,60);
    if (vm->trace) vm->trace("staff roll "+std::to_string(content.size())+" lines, "+std::to_string(int((total+viewHeight)/std::max(1.0,speed)))+" s");
    place();
    return true;
}
bool StaffRoll::open(Widget& window) {
    reset();
    const Value* data=screen->get(window,"RollData");
    Widget* area=screen->find(window,"RollArea");
    if (!area || !load(data ? vm->resolve(*data) : -1)) return false;
    Widget* canvas=screen->createNative("CanvasPanel");
    if (!canvas) return false;
    dialog=&window;
    lines=screen->adopt(*area,*canvas,"BorderSlot");
    lines->slotInstance.values["HorizontalAlignment"]=named(makeInt(0),"HorizontalAlignment");
    lines->slotInstance.values["VerticalAlignment"]=named(makeInt(0),"VerticalAlignment");
    viewWidth=1577;                                    // of RollArea; measured again after the layout
    viewHeight=664;
    if (vm->trace) vm->trace("credits "+std::to_string(content.size())+" lines");
    place();
    return true;
}
void StaffRoll::scroll(double units) {
    if (!dialog) return;
    position=std::max(0.0,std::min(total+viewHeight,position+units));
    place();
}
// 0x144D61190: the music of the event goes in SkipBGMFadeSeconds, with a skip (0x144D602D0) or at the
// end of a roll that has the button (0x144D5FDD0).
void StaffRoll::fadeMusic() {
    if (quiet || musicFade<=0) return;
    quiet=true;
    pv::audio::mixer().clearBgm(1,musicFade,{});
    if (vm->trace) vm->trace("staff roll: the music goes in "+std::to_string(musicFade)+" s");
}
void StaffRoll::skip() {
    if (!overlay || finished || !skippable) return;
    if (vm->trace) vm->trace("staff roll skipped");
    fadeMusic();
    position=std::max(position,total+viewHeight);
    hold=0;
}
void StaffRoll::tick(double dt) {
    if (dialog) {
        const bool shown=std::any_of(screen->viewport.begin(),screen->viewport.end(),[&](const auto& v) { return v.second==dialog; });
        if (!shown) { reset(); return; }
        if (Widget* area=lines ? lines->parent : nullptr; area && area->rect.w>0 && std::fabs(area->rect.w-viewWidth)>1) {
            viewWidth=area->rect.w;
            viewHeight=area->rect.h;
            for (auto& s:pool) if (s.line>=0) { s.line=-1; put(*s.widget,"Visibility",makeInt(1)); }
        }
        // A quarter of the speed of the ending: there is time to read (R078-EYE).
        position=std::min(total+viewHeight,position+speed*0.25*dt);
        if (Widget* bar=screen->find(*dialog,"ScrollBar")) put(*bar,"Value",makeFloat(1-position/(total+viewHeight)));
        place();
        return;
    }
    if (!overlay) return;
    if (!finished) {
        if (delay>0) { delay-=dt; return; }
        if (position<total+viewHeight) { position+=speed*dt; place(); return; }
        if (hold>0) { hold-=dt; return; }
        finished=true;                                  // the script goes on, the picture fades
        if (button) fadeMusic();
    }
    if (keep) return;
    fade+=dt;
    put(*overlay,"RenderOpacity",makeFloat(fadeLength>0 ? std::max(0.0,1-fade/fadeLength) : 0.0));
    if (fade>=fadeLength) reset();
}
void StaffRoll::reset() {
    if (overlay && screen) screen->removeFromViewport(*overlay);
    overlay=dialog=lines=nullptr;
    content.clear();
    pool.clear();
    position=hold=fade=total=delay=0;
    finished=keep=button=quiet=false;
}
}
