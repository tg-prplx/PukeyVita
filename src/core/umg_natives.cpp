// UMG natives for the Blueprint VM (R022): the setters and getters of UMG widgets write the
// widget's runtime values, which layout and drawing read before the cooked templates.
#include "core/umg.hpp"
#include "core/umg_pause.hpp"
#include "core/settings.hpp"
#include "core/gfx.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <functional>

namespace pv::ui {
using namespace pv::vm;
namespace {
Widget* widget(Call& c) { return dynamic_cast<Widget*>(c.self); }
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
bool layoutAffecting(const char* name) {
    static const char* const paintOnly[]={"RenderTransform","RenderOpacity","ColorAndOpacity",
        "ForegroundColor","BrushColor","SliderBarColor","SliderHandleColor","FillColorAndOpacity",
        "ShadowColorAndOpacity","ShadowOffset","TintColor"};
    if (!name) return true;
    const std::size_t size=std::strlen(name);
    for (const char* n:paintOnly) {
        const std::size_t len=std::strlen(n);
        if (size>=len && !std::memcmp(name,n,len) && (size==len || name[len]=='.' || name[len]=='[')) return false;
    }
    return true;
}
bool sameValue(const Value& a,const Value& b) {
    if (a.kind!=b.kind) return false;
    switch (a.kind) {
    case Kind::boolean: case Kind::byte: case Kind::int8: case Kind::int16: case Kind::uint16:
    case Kind::int32: case Kind::uint32: case Kind::int64: case Kind::uint64: case Kind::enumeration:
        return a.i==b.i;
    case Kind::float32: case Kind::float64: return a.f==b.f;
    case Kind::str: case Kind::text: case Kind::name: case Kind::lazy: case Kind::softObject:
    case Kind::softClass: case Kind::fieldPath: return a.s==b.s;
    case Kind::object: return a.object==b.object && a.instance==b.instance && a.s==b.s;
    default: return false;
    }
}
void putWidget(Widget& w,const char* name,Value v) {
    v.name=name;
    const auto it=w.values.find(name ? name : "");
    if (it!=w.values.end() && sameValue(it->second,v)) return;
    w.touch(layoutAffecting(name));
    w.values[name]=std::move(v);
}
bool callNative(pv::vm::Machine& m,Instance* self,const std::string& key,std::vector<Value> args,Value& result) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return false;
    std::vector<Value*> refs;
    for (auto& v:args) refs.push_back(&v);
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
    return true;
}
std::int64_t instanceInt(Screen& s,Instance* i,const char* name,std::int64_t def) {
    if (!i) return def;
    const Value* v=s.machine->get(i,name);
    return v && v->kind!=Kind::unknown ? integer(*v) : def;
}
// FText built by the original for one level parameter: "%d (+%d)" with a positive bonus,
// the plain decimal otherwise (BCS_DifficultySelectDialog.SelectDifficulty 0x144E5D670).
std::string paramText(std::int64_t value,std::int64_t bonus) {
    if (bonus>0) return std::to_string(value)+" (+"+std::to_string(bonus)+")";
    return std::to_string(value);
}
// BCS_PlayerProgressSubsystem.GetDifficultyPreview (0x144E0AC20): level, max level, total XP,
// coins and the level row's parameters (clamped AlcoholMax by MainGameRule.MaxAlcoholMax, LP,
// TrickCount, HandLimit) with the difference to row 1 as bonuses, for a difficulty.
Value difficultyPreview(Screen& s,std::int64_t difficulty) {
    pv::vm::Machine& m=*s.machine;
    Instance* prog=m.wrap(std::string("BCS_PlayerProgressSubsystem"));
    const std::string rulePath="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
    m.require(rulePath);
    const int ruleObject=m.objects.find(rulePath,"DA_MainGameRule");
    Instance* rule=ruleObject>=0 ? m.wrap(ruleObject) : nullptr;
    Instance* table=nullptr;
    if (rule) if (const Value* tv=m.get(rule,"PlayerLevelDataTable")) table=m.instance(*tv);
    const Value* rows=table ? m.get(table,"@Rows") : nullptr;
    auto rowAt=[&](std::int64_t level)->const Value* {
        if (!rows || rows->items.empty()) return nullptr;
        bool named=false;
        for (auto& row:rows->items) if (!row.name.empty()) { named=true; break; }
        if (named) {
            const std::string want=std::to_string(level);
            for (auto& row:rows->items) if (row.name==want) return &row;
            return nullptr;
        }
        if (level<1 || level>std::int64_t(rows->items.size())) return nullptr;
        return &rows->items[std::size_t(level-1)];
    };
    Value maxValue;
    if (!callNative(m,prog,"BCS_PlayerProgressSubsystem.GetMaxPlayerLevel",{},maxValue))
        maxValue=makeInt(rows ? std::int64_t(rows->items.size()) : 20);
    const std::int64_t maxLevel=std::max<std::int64_t>(1,integer(maxValue));
    double multiplier=1.0;
    if (difficulty==1 && rule) {
        const Value* mods=m.get(rule,"HardModifiers");
        const Value* xp=mods ? mods->field("XPMultiplier") : nullptr;
        bool numeric=false;
        if (xp) switch (xp->kind) {
        case Kind::int8: case Kind::byte: case Kind::int16: case Kind::uint16:
        case Kind::int32: case Kind::uint32: case Kind::int64: case Kind::uint64:
        case Kind::float32: case Kind::float64: numeric=true; break;
        default: break;
        }
        if (numeric) { const double x=number(*xp); if (std::isfinite(x) && x>=0) multiplier=x; }
    }
    const std::int64_t raw=std::max<std::int64_t>(0,instanceInt(s,prog,"CurrentTotalXP",0));
    double effective=std::floor(double(raw)*multiplier);
    if (!(effective>0)) effective=0;
    if (effective>2147483647.0) effective=2147483647.0;
    const std::int64_t effXP=std::int64_t(effective);
    std::int64_t level=1;
    if (table) {
        level=maxLevel;
        std::int64_t sum=0;
        for (std::int64_t i=1;i<=maxLevel;++i) {
            const Value* row=rowAt(i);
            if (!row) { level=maxLevel; break; }
            std::int64_t add=0;
            if (const Value* v=row->field("XPToThisLevel")) add=integer(*v);
            if (difficulty==1) if (const Value* h=row->field("XPToThisLevelHard"))
                if (h->kind!=Kind::unknown && integer(*h)>=0) add=integer(*h);
            sum+=add;
            if (effXP<sum) { level=std::max<std::int64_t>(1,i-1); break; }
        }
    }
    level=std::max<std::int64_t>(1,std::min(level,maxLevel));
    const Value* row=rowAt(level);
    const Value* base=rowAt(1);
    auto fieldInt=[](const Value* r,const char* name,std::int64_t def) {
        const Value* v=r ? r->field(name) : nullptr;
        return v && v->kind!=Kind::unknown ? integer(*v) : def;
    };
    std::int64_t cap=99;
    if (rule) if (const Value* ma=m.get(rule,"MaxAlcoholMax")) if (ma->kind!=Kind::unknown) cap=integer(*ma);
    const std::int64_t alcoholMax=std::max<std::int64_t>(0,std::min<std::int64_t>(fieldInt(row,"AlcoholMax",0),cap));
    const std::int64_t baseAlcohol=std::max<std::int64_t>(0,std::min<std::int64_t>(fieldInt(base,"AlcoholMax",0),cap));
    const std::int64_t lp=fieldInt(row,"LP",0), baseLP=fieldInt(base,"LP",0);
    const std::int64_t initialHand=fieldInt(row,"TrickCount",0), baseHand=fieldInt(base,"TrickCount",0);
    const std::int64_t handLimit=std::max<std::int64_t>(0,fieldInt(row,"HandLimit",0));
    const std::int64_t baseHandLimit=std::max<std::int64_t>(0,fieldInt(base,"HandLimit",0));
    std::int64_t coin=instanceInt(s,prog,"CurrentCoins",-1);
    if (coin<0) {
        Value cv;
        if (callNative(m,prog,"BCS_PlayerProgressSubsystem.GetCoin",{},cv)) coin=integer(cv);
        else coin=0;
    }
    Value pv;
    pv.kind=Kind::structure;
    pv.type="BCS_DifficultyPreview";
    auto add=[&](const char* name,std::int64_t x) { Value v=makeInt(x); v.name=name; pv.items.push_back(std::move(v)); };
    add("Level",level); add("MaxLevel",maxLevel); add("EffectiveTotalXP",effXP); add("Coin",coin);
    add("AlcoholMax",alcoholMax); add("LP",lp); add("InitialHandCount",initialHand); add("HandLimit",handLimit);
    add("AlcoholMaxBonus",std::max<std::int64_t>(0,alcoholMax-baseAlcohol));
    add("LPBonus",std::max<std::int64_t>(0,lp-baseLP));
    add("InitialHandCountBonus",std::max<std::int64_t>(0,initialHand-baseHand));
    add("HandLimitBonus",std::max<std::int64_t>(0,handLimit-baseHandLimit));
    return pv;
}
// BCS_DifficultySelectDialog.SelectDifficulty (0x144E5D970): store the selected difficulty,
// update the card look, the four parameter texts and broadcast OnPreviewChanged(Preview).
void applyDifficultyDialog(Screen& s,Widget& dialog,std::int64_t difficulty) {
    if (!s.machine) return;
    difficulty=difficulty==1 ? 1 : 0;
    putWidget(dialog,"SelectedDifficulty",makeInt(difficulty));
    s.difficultyRefresh(dialog);
    const Value preview=difficultyPreview(s,difficulty);
    auto fieldInt=[&](const char* name) {
        for (auto& v:preview.items) if (v.name==name) return integer(v);
        return std::int64_t(0);
    };
    if (Widget* t=s.find(dialog,"Text_AlcoholMax"))
        putWidget(*t,"Text",makeString(paramText(fieldInt("AlcoholMax"),fieldInt("AlcoholMaxBonus"))));
    if (Widget* t=s.find(dialog,"Text_LP"))
        putWidget(*t,"Text",makeString(paramText(fieldInt("LP"),fieldInt("LPBonus"))));
    if (Widget* t=s.find(dialog,"Text_InitialHandCount"))
        putWidget(*t,"Text",makeString(paramText(fieldInt("InitialHandCount"),fieldInt("InitialHandCountBonus"))));
    if (Widget* t=s.find(dialog,"Text_HandLimit"))
        putWidget(*t,"Text",makeString(paramText(fieldInt("HandLimit"),fieldInt("HandLimitBonus"))));
    putWidget(dialog,"@previewDifficulty",makeInt(difficulty));
    s.machine->event(&dialog,"OnPreviewChanged",{preview});
}
// BCS_CommonFrameWidget::UpdateHeading (0x144E374E0): the heading block is shown when HeadingText
// is not empty, its frame image uses HeadingFrameTexture (or HeadingFrameSerifTexture when the
// serif title is set) and both TextBlocks receive the widget's FText values.
void refreshCommonFrame(Screen& s,Widget& w) {
    const Value* heading=s.get(w,"HeadingText");
    const std::string headingText=heading ? s.text(*heading) : std::string();
    const Value* serif=s.get(w,"HeadingSerifText");
    const std::string serifText=serif ? s.text(*serif) : std::string();
    if (Widget* root=s.find(w,"HeadingRoot"))
        putWidget(*root,"Visibility",makeInt(headingText.empty() ? 1 : 3));
    if (Widget* image=s.find(w,"HeadingFrameImage")) {
        const Value* texture=s.get(w,serifText.empty() ? "HeadingFrameTexture" : "HeadingFrameSerifTexture");
        if (texture && texture->object>=0) {
            if (const Value* brush=s.get(*image,"Brush")) {
                Value b=*brush;
                if (Value* res=member(b,"ResourceObject")) { assign(*res,*texture); res->name="ResourceObject"; }
                putWidget(*image,"Brush",std::move(b));
            }
        }
    }
    if (Widget* text=s.find(w,"HeadingTextBlock")) if (heading) putWidget(*text,"Text",*heading);
    if (Widget* text=s.find(w,"HeadingSerifTextBlock")) {
        if (serif) putWidget(*text,"Text",*serif);
        putWidget(*text,"Visibility",makeInt(serifText.empty() ? 1 : 3));
    }
}
// Default of a class property from the class layout (BP variables and native UPROPERTYs that
// were not serialized because they hold their C++/BP zero value). Structure fields stay empty so
// consumers use their own defaults (FSlateFontInfo Size 24, SlateColor white, ...).
Value propDefault(const Objects& o,int typeId) {
    Value v;
    if (typeId<0) return v;
    const pv::io::Type& t=o.type(typeId);
    v.kind=t.kind;
    v.type=t.ref;
    if (t.kind==Kind::object || t.kind==Kind::lazy) v.object=-1;
    if (t.kind==Kind::array || t.kind==Kind::set || t.kind==Kind::map) v.kind=t.kind;
    return v;
}
bool classDefault(const Objects& o,const std::string& cls,const std::string& name,Value& out) {
    std::string c=cls;
    for (int k=0;k<64 && !c.empty() && c!="-";++k) {
        const pv::io::TypeLayout* l=o.findClass(c);
        if (!l) return false;
        for (auto& p:l->props) if (p.name==name) { out=propDefault(o,p.type); return true; }
        c=l->super;
    }
    return false;
}
// Cooked struct properties are delta-serialized: an instance override may contain only the
// changed members (e.g. WB_UINavButton_Text "Button Style" with ClickedSlateSound only). In UE
// the rest of the struct comes from the archetype (class CDO/template); fill missing fields.
void mergeStructDefaults(Value& dst,const Value& base) {
    if (dst.kind!=Kind::structure || base.kind!=Kind::structure) return;
    for (auto& b:base.items) {
        if (b.name.empty()) continue;
        Value* d=nullptr;
        for (auto& x:dst.items) if (x.name==b.name) { d=&x; break; }
        if (!d) dst.items.push_back(b);
        else mergeStructDefaults(*d,b);
    }
}
Value structWithArchetype(const Objects& o,int object,const std::string& name,Value v) {
    for (int ob=object>=0 && std::size_t(object)<o.all.size() ? o.all[std::size_t(object)].archetype : -1,k=0;
         ob>=0 && std::size_t(ob)<o.all.size() && k<16; ++k) {
        const pv::io::Object& a=o.all[std::size_t(ob)];
        bool found=false;
        for (auto& p:a.props) if (p.name==name) { mergeStructDefaults(v,p); found=true; break; }
        if (found) break;
        ob=a.archetype;
    }
    return v;
}
}
void Screen::attach(Machine& m) {
    machine=&m;
    // Widget variables of a user widget are the widgets of its tree with that name
    // (UWidgetBlueprintGeneratedClass::InitializeWidget binds them by name).
    m.bind=[this](Instance* self,const std::string& name,Value& out) {
        auto* w=dynamic_cast<Widget*>(self);
        if (!w) { if (machine && machine->trace && self) machine->trace("bind on non-widget "+self->cls+"."+name); return false; }
        if (name=="Slot" && (w->slot>=0 || !w->slotInstance.cls.empty())) { out=makeObject(&w->slotInstance); return true; }
        if (w->tree) if (Widget* found=find(*w->tree,name)) { out=makeObject(found); return true; }
        // Widget animations: the class's Animations entry <name>_INST, in the class chain.
        for (int cls=w->classObject,k=0;cls>=0 && k<16;cls=machine->super(cls),++k) {
            const auto& co=o.all[std::size_t(cls)];
            const int anim=o.find(co.package,name+"_INST",cls);
            if (anim>=0) { out.kind=Kind::object; out.object=anim; return true; }
        }
        // BP widget variables and native UPROPERTYs: the template/CDO value (serialized) first,
        // then the zero default from the class layout. Both are real bindings (not "unbound"):
        // e.g. WB_MainGame_SkillCard variables, TextBlock.Font (FSlateFontInfo), Goal String Line#.
        if (w->object>=0) if (const Value* d=o.property(w->object,name.c_str())) {
            out=structWithArchetype(o,w->object,name,*d);
            return true;
        }
        if (classDefault(o,w->cls,name,out)) return true;
        if (w->native!="UserWidget" && w->native!=w->cls && classDefault(o,w->native,name,out)) return true;
        if (machine && machine->trace) machine->trace("unbound "+w->cls+"."+name);
        return false;
    };
    // Copy of a widget value (runtime, else template, else empty), stored as runtime value.
    auto own=[this](Widget& w,const char* name)->Value& {
        w.touch(layoutAffecting(name));
        auto it=w.values.find(name);
        if (it!=w.values.end()) return it->second;
        Value v;
        if (const Value* t=get(w,name)) v=*t;
        v.name=name;
        if (v.kind==Kind::unknown) v.kind=Kind::structure;
        return w.values[name]=v;
    };
    auto set=[](Widget& w,const char* name,const Value& v) {
        auto it=w.values.find(name);
        if (it!=w.values.end() && sameValue(it->second,v)) return;
        Value& d=w.values[name];
        assign(d,v);
        d.name=name;
        w.touch(layoutAffecting(name));
    };
    auto setter=[&m,set](const char* key,const char* prop) {
        m.natives[key]=[set,prop](Call& c) { if (Widget* w=widget(c)) set(*w,prop,arg(c,0)); };
    };
    auto getter=[&m,this](const char* key,const char* prop,float def) {
        m.natives[key]=[this,prop,def](Call& c) {
            Widget* w=widget(c);
            const Value* v=w ? get(*w,prop) : nullptr;
            if (v) { c.result=*v; c.result.name.clear(); } else c.result=makeFloat(def);
        };
    };
    setter("Widget.SetVisibility","Visibility");
    getter("Widget.GetVisibility","Visibility",0);
    setter("Widget.SetRenderOpacity","RenderOpacity");
    getter("Widget.GetRenderOpacity","RenderOpacity",1);
    setter("Widget.SetIsEnabled","bIsEnabled");
    setter("Widget.SetToolTipText","ToolTipText");
    setter("ProgressBar.SetPercent","Percent");
    getter("ProgressBar.GetPercent","Percent",0);
    setter("ProgressBar.SetFillColorAndOpacity","FillColorAndOpacity");
    m.natives["Widget.IsVisible"]=[this](Call& c) {
        Widget* w=widget(c);
        const Value* v=w ? get(*w,"Visibility") : nullptr;
        const auto vis=v ? integer(*v) : 0;
        c.result=makeBool(vis!=1 && vis!=2);
    };
    m.natives["Widget.SetRenderScale"]=[own](Call& c) {
        if (Widget* w=widget(c)) { Value& t=own(*w,"RenderTransform"); assign(*member(t,"Scale"),arg(c,0)); }
    };
    m.natives["Widget.SetRenderTranslation"]=[own](Call& c) {
        if (Widget* w=widget(c)) { Value& t=own(*w,"RenderTransform"); assign(*member(t,"Translation"),arg(c,0)); }
    };
    m.natives["Widget.SetRenderTransformAngle"]=[own](Call& c) {
        if (Widget* w=widget(c)) { Value& t=own(*w,"RenderTransform"); assign(*member(t,"Angle"),arg(c,0)); }
    };
    m.natives["Widget.SetRenderTransform"]=[set](Call& c) { if (Widget* w=widget(c)) set(*w,"RenderTransform",arg(c,0)); };
    m.natives["Widget.SetRenderTransformPivot"]=[set](Call& c) { if (Widget* w=widget(c)) set(*w,"RenderTransformPivot",arg(c,0)); };
    m.natives["Widget.SetKeyboardFocus"]=[](Call&) {};
    m.natives["Widget.SetFocus"]=[](Call&) {};
    m.natives["Widget.SetUserFocus"]=[](Call&) {};
    m.natives["Widget.HasKeyboardFocus"]=[](Call& c) { c.result=makeBool(false); };
    m.natives["Widget.ForceLayoutPrepass"]=[](Call&) {};
    m.natives["Widget.InvalidateLayoutAndVolatility"]=[](Call&) {};
    m.natives["Widget.RemoveFromParent"]=[this,set](Call& c) {
        Widget* w=widget(c);
        if (!w) return;
        bool inViewport=false;
        for (auto& v:viewport) inViewport|=v.second==w;
        if (inViewport) removeFromViewport(*w);
        else set(*w,"Visibility",makeInt(1));
    };
    m.natives["Widget.GetParent"]=[](Call& c) { Widget* w=widget(c); c.result=makeObject(w ? w->parent : nullptr); };
    setter("TextBlock.SetText","Text");
    getter("TextBlock.GetText","Text",0);
    setter("TextBlock.SetColorAndOpacity","ColorAndOpacity");
    setter("TextBlock.SetFont","Font");
    setter("TextBlock.SetJustification","Justification");
    setter("TextBlock.SetShadowColorAndOpacity","ShadowColorAndOpacity");
    setter("TextBlock.SetShadowOffset","ShadowOffset");
    setter("TextBlock.SetMinDesiredWidth","MinDesiredWidth");
    setter("RichTextBlock.SetText","Text");
    getter("RichTextBlock.GetText","Text",0);
    setter("Image.SetBrush","Brush");
    setter("Image.SetColorAndOpacity","ColorAndOpacity");
    setter("Image.SetOpacity","RenderOpacity");
    m.natives["Image.SetBrushTintColor"]=[own](Call& c) { if (Widget* w=widget(c)) assign(*member(own(*w,"Brush"),"TintColor"),arg(c,0)); };
    m.natives["Image.SetDesiredSizeOverride"]=[own](Call& c) { if (Widget* w=widget(c)) assign(*member(own(*w,"Brush"),"ImageSize"),arg(c,0)); };
    auto brushFrom=[own,this](Call& c) {
        Widget* w=widget(c);
        if (!w) return;
        Value& b=own(*w,"Brush");
        Value* res=member(b,"ResourceObject");
        assign(*res,arg(c,0));
        res->name="ResourceObject";
        const int tex=arg(c,0).object;
        // R092: a picture set now is read before it is first drawn.
        if (tex>=0 && std::size_t(tex)<o.all.size() && o.all[std::size_t(tex)].cls=="Texture2D" && !images.count(tex) &&
            !(c.args.size()>1 && truth(arg(c,1)))) mount.textureAhead(tex,1024,0);
        if (tex>=0 && c.args.size()>1 && truth(arg(c,1))) {
            int tw=0,th=0;
            if (const Image* img=image(tex,0.5f)) { tw=img->fullW; th=img->fullH; }   // the draw scale of the Vita screen
            if (!tw && o.all[std::size_t(tex)].cls=="Texture2DArray") return;      // its picture is being prepared (R081)
            Value size;
            size.kind=Kind::structure;
            Value x=makeFloat(tw), y=makeFloat(th);
            x.name="X"; y.name="Y";
            size.items={x,y};
            assign(*member(b,"ImageSize"),size);
        }
    };
    m.natives["Image.SetBrushFromTexture"]=brushFrom;
    // Dynamic material instances (R022): parameters are kept as values "@scalar:<name>",
    // "@texture:<name>", "@vector:<name>"; the parent's texture defaults are not read.
    m.natives["KismetMaterialLibrary.CreateDynamicMaterialInstance"]=[this](Call& c) {
        auto mid=std::make_unique<Instance>();
        mid->cls="MaterialInstanceDynamic";
        mid->values["@parent"]=arg(c,1);
        c.result=makeObject(mid.get());
        dynamic.push_back(std::move(mid));
    };
    auto param=[this](const char* kind) {
        return [this,kind](Call& c) {
            if (!c.self) return;
            const std::string name=string(machine->objects,arg(c,0));
            Value v=arg(c,1);
            if (!std::strcmp(kind,"texture") && v.object<0 && !v.instance) v.object=machine->resolve(v);
            const std::string key=std::string("@")+kind+":"+name;
            if (machine->trace && !c.self->values.count(key)) machine->trace("material param "+key+" = "+machine->objects.format(v,1));
            c.self->values[key]=v;
        };
    };
    m.natives["MaterialInstanceDynamic.SetScalarParameterValue"]=param("scalar");
    m.natives["MaterialInstanceDynamic.SetTextureParameterValue"]=param("texture");
    m.natives["MaterialInstanceDynamic.SetVectorParameterValue"]=param("vector");
    // GetTextureArraySliceForFrame(Texture, Frame): the frame wrapped to the slice count (assumption).
    m.natives["BCS_MaterialLibrary.GetTextureArraySliceForFrame"]=[this](Call& c) {
        const int tex=machine->resolve(arg(c,0));
        const std::int64_t frame=integer(arg(c,1));
        // The texture's AssetUserData BCS_TextureArrayFrameMap holds FrameToSlice (repeated
        // frames share a slice); the last entry holds for later frames.
        if (tex>=0) if (const Value* ud=machine->objects.property(tex,"AssetUserData")) for (auto& u:ud->items) {
            const int m=machine->resolve(u);
            const Value* map=m>=0 ? machine->objects.property(m,"FrameToSlice") : nullptr;
            if (!map || map->items.empty()) continue;
            const std::size_t k=std::size_t(std::max<std::int64_t>(0,std::min<std::int64_t>(frame,std::int64_t(map->items.size())-1)));
            c.result=makeInt(integer(map->items[k]));
            return;
        }
        U n=0;
        if (tex>=0) {
            auto it=sliceCounts.find(tex);
            n=it!=sliceCounts.end() ? it->second : (sliceCounts[tex]=mount.textureSlices(tex));
        }
        c.result=makeInt(n ? std::int64_t(((frame%n)+n)%n) : 0);
    };
    m.natives["Image.SetBrushResourceObject"]=brushFrom;
    m.natives["Image.SetBrushFromMaterial"]=brushFrom;
    m.natives["Image.SetBrushFromSoftTexture"]=brushFrom;
    // GetDynamicMaterial: a MaterialInstanceDynamic over the brush's material resource (the
    // parent material supplies its MediaTexture/scalars, R035). Textures keep the old empty result.
    m.natives["Image.GetDynamicMaterial"]=[this,own](Call& c) {
        Widget* w=widget(c);
        if (!w) return;
        Value& b=own(*w,"Brush");
        Value* res=member(b,"ResourceObject");
        if (res && res->instance && res->instance->cls=="MaterialInstanceDynamic") {
            c.result=makeObject(res->instance);
            return;
        }
        const int obj=res && res->object>=0 ? res->object : -1;
        if (obj<0 || std::size_t(obj)>=machine->objects.all.size()) return;
        const std::string& cls=machine->objects.all[std::size_t(obj)].cls;
        if (cls.find("Material")==std::string::npos) return;
        auto mid=std::make_unique<Instance>();
        mid->cls="MaterialInstanceDynamic";
        Value parent;
        parent.kind=Kind::object;
        parent.object=obj;
        parent.name="@parent";
        mid->values["@parent"]=parent;
        Instance* p=mid.get();
        if (res) { res->instance=p; res->object=obj; }
        c.result=makeObject(p);
        dynamic.push_back(std::move(mid));
    };
    setter("Button.SetStyle","WidgetStyle");
    setter("Button.SetBackgroundColor","BackgroundColor");
    setter("Button.SetColorAndOpacity","ColorAndOpacity");
    m.natives["Button.IsHovered"]=[](Call& c) { c.result=makeBool(false); };
    m.natives["Button.IsPressed"]=[](Call& c) { c.result=makeBool(false); };
    setter("Border.SetBrush","Background");
    setter("Border.SetBrushColor","BrushColor");
    setter("Border.SetContentColorAndOpacity","ContentColorAndOpacity");
    setter("Border.SetPadding","Padding");
    auto sizeOverride=[&m,set](const char* key,const char* prop,const char* flag) {
        m.natives[key]=[set,prop,flag](Call& c) {
            if (Widget* w=widget(c)) { set(*w,prop,arg(c,0)); set(*w,flag,makeBool(true)); }
        };
    };
    sizeOverride("SizeBox.SetWidthOverride","WidthOverride","bOverride_WidthOverride");
    sizeOverride("SizeBox.SetHeightOverride","HeightOverride","bOverride_HeightOverride");
    sizeOverride("SizeBox.SetMinDesiredWidth","MinDesiredWidth","bOverride_MinDesiredWidth");
    sizeOverride("SizeBox.SetMinDesiredHeight","MinDesiredHeight","bOverride_MinDesiredHeight");
    m.natives["SizeBox.ClearWidthOverride"]=[set](Call& c) { if (Widget* w=widget(c)) set(*w,"bOverride_WidthOverride",makeBool(false)); };
    m.natives["SizeBox.ClearHeightOverride"]=[set](Call& c) { if (Widget* w=widget(c)) set(*w,"bOverride_HeightOverride",makeBool(false)); };
    auto switchTo=[this](Widget* w,int index) {
        if (!w) return;
        w->activeIndex=index;
        w->touch();
        if (w->constructed && index>=0 && std::size_t(index)<w->children.size())
            constructWidget(*w->children[std::size_t(index)]);
    };
    m.natives["WidgetSwitcher.SetActiveWidgetIndex"]=[this,switchTo](Call& c) { if (Widget* w=widget(c)) switchTo(w,int(integer(arg(c,0)))); };
    m.natives["WidgetSwitcher.GetActiveWidgetIndex"]=[](Call& c) { Widget* w=widget(c); c.result=makeInt(w ? w->activeIndex : 0); };
    m.natives["WidgetSwitcher.GetNumWidgets"]=[](Call& c) { Widget* w=widget(c); c.result=makeInt(w ? std::int64_t(w->children.size()) : 0); };
    m.natives["WidgetSwitcher.SetActiveWidget"]=[this,switchTo](Call& c) {
        Widget* w=widget(c);
        if (!w) return;
        for (std::size_t k=0;k<w->children.size();++k) if (w->children[k].get()==arg(c,0).instance) { switchTo(w,int(k)); break; }
    };
    m.natives["PanelWidget.GetChildrenCount"]=[](Call& c) { Widget* w=widget(c); c.result=makeInt(w ? std::int64_t(w->children.size()) : 0); };
    m.natives["PanelWidget.GetChildAt"]=[](Call& c) {
        Widget* w=widget(c);
        const auto i=integer(arg(c,0));
        c.result=makeObject(w && i>=0 && std::size_t(i)<w->children.size() ? w->children[std::size_t(i)].get() : nullptr);
    };
    m.natives["PanelWidget.GetAllChildren"]=[](Call& c) {
        Widget* w=widget(c);
        c.result=Value{};
        c.result.kind=Kind::array;
        if (w) for (auto& ch:w->children) c.result.items.push_back(makeObject(ch.get()));
    };
    m.natives["PanelWidget.HasAnyChildren"]=[](Call& c) { Widget* w=widget(c); c.result=makeBool(w && !w->children.empty()); };
    // Slots: values of the slot instance.
    auto slotSetter=[&m](const char* key,const char* prop) {
        m.natives[key]=[prop](Call& c) { if (c.self) { Value& d=c.self->values[prop]; assign(d,arg(c,0)); d.name=prop; c.self->touch(); } };
    };
    slotSetter("VerticalBoxSlot.SetPadding","Padding");
    slotSetter("HorizontalBoxSlot.SetPadding","Padding");
    slotSetter("OverlaySlot.SetPadding","Padding");
    slotSetter("CanvasPanelSlot.SetZOrder","ZOrder");
    for (const char* s:{"HorizontalBoxSlot","VerticalBoxSlot","OverlaySlot"})
        for (const char* f:{"SetHorizontalAlignment","SetVerticalAlignment"}) slotSetter((std::string(s)+"."+f).c_str(),f+3);
    slotSetter("HorizontalBoxSlot.SetSize","Size");
    slotSetter("VerticalBoxSlot.SetSize","Size");
    // Children added at run time (R024): the widget leaves created for the panel.
    auto addChild=[this](const char* slotClass) {
        return [this,slotClass](Call& c) {
            Widget* panel=widget(c);
            auto* child=dynamic_cast<Widget*>(arg(c,0).instance);
            Widget* added=panel && child ? adopt(*panel,*child,slotClass) : nullptr;
            c.result=makeObject(added ? &added->slotInstance : nullptr);
        };
    };
    m.natives["PanelWidget.AddChild"]=addChild("PanelSlot");
    m.natives["HorizontalBox.AddChildToHorizontalBox"]=addChild("HorizontalBoxSlot");
    m.natives["VerticalBox.AddChildToVerticalBox"]=addChild("VerticalBoxSlot");
    m.natives["Overlay.AddChildToOverlay"]=addChild("OverlaySlot");
    m.natives["PanelWidget.ClearChildren"]=[this](Call& c) { if (Widget* w=widget(c)) clearChildren(*w); };
    m.natives["ClearChildren"]=m.natives["PanelWidget.ClearChildren"];
    auto slotAs=[](Call& c) {
        auto* w=dynamic_cast<Widget*>(arg(c,0).instance);
        c.result=makeObject(w && w->parent ? &w->slotInstance : nullptr);
    };
    for (const char* k:{"WidgetLayoutLibrary.SlotAsHorizontalBoxSlot","WidgetLayoutLibrary.SlotAsVerticalBoxSlot",
                        "WidgetLayoutLibrary.SlotAsOverlaySlot","WidgetLayoutLibrary.SlotAsCanvasSlot"}) m.natives[k]=slotAs;
    // GameplayStatics.SpawnObject(Class, Outer) of a Widget Blueprint class: a widget like
    // CreateWidget (it is initialized when it enters a panel in UE).
    m.natives["GameplayStatics.SpawnObject"]=[this](Call& c) {
        const int object=machine->resolve(arg(c,0));
        const std::string nc=object>=0 ? machine->nativeClass(object) : std::string();
        Widget* w=object>=0 && (nc=="UserWidget" || o.isA(nc,"UserWidget")) ? createWidget(object) : nullptr;
        if (w) w->outer=arg(c,1).instance;
        c.result=makeObject(w);
    };
    m.natives["CanvasPanelSlot.SetPosition"]=[this](Call& c) {
        if (!c.self) return;
        Value& ld=c.self->values["LayoutData"];
        if (ld.kind==Kind::unknown) { if (const Value* t=mount.objects()->property(c.self->object,"LayoutData")) ld=*t; ld.name="LayoutData"; }
        Value* off=member(ld,"Offsets");
        if (const Value* x=arg(c,0).field("X")) assign(*member(*off,"Left"),*x);
        if (const Value* y=arg(c,0).field("Y")) assign(*member(*off,"Top"),*y);
    };
    m.natives["CanvasPanelSlot.SetSize"]=[this](Call& c) {
        if (!c.self) return;
        Value& ld=c.self->values["LayoutData"];
        if (ld.kind==Kind::unknown) { if (const Value* t=mount.objects()->property(c.self->object,"LayoutData")) ld=*t; ld.name="LayoutData"; }
        Value* off=member(ld,"Offsets");
        if (const Value* x=arg(c,0).field("X")) assign(*member(*off,"Right"),*x);
        if (const Value* y=arg(c,0).field("Y")) assign(*member(*off,"Bottom"),*y);
    };
    // User widget animations: PlayAnimation(Animation, StartAtTime, NumLoops, PlayMode, Speed,
    // bRestoreState), PlayAnimationForward/Reverse(Animation, Speed, bRestoreState).
    m.natives["UserWidget.PlayAnimation"]=[this](Call& c) {
        Widget* w=widget(c);
        c.result=Value{};
        c.result.kind=Kind::object;
        if (!w) return;
        const double speed=c.args.size()>4 ? number(arg(c,4)) : 1.0;
        play(*w,arg(c,0).object,c.args.size()>1 ? number(arg(c,1)) : 0.0,c.args.size()>2 ? int(integer(arg(c,2))) : 1,
             c.args.size()>3 ? int(integer(arg(c,3))) : 0,speed);
    };
    m.natives["UserWidget.PlayAnimationForward"]=[this](Call& c) {
        if (Widget* w=widget(c)) play(*w,arg(c,0).object,0,1,0,c.args.size()>1 ? number(arg(c,1)) : 1.0);
    };
    m.natives["UserWidget.PlayAnimationReverse"]=[this](Call& c) {
        if (Widget* w=widget(c)) play(*w,arg(c,0).object,0,1,1,c.args.size()>1 ? number(arg(c,1)) : 1.0);
    };
    m.natives["UserWidget.PlayAnimationTimeRange"]=[this](Call& c) {
        if (Widget* w=widget(c)) play(*w,arg(c,0).object,number(arg(c,1)),int(integer(arg(c,3))),int(integer(arg(c,4))),number(arg(c,5)));
    };
    m.natives["UserWidget.StopAnimation"]=[this](Call& c) { if (Widget* w=widget(c)) stop(*w,arg(c,0).object); };
    m.natives["UserWidget.StopAllAnimations"]=[this](Call& c) {
        Widget* w=widget(c);
        for (auto& p:players) if (p.owner==w) p.done=true;
    };
    // UUserWidget::StopAnimationsAndLatentActions: StopAllAnimations + remove the widget's
    // pending latent actions (Delay & co. resumed by Machine::tick) from the action manager.
    m.natives["UserWidget.StopAnimationsAndLatentActions"]=[this](Call& c) {
        Widget* w=widget(c);
        if (!w) return;
        for (auto& p:players) if (p.owner==w) p.done=true;
        if (machine) {
            auto& lat=machine->latent;
            lat.erase(std::remove_if(lat.begin(),lat.end(),
                [w](const Machine::Latent& l) { return l.target==w; }),lat.end());
        }
    };
    // Parent calls of UINavComponent.OnNavigatedTo/From from Blueprint overrides: the event and its
    // delegate are already sent by the navigation (umg_nav.cpp), the native part adds nothing here.
    // Widget.SetNavigationRuleExplicit: the navigation goes in tree order, the rule is kept only.
    m.natives["UINavComponent.OnNavigatedTo"]=[](Call&) {};
    m.natives["UINavComponent.OnNavigatedFrom"]=[](Call&) {};
    m.natives["Widget.SetNavigationRuleExplicit"]=[](Call& c) {
        if (Widget* w=widget(c)) { Value v=arg(c,1); v.name.clear(); w->values["@nav:"+std::to_string(integer(arg(c,0)))]=v; w->touch(); }
    };
    // SetAnimationCurrentTime(Animation, Time): as UE, only an existing player of the animation
    // jumps to the time; a finished one is not evaluated again here (not reproduced).
    m.natives["UserWidget.SetAnimationCurrentTime"]=[this](Call& c) {
        Widget* w=widget(c);
        for (auto& p:players) if (w && p.owner==w && p.animation==arg(c,0).object && !p.done)
            p.time=std::max(p.start,std::min(p.end,number(arg(c,1))));
    };
    // WB_MainGame_RunSkill.SyncGamePause: the cut-in of a card stands still while the menu is open.
    m.natives["UserWidget.SetPlaybackSpeed"]=[this](Call& c) {
        Widget* w=widget(c);
        for (auto& p:players) if (w && p.owner==w && p.animation==arg(c,0).object && !p.done) p.speed=number(arg(c,1));
    };
    m.natives["GameplayStatics.IsGamePaused"]=[](Call& c) { c.result=makeBool(c.vm.paused); };
    m.natives["UserWidget.IsAnimationPlaying"]=[this](Call& c) { Widget* w=widget(c); c.result=makeBool(w && playing(*w,arg(c,0).object)); };
    m.natives["UserWidget.IsAnyAnimationPlaying"]=[this](Call& c) {
        Widget* w=widget(c);
        bool any=false;
        for (auto& p:players) any|=!p.done && p.owner==w;
        c.result=makeBool(any);
    };
    // Async node "Play Animation with Finished event": (out Result, Widget, Animation, StartAtTime,
    // NumLoops, PlayMode, Speed) -> proxy whose Finished delegate fires at the end.
    m.natives["WidgetAnimationPlayCallbackProxy.NewPlayAnimationProxyObject"]=[this](Call& c) {
        auto proxy=std::make_unique<Instance>();
        proxy->cls="WidgetAnimationPlayCallbackProxy";
        Instance* raw=proxy.get();
        proxies.push_back(std::move(proxy));
        c.result=makeObject(raw);
        Widget* w=dynamic_cast<Widget*>(arg(c,1).instance);
        if (!w) return;
        if (Player* p=play(*w,arg(c,2).object,number(arg(c,3)),int(integer(arg(c,4))),int(integer(arg(c,5))),
                           c.args.size()>6 ? number(arg(c,6)) : 1.0)) p->proxy=raw;
    };
    // WidgetAnimation.GetEndTime(Animation): length of the animation's MovieScene playback
    // range in seconds (ticks / TickResolution), as Screen::play computes the playback end.
    m.natives["WidgetAnimation.GetEndTime"]=[this](Call& c) {
        int anim=c.self && c.self->object>=0 ? c.self->object : -1;
        if (anim<0) anim=arg(c,0).object;
        double end=0;
        if (anim>=0 && std::size_t(anim)<o.all.size()) {
            const Value* scene=o.property(anim,"MovieScene");
            if (scene && scene->object>=0) {
                if (const Value* range=o.property(scene->object,"PlaybackRange")) {
                    const std::string& hex=range->s;
                    if (hex.size()>=20) {
                        unsigned v=0;
                        for (int k=3;k>=0;--k) v=(v<<8)|unsigned(std::strtoul(hex.substr(12+2*std::size_t(k),2).c_str(),nullptr,16));
                        end=double(std::int32_t(v));
                    }
                }
                double rate=60000;
                for (std::size_t k=std::size_t(scene->object);k<o.all.size() && o.all[k].package==o.all[std::size_t(anim)].package;++k)
                    for (auto& v:o.all[k].props) if (const Value* tick=v.field("TickResolution")) if (tick->i) { rate=double(tick->i); goto found; }
                found:;
                end/=rate;
            }
        }
        c.result=makeFloat(end);
    };
    m.natives["UserWidget.BindToAnimationFinished"]=[](Call&) {};
    m.natives["UserWidget.BindToAnimationStarted"]=[](Call&) {};
    m.natives["UserWidget.UnbindAllFromAnimationFinished"]=[](Call&) {};    m.natives["UserWidget.AddToViewport"]=[this](Call& c) { if (Widget* w=widget(c)) addToViewport(*w,int(integer(arg(c,0)))); };
    m.natives["UserWidget.AddToPlayerScreen"]=m.natives["UserWidget.AddToViewport"];
    m.natives["UserWidget.RemoveFromViewport"]=[this](Call& c) { if (Widget* w=widget(c)) removeFromViewport(*w); };
    // CreateWidget(WorldContextObject, WidgetType, OwningPlayer).
    m.natives["WidgetBlueprintLibrary.Create"]=[this](Call& c) {
        const Value& cls=arg(c,1);
        int object=machine->resolve(cls);
        if (object<0 && !cls.s.empty()) object=machine->classOf(cls.s.substr(cls.s.find_last_of("./")+1));
        c.result=makeObject(object>=0 ? createWidget(object) : nullptr);
    };
    // BCS_MenuRootWidget.OpenDifficultySelect(DialogClass, ZOrder): the dialog is created on
    // top of the menu (native code of Bacchus; the result is the dialog, assumed).
    m.natives["BCS_MenuRootWidget.OpenDifficultySelect"]=[this](Call& c) {
        Widget* w=openDialog(c.self,arg(c,0),int(integer(arg(c,1))));
        if (w) {
            const Value* selected=get(*w,"SelectedDifficulty");
            applyDifficultyDialog(*this,*w,selected && selected->kind!=Kind::unknown ? integer(*selected) : 0);
        }
        c.result=makeObject(w);
    };
    // OpenConfirmDialog(DialogClass, Message, RequestId, ZOrder).
    m.natives["BCS_MenuRootWidget.OpenConfirmDialog"]=[this](Call& c) {
        const Value cls=arg(c,0), message=arg(c,1), request=arg(c,2);
        c.result=makeObject(openConfirm(c.self,cls,message,request,int(integer(arg(c,3)))));
    };
    // OpenChoiceDialog(DialogClass, Choices, RequestId, ZOrder): the answer goes to
    // OnChoiceDialogResult(RequestId, ChoiceIndex) of the menu, counted from 1; 0 when it is left.
    m.natives["BCS_MenuRootWidget.OpenChoiceDialog"]=[this](Call& c) {
        const Value cls=arg(c,0), texts=arg(c,1), request=arg(c,2);
        Widget* w=openDialog(c.self,cls,int(integer(arg(c,3))));
        c.result=makeObject(w);
        if (!w) return;
        w->values["@request"]=request;
        w->values["@choices"]=makeInt(std::int64_t(texts.items.size()));
        std::vector<Widget*> buttons;
        if (!fillChoices(*w,texts.items,{},buttons)) { closeDialog(false); return; }
        for (std::size_t i=0;i<buttons.size();++i) buttons[i]->values["@choice"]=makeInt(std::int64_t(i)+1);
        if (Widget* menu=widget(c)) dimBehindChoice(*menu,true);
        navigate(0);
    };
    m.natives["BCS_MenuRootWidget.OpenCreditsDialog"]=[this](Call& c) {
        Widget* w=openDialog(c.self,arg(c,0),int(integer(arg(c,1))));
        if (w && openedDialog) openedDialog(*w);
        c.result=makeObject(w);
    };
    m.natives["BCS_DifficultySelectDialog.GetSelectedDifficulty"]=[this](Call& c) {
        Widget* w=widget(c);
        const Value* v=w ? get(*w,"SelectedDifficulty") : nullptr;
        c.result=makeInt(v && v->kind!=Kind::unknown ? integer(*v) : 0);
    };
    m.natives["BCS_DifficultySelectDialog.SelectDifficulty"]=[this](Call& c) {
        if (Widget* w=widget(c)) applyDifficultyDialog(*this,*w,integer(arg(c,0)));
    };
    // KismetSystemLibrary.LoadAsset(Context, Asset, OnLoaded, LatentInfo): loaded at once;
    // maps are not loaded here (OpenLevel loads them), their object is a named placeholder.
    m.natives["KismetSystemLibrary.LoadAsset"]=[this](Call& c) {
        const Value& asset=arg(c,1);
        const Value& done=arg(c,2);
        Instance* loaded=nullptr;
        if (asset.s.find("/Maps/")!=std::string::npos) loaded=machine->wrap(asset.s);
        else if (const int object=machine->resolve(asset); object>=0) loaded=machine->wrap(object);
        if (!done.instance || done.s.empty()) return;
        if (const pv::vm::Function* f=machine->find(done.instance->classObject,done.s)) {
            Value v=makeObject(loaded), r;
            std::vector<Value*> args{&v};
            machine->call(done.instance,*f,args,&r);
        }
    };
    m.natives["UserWidget.SetColorAndOpacity"]=[set](Call& c) { if (Widget* w=widget(c)) set(*w,"ColorAndOpacity",arg(c,0)); };
    m.natives["UserWidget.IsInViewport"]=[](Call& c) { c.result=makeBool(true); };
    m.natives["UserWidget.GetOwningPlayer"]=[](Call& c) { c.result=Value{}; c.result.kind=Kind::object; };
    // BCS_BootNoticeWidget (Bacchus): logo movie of the current language.
    m.natives["BCS_BootNoticeWidget.GetLocalizedLogoMovie"]=[this](Call& c) {
        Widget* w=widget(c);
        const char* field=language=="ja" ? "LogoMovieJP" : (language=="zh-Hans" || language=="zh-hans") ? "LogoMovieSC" : "LogoMovieEN";
        const Value* v=w ? get(*w,field) : nullptr;
        c.result=v ? *v : Value{};
        c.result.name.clear();
    };
    // BeginLogoMovie(MediaPlayer): the native widget calls OnLogoMovieFinished when the movie
    // reaches its end (bound here as an OnEndReached delegate of the player).
    m.natives["BCS_BootNoticeWidget.BeginLogoMovie"]=[this](Call& c) {
        Widget* w=widget(c);
        Instance* player=c.args.empty() || !c.args[0] ? nullptr : c.args[0]->instance ? c.args[0]->instance :
                         c.args[0]->object>=0 ? machine->wrap(c.args[0]->object) : nullptr;
        if (!w || !player) return;
        Value& d=player->values["OnEndReached"];
        d.name="OnEndReached";
        d.kind=Kind::inlineMulticast;
        Value b;
        b.kind=Kind::delegate;
        b.instance=w;
        b.s="OnLogoMovieFinished";
        d.items.push_back(b);
        w->values["@logoPlayer"]=makeObject(player);
    };
    // BCS_ButtonGuideGlyph: native RefreshGlyph and SetAction of the button guide glyph widget.
    m.natives["BCS_ButtonGuideGlyph.RefreshGlyph"]=[this](Call& c) {
        if (Widget* w=widget(c)) refreshGlyph(*w);
    };
    m.natives["BCS_ButtonGuideGlyph.SetAction"]=[this,set](Call& c) {
        if (Widget* w=widget(c)) {
            set(*w,"Action",arg(c,0));
            refreshGlyph(*w);
        }
    };
    // UPaperFlipbook::GetNumFrames/GetSpriteAtFrame and MakeBrushFromSprite: WB_PaperFlipbook, the
    // coin of the last chance (R083).
    auto flipFrames=[this](Call& c) -> const Value* {
        if (!c.self) return nullptr;
        auto it=c.self->values.find("KeyFrames");
        if (it!=c.self->values.end() && it->second.kind!=Kind::unknown) return &it->second;
        return c.self->object>=0 ? machine->objects.property(c.self->object,"KeyFrames") : nullptr;
    };
    auto frameRun=[](const Value& item) -> std::int64_t { const Value* run=item.field("FrameRun"); return run ? integer(*run) : 1; };
    m.natives["PaperFlipbook.GetNumFrames"]=[this,flipFrames,frameRun](Call& c) {
        std::int64_t n=0;
        if (const Value* frames=flipFrames(c)) for (const auto& item:frames->items) n+=frameRun(item);
        c.result=makeInt(n);
        if (c.self) prepareBook(c.self->object);
    };
    m.natives["PaperFlipbook.GetSpriteAtFrame"]=[this,flipFrames,frameRun](Call& c) {
        std::int64_t at=c.args.empty() || !c.args[0] ? 0 : integer(*c.args[0]);
        c.result=makeObject(nullptr);
        if (at<0) return;
        if (const Value* frames=flipFrames(c)) for (const auto& item:frames->items) {
            if (at<frameRun(item)) {
                const Value* sprite=item.field("Sprite");
                const int k=sprite ? machine->resolve(*sprite) : -1;
                if (k>=0) c.result=makeObject(machine->wrap(k));
                return;
            }
            at-=frameRun(item);
        }
    };
    m.natives["PaperSpriteBlueprintLibrary.MakeBrushFromSprite"]=[](Call& c) {
        Value brush, resource=c.args.empty() || !c.args[0] ? Value{} : *c.args[0], size, x, y;
        auto side=[&](std::size_t k) { return makeFloat(c.args.size()>k && c.args[k] ? number(*c.args[k]) : 0.0); };
        brush.kind=Kind::structure;
        brush.type="SlateBrush";
        resource.name="ResourceObject";
        size.kind=Kind::structure;
        size.name="ImageSize";
        x=side(1); x.name="X";
        y=side(2); y.name="Y";
        size.items={std::move(x),std::move(y)};
        brush.items={std::move(size),std::move(resource)};
        c.result=std::move(brush);
    };
    // UPaperFlipbook::GetTotalDuration: sum of FrameRun over KeyFrames divided by FramesPerSecond.
    // Missing FrameRun defaults to 1, missing FramesPerSecond to 15 (UE defaults).
    m.natives["PaperFlipbook.GetTotalDuration"]=[this](Call& c) {
        double d=0;
        if (c.self) {
            auto prop=[&](const char* n)->const Value* {
                auto it=c.self->values.find(n);
                if (it!=c.self->values.end() && it->second.kind!=Kind::unknown) return &it->second;
                return c.self->object>=0 ? machine->objects.property(c.self->object,n) : nullptr;
            };
            const Value* fps=prop("FramesPerSecond");
            const double rate=fps ? number(*fps) : 15.0;
            if (rate>0) {
                std::int64_t runs=0;
                if (const Value* frames=prop("KeyFrames"))
                    for (const auto& item:frames->items) {
                        const Value* run=item.field("FrameRun");
                        runs+=run ? integer(*run) : 1;
                    }
                d=double(runs)/rate;
            }
        }
        c.result=makeFloat(d);
        if (machine && machine->trace) machine->trace("flipbook duration "+std::to_string(d));
    };
    // BCS_SkipButton (x64 0x144E5AFF0..0x144E5BDC0): the skip button of a comic or growth
    // screen. Available flag, pressed lock (one request per ResetSkip) and OnSkipRequested
    // broadcast; SetSkipAvailable(false) disables requests.
    {
        auto flagOf=[&](Widget* w,const char* name,bool def)->bool {
            if (!w) return def;
            auto it=w->values.find(name);
            return it!=w->values.end() && it->second.kind!=Kind::unknown ? truth(it->second) : def;
        };
        auto putFlag=[&](Widget* w,const char* name,bool value) {
            if (!w) return;
            Value v=makeBool(value);
            v.name=name;
            w->values[name]=std::move(v);
            w->touch();
        };
        auto requestSkip=[flagOf,putFlag](Call& c)->bool {
            Widget* w=widget(c);
            if (!w) return false;
            if (!flagOf(w,"@skipAvailable",true) || flagOf(w,"@skipPressed",false)) return false;
            putFlag(w,"@skipPressed",true);
            auto d=w->values.find("OnSkipRequested");
            if (d!=w->values.end()) c.vm.broadcast(d->second);
            if (c.vm.trace) c.vm.trace("skip requested "+w->cls);
            return true;
        };
        m.natives["BCS_SkipButton.SetSkipAvailable"]=[putFlag](Call& c) {
            if (Widget* w=widget(c)) putFlag(w,"@skipAvailable",truth(arg(c,0)));
        };
        m.natives["BCS_SkipButton.ResetSkip"]=[putFlag](Call& c) {
            if (Widget* w=widget(c)) putFlag(w,"@skipPressed",false);
        };
        m.natives["BCS_SkipButton.IsSkipAvailable"]=[flagOf](Call& c) {
            c.result=makeBool(flagOf(widget(c),"@skipAvailable",true));
        };
        m.natives["BCS_SkipButton.IsSkipPressed"]=[flagOf](Call& c) {
            c.result=makeBool(flagOf(widget(c),"@skipPressed",false));
        };
        m.natives["BCS_SkipButton.RequestSkip"]=[requestSkip](Call& c) {
            c.result=makeBool(requestSkip(c));
        };
        m.natives["BCS_SkipButton.HandleButtonClicked"]=[requestSkip](Call& c) {
            requestSkip(c);
        };
        m.natives["BCS_SkipButton.HandleInputTypeChanged"]=[](Call&) {};
        m.natives["BCS_SkipButton.IsFocusedByNavigation"]=[](Call& c) { c.result=makeBool(false); };
        m.natives["BCS_SkipButton.OnNavigationFocusChanged"]=[](Call&) {};
    }
    // Game settings screen natives and persistence (R035): needs Screen for the widget.
    {
        std::string ini;
        std::vector<pv::io::Byte> data;
        if (mount.pakFile("PUKEY_GODDESS_SHOT_TRICK/Config/DefaultGame.ini",data)==pv::io::Status::ok)
            ini.assign(data.begin(),data.end());
        pv::settings::attach(m,*this,ini);
    }
    // Difficulty dialog preview: SelectDifficulty/OnPreviewChanged are triggered when the dialog
    // enters the viewport (OpenDifficultySelect) and whenever UINav changes SelectedDifficulty;
    // the native dialog code does the same in its construction and navigation callbacks.
    m.tickers.push_back([this](double) {
        if (!machine) return;
        const auto list=viewport;
        for (auto& entry:list) {
            Widget* dialog=entry.second;
            if (!dialog) continue;
            if (machine->nativeClass(dialog->classObject)!="BCS_DifficultySelectDialog") continue;
            const Value* selected=get(*dialog,"SelectedDifficulty");
            const std::int64_t want=selected && selected->kind!=Kind::unknown ? integer(*selected) : 0;
            auto it=dialog->values.find("@previewDifficulty");
            if (it==dialog->values.end() || it->second.kind==Kind::unknown || integer(it->second)!=want)
                applyDifficultyDialog(*this,*dialog,want);
        }
    });
    m.fallback=library;
}
// C++ parts of NativePreConstruct after the Blueprint event, for native classes of the game.
void Screen::nativePreConstruct(Widget& w) {
    const std::string nc=machine->nativeClass(w.classObject);
    bacchusPreConstruct(w,nc);
    pv::settings::nativeConstruct(*this,w,nc);
    if (nc=="BCS_CommonFrameWidget") refreshCommonFrame(*this,w);
    touchLayout();
    if (nc=="UINavComponent" || o.isA(nc,"UINavComponent")) {
        // UINav: UUINavComponent::NativePreConstruct applies text, font, colour and style
        // overrides to NavText and NavButton.
        Widget* text=w.tree ? find(*w.tree,"NavText") : nullptr;
        Widget* button=w.tree ? find(*w.tree,"NavButton") : nullptr;
        auto put=[](Widget& t,const char* n,const Value& v) { Value& d=t.values[n]; assign(d,v); d.name=n; t.touch(); };
        if (text) {
            const Value* ct=get(w,"ComponentText");
            if (ct && !this->text(*ct).empty()) put(*text,"Text",*ct);
            const Value* useFont=get(w,"bOverride_Font");
            if (useFont && truth(*useFont)) if (const Value* f=get(w,"FontOverride")) put(*text,"Font",*f);
            const Value* useColor=get(w,"bUseTextColor");
            if (useColor && truth(*useColor)) if (const Value* c=get(w,"TextDefaultColor")) put(*text,"ColorAndOpacity",*c);
        }
        const Value* useStyle=get(w,"bOverride_Style");
        if (button && useStyle && truth(*useStyle)) if (const Value* st=get(w,"StyleOverride")) put(*button,"WidgetStyle",*st);
    }
}
Widget* Screen::createNative(const char* nativeClass) {
    auto w=std::make_unique<Widget>();
    w->cls=nativeClass;
    w->native=nativeClass;
    w->classObject=-1;
    w->object=-1;
    w->revision=&revision;
    w->measureDirty=w->arrangeDirty=true;
    Widget* raw=w.get();
    created.push_back(std::move(w));
    return raw;
}
Widget* Screen::createWidget(int classObject) {
    if (classObject<0) return nullptr;
    pv::watchdog::Scope createScope("umg/create");
    auto w=create(o.all[std::size_t(classObject)].package);
    if (!w) return nullptr;
    Widget* raw=w.get();
    created.push_back(std::move(w));
    if (machine) {
        std::function<void(Widget&)> init=[&](Widget& x) {
            if (x.tree) init(*x.tree);
            for (auto& ch:x.children) init(*ch);
            if (x.native!="UserWidget") return;
            bindComponents(x);
            pv::watchdog::Scope eventScope("umg/init");
            machine->event(&x,"OnInitialized");
        };
        init(*raw);
    }
    return raw;
}
void Screen::constructWidget(Widget& w) {
    touchLayout();
    if (!machine) return;
    pv::watchdog::Scope constructScope("umg/construct");
    std::function<void(Widget&)> build=[&](Widget& x) {
        if (x.constructed) return;
        x.constructed=true;
        if (x.tree) build(*x.tree);
        // R067: a WidgetSwitcher shows one child; widgets in the other pages (the skill-card
        // fan of WB_MainGame_BeforeStart_V2 has one box of 1..10 cards per hand size, 55 card
        // widgets total) are constructed when their page is activated instead of every time
        // the screen is shown.
        const bool switcher=x.native=="WidgetSwitcher";
        for (std::size_t k=0;k<x.children.size();++k) {
            if (switcher && int(k)!=x.activeIndex) continue;
            build(*x.children[k]);
        }
        if (x.native!="UserWidget") return;
        {
            pv::watchdog::Scope eventScope("umg/preconstruct");
            machine->event(&x,"PreConstruct",{makeBool(false)});
        }
        nativePreConstruct(x);
        {
            pv::watchdog::Scope eventScope("umg/construct-event");
            machine->event(&x,"Construct");
        }
    };
    build(w);
}
Widget* Screen::adopt(Widget& panel,Widget& child,const std::string& slotClass) {
    std::unique_ptr<Widget> owned;
    for (auto it=created.begin();it!=created.end();++it) if (it->get()==&child) { owned=std::move(*it); created.erase(it); break; }
    if (!owned) return nullptr;                  // already in a tree
    owned->parent=&panel;
    owned->outer=&panel;
    owned->slot=-1;
    owned->slotInstance=pv::io::Instance{};
    owned->slotInstance.cls=slotClass;
    owned->slotInstance.outer=&panel;
    std::function<void(Widget&)> setRevision=[&](Widget& x) {
        x.revision=panel.revision ? panel.revision : &revision;
        x.slotInstance.revision=x.revision;
        if (x.tree) setRevision(*x.tree);
        for (auto& ch:x.children) setRevision(*ch);
    };
    setRevision(*owned);
    touchLayout();
    Widget* raw=owned.get();
    panel.children.push_back(std::move(owned));
    constructWidget(*raw);
    return raw;
}
Widget* Screen::transplant(Widget& panel,Widget& child,std::size_t at) {
    Widget* from=child.parent;
    if (!from) return nullptr;
    std::unique_ptr<Widget> owned;
    for (auto it=from->children.begin();it!=from->children.end();++it)
        if (it->get()==&child) { owned=std::move(*it); from->children.erase(it); break; }
    if (!owned) return nullptr;
    owned->parent=&panel;
    owned->outer=&panel;
    owned->slotInstance.outer=&panel;
    std::function<void(Widget&)> setRevision=[&](Widget& x) {
        x.revision=panel.revision ? panel.revision : &revision;
        x.slotInstance.revision=x.revision;
        if (x.tree) setRevision(*x.tree);
        for (auto& ch:x.children) setRevision(*ch);
    };
    setRevision(*owned);
    touchLayout();
    panel.children.insert(panel.children.begin()+std::ptrdiff_t(std::min(at,panel.children.size())),std::move(owned));
    return &child;
}
namespace {
void resetConstructed(Widget& w) {
    w.constructed=false;
    if (w.tree) resetConstructed(*w.tree);
    for (auto& c:w.children) resetConstructed(*c);
}
}
void Screen::clearChildren(Widget& panel) {
    // Nothing of the panel may stay in them: it can be deleted before they are.
    std::function<void(Widget&,std::uint64_t*)> own=[&](Widget& x,std::uint64_t* counter) {
        x.revision=x.slotInstance.revision=counter;
        if (x.tree) own(*x.tree,counter);
        for (auto& c:x.children) own(*c,counter);
    };
    for (auto& ch:panel.children) {
        ch->parent=nullptr;
        ch->outer=nullptr;
        ch->slotInstance.outer=ch.get();
        own(*ch,&ch->treeRevision);
        resetConstructed(*ch);
        created.push_back(std::move(ch));
    }
    panel.children.clear();
    touchLayout();
}
void Screen::addToViewport(Widget& w,int zOrder) {
    for (auto& v:viewport) if (v.second==&w) return;
    if (machine && machine->trace) machine->trace("viewport add "+w.cls+" z "+std::to_string(zOrder));
    touchLayout();
    w.held=0;
    constructWidget(w);
    auto at=viewport.begin();
    while (at!=viewport.end() && at->first<=zOrder) ++at;
    viewport.insert(at,{zOrder,&w});
}
void Screen::dropOrphanTimers() {
    auto shown=[this](const Widget* w) {
        while (w->parent) w=w->parent;
        if (w==notice) return true;
        for (auto& v:viewport) if (v.second==w) return true;
        return false;
    };
    for (std::size_t k=0;k<machine->timers.size();) {
        auto& t=machine->timers[k];
        const Widget* w=t.loop ? dynamic_cast<const Widget*>(t.target) : nullptr;
        t.orphan=w && !shown(w) ? t.orphan+1 : 0;
        if (t.orphan<=6) { ++k; continue; }
        if (machine->trace) machine->trace("timer of a removed "+w->cls+"."+t.function+" stops");
        machine->timers.erase(machine->timers.begin()+std::ptrdiff_t(k));
    }
}
void Screen::removeFromViewport(Widget& w) {
    for (auto it=viewport.begin();it!=viewport.end();++it) if (it->second==&w) {
        viewport.erase(it);
        touchLayout();
        if (machine) machine->event(&w,"Destruct");
        resetConstructed(w);
        return;
    }
}
void Screen::showNotice(Widget& w) {
    if (notice==&w) return;
    hideNotice();
    if (machine && machine->trace) machine->trace("notice "+w.cls+" t="+std::to_string(machine->now));
    constructWidget(w);
    notice=&w;
    touchLayout();
}
void Screen::hideNotice() {
    if (!notice) return;
    Widget* w=notice;
    notice=nullptr;
    if (machine) machine->event(w,"Destruct");
    resetConstructed(*w);
    touchLayout();
}
namespace {
// The notice joins the windows only while they are laid out or drawn.
struct NoticeOnTop {
    std::vector<std::pair<int,Widget*>>& list;
    bool on;
    NoticeOnTop(std::vector<std::pair<int,Widget*>>& windows,Widget* notice):list(windows),on(notice!=nullptr) { if (on) list.push_back({12000,notice}); }
    ~NoticeOnTop() { if (on) list.pop_back(); }
    NoticeOnTop(const NoticeOnTop&)=delete;
    NoticeOnTop& operator=(const NoticeOnTop&)=delete;
};
}
// A fitted text changed its size: lay it out again now, or it is seen shrinking over several frames.
bool Screen::settleFit(const std::vector<std::pair<int,Widget*>>& roots,float width,float height) {
    bool any=false;
    for (int k=0;k<12 && fitPending;++k) {
        fitPending=false;
        for (auto& v:roots) if (v.second && markFitDirty(*v.second)) { layoutPass(*v.second,width,height); any=true; }
    }
    return any;
}
void Screen::layoutViewport(float width,float height) {
    const NoticeOnTop onTop(viewport,notice);
    if (const Widget* menu=pauseui::overlayTop()) {
        const auto first=std::find_if(viewport.begin(),viewport.end(),[menu](const auto& v) { return v.second==menu; });
        if (first!=viewport.end()) {
            // R066: over a cached blurred backdrop only the pause menu and its windows need layout.
            const bool sizeChanged=width!=lastLayoutW || height!=lastLayoutH;
            const bool full=layoutDirty || sizeChanged;
            const bool widthPass=layoutChanged && !full;
            bool changed=false;
            for (auto v=first;v!=viewport.end();++v) {
                layoutChanged=false;
                if (full) markAllDirty(*v->second);
                else if (widthPass) markWidthDirty(*v->second);
                if (v->second->measureDirty || v->second->arrangeDirty) layoutPass(*v->second,width,height);
                changed|=layoutChanged;
            }
            changed|=settleFit(std::vector<std::pair<int,Widget*>>(first,viewport.end()),width,height);
            layoutChanged=changed;
            if (layoutChanged) ++revision;
            layoutDirty=false;
            lastLayoutW=width; lastLayoutH=height;
            return;
        }
    }
    if (!layoutDirty && width==lastLayoutW && height==lastLayoutH && !layoutChanged) {
        bool any=false;
        for (auto& v:viewport) if (v.second && (v.second->measureDirty || v.second->arrangeDirty)) { any=true; break; }
        if (!any) { layoutChanged=false; return; }
    }
    const bool sizeChanged=width!=lastLayoutW || height!=lastLayoutH;
    const bool full=layoutDirty || sizeChanged;
    const bool widthPass=layoutChanged && !full;
    layoutChanged=false;
    const auto list=viewport;
    bool anyChanged=false;
    static const Screen* rootsScreen=nullptr;
    static std::vector<Widget*> widthPassRoots;
    if (rootsScreen!=this) { rootsScreen=this; widthPassRoots.clear(); }
    if (widthPass) {
        // R066: only roots whose rects actually changed need the width re-pass; previously
        // every root with an auto-wrapped text block was re-laid on every typed character.
        std::vector<Widget*> roots=std::move(widthPassRoots);
        widthPassRoots.clear();
        std::vector<Widget*> next;
        // The other roots still take what has changed in them since: skipped, they were drawn for
        // one frame with the rects of the time before (R083).
        for (auto& v:list) {
            Widget* root=v.second;
            if (!root) continue;
            if (std::find(roots.begin(),roots.end(),root)!=roots.end()) markWidthDirty(*root);
            if (!root->measureDirty && !root->arrangeDirty) continue;
            layoutChanged=false;
            layoutPass(*root,width,height);
            if (layoutChanged) { anyChanged=true; next.push_back(root); }
        }
        widthPassRoots=std::move(next);
        layoutChanged=anyChanged;
    } else {
        widthPassRoots.clear();
        std::vector<Widget*> next;
        for (auto& v:list) {
            Widget* root=v.second;
            if (!root) continue;
            if (full) markAllDirty(*root);
            if (!root->measureDirty && !root->arrangeDirty) continue;
            layoutChanged=false;
            layoutPass(*root,width,height);
            if (layoutChanged) { anyChanged=true; next.push_back(root); }
        }
        widthPassRoots=std::move(next);
        layoutChanged=anyChanged;
    }
    anyChanged|=settleFit(list,width,height);
    if (anyChanged) ++revision;
    layoutDirty=false;
    lastLayoutW=width; lastLayoutH=height;
}
void Screen::drawViewport(pv::io::Byte* rgba,int width,int height,float scale) {
    const NoticeOnTop onTop(viewport,notice);
    const auto list=viewport;
    if (const Widget* menu=pauseui::overlayTop()) {
        bool above=false;
        for (auto& v:list) {
            // R066: the menu above its full-screen BackgroundBlur, then the windows over it.
            if (v.second==menu) { above=true; pauseui::setSkipUntilBlur(true); }
            if (above) draw(*v.second,rgba,width,height,scale);
            pauseui::setSkipUntilBlur(false);
        }
        if (above) return;
    }
    for (auto& v:list) draw(*v.second,rgba,width,height,scale);
}
void Screen::construct(Widget& root) {
    touchLayout();
    if (!machine) return;
    std::function<void(Widget&)> bind=[&](Widget& w) {
        if (w.tree) bind(*w.tree);
        for (auto& c:w.children) bind(*c);
        if (w.native=="UserWidget") bindComponents(w);
    };
    bind(root);
    std::function<void(Widget&,const char*)> visit=[&](Widget& w,const char* event) {
        if (w.tree) visit(*w.tree,event);
        for (auto& c:w.children) visit(*c,event);
        if (w.native!="UserWidget") return;
        if (!std::strcmp(event,"PreConstruct")) machine->event(&w,"PreConstruct",{makeBool(false)});
        else machine->event(&w,event);
    };
    visit(root,"OnInitialized");
    std::function<void(Widget&)> build=[&](Widget& w) {
        if (w.tree) build(*w.tree);
        for (auto& c:w.children) build(*c);
        if (w.native!="UserWidget") return;
        machine->event(&w,"PreConstruct",{makeBool(false)});
        nativePreConstruct(w);
        machine->event(&w,"Construct");
    };
    build(root);
}
}
