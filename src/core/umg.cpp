#include "core/umg.hpp"
#include "core/umg_pause.hpp"
#include "core/media.hpp"
#include "core/gfx.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>

namespace pv::ui {
using namespace pv::io;
namespace pauseui {
namespace { Widget* gOverlayTop=nullptr; bool gSkip=false; }
void setOverlayTop(Widget* top) { gOverlayTop=top; }
Widget* overlayTop() { return gOverlayTop; }
void setSkipUntilBlur(bool skip) { gSkip=skip; }
bool skipUntilBlur() { return gSkip; }
}
namespace {
const Value* field(const Value* v,const char* n) { return v ? v->field(n) : nullptr; }
float num(const Value* v,float def) {
    if (!v) return def;
    switch (v->kind) {
    case Kind::float32: case Kind::float64: return float(v->f);
    case Kind::unknown: return def;
    default: return float(v->i);
    }
}
// Native defaults of UMG classes and structs (UE C++ constructors), by class and value path.
struct Default { const char* cls; const char* path; float value; };
constexpr Default defaults[]={
    {"CanvasPanelSlot","LayoutData.Offsets.Right",100},{"CanvasPanelSlot","LayoutData.Offsets.Bottom",30},
    {"OverlaySlot","HorizontalAlignment",1},{"OverlaySlot","VerticalAlignment",1},
    {"ButtonSlot","Padding.Left",4},{"ButtonSlot","Padding.Top",2},{"ButtonSlot","Padding.Right",4},
    {"ButtonSlot","Padding.Bottom",2},{"ButtonSlot","HorizontalAlignment",2},{"ButtonSlot","VerticalAlignment",2},
    {"ScaleBoxSlot","HorizontalAlignment",2},{"ScaleBoxSlot","VerticalAlignment",2},
    {"VerticalBoxSlot","Size.Value",1},{"HorizontalBoxSlot","Size.Value",1},
    {"Widget","RenderOpacity",1},{"Widget","RenderTransform.Scale.X",1},{"Widget","RenderTransform.Scale.Y",1},
    {"Widget","RenderTransformPivot.X",0.5f},{"Widget","RenderTransformPivot.Y",0.5f},
    {"Image","Brush.ImageSize.X",32},{"Image","Brush.ImageSize.Y",32},{"Image","Brush.DrawAs",3},
    {"TextBlock","Font.Size",24},{"TextBlock","LineHeightPercentage",1},
    {"TextBlock","ShadowOffset.X",1},{"TextBlock","ShadowOffset.Y",1},
    {"Spacer","Size.X",1},{"Spacer","Size.Y",1},{"Border","Padding.Left",4},{"Border","Padding.Top",2},
    {"Border","Padding.Right",4},{"Border","Padding.Bottom",2}};
constexpr const char* natives[]={"CanvasPanel","VerticalBox","HorizontalBox","Overlay","SizeBox","ScaleBox",
    "WidgetSwitcher","Border","Button","Image","TextBlock","RichTextBlock","Spacer","RetainerBox",
    "UniformGridPanel","GridPanel","WrapBox","ScrollBox","ProgressBar","CheckBox","Slider","UserWidget",
    "BackgroundBlur"};
// FSlateFontInfo::LetterSpacing is 1/1000 em of Font.Size in points (Slate layout units),
// whereas measureText derives em from the pixel size (Size*96/72); pass the equivalent value.
float measureSpaced(const std::vector<const FontFile*>& fonts,const std::string& s,float size,float letterSpacing) {
    return measureText(fonts,s,size,letterSpacing*72.0f/96.0f);
}
// Lines of a text block: explicit line breaks, then greedy wrapping at wrap layout units
// (spaces, and between CJK characters). wrap 0: no wrapping.
std::vector<std::string> wrapLines(const std::vector<const FontFile*>& fonts,const std::string& s,float size,float wrap,
                                   float letterSpacing=0,bool perCharacter=false) {
    std::vector<std::string> out;
    auto flush=[&](const std::string& p) {
        if (wrap<=0) { out.push_back(p); return; }
        std::vector<std::string> tokens;
        for (std::size_t i=0;i<p.size();) {
            const unsigned char c=static_cast<unsigned char>(p[i]);
            std::size_t len=c<0x80 ? 1 : c<0xe0 ? 2 : c<0xf0 ? 3 : 4;
            if (i+len>p.size()) len=p.size()-i;
            const bool wide=len>=3;                  // CJK and other wide scripts break anywhere
            if (c==' ' || wide || tokens.empty() || tokens.back()==" " ||
                static_cast<unsigned char>(tokens.back()[0])>=0xe0) tokens.push_back(p.substr(i,len));
            else tokens.back()+=p.substr(i,len);
            i+=len;
        }
        if (perCharacter) {
            // ETextWrappingPolicy::AllowPerCharacterWrapping: split an over-long word into
            // clusters that fit the wrap width.
            std::vector<std::string> split;
            for (auto& t:tokens) {
                if (measureSpaced(fonts,t,size,letterSpacing)<=wrap) { split.push_back(t); continue; }
                std::string part;
                for (std::size_t i=0;i<t.size();) {
                    const unsigned char c=static_cast<unsigned char>(t[i]);
                    std::size_t len=c<0x80 ? 1 : c<0xe0 ? 2 : c<0xf0 ? 3 : 4;
                    if (i+len>t.size()) len=t.size()-i;
                    const std::string ch=t.substr(i,len);
                    if (!part.empty() && measureSpaced(fonts,part+ch,size,letterSpacing)>wrap) { split.push_back(part); part.clear(); }
                    part+=ch;
                    i+=len;
                }
                if (!part.empty()) split.push_back(part);
            }
            tokens.swap(split);
        }
        std::string line;
        for (auto& t:tokens) {
            if (!line.empty() && measureSpaced(fonts,line+t,size,letterSpacing)>wrap) {
                while (!line.empty() && line.back()==' ') line.pop_back();
                out.push_back(line);
                line.clear();
                if (t==" ") continue;
            }
            line+=t;
        }
        out.push_back(line);
    };
    std::string para;
    for (char ch:s) {
        if (ch=='\n') { flush(para); para.clear(); }
        else if (ch!='\r') para+=ch;
    }
    flush(para);
    return out;
}
float textWrap(float wrapAt,bool autoWrap,float width) {
    if (wrapAt>0) return wrapAt;
    return autoWrap && width>0 ? width : 0;
}
// Percent-encoded token for the layout trace (spaces/newlines stay out of the key=value list).
[[maybe_unused]] std::string esc(const std::string& s) {
    static const char* hex="0123456789ABCDEF";
    std::string r;
    for (unsigned char c:s) {
        if ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'||c==':'||c=='/') r+=char(c);
        else { r+='%'; r+=hex[c>>4]; r+=hex[c&15]; }
    }
    return r;
}
U srgb(float linear) {
    linear=std::max(0.0f,std::min(1.0f,linear));
    const float s=linear<=0.0031308f ? linear*12.92f : 1.055f*std::pow(linear,1.0f/2.4f)-0.055f;
    return U(s*255.0f+0.5f);
}
struct Color { float r=1,g=1,b=1,a=1; };
thread_local Color gUmgForeground{1,1,1,1};   // Slate foreground attribute inherited down the tree
thread_local bool gUmgDisabled=false;         // the widget or one of its parents is not enabled
Color colorOf(const Value* v,Color def={},Color foreground={1,1,1,1}) {
    if (!v || v->kind==Kind::unknown) return def;
    // FSlateColor: ColorUseRule 2/3 use the inherited foreground instead of SpecifiedColor.
    if (const Value* rule=v->field("ColorUseRule")) {
        const int r=int(num(rule,0));
        if (r==2 || r==3) return foreground;
    }
    if (const Value* s=v->field("SpecifiedColor")) v=s;
    if (!v || v->kind==Kind::unknown) return def;
    const bool any=v->field("R") || v->field("G") || v->field("B") || v->field("A");
    if (!any) {
        // A serialized FLinearColor/FSlateColor with all fields zero is stored as an empty
        // structure (R041): black with alpha 0, not the fallback colour (e.g. Button styles
        // whose Normal TintColor is transparent black hid their content behind a white box).
        if (v->kind==Kind::structure) return {0,0,0,0};
        return def;
    }
    return {num(v->field("R"),0),num(v->field("G"),0),num(v->field("B"),0),num(v->field("A"),1)};
}
// Material properties collected along a MaterialInstance/Material parent chain (R040): blend
// mode and opacity-mask clip from BasePropertyOverrides/BlendMode, chroma key and simple
// scalar/vector parameters (opacity, glow colour), plus the child-first texture selection.
struct MatProps {
    gfx::MaterialBlend blend=gfx::MaterialBlend::Translucent;
    float alphaClip=0;
    bool chroma=false;
    float opacity=1;
    bool glow=false;
    Color glowColor{0,0,0,1};
    float glowMax=0, glowMin=0;
};
}  // namespace (continued in paint)
const std::vector<std::string>& Screen::wrappedLines(const std::vector<const FontFile*>& fonts,
    const std::string& text,float size,float wrap,float spacing,bool perChar) {
    const FontFile* primary=fonts.empty() ? nullptr : fonts[0];
    for (const auto& e:wrapCache)
        if (e.primary==primary && e.fontCount==int(fonts.size()) && e.text==text && e.size==size &&
            e.wrap==wrap && e.spacing==spacing && e.perChar==perChar) return e.lines;
    if (wrapCache.size()>=256) wrapCache.clear();
    WrapCacheEntry e;
    e.primary=primary; e.fontCount=int(fonts.size());
    e.text=text; e.size=size; e.wrap=wrap; e.spacing=spacing; e.perChar=perChar;
    e.lines=wrapLines(fonts,text,size,wrap,spacing,perChar);
    wrapCache.push_back(std::move(e));
    return wrapCache.back().lines;
}
float Screen::measuredWidth(const std::vector<const FontFile*>& fonts,const std::string& text,float size,float spacing) {
    const FontFile* primary=fonts.empty() ? nullptr : fonts[0];
    for (const auto& e:widthCache)
        if (e.primary==primary && e.fontCount==int(fonts.size()) && e.text==text &&
            e.size==size && e.spacing==spacing) return e.width;
    if (widthCache.size()>=512) widthCache.clear();
    const float width=measureSpaced(fonts,text,size,spacing);
    widthCache.push_back({primary,int(fonts.size()),text,size,spacing,width});
    return width;
}

const std::string& Widget::name(const Objects& o) const {
    static const std::string none;
    return object>=0 ? o.all[std::size_t(object)].name : none;
}
Screen::Screen(Mount& m,const std::string& lang) : mount(m),o(*m.objects()),language(lang) {}

// A path through struct fields ("LayoutData.Offsets.Right"): runtime values, then each object of
// the archetype chain (struct fields absent there come from the next archetype), then defaults.
namespace {
// Path lookups on the hot layout/paint path: compare components in place (no std::string).
const Value* fieldN(const Value* v,const char* s,std::size_t n) {
    if (!v) return nullptr;
    for (auto& f:v->items)
        if (f.name.size()==n && std::memcmp(f.name.data(),s,n)==0) return &f;
    return nullptr;
}
const Value* walkPath(const Value* v,const char* rest) {
    while (v && *rest) {
        if (const Value* zero=Objects::zeroField(*v)) return zero;
        const char* dot=std::strchr(rest,'.');
        const std::size_t n=dot ? std::size_t(dot-rest) : std::strlen(rest);
        v=fieldN(v,rest,n);
        rest=dot ? dot+1 : "";
    }
    return v;
}
const Value* lookup(const Objects& o,const ValueMap& values,int object,const char* path) {
    // One pass over the path gives the hash of its first name (runtime values) and of all of it
    // (the cooked value of the archetype chain, cached in Objects).
    pv::NameHash hash;
    const char* end=path;
    for (;*end && *end!='.';++end) hash.add(*end);
    if (!values.empty()) {
        const auto it=values.find(std::string_view(path,std::size_t(end-path)),hash.a);
        if (it!=values.end()) if (const Value* v=walkPath(&it->second,*end ? end+1 : "")) return v;
    }
    for (;*end;++end) hash.add(*end);
    return o.propertyPath(object,path,hash);
}
}
const Value* Screen::get(const Widget& w,const char* path) const {
    return lookup(o,w.values,w.object,path);
}
const Value* Screen::slotValue(const Widget& w,const char* path) const {
    return lookup(o,w.slotInstance.values,w.slot,path);
}
namespace {
float nativeDefault(const Objects& o,const std::string& cls,const char* path,float def) {
    // Most paths have no native default: the first characters decide.
    for (auto& d:defaults) if (d.path[0]==path[0] && !std::strcmp(d.path,path) && (cls==d.cls || o.isA(cls,d.cls))) return d.value;
    return def;
}
// The native default is only searched for when the value itself is missing.
float numberOr(const Objects& o,const Value* v,const std::string& cls,const char* path,float def) {
    return num(v,!v || v->kind==Kind::unknown ? nativeDefault(o,cls,path,def) : def);
}
}
#define WNUM(w,path,def) numberOr(o,get(w,path),(w).cls,path,def)
#define SNUM(w,path,def) numberOr(o,slotValue(w,path),(w).slotInstance.cls,path,def)

int Screen::treeOf(int classObject) const {
    for (std::size_t k=0;k<o.all.size();++k)
        if (o.all[k].outer==classObject && o.all[k].cls=="WidgetTree") return int(k);
    return -1;
}
std::unique_ptr<Widget> Screen::instance(int object,Widget* parent) {
    auto w=std::make_unique<Widget>();
    ++made;
    w->object=object;
    w->parent=parent;
    w->outer=parent;
    w->revision=parent && parent->revision ? parent->revision : &revision;
    w->measureDirty=w->arrangeDirty=true;
    const Object& ob=o.all[std::size_t(object)];
    w->cls=ob.cls;
    w->classObject=ob.classObject;
    for (auto* n:natives) if (w->cls==n || o.isA(w->cls,n)) { w->native=n; break; }
    if (w->native.empty()) missing.push_back("class "+w->cls);
    if (w->native=="UserWidget") {
        int cls=ob.classObject;
        for (int depth=0;cls>=0 && depth<8;++depth) {
            const int tree=treeOf(cls);
            if (tree>=0) {
                if (const Value* root=o.property(tree,"RootWidget")) if (root->object>=0) w->tree=instance(root->object,w.get());
                break;
            }
            // Widget Blueprint without its own tree: the parent Blueprint class's tree.
            const Object& c=o.all[std::size_t(cls)];
            cls=c.archetype>=0 ? o.all[std::size_t(c.archetype)].classObject : -1;
        }
        return w;
    }
    if (const Value* slots=o.property(object,"Slots"))
        for (auto& ref:slots->items) {
            if (ref.object<0) continue;
            const Value* content=o.property(ref.object,"Content");
            if (!content || content->object<0) continue;
            auto child=instance(content->object,w.get());
            child->slot=ref.object;
            child->slotInstance.object=ref.object;
            child->slotInstance.cls=o.all[std::size_t(ref.object)].cls;
            child->slotInstance.outer=w.get();
            child->slotInstance.revision=child->revision;
            w->children.push_back(std::move(child));
        }
    return w;
}
std::unique_ptr<Widget> Screen::create(const std::string& package) {
    const std::string leaf=package.substr(package.rfind('/')+1);
    const int cls=o.find(package,leaf+"_C");
    const int cdo=o.find(package,"Default__"+leaf+"_C");
    if (cls<0) { missing.push_back("package "+package); return nullptr; }
    auto w=std::make_unique<Widget>();
    w->object=cdo;
    w->cls=leaf+"_C";
    w->classObject=cls;
    w->native="UserWidget";
    w->revision=&w->treeRevision;
    w->measureDirty=w->arrangeDirty=true;
    const int tree=treeOf(cls);
    if (tree>=0) if (const Value* root=o.property(tree,"RootWidget")) if (root->object>=0) w->tree=instance(root->object,w.get());
    return w;
}
Widget* Screen::find(Widget& root,const std::string& name) {
    if (root.name(o)==name) return &root;
    if (root.tree) if (Widget* f=find(*root.tree,name)) return f;
    for (auto& c:root.children) if (Widget* f=find(*c,name)) return f;
    return nullptr;
}
std::string Screen::counts() const {
    std::size_t nodes=0, values=0, off=0;
    std::function<void(const Widget&)> walk=[&](const Widget& w) {
        ++nodes; values+=w.values.size()+w.frame.size()+w.slotInstance.values.size();
        if (w.tree) walk(*w.tree);
        for (auto& c:w.children) walk(*c);
    };
    for (auto& w:created) {
        const std::size_t before=nodes;
        walk(*w);
        bool shown=w->parent!=nullptr;
        for (auto& v:viewport) shown|=v.second==w.get();
        if (!shown) off+=nodes-before;
    }
    return "widgets "+std::to_string(nodes)+" (off the screen "+std::to_string(off)+") with values "+std::to_string(values)+" created "+std::to_string(created.size())+" proxies "+std::to_string(proxies.size())+" dynamic "+std::to_string(dynamic.size())+
        " players "+std::to_string(players.size())+" viewport "+std::to_string(viewport.size());
}
std::string Screen::text(const Value& v) const {
    std::string out;
    if (vm::localized(o,v,language,out) || o.localize(v,"en",out)) return out;
    return v.s;
}

// Font: Font object's composite font; the typeface entry named TypefaceFontName.
const FontFile* Screen::face(int fontFace) {
    auto it=faces.find(fontFace);
    if (it!=faces.end()) return it->second.get();
    pv::watchdog::Scope fontScope("load/font");
    auto& slot=faces[fontFace];
    if (fontFace<0) return nullptr;
    const std::string& pkg=o.all[std::size_t(fontFace)].package;
    std::string path;
    if (!pkg.compare(0,6,"/Game/")) path="PUKEY_GODDESS_SHOT_TRICK/Content/"+pkg.substr(6)+".ufont";
    else if (!pkg.compare(0,8,"/Engine/")) path="Engine/Content/"+pkg.substr(8)+".ufont";
    // Large compressed TrueType fonts are read lazily block by block from the PAK: only the
    // tables and glyph outlines actually needed are decompressed (the CJK fallback face is
    // 43 MB; a single triangle glyph used to cost the whole file on the first frame).
    if (!path.empty()) {
        if (const Pak* pak=mount.pak()) {
            PakFile file;
            if (pak->find(path,file) && file.size>1024u*1024u) {
                if (auto lazy=pak->reader(file)) {
                    Byte head[4];
                    if (lazy->read(0,head,4)) {
                        const U n=U(head[0]|(head[1]<<8)|(head[2]<<16)|(head[3]<<24));
                        if (n<=file.size-4) {
                            auto f=std::make_unique<FontFile>();
                            if (f->openLazy(std::move(lazy),4,n)) { slot=std::move(f); return slot.get(); }
                        }
                    }
                }
            }
        }
    }
    std::vector<Byte> wrapped;
    {
        pv::watchdog::Scope ioScope("font/io");
        if (path.empty() || mount.pakFile(path,wrapped)!=Status::ok || wrapped.size()<4) { missing.push_back("font "+path); return nullptr; }
    }
    const U n=U(wrapped[0]|(wrapped[1]<<8)|(wrapped[2]<<16)|(wrapped[3]<<24));
    if (n>wrapped.size()-4) return nullptr;
    auto f=std::make_unique<FontFile>();
    if (!f->open(std::vector<Byte>(wrapped.begin()+4,wrapped.begin()+4+n))) { missing.push_back("font format "+path); return nullptr; }
    slot=std::move(f);
    return slot.get();
}
std::vector<const FontFile*> Screen::fontFor(const Value* font,const std::string& sample) {
    for (const auto& e:fontCache)
        if (e.font==font && e.text==sample) return e.faces;
    std::vector<const FontFile*> out;
    // Faces in order of preference; one is loaded only while some code point of the text is
    // not covered yet (fallback CJK faces stay unloaded for Latin text).
    std::vector<U> points;
    codepoints(sample,points);
    std::vector<bool> covered(points.size(),false);
    std::size_t left=points.size();
    std::vector<int> tried;
    const Value* object=field(font,"FontObject");
    const std::string typeface=field(font,"TypefaceFontName") ? field(font,"TypefaceFontName")->s : std::string("Default");
    if (object && object->object>=0) {
        const Value* composite=o.property(object->object,"CompositeFont");
        // One face of a typeface entry: face name matching the font's TypefaceFontName, else
        // the first entry (Slate's TypefaceFontName "Default" falls back to the first entry).
        // allowed[k] restricts which code points of the sample this face may cover: the
        // FCompositeSubFont CharacterRanges determine where a sub-typeface is used (without
        // it NotoEmoji's emoji-presentation box glyph would cover U+25C0 instead of the
        // fallback serif font's plain triangle arrow, R041).
        auto addFace=[&](const Value* tf,const std::vector<bool>* allowed,bool allEntries) {
            const Value* fonts=field(tf,"Fonts");
            if (!fonts) return;
            auto tryEntry=[&](const Value* e) {
                if (!out.empty() && !left) return;
                // Skip candidate faces with no allowed, still uncovered code point: loading
                // them (and reporting unsupported fonts such as CFF MinSans) is unnecessary.
                bool needed=out.empty();
                for (std::size_t k=0;k<points.size() && !needed;++k)
                    needed=!covered[k] && (!allowed || (*allowed)[k]);
                if (!needed) return;
                const Value* faceRef=field(field(e,"Font"),"FontFaceAsset");
                if (!faceRef || faceRef->object<0) return;
                if (std::find(tried.begin(),tried.end(),faceRef->object)!=tried.end()) return;
                tried.push_back(faceRef->object);
                const FontFile* f=face(faceRef->object);
                if (!f) return;
                bool useful=out.empty();
                for (std::size_t k=0;k<points.size();++k) {
                    if (covered[k] || (allowed && !(*allowed)[k])) continue;
                    if (f->glyph(points[k])) { covered[k]=true; --left; useful=true; }
                }
                if (useful) out.push_back(f);
            };
            if (allEntries) {
                for (auto& e:fonts->items) tryEntry(&e);
                return;
            }
            const Value* pick=nullptr;
            for (auto& e:fonts->items) if (field(&e,"Name") && field(&e,"Name")->s==typeface) pick=&e;
            if (!pick && !fonts->items.empty()) pick=&fonts->items[0];
            if (pick) tryEntry(pick);
        };
        const Value* subs=field(composite,"SubTypefaces");
        // Default typeface first (the primary face is always added).
        addFace(field(composite,"DefaultTypeface"),nullptr,false);
        if (subs) for (auto& s:subs->items) {
            const Value* cultures=field(&s,"Cultures");
            if (cultures && !cultures->s.empty() && cultures->s.find(language)==std::string::npos) continue;
            std::vector<bool> allowed(points.size(),true);
            if (const Value* rg=field(&s,"CharacterRanges")) if (!rg->items.empty()) {
                allowed.assign(points.size(),false);
                for (auto& r:rg->items) {
                    const float lo=num(field(field(&r,"LowerBound"),"Value"),0);
                    const float hi=num(field(field(&r,"UpperBound"),"Value"),0);
                    for (std::size_t k=0;k<points.size();++k)
                        if (float(points[k])>=lo && float(points[k])<=hi) allowed[k]=true;
                }
            }
            addFace(field(&s,"Typeface"),&allowed,false);
        }
        // FallbackTypeface entries (SC, JA): all of them in order for remaining code points.
        if (const Value* fb=field(composite,"FallbackTypeface")) addFace(field(fb,"Typeface"),nullptr,true);
    }
    if (out.empty()) missing.push_back("font object");
    if (fontCache.size()>=256) fontCache.erase(fontCache.begin());
    fontCache.push_back({font,sample,out});
    return out;
}
float Screen::fontSize(const Value* font) const { return num(field(font,"Size"),24); }

void Screen::measure(Widget& w) {
    if (!w.measureDirty) return;
    pv::watchdog::setWidget(w.cls.c_str(),w.name(o).c_str());
    for (auto& c:w.children) measure(*c);
    if (w.tree) measure(*w.tree);
    w.desiredW=w.desiredH=0;
    if (WNUM(w,"Visibility",0)==1) return;                    // collapsed
    const std::string& n=w.native;
    auto padded=[&](const Widget& c,float& cw,float& ch) {
        cw=c.desiredW+SNUM(c,"Padding.Left",0)+SNUM(c,"Padding.Right",0);
        ch=c.desiredH+SNUM(c,"Padding.Top",0)+SNUM(c,"Padding.Bottom",0);
    };
    if (n=="UserWidget") { if (w.tree) { w.desiredW=w.tree->desiredW; w.desiredH=w.tree->desiredH; } }
    else if (n=="VerticalBox" || n=="HorizontalBox") {
        const bool v=n=="VerticalBox";
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;            // Collapsed children take no space
            float cw,ch; padded(*c,cw,ch);
            if (v) { w.desiredW=std::max(w.desiredW,cw); w.desiredH+=ch; }
            else { w.desiredH=std::max(w.desiredH,ch); w.desiredW+=cw; }
        }
    } else if (n=="CanvasPanel") {
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;            // Collapsed children take no space
            const bool autoSize=SNUM(*c,"bAutoSize",0)!=0;
            const float cw=autoSize ? c->desiredW : SNUM(*c,"LayoutData.Offsets.Right",100);
            const float ch=autoSize ? c->desiredH : SNUM(*c,"LayoutData.Offsets.Bottom",30);
            w.desiredW=std::max(w.desiredW,SNUM(*c,"LayoutData.Offsets.Left",0)+cw);
            w.desiredH=std::max(w.desiredH,SNUM(*c,"LayoutData.Offsets.Top",0)+ch);
        }
    } else if (n=="WidgetSwitcher") {
        // SWidgetSwitcher::ComputeDesiredSize: the active page only (inactive pages are hidden
        // and arranged by nothing; they do not take layout space).
        if (w.activeIndex>=0 && std::size_t(w.activeIndex)<w.children.size()) {
            Widget& c=*w.children[std::size_t(w.activeIndex)];
            if (WNUM(c,"Visibility",0)!=1) { float cw=0,ch=0; padded(c,cw,ch); w.desiredW=cw; w.desiredH=ch; }
        }
    } else if (n=="Image") {
        w.desiredW=WNUM(w,"Brush.ImageSize.X",32); w.desiredH=WNUM(w,"Brush.ImageSize.Y",32);
    } else if (n=="Spacer") {
        w.desiredW=WNUM(w,"Size.X",1); w.desiredH=WNUM(w,"Size.Y",1);
    } else if (n=="UniformGridPanel") {
        // SUniformGridPanel: slots carry Column/Row; the panel's SlotPadding is inside each
        // equal cell and MinDesiredSlotWidth/Height set the minimum cell size. Slots created in
        // code without Row/Column fall back to 3 implicit columns.
        int count=0;
        for (auto& c:w.children) if (WNUM(*c,"Visibility",0)!=1) ++count;
        int cols=0, rows=0, idx=0;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            int col=int(SNUM(*c,"Column",-1)), row=int(SNUM(*c,"Row",-1));
            if (col<0) col=idx%3;
            if (row<0) row=idx/3;
            cols=std::max(cols,col+1); rows=std::max(rows,row+1);
            ++idx;
        }
        cols=std::max(1,cols); rows=std::max(1,rows);
        const float pl=WNUM(w,"SlotPadding.Left",0), pt=WNUM(w,"SlotPadding.Top",0);
        const float pr=WNUM(w,"SlotPadding.Right",0), pb=WNUM(w,"SlotPadding.Bottom",0);
        float cw=WNUM(w,"MinDesiredSlotWidth",0), ch=WNUM(w,"MinDesiredSlotHeight",0);
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            cw=std::max(cw,c->desiredW+pl+pr);
            ch=std::max(ch,c->desiredH+pt+pb);
        }
        w.desiredW=cols*cw; w.desiredH=rows*ch;
    } else if (n=="TextBlock" || n=="RichTextBlock") {
        const Value* t=get(w,"Text");
        const std::string s=t ? text(*t) : std::string();
        const Value* font=get(w,"Font");
        auto fonts=fontFor(font,s);
        const bool fitted=w.fitSize>0;
        const float size=fitted ? w.fitSize : fontSize(font);
        const float spacing=num(field(font,"LetterSpacing"),0);
        const bool perChar=WNUM(w,"WrappingPolicy",0)!=0;       // AllowPerCharacterWrapping
        // Auto wrap uses the width arranged in the previous layout pass (Slate does the same
        // with the previous frame's geometry).
        const float wrapAt=fitted ? w.fitWrap : textWrap(WNUM(w,"WrapTextAt",0),WNUM(w,"AutoWrapText",0)!=0,w.rect.w);
        const auto& lines=wrappedLines(fonts,s,size,wrapAt,spacing,perChar);
        for (auto& l:lines) w.desiredW=std::max(w.desiredW,measuredWidth(fonts,l,size,spacing));
        w.desiredW=std::max(w.desiredW,WNUM(w,"MinDesiredWidth",0));
        w.desiredW+=WNUM(w,"Margin.Left",0)+WNUM(w,"Margin.Right",0);
        if (!fonts.empty()) {
            const FontFile* f=fonts[0];
            w.desiredH=float(lines.size())*float(f->ascent-f->descent)*f->scale(size*96.0f/72.0f)*WNUM(w,"LineHeightPercentage",1);
        }
        w.desiredH+=WNUM(w,"Margin.Top",0)+WNUM(w,"Margin.Bottom",0);
    } else if (n=="ProgressBar") {
        // SProgressBar::ComputeDesiredSize: the marquee image, 20 x 12 in the default style.
        const Value* size=field(field(get(w,"WidgetStyle"),"MarqueeImage"),"ImageSize");
        w.desiredW=num(field(size,"X"),20); w.desiredH=num(field(size,"Y"),12);
    } else if (n=="Slider") {
        // SSlider::ComputeDesiredSize: a fixed 200x24 box, swapped for vertical sliders
        // (the thumb image may be taller and is painted centred on the box).
        if (int(WNUM(w,"Orientation",0))==1) { w.desiredW=24; w.desiredH=200; }
        else { w.desiredW=200; w.desiredH=24; }
    } else if (n=="ScrollBox") {
        // SScrollBox desired size follows its single content widget plus the slot padding.
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            padded(*c,w.desiredW,w.desiredH);
        }
    } else if (n=="GridPanel") {
        // SGridPanel: column/row tracks sized by slots (span distributed evenly); fill
        // coefficients are applied in arrange.
        int cols=0, rows=0;
        struct Item { int col,row,cs,rs; float pl,pt,pr,pb; const Widget* w; };
        std::vector<Item> items;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const int col=std::max(0,int(SNUM(*c,"Column",0))), row=std::max(0,int(SNUM(*c,"Row",0)));
            const int cs=std::max(1,int(SNUM(*c,"ColumnSpan",1))), rs=std::max(1,int(SNUM(*c,"RowSpan",1)));
            cols=std::max(cols,col+cs); rows=std::max(rows,row+rs);
            items.push_back({col,row,cs,rs,SNUM(*c,"Padding.Left",0),SNUM(*c,"Padding.Top",0),
                             SNUM(*c,"Padding.Right",0),SNUM(*c,"Padding.Bottom",0),c.get()});
        }
        std::vector<float> cw(std::size_t(cols),0), ch(std::size_t(rows),0);
        for (auto& it:items) {
            const float sw=(it.w->desiredW+it.pl+it.pr)/float(it.cs);
            const float sh=(it.w->desiredH+it.pt+it.pb)/float(it.rs);
            for (int k=0;k<it.cs;++k) cw[std::size_t(it.col+k)]=std::max(cw[std::size_t(it.col+k)],sw);
            for (int k=0;k<it.rs;++k) ch[std::size_t(it.row+k)]=std::max(ch[std::size_t(it.row+k)],sh);
        }
        for (float v:cw) w.desiredW+=v;
        for (float v:ch) w.desiredH+=v;
    } else if (n=="WrapBox") {
        // SWrapBox: wrap at WrapSize when explicit (otherwise one line for desired size).
        const int orient=int(WNUM(w,"Orientation",0));
        const float ipx=WNUM(w,"InnerSlotPadding.X",0), ipy=WNUM(w,"InnerSlotPadding.Y",0);
        const float wrapMain=WNUM(w,"WrapSize",0);
        const bool limited=WNUM(w,"bExplicitWrapSize",0)!=0 || wrapMain>0;
        const float mainGap=orient==0 ? ipx : ipy, lineGap=orient==0 ? ipy : ipx;
        float lineMain=0, lineCross=0, totalMain=0, totalCross=0;
        bool any=false;
        auto flushLine=[&]() {
            if (!any) return;
            totalMain=std::max(totalMain,lineMain); totalCross+=lineCross+(totalCross>0 ? lineGap : 0);
            lineMain=lineCross=0; any=false;
        };
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const float pl=SNUM(*c,"Padding.Left",0), pt=SNUM(*c,"Padding.Top",0);
            const float pr=SNUM(*c,"Padding.Right",0), pb=SNUM(*c,"Padding.Bottom",0);
            const float im=(orient==0 ? c->desiredW+pl+pr : c->desiredH+pt+pb);
            const float ic=(orient==0 ? c->desiredH+pt+pb : c->desiredW+pl+pr);
            const bool force=SNUM(*c,"bForceNewLine",0)!=0;
            if (any && (force || (limited && lineMain+mainGap+im>wrapMain))) flushLine();
            if (any) lineMain+=mainGap;
            lineMain+=im; lineCross=std::max(lineCross,ic); any=true;
        }
        flushLine();
        if (orient==0) { w.desiredW=totalMain; w.desiredH=totalCross; }
        else { w.desiredW=totalCross; w.desiredH=totalMain; }
    } else {                                                   // single-child and overlay panels
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            float cw,ch; padded(*c,cw,ch); w.desiredW=std::max(w.desiredW,cw); w.desiredH=std::max(w.desiredH,ch);
        }
        if (n=="Border") { w.desiredW+=WNUM(w,"Padding.Left",4)+WNUM(w,"Padding.Right",4); w.desiredH+=WNUM(w,"Padding.Top",2)+WNUM(w,"Padding.Bottom",2); }
        if (n=="SizeBox") {
            if (WNUM(w,"bOverride_WidthOverride",0)!=0) w.desiredW=WNUM(w,"WidthOverride",0);
            if (WNUM(w,"bOverride_HeightOverride",0)!=0) w.desiredH=WNUM(w,"HeightOverride",0);
            if (WNUM(w,"bOverride_MinDesiredWidth",0)!=0) w.desiredW=std::max(w.desiredW,WNUM(w,"MinDesiredWidth",0));
            if (WNUM(w,"bOverride_MinDesiredHeight",0)!=0) w.desiredH=std::max(w.desiredH,WNUM(w,"MinDesiredHeight",0));
            if (WNUM(w,"bOverride_MaxDesiredWidth",0)!=0) w.desiredW=std::min(w.desiredW,WNUM(w,"MaxDesiredWidth",0));
            if (WNUM(w,"bOverride_MaxDesiredHeight",0)!=0) w.desiredH=std::min(w.desiredH,WNUM(w,"MaxDesiredHeight",0));
        }
        if (n=="ScaleBox" && WNUM(w,"Stretch",2)>=7) {          // UserSpecified, UserSpecifiedWithClipping
            const float s=WNUM(w,"UserSpecifiedScale",1);
            w.desiredW*=s; w.desiredH*=s;
        }
        if (n=="Button") {
            // SButton::ComputeDesiredSize: content + style NormalPadding (UButtonSlot padding
            // is already in the child's slot). The arrow buttons of the volume rows carry
            // NormalPadding 6/0 on each side.
            const Value* st=get(w,"WidgetStyle");
            if (const Value* np=field(st,"NormalPadding")) {
                w.desiredW+=num(field(np,"Left"),0)+num(field(np,"Right"),0);
                w.desiredH+=num(field(np,"Top"),0)+num(field(np,"Bottom"),0);
            }
        }
    }
    w.measureDirty=false;
}
namespace {
// Child rectangle in a cell: padding, then fill or alignment (1 left/top, 2 center, 3 right/bottom).
// Slate keeps an aligned child inside the padded cell (bClampToParent); Fill (0) takes all of it.
Rect align(Rect cell,float l,float t,float r,float b,int h,int v,float dw,float dh) {
    // Slate AlignChild: center is (allotted - child)/2 + pre - post, not centered in the
    // padded cell (R045: OverlaySlot Top=100, VAlign Center puts the child 50 lower).
    Rect in{cell.x+l,cell.y+t,std::max(0.0f,cell.w-l-r),std::max(0.0f,cell.h-t-b)};
    Rect out=in;
    if (h) dw=std::min(dw,in.w);
    if (v) dh=std::min(dh,in.h);
    if (h) { out.w=dw; out.x=h==1 ? cell.x+l : h==2 ? cell.x+(cell.w-dw)/2+l-r : cell.x+cell.w-r-dw; }
    if (v) { out.h=dh; out.y=v==1 ? cell.y+t : v==2 ? cell.y+(cell.h-dh)/2+t-b : cell.y+cell.h-b-dh; }
    return out;
}
// Resolve a soft object path of a brush. Duplicated PSD packages keep the exported texture
// under a different object name than the package leaf (e.g. ..._Dup_1 in package ..._Dup),
// so Machine::resolve finds nothing; fall back to the single texture asset of the package.
int resolveBrushAsset(pv::vm::Machine* m,const Value& res) {
    if (!m || res.object>=0 || res.s.compare(0,6,"/Game/")!=0) return -1;
    int k=m->resolve(res);
    if (k>=0) return k;
    const auto dot=res.s.find('.');
    const std::string pkg=res.s.substr(0,dot);
    if (!m->require(pkg)) return -1;
    const auto& all=m->objects.all;
    for (std::size_t i=0;i<all.size();++i) {
        if (all[i].package!=pkg || all[i].outer>=0) continue;
        const std::string& c=all[i].cls;
        if (c=="Texture2D" || c=="Texture2DArray" || c=="PaperSprite") return int(i);
    }
    return -1;
}
}
void Screen::arrange(Widget& w,Rect r) {
    const bool rectChanged=w.rect.x!=r.x || w.rect.y!=r.y || w.rect.w!=r.w || w.rect.h!=r.h;
    if (!rectChanged && !w.arrangeDirty) return;
    w.arrangeDirty=false;
    pv::watchdog::setWidget(w.cls.c_str(),w.name(o).c_str());
    if (rectChanged) layoutChanged=true;
    w.rect=r;
    const std::string& n=w.native;
    auto slotRect=[&](Widget& c,Rect cell) {
        return align(cell,SNUM(c,"Padding.Left",0),SNUM(c,"Padding.Top",0),SNUM(c,"Padding.Right",0),SNUM(c,"Padding.Bottom",0),
                     int(SNUM(c,"HorizontalAlignment",0)),int(SNUM(c,"VerticalAlignment",0)),c.desiredW,c.desiredH);
    };
    if (n=="UserWidget") { if (w.tree) arrange(*w.tree,r); return; }
    if (n=="TextBlock") {
        if (w.cls=="BCS_FitTextBlock" && fitText(w)) { w.fitDirty=fitPending=layoutChanged=true; if (w.revision) ++*w.revision; }
        return;
    }
    if (n=="CanvasPanel") {
        // SConstraintCanvas arranges/paints slots ordered by ZOrder (stable for equal values).
        std::stable_sort(w.children.begin(),w.children.end(),[&](const std::unique_ptr<Widget>& a,const std::unique_ptr<Widget>& b) {
            return SNUM(*a,"ZOrder",0)<SNUM(*b,"ZOrder",0);
        });
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;            // Collapsed: not arranged
            const float minX=SNUM(*c,"LayoutData.Anchors.Minimum.X",0), minY=SNUM(*c,"LayoutData.Anchors.Minimum.Y",0);
            const float maxX=SNUM(*c,"LayoutData.Anchors.Maximum.X",0), maxY=SNUM(*c,"LayoutData.Anchors.Maximum.Y",0);
            const float l=SNUM(*c,"LayoutData.Offsets.Left",0), t=SNUM(*c,"LayoutData.Offsets.Top",0);
            const float rt=SNUM(*c,"LayoutData.Offsets.Right",100), b=SNUM(*c,"LayoutData.Offsets.Bottom",30);
            const float ax=SNUM(*c,"LayoutData.Alignment.X",0), ay=SNUM(*c,"LayoutData.Alignment.Y",0);
            const bool autoSize=SNUM(*c,"bAutoSize",0)!=0;
            const float sw=autoSize ? c->desiredW : rt, sh=autoSize ? c->desiredH : b;
            Rect out;
            if (minX!=maxX) { out.x=r.x+r.w*minX+l; out.w=r.x+r.w*maxX-rt-out.x; }
            else { out.x=r.x+r.w*minX+l-sw*ax; out.w=sw; }
            if (minY!=maxY) { out.y=r.y+r.h*minY+t; out.h=r.y+r.h*maxY-b-out.y; }
            else { out.y=r.y+r.h*minY+t-sh*ay; out.h=sh; }
            arrange(*c,out);
        }
        return;
    }
    if (n=="VerticalBox" || n=="HorizontalBox") {
        const bool v=n=="VerticalBox";
        // SBoxPanel: fill coefficients split what remains after auto children and after the
        // padding of the fill slots themselves; a fill child gets its share and its padding is
        // added outside that share (the cell passed to slotRect includes the padding).
        float fixed=0, weights=0;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const float pad=v ? SNUM(*c,"Padding.Top",0)+SNUM(*c,"Padding.Bottom",0) : SNUM(*c,"Padding.Left",0)+SNUM(*c,"Padding.Right",0);
            if (SNUM(*c,"Size.SizeRule",0)==1) { weights+=SNUM(*c,"Size.Value",1); fixed+=pad; continue; }
            fixed+=(v ? c->desiredH : c->desiredW)+pad;
        }
        const float spare=std::max(0.0f,(v ? r.h : r.w)-fixed);
        float at=v ? r.y : r.x;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const float pad=v ? SNUM(*c,"Padding.Top",0)+SNUM(*c,"Padding.Bottom",0) : SNUM(*c,"Padding.Left",0)+SNUM(*c,"Padding.Right",0);
            const bool fill=SNUM(*c,"Size.SizeRule",0)==1;
            const float size=fill ? (weights>0 ? spare*SNUM(*c,"Size.Value",1)/weights : 0)+pad
                                  : (v ? c->desiredH : c->desiredW)+pad;
            const Rect cell=v ? Rect{r.x,at,r.w,size} : Rect{at,r.y,size,r.h};
            arrange(*c,slotRect(*c,cell));
            at+=size;
        }
        return;
    }
    if (n=="WidgetSwitcher") {
        // SWidgetSwitcher::OnArrangeChildren arranges only the active page.
        if (w.activeIndex>=0 && std::size_t(w.activeIndex)<w.children.size()) {
            Widget& c=*w.children[std::size_t(w.activeIndex)];
            if (WNUM(c,"Visibility",0)!=1) arrange(c,slotRect(c,r));
        }
        return;
    }
    if (n=="UniformGridPanel") {
        // SUniformGridPanel: equal cells; panel SlotPadding is inside every cell; the slot's
        // HAlign/VAlign places the child in the padded cell.
        int cols=0, rows=0, idx=0;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const int ci=int(SNUM(*c,"Column",-1)), ri=int(SNUM(*c,"Row",-1));
            const int col=ci>=0 ? ci : idx%3, row=ri>=0 ? ri : idx/3;
            cols=std::max(cols,col+1); rows=std::max(rows,row+1);
            ++idx;
        }
        cols=std::max(1,cols); rows=std::max(1,rows);
        const float cw=r.w/float(cols), ch=r.h/float(rows);
        const float pl=WNUM(w,"SlotPadding.Left",0), pt=WNUM(w,"SlotPadding.Top",0);
        const float pr=WNUM(w,"SlotPadding.Right",0), pb=WNUM(w,"SlotPadding.Bottom",0);
        idx=0;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const int ci=int(SNUM(*c,"Column",-1)), ri=int(SNUM(*c,"Row",-1));
            const int col=ci>=0 ? ci : idx%3, row=ri>=0 ? ri : idx/3;
            ++idx;
            const Rect cell{r.x+float(col)*cw,r.y+float(row)*ch,cw,ch};
            arrange(*c,align(cell,pl,pt,pr,pb,int(SNUM(*c,"HorizontalAlignment",0)),int(SNUM(*c,"VerticalAlignment",0)),
                             c->desiredW,c->desiredH));
        }
        return;
    }
    if (n=="GridPanel") {
        // SGridPanel: tracks from slot desired sizes divided by span; remaining space is given
        // to columns/rows with ColumnFill/RowFill coefficients, proportional to the coefficient.
        int cols=0, rows=0;
        struct Item { int col,row,cs,rs; float pl,pt,pr,pb; Widget* w; };
        std::vector<Item> items;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const int col=std::max(0,int(SNUM(*c,"Column",0))), row=std::max(0,int(SNUM(*c,"Row",0)));
            const int cs=std::max(1,int(SNUM(*c,"ColumnSpan",1))), rs=std::max(1,int(SNUM(*c,"RowSpan",1)));
            cols=std::max(cols,col+cs); rows=std::max(rows,row+rs);
            items.push_back({col,row,cs,rs,SNUM(*c,"Padding.Left",0),SNUM(*c,"Padding.Top",0),
                             SNUM(*c,"Padding.Right",0),SNUM(*c,"Padding.Bottom",0),c.get()});
        }
        std::vector<float> cw(std::size_t(cols),0), ch(std::size_t(rows),0);
        for (auto& it:items) {
            const float sw=(it.w->desiredW+it.pl+it.pr)/float(it.cs);
            const float sh=(it.w->desiredH+it.pt+it.pb)/float(it.rs);
            for (int k=0;k<it.cs;++k) cw[std::size_t(it.col+k)]=std::max(cw[std::size_t(it.col+k)],sw);
            for (int k=0;k<it.rs;++k) ch[std::size_t(it.row+k)]=std::max(ch[std::size_t(it.row+k)],sh);
        }
        float sumW=0, sumH=0;
        for (float v:cw) sumW+=v;
        for (float v:ch) sumH+=v;
        const float extraW=std::max(0.0f,r.w-sumW), extraH=std::max(0.0f,r.h-sumH);
        std::vector<float> cfill, rfill;
        if (const Value* v=get(w,"ColumnFill")) for (auto& e:v->items) cfill.push_back(std::max(0.0f,num(&e,0)));
        if (const Value* v=get(w,"RowFill")) for (auto& e:v->items) rfill.push_back(std::max(0.0f,num(&e,0)));
        float csum=0, rsum=0;
        for (float v:cfill) csum+=v;
        for (float v:rfill) rsum+=v;
        if (csum>0) for (std::size_t i=0;i<cw.size() && i<cfill.size();++i) cw[i]+=extraW*cfill[i]/csum;
        if (rsum>0) for (std::size_t i=0;i<ch.size() && i<rfill.size();++i) ch[i]+=extraH*rfill[i]/rsum;
        std::vector<float> cx(cw.size()+1,0), cy(ch.size()+1,0);
        for (std::size_t i=0;i<cw.size();++i) cx[i+1]=cx[i]+cw[i];
        for (std::size_t i=0;i<ch.size();++i) cy[i+1]=cy[i]+ch[i];
        for (auto& it:items) {
            const int c1=std::min(cols,it.col+it.cs), r1=std::min(rows,it.row+it.rs);
            const Rect cell{r.x+cx[std::size_t(it.col)],r.y+cy[std::size_t(it.row)],
                            cx[std::size_t(c1)]-cx[std::size_t(it.col)],cy[std::size_t(r1)]-cy[std::size_t(it.row)]};
            Rect out=align(cell,it.pl,it.pt,it.pr,it.pb,int(SNUM(*it.w,"HorizontalAlignment",0)),
                           int(SNUM(*it.w,"VerticalAlignment",0)),it.w->desiredW,it.w->desiredH);
            out.x+=SNUM(*it.w,"Nudge.X",0); out.y+=SNUM(*it.w,"Nudge.Y",0);
            arrange(*it.w,out);
        }
        return;
    }
    if (n=="WrapBox") {
        // SWrapBox: wrap at WrapSize when explicit, else at the allotted main size. Horizontal
        // alignment aligns each line; bFillEmptySpace shares the remaining line space.
        const int orient=int(WNUM(w,"Orientation",0));
        const float ipx=WNUM(w,"InnerSlotPadding.X",0), ipy=WNUM(w,"InnerSlotPadding.Y",0);
        const float mainGap=orient==0 ? ipx : ipy, lineGap=orient==0 ? ipy : ipx;
        const float wrapSize=WNUM(w,"WrapSize",0);
        const bool explicitWrap=WNUM(w,"bExplicitWrapSize",0)!=0 || wrapSize>0;
        const float availMain=explicitWrap ? wrapSize : (orient==0 ? r.w : r.h);
        const float availCross=orient==0 ? r.h : r.w;
        const int halign=int(WNUM(w,"HorizontalAlignment",0));
        struct Item { Widget* w; float pl,pt,pr,pb,im,ic; bool fill,force; int halign,valign; };
        std::vector<Item> items;
        std::vector<std::vector<std::size_t>> lines;
        for (auto& c:w.children) {
            if (WNUM(*c,"Visibility",0)==1) continue;
            const float pl=SNUM(*c,"Padding.Left",0), pt=SNUM(*c,"Padding.Top",0);
            const float pr=SNUM(*c,"Padding.Right",0), pb=SNUM(*c,"Padding.Bottom",0);
            const float im=(orient==0 ? c->desiredW+pl+pr : c->desiredH+pt+pb);
            const float ic=(orient==0 ? c->desiredH+pt+pb : c->desiredW+pl+pr);
            items.push_back({c.get(),pl,pt,pr,pb,im,ic,SNUM(*c,"bFillEmptySpace",0)!=0,SNUM(*c,"bForceNewLine",0)!=0,
                             int(SNUM(*c,"HorizontalAlignment",0)),int(SNUM(*c,"VerticalAlignment",0))});
        }
        // Build lines.
        lines.clear();
        float lineMain=0; std::vector<std::size_t> cur;
        for (std::size_t i=0;i<items.size();++i) {
            const Item& it=items[i];
            if (!cur.empty() && (it.force || lineMain+mainGap+it.im>availMain)) {
                lines.push_back(cur); cur.clear(); lineMain=0;
            }
            if (!cur.empty()) lineMain+=mainGap;
            lineMain+=it.im; cur.push_back(i);
        }
        if (!cur.empty()) lines.push_back(cur);
        float crossAt=0;
        for (auto& line:lines) {
            float total=0, lineCross=0; int fillCount=0;
            for (std::size_t k=0;k<line.size();++k) {
                const Item& it=items[line[k]];
                if (k) total+=mainGap;
                total+=it.im; lineCross=std::max(lineCross,it.ic);
                if (it.fill) ++fillCount;
            }
            const float extra=std::max(0.0f,availMain-total);
            const float fillAdd=fillCount>0 ? extra/float(fillCount) : 0;
            float mainAt=0;
            if (halign==2) mainAt=(availMain-total)/2;
            else if (halign==3) mainAt=availMain-total;
            for (std::size_t k=0;k<line.size();++k) {
                Item& it=items[line[k]];
                if (k) mainAt+=mainGap;
                const float im=it.im+(it.fill ? fillAdd : 0);
                Rect cell=orient==0 ? Rect{r.x+mainAt,r.y+crossAt,im,lineCross}
                                    : Rect{r.x+crossAt,r.y+mainAt,lineCross,im};
                arrange(*it.w,align(cell,it.pl,it.pt,it.pr,it.pb,it.halign,it.valign,it.w->desiredW,it.w->desiredH));
                mainAt+=im;
            }
            crossAt+=lineCross+lineGap;
        }
        (void)availCross;
        return;
    }
    if (n=="ScrollBox" && !w.children.empty()) {
        // SScrollBox: the content is at least the viewport size along the scroll axis (and fills
        // the other axis); its slot padding is applied. The scroll offset is not part of layout.
        Widget& c=*w.children[0];
        if (WNUM(c,"Visibility",0)==1) return;
        const float pl=SNUM(c,"Padding.Left",0), pt=SNUM(c,"Padding.Top",0);
        const float pr=SNUM(c,"Padding.Right",0), pb=SNUM(c,"Padding.Bottom",0);
        const int orient=int(WNUM(w,"Orientation",1));          // 0 horizontal, 1 vertical
        Rect out;
        if (orient==0) {
            out={r.x+pl,r.y+pt,std::max(c.desiredW,r.w-pl-pr),std::max(0.0f,r.h-pt-pb)};
        } else {
            out={r.x+pl,r.y+pt,std::max(0.0f,r.w-pl-pr),std::max(c.desiredH,r.h-pt-pb)};
        }
        arrange(c,out);
        return;
    }
    if (n=="ScaleBox" && !w.children.empty()) {
        // Stretch (EStretch): 0 none, 1 fill, 2 scale to fit (native default), 3 fit X,
        // 4 fit Y, 5 scale to fill, 6 by the safe zone, 7 and 8 user specified. Fill stretches the
        // child to the SScaleBox allotted rect; in the other modes it keeps its desired size and
        // is drawn scaled (boxScale), so a long text shrinks with it.
        Widget& c=*w.children[0];
        if (WNUM(c,"Visibility",0)==1) return;                   // Collapsed: not arranged
        const int stretch=int(WNUM(w,"Stretch",2));
        w.boxScale=1;
        if (stretch==1) { arrange(c,r); return; }
        const float cw=std::max(1.0f,c.desiredW), ch=std::max(1.0f,c.desiredH);
        float sx=r.w/cw, sy=r.h/ch, s=1;
        switch (stretch) {
        case 2: s=std::min(sx,sy); break;
        case 3: s=sx; break;
        case 4: s=sy; break;
        case 5: s=std::max(sx,sy); break;
        case 7: case 8: s=WNUM(w,"UserSpecifiedScale",1); break;
        default: s=1; break;
        }
        // EStretchDirection: 0 Both, 1 DownOnly, 2 UpOnly.
        const int dir=int(WNUM(w,"StretchDirection",0));
        if (dir==1) s=std::min(s,1.0f);
        else if (dir==2) s=std::max(s,1.0f);
        sx=sy=s;
        const float ow=cw*sx, oh=ch*sy;
        const int h=int(SNUM(c,"HorizontalAlignment",2)), v=int(SNUM(c,"VerticalAlignment",2));
        Rect out{r.x,r.y,ow,oh};
        if (h==2 || h==0) out.x=r.x+(r.w-ow)/2; else if (h==3) out.x=r.x+r.w-ow;
        if (v==2 || v==0) out.y=r.y+(r.h-oh)/2; else if (v==3) out.y=r.y+r.h-oh;
        out.w=cw; out.h=ch;
        w.boxScale=s;
        arrange(c,out);
        return;
    }
    Rect inner=r;
    if (n=="Border") inner={r.x+WNUM(w,"Padding.Left",4),r.y+WNUM(w,"Padding.Top",2),r.w-WNUM(w,"Padding.Left",4)-WNUM(w,"Padding.Right",4),r.h-WNUM(w,"Padding.Top",2)-WNUM(w,"Padding.Bottom",2)};
    if (n=="Button") {
        // SButton places its content inside the style's NormalPadding (plus the UButtonSlot
        // padding/alignment applied by slotRect).
        const Value* st=get(w,"WidgetStyle");
        const Value* np=field(st,"NormalPadding");
        const float pl=num(field(np,"Left"),0), pt=num(field(np,"Top"),0);
        const float pr=num(field(np,"Right"),0), pb=num(field(np,"Bottom"),0);
        inner={r.x+pl,r.y+pt,std::max(0.0f,r.w-pl-pr),std::max(0.0f,r.h-pt-pb)};
    }
    for (auto& c:w.children) {
        if (WNUM(*c,"Visibility",0)==1) continue;
        arrange(*c,slotRect(*c,inner));
    }
}
void Screen::markAllDirty(Widget& w) {
    w.measureDirty=true;
    w.arrangeDirty=true;
    if (w.tree) markAllDirty(*w.tree);
    for (auto& c:w.children) markAllDirty(*c);
}
// R065: after a width change only auto-wrapped text depends on the arranged width
// (measure() reads w.rect.w for TextBlock/RichTextBlock with AutoWrapText and no
// WrapTextAt). Marking just those blocks and their ancestor chains avoids a full
// markAllDirty relayout on every typed character.
void Screen::markWidthDirty(Widget& w) {
    bool dep=false;
    if (w.native=="TextBlock" || w.native=="RichTextBlock")
        dep=WNUM(w,"WrapTextAt",0)<=0 && WNUM(w,"AutoWrapText",0)!=0;
    if (w.fitDirty) { dep=true; w.fitDirty=false; }
    if (w.tree) markWidthDirty(*w.tree);
    for (auto& c:w.children) markWidthDirty(*c);
    if (dep) for (pv::io::Instance* p=&w; p; p=p->outer) { p->measureDirty=true; p->arrangeDirty=true; }
}
bool Screen::markFitDirty(Widget& w) {
    bool any=w.fitDirty;
    if (w.fitDirty) for (pv::io::Instance* p=&w; p; p=p->outer) { p->measureDirty=true; p->arrangeDirty=true; }
    w.fitDirty=false;
    if (w.tree) any|=markFitDirty(*w.tree);
    for (auto& c:w.children) any|=markFitDirty(*c);
    return any;
}
// BCS_FitTextBlock (x64 0x144E91640, 0x144E901A0): the largest size, half a point apart, with which
// the text keeps inside its box less one unit. First on its own lines, down to NoWrapMinScale (to
// MinScale in the NoWrapPreferredLanguages, Japanese and Chinese), then wrapped, down to MinScale,
// and at last down to 4 points. The chosen size counts as the size of the widget, so a box that
// follows its text shrinks with it until both agree.
bool Screen::fitText(Widget& w) {
    const Value* t=get(w,"Text");
    const Value* font=get(w,"Font");
    const std::string s=t ? text(*t) : std::string();
    const float base=fontSize(font);
    char box[96];
    std::snprintf(box,sizeof(box),"\n%.2f %.2f %.2f",w.rect.w,w.rect.h,base);
    std::string key=s+box;
    if (key==w.fitKey) return false;
    w.fitKey=std::move(key);
    const float width=w.rect.w-1, height=w.rect.h-1;
    const auto fonts=fontFor(font,s);
    float size=0, wrap=0;
    if (WNUM(w,"bFitToBox",1)!=0 && base>0 && width>0 && height>0 && !s.empty() && !fonts.empty()) {
        const float spacing=num(field(font,"LetterSpacing"),0), least=std::min(base,4.0f);
        const float mx=WNUM(w,"Margin.Left",0)+WNUM(w,"Margin.Right",0), my=WNUM(w,"Margin.Top",0)+WNUM(w,"Margin.Bottom",0);
        const float line=float(fonts[0]->ascent-fonts[0]->descent)*WNUM(w,"LineHeightPercentage",1);
        const bool perChar=WNUM(w,"WrappingPolicy",0)!=0;
        auto fits=[&](float points,float at) {
            const auto& lines=wrappedLines(fonts,s,points,at,spacing,perChar);
            if (float(lines.size())*line*fonts[0]->scale(points*96.0f/72.0f)+my>height) return false;
            for (auto& l:lines) if (measuredWidth(fonts,l,points,spacing)+mx>width) return false;
            return true;
        };
        auto search=[&](float from,float to,float at) {
            std::vector<float> sizes;
            for (float p=from;p>=to-0.0001f;p-=0.5f) sizes.push_back(p);
            if (sizes.empty() || sizes.back()>to+0.0001f) sizes.push_back(to);
            std::size_t lo=0, hi=sizes.size();
            while (lo<hi) { const std::size_t mid=(lo+hi)/2; if (fits(sizes[mid],at)) hi=mid; else lo=mid+1; }
            wrap=at;
            size=sizes[std::min(lo,sizes.size()-1)];
            return lo<sizes.size();
        };
        auto least_=[&](float k) { return std::max(least,base*std::max(0.0f,std::min(1.0f,k))); };
        const bool whole=language.compare(0,2,"ja")==0 || language.compare(0,2,"zh")==0;
        const float smallest=least_(WNUM(w,"MinScale",0.6f)), single=whole ? smallest : least_(WNUM(w,"NoWrapMinScale",0.8f));
        if (!search(base,single,0) && !search(base,smallest,width) && smallest>least+0.0001f) search(smallest,least,width);
    }
    if (std::fabs(size-w.fitSize)<0.01f && std::fabs(wrap-w.fitWrap)<0.5f) return false;
    w.fitSize=size;
    w.fitWrap=wrap;
    return true;
}
void Screen::layout(Widget& root,float width,float height) {
    markAllDirty(root);
    layoutPass(root,width,height);
}
void Screen::layoutPass(Widget& root,float width,float height) {
    pv::watchdog::Scope layoutScope("umg/layout");
    pv::watchdog::setWidget(root.cls.c_str(),root.name(o).c_str());
#ifdef __vita__
    // R069: layout geometry trace is a PC reference tool (check_ui --dump): on the console
    // the trace callback flushes one line per widget to ux0 storage, which turned every
    // relayout of animated text into seconds. Keep only the functional layout on Vita.
    measure(root);
    arrange(root,{0,0,width,height});
#else
    std::map<const Widget*,float> prevW;
    if (machine && machine->trace) {
        std::function<void(const Widget&)> record=[&](const Widget& w) {
            prevW[&w]=w.rect.w;
            if (w.tree) record(*w.tree);
            for (auto& c:w.children) record(*c);
        };
        record(root);
    }
    measure(root);
    arrange(root,{0,0,width,height});
    // Layout trace for --dump (check_ui enables machine.trace only in verbose mode):
    // "geom <widget> x y w h" in layout units, one line per widget of the tree, plus a
    // "lay <index> ..." line with the raw slot/widget properties used by the reference checker
    // build/code/agent_lay/layout_ref.py. Only layout diagnostics: no effect on geometry.
    if (machine && machine->trace) {
        static int passNo=0;
        ++passNo;
        {
            char ph[96];
            std::snprintf(ph,sizeof(ph),"geompass %d %s %.2f %.2f",passNo,esc(root.name(o)).c_str(),width,height);
            machine->trace(ph);
        }
        int index=0;
        std::function<void(const Widget&,int)> emit=[&](const Widget& w,int depth) {
            char line[512];
            const std::string wn=esc(w.name(o));
            std::snprintf(line,sizeof(line),"geom %s %.2f %.2f %.2f %.2f",w.name(o).c_str(),w.rect.x,w.rect.y,w.rect.w,w.rect.h);
            machine->trace(line);
            std::string s="lay "+std::to_string(index)+" d="+std::to_string(depth)+" nat="+esc(w.native)+
                          " name="+wn+" vis="+std::to_string(int(WNUM(w,"Visibility",0)))+
                          " dw="+std::to_string(w.desiredW)+" dh="+std::to_string(w.desiredH)+
                          " slot="+esc(w.slotInstance.cls);
            auto add=[&](const char* key,double v) { char b[48]; std::snprintf(b,sizeof(b)," %s=%.7g",key,v); s+=b; };
            // Raw slot properties (only those present; layout_ref.py applies UE defaults itself).
            auto sp=[&](const char* path,const char* key) {
                if (const Value* v=slotValue(w,path)) add(key,num(v,0));
            };
            if (!w.slotInstance.cls.empty()) {
                sp("LayoutData.Anchors.Minimum.X","s.minx"); sp("LayoutData.Anchors.Minimum.Y","s.miny");
                sp("LayoutData.Anchors.Maximum.X","s.maxx"); sp("LayoutData.Anchors.Maximum.Y","s.maxy");
                sp("LayoutData.Offsets.Left","s.left"); sp("LayoutData.Offsets.Top","s.top");
                sp("LayoutData.Offsets.Right","s.right"); sp("LayoutData.Offsets.Bottom","s.bottom");
                sp("LayoutData.Alignment.X","s.ax"); sp("LayoutData.Alignment.Y","s.ay");
                sp("bAutoSize","s.autosize"); sp("ZOrder","s.zorder");
                sp("Padding.Left","s.pl"); sp("Padding.Top","s.pt"); sp("Padding.Right","s.pr"); sp("Padding.Bottom","s.pb");
                sp("HorizontalAlignment","s.halign"); sp("VerticalAlignment","s.valign");
                sp("Size.Value","s.sizeval"); sp("Size.SizeRule","s.sizerule");
                sp("Column","s.col"); sp("Row","s.row"); sp("ColumnSpan","s.colspan"); sp("RowSpan","s.rowspan");
                sp("Layer","s.layer"); sp("Nudge.X","s.nudgex"); sp("Nudge.Y","s.nudgey");
                sp("FillSpanWhenLessThan","s.fillspan"); sp("bFillEmptySpace","s.fillempty"); sp("bForceNewLine","s.forcenl");
            }
            auto wp=[&](const char* path,const char* key,float def) { add(key,WNUM(w,path,def)); };
            if (w.native=="TextBlock" || w.native=="RichTextBlock") {
                const Value* t=get(w,"Text");
                const std::string txt=t ? text(*t) : std::string();
                const Value* font=get(w,"Font");
                auto fonts=fontFor(font,txt);
                s+=" txt="+esc(txt);
                add("fsize",fontSize(font));
                const float spacing=num(field(font,"LetterSpacing"),0);
                add("ls",spacing);
                add("wrapat",WNUM(w,"WrapTextAt",0)); add("autowrap",WNUM(w,"AutoWrapText",0)!=0?1:0);
                add("wrappol",WNUM(w,"WrappingPolicy",0)); add("just",WNUM(w,"Justification",0));
                add("lhp",WNUM(w,"LineHeightPercentage",1)); add("minw",WNUM(w,"MinDesiredWidth",0));
                add("ml",WNUM(w,"Margin.Left",0)); add("mt",WNUM(w,"Margin.Top",0));
                add("mr",WNUM(w,"Margin.Right",0)); add("mb",WNUM(w,"Margin.Bottom",0));
                const float wrapw=textWrap(WNUM(w,"WrapTextAt",0),WNUM(w,"AutoWrapText",0)!=0,prevW[&w]);
                add("wrapw",wrapw);
                std::string faceList;
                for (auto* f:fonts) {
                    for (auto& kv:faces) if (kv.second.get()==f) { if (!faceList.empty()) faceList+=','; faceList+=esc(o.all[std::size_t(kv.first)].package); break; }
                }
                s+=" faces="+(faceList.empty()?std::string("-"):faceList);
            } else if (w.native=="Image") {
                add("bw",WNUM(w,"Brush.ImageSize.X",32)); add("bh",WNUM(w,"Brush.ImageSize.Y",32));
            } else if (w.native=="Spacer") {
                add("sx",WNUM(w,"Size.X",1)); add("sy",WNUM(w,"Size.Y",1));
            } else if (w.native=="SizeBox") {
                add("wov",WNUM(w,"bOverride_WidthOverride",0)!=0?1:0); add("w",WNUM(w,"WidthOverride",0));
                add("hov",WNUM(w,"bOverride_HeightOverride",0)!=0?1:0); add("h",WNUM(w,"HeightOverride",0));
                add("minwov",WNUM(w,"bOverride_MinDesiredWidth",0)!=0?1:0); add("minw",WNUM(w,"MinDesiredWidth",0));
                add("minhov",WNUM(w,"bOverride_MinDesiredHeight",0)!=0?1:0); add("minh",WNUM(w,"MinDesiredHeight",0));
                add("maxwov",WNUM(w,"bOverride_MaxDesiredWidth",0)!=0?1:0); add("maxw",WNUM(w,"MaxDesiredWidth",0));
                add("maxhov",WNUM(w,"bOverride_MaxDesiredHeight",0)!=0?1:0); add("maxh",WNUM(w,"MaxDesiredHeight",0));
            } else if (w.native=="ScaleBox") {
                add("stretch",WNUM(w,"Stretch",2)); add("stretchdir",WNUM(w,"StretchDirection",0));
                add("userscale",WNUM(w,"UserSpecifiedScale",1));
            } else if (w.native=="Border") {
                wp("Padding.Left","bpl",4); wp("Padding.Top","bpt",2); wp("Padding.Right","bpr",4); wp("Padding.Bottom","bpb",2);
            } else if (w.native=="ProgressBar") {
                const Value* bg=field(get(w,"WidgetStyle"),"BackgroundImage");
                const Value* sz=field(bg,"ImageSize");
                add("pbgw",num(field(sz,"X"),0)); add("pbgh",num(field(sz,"Y"),0));
            } else if (w.native=="UniformGridPanel") {
                add("ugpl",WNUM(w,"SlotPadding.Left",0)); add("ugpt",WNUM(w,"SlotPadding.Top",0));
                add("ugpr",WNUM(w,"SlotPadding.Right",0)); add("ugpb",WNUM(w,"SlotPadding.Bottom",0));
                add("ugminw",WNUM(w,"MinDesiredSlotWidth",0)); add("ugminh",WNUM(w,"MinDesiredSlotHeight",0));
            } else if (w.native=="GridPanel") {
                std::string cf,rf;
                if (const Value* v=get(w,"ColumnFill")) for (auto& e:v->items) { if (!cf.empty()) cf+=','; cf+=std::to_string(num(&e,0)); }
                if (const Value* v=get(w,"RowFill")) for (auto& e:v->items) { if (!rf.empty()) rf+=','; rf+=std::to_string(num(&e,0)); }
                s+=" colfill="+(cf.empty()?std::string("-"):cf)+" rowfill="+(rf.empty()?std::string("-"):rf);
            } else if (w.native=="WrapBox") {
                add("wpx",WNUM(w,"InnerSlotPadding.X",0)); add("wpy",WNUM(w,"InnerSlotPadding.Y",0));
                add("wrapsize",WNUM(w,"WrapSize",0)); add("explicitwrap",WNUM(w,"bExplicitWrapSize",0)!=0?1:0);
                add("whalign",WNUM(w,"HorizontalAlignment",0)); add("worient",WNUM(w,"Orientation",0));
            } else if (w.native=="ScrollBox") {
                add("orient",WNUM(w,"Orientation",1)); add("sbvis",WNUM(w,"ScrollBarVisibility",0));
            } else if (w.native=="WidgetSwitcher") {
                add("active",float(w.activeIndex));
            }
            machine->trace(s);
            ++index;
            if (w.tree) emit(*w.tree,depth+1);
            for (auto& c:w.children) emit(*c,depth+1);
        };
        emit(root,0);
    }
#endif
}

void Screen::preloadTexture(const std::string& name) {
    if (name.empty()) return;
    int tex=-1;
    for (std::size_t k=0;k<o.all.size();++k)
        if (o.all[k].name==name && (o.all[k].cls=="Texture2D" || o.all[k].cls=="Texture2DArray")) { tex=int(k); break; }
    if (tex<0) return;
    if (o.all[std::size_t(tex)].cls!="Texture2DArray") {
        if (!images.count(tex) && !mount.textureAhead(tex,1024,0)) image(tex,0.5f,0);
        return;
    }
    if (Mount::aheadPossible()) { prepareSlices(tex); return; }
    for (int s:slicesOf(tex)) image(tex,0.5f,s);
}
void Screen::preparePicture(int tex) {
    if (tex<0 || std::size_t(tex)>=o.all.size() || o.all[std::size_t(tex)].cls!="Texture2D" || !Mount::aheadPossible()) return;
    if (!images.count(tex)) mount.textureAhead(tex,1024,0);
}
void Screen::prepareBook(int book) {
    if (book<0 || std::size_t(book)>=o.all.size() || !machine || !Mount::aheadPossible()) return;
    auto it=books.find(book);
    if (it==books.end()) {
        std::vector<int> pictures;
        if (const Value* frames=o.property(book,"KeyFrames")) for (std::size_t n=0;n<frames->items.size();++n) {
            // resolve() may load a package and move the objects: the property is taken anew.
            const Value* sprite=o.property(book,"KeyFrames")->items[n].field("Sprite");
            const Value ref=sprite ? *sprite : Value{};
            const int k=machine->resolve(ref);
            const Value* source=k>=0 ? o.property(k,"BakedSourceTexture") : nullptr;
            const Value from=source ? *source : Value{};
            const int tex=machine->resolve(from);
            if (tex>=0 && std::find(pictures.begin(),pictures.end(),tex)==pictures.end()) pictures.push_back(tex);
            frames=o.property(book,"KeyFrames");
        }
        it=books.emplace(book,std::move(pictures)).first;
    }
    for (int tex:it->second) preparePicture(tex);
}
void Screen::trimPictures() {
    if (!Mount::aheadPossible() || ++drawTick%64) return;
    constexpr std::size_t kKept=24u*1024*1024;
    constexpr std::uint32_t kIdle=1200;
    std::size_t bytes=0;
    for (const auto& [tex,img]:images) bytes+=img.rgba.size();
    while (bytes>kKept) {
        auto oldest=images.end();
        for (auto it=images.begin();it!=images.end();++it) {
            if (it->second.rgba.size()<64*1024 || drawTick-it->second.used<kIdle) continue;
            if (oldest==images.end() || drawTick-it->second.used>drawTick-oldest->second.used) oldest=it;
        }
        if (oldest==images.end()) return;
        bytes-=oldest->second.rgba.size();
        for (auto it=halvedImages.begin();it!=halvedImages.end();) it=it->first.first==oldest->first ? halvedImages.erase(it) : std::next(it);
        images.erase(oldest);
    }
}
void Screen::prepareSlices(int tex) {
    if (tex<0 || std::size_t(tex)>=o.all.size() || o.all[std::size_t(tex)].cls!="Texture2DArray" || !Mount::aheadPossible()) return;
    for (int s:slicesOf(tex)) if (!sliceImages.count({tex,s})) mount.textureAhead(tex,512,U(std::max(0,s)));
}
std::vector<int> Screen::slicesOf(int tex) {
    std::vector<int> slices;
    bool mapped=false;
    if (const Value* ud=o.property(tex,"AssetUserData")) for (auto& u:ud->items) {
        const int m=u.object>=0 ? u.object : (u.instance ? u.instance->object : -1);
        const Value* map=m>=0 ? o.property(m,"FrameToSlice") : nullptr;
        if (!map || map->items.empty()) continue;
        mapped=true;
        for (auto& it:map->items) {
            const int s=int(pv::vm::integer(it));
            if (std::find(slices.begin(),slices.end(),s)==slices.end()) slices.push_back(s);
        }
    }
    if (!mapped) {
        const U n=mount.textureSlices(tex);
        for (U s=0;s<n && s<32;++s) slices.push_back(int(s));
    }
    return slices;
}
const Screen::Image* Screen::halved(int texture,const Image& source,int level) {
    const auto key=std::make_pair(texture,level);
    auto it=halvedImages.find(key);
    if (it!=halvedImages.end()) return &it->second;
    const Image* from=level>1 ? halved(texture,source,level-1) : &source;
    Image out;
    out.w=from->w/2; out.h=from->h/2; out.fullW=source.fullW; out.fullH=source.fullH;
    out.rgba.resize(std::size_t(out.w)*out.h*4);
    for (int y=0;y<out.h;++y) {
        // The last row and column of an odd size take three pixels, so nothing is cut off.
        const int y0=2*y, y1=y+1==out.h ? from->h : 2*y+2;
        for (int x=0;x<out.w;++x) {
            const int x0=2*x, x1=x+1==out.w ? from->w : 2*x+2;
            unsigned sum[4]={}, plain[3]={}, n=0;
            for (int j=y0;j<y1;++j) for (int i=x0;i<x1;++i,++n) {
                const Byte* p=&from->rgba[(std::size_t(j)*from->w+i)*4];
                for (int c=0;c<3;++c) { sum[c]+=unsigned(p[c])*p[3]; plain[c]+=p[c]; }
                sum[3]+=p[3];
            }
            Byte* q=&out.rgba[(std::size_t(y)*out.w+x)*4];
            for (int c=0;c<3;++c) q[c]=Byte(sum[3] ? (sum[c]+sum[3]/2)/sum[3] : plain[c]/n);
            q[3]=Byte((sum[3]+n/2)/n);
        }
    }
    return &(halvedImages[key]=std::move(out));
}
const Screen::Image* Screen::image(int texture,float scale,int slice) {
    if (texture>=0 && o.all[std::size_t(texture)].cls=="Texture2DArray") {
        const auto key=std::make_pair(texture,slice);
        auto si=sliceImages.find(key);
        shownSlice=slice;
        if (si!=sliceImages.end()) {
            if (si->second.w) lastSlice[texture]=slice;
            return si->second.w ? &si->second : nullptr;
        }
        // Animation frames are drawn large but change every frame: a lower limit keeps the
        // decode cost and the cache small (assumption tuned for the Vita, DECISIONS 45).
        const U limit=U(std::max(64.0f,1024.0f*scale));
        Image prepared;
        if (Mount::aheadPossible()) {
            // R081: a frame that is not ready is skipped, the one before it stays on the screen.
            Texture pt;
            U pw=0,ph=0;
            const int got=mount.textureTake(texture,limit,U(std::max(0,slice)),pt,pw,ph,prepared.rgba);
            if (got==0 || (got<0 && mount.textureAhead(texture,limit,U(std::max(0,slice)),true))) {
                const auto before=lastSlice.find(texture);
                si=before==lastSlice.end() ? sliceImages.end() : sliceImages.find(std::make_pair(texture,before->second));
                if (si==sliceImages.end() || !si->second.w) return nullptr;
                shownSlice=before->second;
                return &si->second;
            }
            if (got>0) { prepared.w=int(pw); prepared.h=int(ph); prepared.fullW=int(pt.width); prepared.fullH=int(pt.height); }
        }
        if (sliceOrder.size()>=sliceLimit) { sliceImages.erase(sliceOrder.front()); sliceOrder.erase(sliceOrder.begin()); }
        sliceOrder.push_back(key);
        Image& img=sliceImages[key];
        lastSlice[texture]=slice;
        if (prepared.w) { img=std::move(prepared); return &img; }
        Texture t;
        U w=0,h=0;
        Status textureStatus;
        {
            pv::watchdog::Scope textureScope("load/texture");
            textureStatus=mount.texture(texture,limit,t,w,h,img.rgba,U(std::max(0,slice)));
        }
        if (textureStatus!=Status::ok) {
            missing.push_back("texture slice "+o.all[std::size_t(texture)].name);
            return nullptr;
        }
        img.w=int(w); img.h=int(h); img.fullW=int(t.width); img.fullH=int(t.height);
        return &img;
    }
    auto it=images.find(texture);
    if (it!=images.end()) { it->second.used=drawTick; return it->second.w ? &it->second : nullptr; }
    const U limit=U(std::max(64.0f,2048.0f*scale));
    if (Mount::aheadPossible() && texture>=0 && o.all[std::size_t(texture)].cls=="Texture2D") {
        Image got;
        Texture gt;
        U gw=0,gh=0;
        const int state=mount.textureTake(texture,limit,0,gt,gw,gh,got.rgba,nullptr,mayBeLate);
        if (state>0) {
            got.w=int(gw); got.h=int(gh); got.fullW=int(gt.width); got.fullH=int(gt.height);
            got.used=drawTick;
            return &(images[texture]=std::move(got));
        }
        if (mayBeLate && (state==0 || mount.textureAhead(texture,limit,0,true))) { ++lateCount; return nullptr; }
        if (state==0) mount.textureForget(texture,limit);
    }
    Image& img=images[texture];
    img.used=drawTick;
    if (texture<0 || o.all[std::size_t(texture)].cls!="Texture2D") {
        if (texture>=0) missing.push_back("brush resource "+o.all[std::size_t(texture)].cls+" "+o.all[std::size_t(texture)].name);
        return nullptr;
    }
    Texture t;
    U w=0,h=0;
    Status textureStatus;
    {
        pv::watchdog::Scope textureScope("load/texture");
        textureStatus=mount.texture(texture,limit,t,w,h,img.rgba);
    }
    if (textureStatus!=Status::ok) { missing.push_back("texture "+o.all[std::size_t(texture)].name); return nullptr; }
    img.w=int(w); img.h=int(h); img.fullW=int(t.width); img.fullH=int(t.height);
    static const bool traced=std::getenv("PV_TEXTRACE")!=nullptr;
    if (traced && machine && machine->trace)
        machine->trace("window picture "+o.all[std::size_t(texture)].name+" "+t.format+" "+std::to_string(t.width)+"x"+std::to_string(t.height)+" -> "+std::to_string(w)+"x"+std::to_string(h));
    return &img;
}
namespace {
// Glyph bitmaps rendered by FontFile::render for the 2D command list (coverage in alpha;
// CPU backend reproduces drawText's integer blend, GXM draws them as textured quads).
// R040: an optional dilated variant (grow>0) renders the font outline/glow (OutlineSettings /
// FontMaterial) as a soft coverage halo cached per radius.
struct GlyphEntry {
    int w=0, h=0;
    int xoff=0;                                // R051: sheared bitmap offset from the glyph origin
    std::vector<Byte> rgba;
    std::uint64_t key=0;
};
std::map<std::tuple<std::uint64_t,U,std::uint64_t,int,int,std::uint32_t>,GlyphEntry>& glyphCache() {
    static std::map<std::tuple<std::uint64_t,U,std::uint64_t,int,int,std::uint32_t>,GlyphEntry> cache;
    return cache;
}
// Rasterized glyph bitmaps (outline fill) cached by font, glyph and scale: recordText used to
// re-rasterize every glyph of every TextBlock on every frame before hitting glyphCache.
struct GlyphBitmapEntry { GlyphBitmap bm; };
std::map<std::tuple<std::uint64_t,U,std::uint64_t>,GlyphBitmapEntry>& bitmapCache() {
    static std::map<std::tuple<std::uint64_t,U,std::uint64_t>,GlyphBitmapEntry> cache;
    return cache;
}
std::uint64_t sizeKey(float scale,float wide) {
    std::uint32_t a=0, b=0;
    std::memcpy(&a,&scale,sizeof(a));
    std::memcpy(&b,&wide,sizeof(b));
    return std::uint64_t(b)<<32|a;
}
const GlyphBitmap* cachedBitmap(const FontFile* f,U g,float scale,float wide) {
    const auto key=std::make_tuple(f->id,g,sizeKey(scale,wide));
    auto it=bitmapCache().find(key);
    if (it!=bitmapCache().end()) return &it->second.bm;
    GlyphBitmap bm;
    if (!f->render(g,scale,bm,wide)) return nullptr;
    return &bitmapCache().emplace(key,GlyphBitmapEntry{std::move(bm)}).first->second.bm;
}
GlyphEntry& glyphFor(const FontFile* f,U g,float scale,float wide,const GlyphBitmap& bm,int grow=0,bool soft=false,float skew=0) {
    std::uint32_t skewBits=0;
    std::memcpy(&skewBits,&skew,sizeof(skewBits));
    const auto key=std::make_tuple(f->id,g,sizeKey(scale,wide),grow,soft?1:0,skewBits);
    auto it=glyphCache().find(key);
    if (it!=glyphCache().end()) return it->second;
    GlyphEntry e;
    const int pad=grow>0 ? grow : 0;
    const int w0=bm.width+2*pad, h0=bm.height+2*pad;
    std::vector<Byte> cov;
    if (grow<=0) {
        cov=bm.alpha;
    } else {
        // Dilated coverage: max over a disc of radius grow, soft falloff for glow materials.
        cov.assign(std::size_t(w0)*h0,0);
        const float inv=1.0f/float(grow+0.5f);
        for (int y=0;y<h0;++y) for (int x=0;x<w0;++x) {
            float best=0;
            for (int dy=-grow;dy<=grow;++dy) for (int dx=-grow;dx<=grow;++dx) {
                const int dist2=dx*dx+dy*dy;
                if (dist2>grow*grow) continue;
                const int sx=x-grow+dx, sy=y-grow+dy;
                if (sx<0 || sy<0 || sx>=bm.width || sy>=bm.height) continue;
                float a=bm.alpha[std::size_t(sy)*bm.width+sx];
                if (soft) {
                    const float d=std::sqrt(float(dist2));
                    a*=std::max(0.0f,1.0f-d*inv);
                }
                if (a>best) best=a;
            }
            cov[std::size_t(y)*w0+x]=Byte(std::max(0.0f,std::min(255.0f,best+0.5f)));
        }
    }
    if (skew!=0 && w0>0 && h0>0) {
        // R051: FSlateFontInfo::SkewAmount (the board dialogue's italic is SkewAmount=0.15,
        // not a separate italic typeface). Shear around the baseline; positive leans right.
        const float top=float(bm.top+pad);
        const float s0=skew*top, s1=skew*(top-float(h0-1));
        const float minS=std::min(s0,s1), maxS=std::max(s0,s1);
        const int x0=int(std::floor(minS));
        const int newW=std::max(1,int(std::ceil(float(w0-1)+maxS-float(x0)))+1);
        e.w=newW; e.h=h0; e.xoff=x0;
        e.rgba.assign(std::size_t(newW)*h0*4,0);
        for (int y=0;y<h0;++y) {
            const float shift=skew*(top-float(y));
            for (int x=0;x<newW;++x) {
                const float src=float(x0+x)-shift;
                const int i0=int(std::floor(src));
                const float fr=src-float(i0);
                auto sample=[&](int c)->float {
                    return c>=0 && c<w0 ? float(cov[std::size_t(y)*w0+c]) : 0.0f;
                };
                const float a=sample(i0)*(1.0f-fr)+sample(i0+1)*fr;
                const std::size_t o=(std::size_t(y)*newW+x)*4;
                e.rgba[o]=255; e.rgba[o+1]=255; e.rgba[o+2]=255;
                e.rgba[o+3]=Byte(std::max(0.0f,std::min(255.0f,a+0.5f)));
            }
        }
    } else {
        e.w=w0; e.h=h0;
        e.rgba.resize(std::size_t(e.w)*e.h*4);
        for (std::size_t i=0;i<std::size_t(e.w)*e.h;++i) {
            e.rgba[4*i]=255; e.rgba[4*i+1]=255; e.rgba[4*i+2]=255; e.rgba[4*i+3]=cov[i];
        }
    }
    static std::uint64_t serial=0;
    e.key=gfx::glyphKey(++serial);
    return glyphCache().emplace(key,std::move(e)).first->second;
}
void recordText(gfx::Frame& rec,const std::vector<const FontFile*>& faces,const std::string& text,
                const TextStyle& style,int width,int height,float x,float y,
                const TextStyle* outline=nullptr,int outlinePx=0,bool soft=false,float letterSpacing=0,
                float skew=0,float wide=1) {
    std::vector<U> cps;
    codepoints(text,cps);
    // FSlateFontInfo::LetterSpacing is in 1/1000 em of Font.Size, added between glyphs.
    const float spacing=letterSpacing*0.001f*style.size*wide;
    for (std::size_t ci=0;ci<cps.size();++ci) {
        const U cp=cps[ci];
        U g=0;
        const FontFile* f=nullptr;
        for (auto* cand:faces) if (cand && cand->ready() && (g=cand->glyph(cp))!=0) { f=cand; break; }
        if (!f) { g=0; f=faces.empty() ? nullptr : faces[0]; }
        if (!f) continue;
        const float fscale=f->scale(style.size*96.0f/72.0f);
        const GlyphBitmap* bmp=cachedBitmap(f,g,fscale,wide);
        if (!bmp) continue;
        const GlyphBitmap& bm=*bmp;
        const int ox=int(std::lround(x))+bm.left, oy=int(std::lround(y))-bm.top;
        if (bm.width>0 && bm.height>0) {
            auto addQuad=[&](GlyphEntry& e,int qx,int qy,int qw,int qh,const TextStyle& st) {
                gfx::Quad2D q;
                q.kind=gfx::QuadKind::Glyph;
                q.x0=float(qx+e.xoff); q.y0=float(qy); q.x1=float(qx+e.xoff+qw); q.y1=float(qy+qh);
                q.scale=1.0f;
                q.clipX0=0; q.clipY0=0; q.clipX1=width; q.clipY1=height;
                q.texture.key=e.key; q.texture.pixels=e.rgba.data();
                q.texture.w=e.w; q.texture.h=e.h;
                q.texture.wrap=false; q.texture.bilinear=false; q.texture.dynamic=false;
                q.color[0]=st.color[0]; q.color[1]=st.color[1];
                q.color[2]=st.color[2]; q.color[3]=st.color[3];
                rec.addQuad(std::move(q));
            };
            if (outline && outlinePx>0 && outline->color[3]>0) {
                GlyphEntry& oe=glyphFor(f,g,fscale,wide,bm,outlinePx,soft,skew);
                addQuad(oe,ox-outlinePx,oy-outlinePx,oe.w,oe.h,*outline);
            }
            GlyphEntry& e=glyphFor(f,g,fscale,wide,bm,0,false,skew);
            addQuad(e,ox,oy,e.w,e.h,style);
        }
        x+=bm.advance;
        if (spacing!=0 && ci+1<cps.size()) x+=spacing;
    }
}
}
void Screen::paint(const Widget& w,Byte* rgba,int width,int height,float scale,float opacity,
                   float sx,float sy,float tx,float ty) {
    pv::watchdog::setWidget(w.cls.c_str(),w.name(o).c_str());
    struct FgGuard { Color prev; bool disabled; ~FgGuard() { gUmgForeground=prev; gUmgDisabled=disabled; } }
        fgGuard{gUmgForeground,gUmgDisabled};
    if (WNUM(w,"bIsEnabled",1)==0) gUmgDisabled=true;
    if (const Value* fv=get(w,"ForegroundColor")) {
        const Color f=colorOf(fv,gUmgForeground,gUmgForeground);
        if (f.a>0.001f) gUmgForeground=f;
    }
    const float vis=WNUM(w,"Visibility",0);
    if (vis==1 || vis==2) return;
    opacity*=WNUM(w,"RenderOpacity",1);
    if (opacity<=0.001f) return;
    // RenderTransform.Angle: the widget and its children are recorded upright, then their quads
    // are turned around the pivot (clockwise on screen, as Slate does).
    struct Turn {
        gfx::Frame* frame=nullptr;
        std::size_t from=0;
        float c=1, s=0, x=0, y=0;
        ~Turn() {
            if (!frame) return;
            for (std::size_t k=from;k<frame->commands.size();++k) {
                if (frame->commands[k].kind!=gfx::CmdKind::Quad) continue;
                gfx::Quad2D& q=frame->commands[k].quad;
                float* m=q.turn;
                const float a[6]={c*m[0]-s*m[3],c*m[1]-s*m[4],c*(m[2]-x)-s*(m[5]-y)+x,
                                  s*m[0]+c*m[3],s*m[1]+c*m[4],s*(m[2]-x)+c*(m[5]-y)+y};
                std::copy(a,a+6,m);
                q.turned=true;
            }
        }
    } turn;
    if (const float angle=WNUM(w,"RenderTransform.Angle",0)) if (gfx::Frame* target=gfx::current()) {
        turn.frame=target;
        turn.from=target->commands.size();
        turn.c=std::cos(angle*3.14159265f/180);
        turn.s=std::sin(angle*3.14159265f/180);
        turn.x=((w.rect.x+WNUM(w,"RenderTransformPivot.X",0.5f)*w.rect.w+WNUM(w,"RenderTransform.Translation.X",0))*sx+tx)*scale;
        turn.y=((w.rect.y+WNUM(w,"RenderTransformPivot.Y",0.5f)*w.rect.h+WNUM(w,"RenderTransform.Translation.Y",0))*sy+ty)*scale;
    }
    // UserWidget.ColorAndOpacity tints everything inside the widget.
    struct Wash {
        gfx::Frame* frame=nullptr;
        std::size_t from=0;
        Color by{1,1,1,1};
        ~Wash() {
            if (!frame) return;
            const float ink[3]={by.r,by.g,by.b};
            for (std::size_t k=from;k<frame->commands.size();++k) {
                if (frame->commands[k].kind!=gfx::CmdKind::Quad) continue;
                gfx::Quad2D& q=frame->commands[k].quad;
                q.r*=by.r; q.g*=by.g; q.b*=by.b; q.a*=by.a;
                for (std::uint8_t* c:{q.color,q.outline}) {
                    for (int i=0;i<3;++i) c[i]=Byte(srgb(ink[i]*float(std::pow(c[i]/255.0,2.2))));
                    c[3]=Byte(c[3]*std::max(0.0f,std::min(1.0f,by.a))+0.5f);
                }
            }
        }
    } wash;
    if (w.native=="UserWidget") if (const Value* tint=get(w,"ColorAndOpacity")) if (gfx::Frame* target=gfx::current()) {
        const Color by=colorOf(tint,{1,1,1,1},gUmgForeground);
        if (by.a<=0.001f) return;
        if (by.r!=1 || by.g!=1 || by.b!=1 || by.a!=1) { wash.frame=target; wash.from=target->commands.size(); wash.by=by; }
    }
    // Clipping=ClipToBounds: the quads of the subtree are cut at the rectangle of the widget.
    struct Clip {
        gfx::Frame* frame=nullptr;
        std::size_t from=0;
        int x0=0, y0=0, x1=0, y1=0;
        ~Clip() {
            if (!frame) return;
            for (std::size_t k=from;k<frame->commands.size();++k) {
                if (frame->commands[k].kind!=gfx::CmdKind::Quad) continue;
                gfx::Quad2D& q=frame->commands[k].quad;
                q.clipX0=std::max(q.clipX0,x0); q.clipY0=std::max(q.clipY0,y0);
                q.clipX1=std::min(q.clipX1,x1); q.clipY1=std::min(q.clipY1,y1);
            }
        }
    } clip;
    if (int(WNUM(w,"Clipping",0))==1) if (gfx::Frame* target=gfx::current()) {
        clip.frame=target;
        clip.from=target->commands.size();
        clip.x0=int(std::lround((w.rect.x*sx+tx)*scale));
        clip.y0=int(std::lround((w.rect.y*sy+ty)*scale));
        clip.x1=int(std::lround(((w.rect.x+w.rect.w)*sx+tx)*scale));
        clip.y1=int(std::lround(((w.rect.y+w.rect.h)*sy+ty)*scale));
    }
    // Render transform: scale and translation around the pivot.
    const float ks=WNUM(w,"RenderTransform.Scale.X",1), kt=WNUM(w,"RenderTransform.Scale.Y",1);
    const float dx=WNUM(w,"RenderTransform.Translation.X",0), dy=WNUM(w,"RenderTransform.Translation.Y",0);
    if (ks!=1 || kt!=1 || dx || dy) {
        const float px=w.rect.x+WNUM(w,"RenderTransformPivot.X",0.5f)*w.rect.w;
        const float py=w.rect.y+WNUM(w,"RenderTransformPivot.Y",0.5f)*w.rect.h;
        tx+=sx*(px-px*ks+dx); ty+=sy*(py-py*kt+dy);
        sx*=ks; sy*=kt;
    }
    const float x0=w.rect.x*sx+tx, y0=w.rect.y*sy+ty, x1=(w.rect.x+w.rect.w)*sx+tx, y1=(w.rect.y+w.rect.h)*sy+ty;
    if (pauseui::skipUntilBlur()) {
        // R066: skip the frozen background and the blur itself; continue with the siblings
        // and ancestors after the full-screen BackgroundBlur (the cached image already holds
        // the blurred scene and the dimming image drawn before it).
        if (w.native=="BackgroundBlur" && WNUM(w,"BlurStrength",0)>0.001f) {
            const int px0=std::max(0,int(std::floor(x0*scale))), py0=std::max(0,int(std::floor(y0*scale)));
            const int px1=std::min(width,int(std::ceil(x1*scale))), py1=std::min(height,int(std::ceil(y1*scale)));
            if (px0<=0 && py0<=0 && px1>=width && py1>=height) { pauseui::setSkipUntilBlur(false); return; }
        }
        if (w.tree) paint(*w.tree,rgba,width,height,scale,opacity,sx,sy,tx,ty);
        for (auto& c:w.children) paint(*c,rgba,width,height,scale,opacity,sx,sy,tx,ty);
        return;
    }
    gfx::Frame* rec=gfx::current();
    // ---- material chain readers (R040): child-first properties and parameters ----
    auto applyScalarParam=[&](const std::string& n,double x,MatProps& mp) {
        if (n.find("Chroma")!=std::string::npos) { if (x>0.5) mp.chroma=true; }
        else if (n=="Opacity" || n=="OpacityMultiplier" || n=="OpacityScale" || n=="Alpha" || n=="AlphaScale")
            mp.opacity*=float(std::max(0.0,std::min(1.0,x)));
        else if (n.find("GlowMax")!=std::string::npos) { mp.glow=true; mp.glowMax=float(x); }
        else if (n.find("GlowMin")!=std::string::npos) { mp.glow=true; mp.glowMin=float(x); }
    };
    auto applyVectorParam=[&](const std::string& n,const Value& v,MatProps& mp) {
        if (n.find("Glow")==std::string::npos && n.find("Color")==std::string::npos) return;
        Color c=colorOf(&v,{0,0,0,0},gUmgForeground);
        if (!v.field("R") && !v.field("G") && !v.field("B") && !v.field("A") && v.items.size()>=4)
            c={num(&v.items[0],0),num(&v.items[1],0),num(&v.items[2],0),num(&v.items[3],1)};
        mp.glow=true; mp.glowColor=c;
    };
    auto readChain=[&](int obj,MatProps& mp,int& texOut,bool& blendSet) {
        // Parameter names already applied (child-first); fixed small arrays avoid per-brush
        // std::set<std::string> allocations on the paint path.
        const Value* scalarSeen[16]{};
        const Value* vectorSeen[16]{};
        int scalarCount=0, vectorCount=0;
        bool clipSet=false;
        int firstTex=-1, firstMedia=-1;
        for (int depth=0;depth<8 && obj>=0 && std::size_t(obj)<o.all.size();++depth) {
            const Object& ob=o.all[std::size_t(obj)];
            if (ob.name.find("Chroma")!=std::string::npos) mp.chroma=true;
            if (!blendSet) {
                const Value* ov=o.property(obj,"BasePropertyOverrides");
                if (ov) if (const Value* bm=ov->field("BlendMode")) {
                    const double m=num(bm,-1);
                    if (m>=-0.5 && m<=5.5) { mp.blend=gfx::MaterialBlend(int(m+0.5)); blendSet=true; }
                }
            }
            if (!clipSet) {
                const Value* ov=o.property(obj,"BasePropertyOverrides");
                if (ov) if (const Value* cl=ov->field("OpacityMaskClipValue")) {
                    const double x=num(cl,0);
                    if (x>0) { mp.alphaClip=float(x); clipSet=true; }
                }
            }
            if (!blendSet) if (const Value* bm=o.property(obj,"BlendMode")) {
                const double m=num(bm,-1);
                if (m>=-0.5 && m<=5.5) { mp.blend=gfx::MaterialBlend(int(m+0.5)); blendSet=true; }
            }
            if (const Value* sv=o.property(obj,"ScalarParameterValues"))
                for (auto& p:sv->items) {
                    const Value* info=p.field("ParameterInfo");
                    const Value* name=info ? info->field("Name") : nullptr;
                    const Value* val=p.field("ParameterValue");
                    if (!name || !val) continue;
                    bool seen=false;
                    for (int k=0;k<scalarCount;++k) if (scalarSeen[k]->s==name->s) { seen=true; break; }
                    if (!seen) {
                        if (scalarCount<16) scalarSeen[scalarCount++]=name;
                        applyScalarParam(name->s,num(val,0.0),mp);
                    }
                }
            if (const Value* vv=o.property(obj,"VectorParameterValues"))
                for (auto& p:vv->items) {
                    const Value* info=p.field("ParameterInfo");
                    const Value* name=info ? info->field("Name") : nullptr;
                    const Value* val=p.field("ParameterValue");
                    if (!name || !val) continue;
                    bool seen=false;
                    for (int k=0;k<vectorCount;++k) if (vectorSeen[k]->s==name->s) { seen=true; break; }
                    if (!seen) {
                        if (vectorCount<16) vectorSeen[vectorCount++]=name;
                        applyVectorParam(name->s,*val,mp);
                    }
                }
            if (const Value* params=o.property(obj,"TextureParameterValues"))
                for (auto& p:params->items) {
                    const Value* pv=p.field("ParameterValue");
                    const int id=pv ? (pv->object>=0 ? pv->object : pv->instance ? pv->instance->object : -1) : -1;
                    if (id<0 || std::size_t(id)>=o.all.size()) continue;
                    const std::string& cls=o.all[std::size_t(id)].cls;
                    if (cls=="MediaTexture") { if (firstMedia<0) firstMedia=id; }
                    else if (cls=="Texture2D" || cls=="Texture2DArray") { if (firstTex<0) firstTex=id; }
                }
            if (const Value* refs=o.property(obj,"ReferencedDefaultTextures"))
                for (auto& t:refs->items) {
                    const int id=t.object>=0 ? t.object : t.instance ? t.instance->object : -1;
                    if (id<0 || std::size_t(id)>=o.all.size()) continue;
                    const std::string& cls=o.all[std::size_t(id)].cls;
                    if (cls=="MediaTexture") { if (firstMedia<0) firstMedia=id; }
                    else if (cls=="Texture2D" || cls=="Texture2DArray") { if (firstTex<0) firstTex=id; }
                }
            if (ob.cls!="MaterialInstanceConstant" && ob.cls!="MaterialInstanceDynamic" && ob.cls!="MaterialInstance") break;
            const Value* parent=o.property(obj,"Parent");
            if (!parent || parent->object<0) break;
            obj=parent->object;
        }
        if (texOut<0) texOut=firstMedia>=0 ? firstMedia : firstTex;
    };
    auto fill=[&](const Value* brush,Color tint,float bx0,float by0,float bx1,float by1) {
        if (!rec || !brush) return;
        const int drawAs=int(num(brush->field("DrawAs"),3));
        if (drawAs==0) return;                               // NoDrawType
        const Color bc=colorOf(brush->field("TintColor"),{1,1,1,1},gUmgForeground);
        tint={tint.r*bc.r,tint.g*bc.g,tint.b*bc.b,tint.a*bc.a*opacity};
        if (tint.a<=0.0001f) return;
        const Value* res=brush->field("ResourceObject");
        const bool hasRes=res && (res->object>=0 || res->instance || !res->s.empty());
        const Value* os=brush->field("OutlineSettings");
        float radius=0, outlineWidth=0;
        Color outlineColor{0,0,0,0};
        if (os) {
            if (const Value* cr=os->field("CornerRadii"))
                radius=std::max({num(cr->field("X"),0),num(cr->field("Y"),0),num(cr->field("Z"),0),num(cr->field("W"),0)});
            outlineWidth=num(os->field("Width"),0);
            outlineColor=colorOf(os->field("Color"),{0,0,0,0},gUmgForeground);
        }
        // DrawAs=RoundedBox (4) or a brush with an explicit rounded outline (R040): data has
        // SoulPopupPlate (radius 6, dark fill) and SkipButton states (radius 6, white outline).
        if (drawAs==4 || (os && (outlineWidth>0 || outlineColor.a>0))) {
            if (!hasRes) {
                gfx::Quad2D q;
                q.kind=gfx::QuadKind::Solid;
                q.x0=bx0; q.y0=by0; q.x1=bx1; q.y1=by1; q.scale=scale;
                q.clipX0=0; q.clipY0=0; q.clipX1=width; q.clipY1=height;
                q.r=tint.r; q.g=tint.g; q.b=tint.b; q.a=tint.a;
                q.radius=radius; q.outlineWidth=outlineWidth;
                q.outline[0]=Byte(srgb(outlineColor.r)); q.outline[1]=Byte(srgb(outlineColor.g));
                q.outline[2]=Byte(srgb(outlineColor.b));
                q.outline[3]=Byte(std::max(0.0f,std::min(1.0f,outlineColor.a))*255.0f+0.5f);
                rec->addQuad(std::move(q));
                return;
            }
        }
        const Image* img=nullptr;
        const int lateBefore=lateCount;
        // The picture before stays until the new one is there; without one nothing is drawn yet.
        auto keepShown=[&]()->bool {
            const auto old=lateCount!=lateBefore && w.native=="Image" ? images.find(w.shownTexture) : images.end();
            if (old==images.end() || !old->second.w) return false;
            img=&old->second;
            return true;
        };
        int imgTex=-1, imgSlice=0, mediaTex=-1;
        const Byte* mediaPixels=nullptr;
        int mediaW=0, mediaH=0;
        MatProps mp;
        bool blendSet=false;
        int matTex=-1;
        pv::vm::Media* media=machine ? pv::vm::Media::find(*machine) : nullptr;
        auto isMediaClass=[&](int obj)->bool {
            if (obj<0 || std::size_t(obj)>=o.all.size()) return false;
            const std::string& cls=o.all[std::size_t(obj)].cls;
            return cls=="MediaTexture" || cls.find("Material")!=std::string::npos;
        };
        auto useTexture=[&](int texObj,int slice)->bool {
            if (texObj<0 || std::size_t(texObj)>=o.all.size()) return false;
            const std::string& cls=o.all[std::size_t(texObj)].cls;
            if (cls=="MediaTexture") {
                if (!media || !media->textureFrame(texObj,mediaPixels,mediaW,mediaH)) return false;
                mediaTex=texObj; return true;
            }
            img=image(texObj,scale,slice);
            if (!img && cls=="Texture2DArray" && Mount::aheadPossible()) return false;     // being prepared
            if (!img && lateCount!=lateBefore) {
                if (!keepShown()) return false;
                imgTex=w.shownTexture; imgSlice=0; return true;
            }
            if (cls=="Texture2DArray") slice=shownSlice;
            if (!img) { missing.push_back("material texture "+cls+" "+o.all[std::size_t(texObj)].name); return false; }
            imgTex=texObj; imgSlice=slice; return true;
        };
        // PaperSprite brush resource (Paper2D): the source texture and the sprite's UV rectangle
        // from BakedRenderData (UMG GlassIcon, GameOver gauge icon, skill card images).
        float sprU0=0, sprV0=0, sprU1=1, sprV1=1;
        bool hasSpriteUV=false;
        auto usePaperSprite=[&](int obj)->bool {
            if (obj<0 || std::size_t(obj)>=o.all.size() || o.all[std::size_t(obj)].cls!="PaperSprite") return false;
            Value tref;
            if (const Value* t=o.property(obj,"BakedSourceTexture")) tref=*t;
            int tex=tref.object>=0 ? tref.object : -1;
            if (tex<0 && !tref.s.empty()) {
                if (tref.s[0]=='/') { Value ref=tref; ref.object=-1; tex=machine ? machine->resolve(ref) : -1; }
                if (tex<0) tex=o.find(o.all[std::size_t(obj)].package,tref.s);   // R045: local export by name
            }
            if (tex<0) return false;
            img=image(tex,scale);
            if (!img && keepShown()) tex=w.shownTexture;
            if (!img) return lateCount!=lateBefore;
            imgTex=tex; imgSlice=0;
            // R045: the sprite's BakedRenderData rectangle is not a UV crop to stretch across
            // the whole Image brush: the UI sprite textures are full canvases with transparent
            // margins (GlassIcon: the visible glass is ~0.33 x 0.46 of the 220 px box as in the
            // original pause screen). Keep the full 0..1 texture rectangle.
            return true;
        };
        if (res && res->object>=0 && !(res->instance && res->instance->cls=="MaterialInstanceDynamic")) {
            if (isMediaClass(res->object)) {
                if (o.all[std::size_t(res->object)].cls=="MediaTexture") {
                    if (!useTexture(res->object,0)) return;
                } else {
                    readChain(res->object,mp,matTex,blendSet);
                    if (matTex<0 || !useTexture(matTex,0)) return;   // material without a frame: draw nothing
                }
            } else if (!usePaperSprite(res->object)) {
                img=image(res->object,scale);
                imgTex=res->object;
                if (!img && keepShown()) imgTex=w.shownTexture;
                if (!img) return;
            }
        }
        // A resource given by path only (not loaded with the widget): load it, else draw nothing.
        if (res && res->object<0 && !res->instance && !res->s.empty()) {
            const int k=resolveBrushAsset(machine,*res);
            if (k>=0 && isMediaClass(k)) {
                if (o.all[std::size_t(k)].cls=="MediaTexture") {
                    if (!useTexture(k,0)) return;
                } else {
                    readChain(k,mp,matTex,blendSet);
                    if (matTex<0 || !useTexture(matTex,0)) return;
                }
            } else if (k>=0 && usePaperSprite(k)) {
            } else {
                img=k>=0 ? image(k,scale) : nullptr;
                if (img) { imgTex=k; imgSlice=0; }
                else if (keepShown()) imgTex=w.shownTexture;
            }
            if (!img && lateCount!=lateBefore) return;
            if (!img && !mediaPixels) { missing.push_back("brush "+res->s); return; }
        }
        if (res && res->instance && res->instance->cls=="MaterialInstanceDynamic") {
            // Dynamic material (R022/R040): its texture/scalar/vector parameters override the
            // parent chain; the parent supplies the texture, blend mode, mask clip, opacity,
            // chroma key and glow parameters.
            const auto& pv=res->instance->values;
            int tex=-1, slice=0;
            bool keyed=false;
            const std::string* scalarSeen[16]{};
            const std::string* vectorSeen[16]{};
            int scalarCount=0, vectorCount=0;
            auto parentChain=[&](const Value& parent) {
                int po=parent.object>=0 ? parent.object : parent.instance && parent.instance->object>=0 ? parent.instance->object : -1;
                if (po>=0) readChain(po,mp,matTex,blendSet);
                else if (!parent.s.empty()) {
                    const int pid=machine ? machine->resolve(parent) : -1;
                    if (pid>=0) readChain(pid,mp,matTex,blendSet);
                }
            };
            for (auto& [k,v]:pv) if (k.rfind("@scalar:",0)==0) {
                bool seen=false;
                for (int i=0;i<scalarCount;++i) if (*scalarSeen[i]==k) { seen=true; break; }
                if (seen) continue;
                if (scalarCount<16) scalarSeen[scalarCount++]=&k;
                const std::string n=k.substr(8);
                const double x=num(&v,0.0);
                if (n.find("Index")!=std::string::npos || n.find("Frame")!=std::string::npos || n.find("Slice")!=std::string::npos) slice=int(x+0.5);
                else if (n.find("Chroma")!=std::string::npos) { if (x>0.5) keyed=true; }
                else applyScalarParam(n,x,mp);
            }
            for (auto& [k,v]:pv) if (k.rfind("@vector:",0)==0) {
                bool seen=false;
                for (int i=0;i<vectorCount;++i) if (*vectorSeen[i]==k) { seen=true; break; }
                if (seen) continue;
                if (vectorCount<16) vectorSeen[vectorCount++]=&k;
                const std::string n=k.substr(8);
                applyVectorParam(n,v,mp);
            }
            for (auto& [k,v]:pv) if (k.rfind("@texture:",0)==0 && v.object>=0) tex=v.object;
            if (const auto p=pv.find("@parent"); p!=pv.end()) parentChain(p->second);
            if (keyed) mp.chroma=true;
            if (tex<0) tex=matTex;
            if (tex<0) { missing.push_back("material without texture"); return; }
            if (!useTexture(tex,slice)) return;
        }
        if (res && res->instance && res->instance->cls!="MaterialInstanceDynamic") {
            missing.push_back("brush instance "+res->instance->cls); return;
        }
        if (!img && lateCount!=lateBefore) return;
        if (img && imgTex>=0 && lateCount==lateBefore) w.shownTexture=imgTex;
        if (mp.chroma) mp.chroma=true;
        tint.a*=mp.opacity;
        std::uint64_t key=0;
        const Byte* pixels=nullptr;
        int sw=0, sh=0;
        bool dynamic=false;
        if (mediaPixels) {
            key=mediaTex>=0 ? gfx::texKey(mediaTex,0,0) : gfx::dynamicKey(mediaPixels);
            pixels=mediaPixels; sw=mediaW; sh=mediaH; dynamic=true;
        } else if (img) {
            if (imgTex>=0) {
                const U limit=o.all[std::size_t(imgTex)].cls=="Texture2DArray"
                    ? U(std::max(64.0f,1024.0f*scale)) : U(std::max(64.0f,2048.0f*scale));
                key=gfx::texKey(imgTex,imgSlice,int(limit));
            } else {
                key=gfx::dynamicKey(img->rgba.data());
            }
            pixels=img->rgba.data(); sw=img->w; sh=img->h;
        }
        // Brush UV rectangle, mirroring, tiling and 9-slice margins (R040).
        float u0=0, v0=0, u1=1, v1=1;
        if (const Value* uvr=brush->field("UVRegion")) {
            if (const Value* mn=uvr->field("Min")) { u0=num(mn->field("X"),0); v0=num(mn->field("Y"),0); }
            if (const Value* mx=uvr->field("Max")) { u1=num(mx->field("X"),1); v1=num(mx->field("Y"),1); }
            if (u1<=u0) { u0=0; u1=1; }
            if (v1<=v0) { v0=0; v1=1; }
        }
        if (hasSpriteUV) { u0=sprU0; v0=sprV0; u1=sprU1; v1=sprV1; }
        const int mirror=int(num(brush->field("Mirroring"),0));
        if (mirror&1) std::swap(u0,u1);
        if (mirror&2) std::swap(v0,v1);
        const int tiling=int(num(brush->field("Tiling"),0));
        const bool wrapU=(tiling&1)!=0, wrapV=(tiling&2)!=0;
        if ((wrapU || wrapV) && brush) {
            float tw=0, th=0;
            if (const Value* isz=brush->field("ImageSize")) { tw=num(isz->field("X"),0); th=num(isz->field("Y"),0); }
            if (wrapU) { u0=0; u1=tw>0 ? std::max(1.0f,(bx1-bx0)/tw) : 1; }
            if (wrapV) { v0=0; v1=th>0 ? std::max(1.0f,(by1-by0)/th) : 1; }
        }
        if (img && imgTex>=0 && pixels==img->rgba.data() && !mp.chroma && !wrapU && !wrapV && !hasSpriteUV &&
            o.all[std::size_t(imgTex)].cls=="Texture2D") {
            // How many pixels of the picture fall on one of the screen.
            const float across=std::fabs(u1-u0)*float(sw)/std::max(1.0f,(bx1-bx0)*scale);
            const float along=std::fabs(v1-v0)*float(sh)/std::max(1.0f,(by1-by0)*scale);
            int level=0;
            for (float r=std::min(across,along);r>=1.9f && (sw>>(level+1))>=8 && (sh>>(level+1))>=8;r/=2) ++level;
            if (level>0) {
                const Image* small=halved(imgTex,*img,level);
                pixels=small->rgba.data(); sw=small->w; sh=small->h;
                key=gfx::texKey(imgTex,imgSlice,int(std::max(64.0f,2048.0f*scale))-level);
            }
        }
        const bool masked=mp.blend==gfx::MaterialBlend::Masked;
        const float alphaClip=masked ? (mp.alphaClip>0 ? mp.alphaClip : 0.3333f) : 0.0f;
        auto emitQuad=[&](float ax0,float ay0,float ax1,float ay1,float au0,float av0,float au1,float av1,bool awrapU,bool awrapV) {
            if (ax1<=ax0 || ay1<=ay0) return;
            const int ix0=std::max(0,int(std::floor(ax0*scale))), iy0=std::max(0,int(std::floor(ay0*scale)));
            const int ix1=std::min(width,int(std::ceil(ax1*scale))), iy1=std::min(height,int(std::ceil(ay1*scale)));
            if (ix1<=ix0 || iy1<=iy0) return;
            gfx::Quad2D q;
            q.kind=(pixels && sw>0 && sh>0) ? gfx::QuadKind::Image : gfx::QuadKind::Solid;
            q.x0=ax0; q.y0=ay0; q.x1=ax1; q.y1=ay1; q.scale=scale;
            q.clipX0=0; q.clipY0=0; q.clipX1=width; q.clipY1=height;
            q.r=tint.r; q.g=tint.g; q.b=tint.b; q.a=tint.a;
            q.texture.key=key; q.texture.pixels=pixels; q.texture.w=sw; q.texture.h=sh;
            q.texture.wrap=false; q.texture.bilinear=true; q.texture.dynamic=dynamic;
            q.texture.chromaKey=mp.chroma;
            q.u0=au0; q.v0=av0; q.u1=au1; q.v1=av1;
            q.wrapU=awrapU; q.wrapV=awrapV;
            q.blend=mp.blend; q.alphaClip=alphaClip;
            rec->addQuad(std::move(q));
        };
        const bool sliceType=(drawAs==2 || drawAs==3);
        float ml=0,mt=0,mr=0,mb=0;
        if (sliceType) if (const Value* mg=brush->field("Margin")) {
            ml=num(mg->field("Left"),0); mt=num(mg->field("Top"),0);
            mr=num(mg->field("Right"),0); mb=num(mg->field("Bottom"),0);
        }
        if (sliceType && (ml>0||mt>0||mr>0||mb>0) && pixels && sw>0 && sh>0 && !wrapU && !wrapV) {
            // 9-slice Border/Box. Margins <= 1 are fractions of the texture (UE5 data:
            // 0.055/0.025/0.06/0.25); larger values are pixels.
            auto frac=[&](float m,float size,float full,float& src,float& dst) {
                if (m<=0) { src=0; dst=0; return; }
                if (m<=1.0f) { src=m*size; dst=m*full; }
                else { src=m; dst=m; }
            };
            float sl,dl,sr,dr,st2,dt,sb,db;
            frac(ml,float(sw),bx1-bx0,sl,dl); frac(mr,float(sw),bx1-bx0,sr,dr);
            frac(mt,float(sh),by1-by0,st2,dt); frac(mb,float(sh),by1-by0,sb,db);
            sl=std::min(sl,sw*0.5f); sr=std::min(sr,sw*0.5f); st2=std::min(st2,sh*0.5f); sb=std::min(sb,sh*0.5f);
            dl=std::min(dl,(bx1-bx0)*0.5f); dr=std::min(dr,(bx1-bx0)*0.5f);
            dt=std::min(dt,(by1-by0)*0.5f); db=std::min(db,(by1-by0)*0.5f);
            const float du=u1-u0, dv=v1-v0;
            const float sx[4]={u0,u0+du*sl/sw,u1-du*sr/sw,u1};
            const float sy2[4]={v0,v0+dv*st2/sh,v1-dv*sb/sh,v1};
            const float dx2[4]={bx0,bx0+dl,bx1-dr,bx1};
            const float dy2[4]={by0,by0+dt,by1-db,by1};
            for (int j=0;j<3;++j) for (int i=0;i<3;++i) {
                if (sx[i+1]<=sx[i] || sy2[j+1]<=sy2[j]) continue;
                emitQuad(dx2[i],dy2[j],dx2[i+1],dy2[j+1],sx[i],sy2[j],sx[i+1],sy2[j+1],false,false);
            }
            return;
        }
        emitQuad(bx0,by0,bx1,by1,u0,v0,u1,v1,wrapU,wrapV);
    };
    const std::string& n=w.native;
    if (n=="BackgroundBlur") {
        // UBackgroundBlur: a blurred copy of everything already drawn behind the widget (Slate
        // SBackgroundBlur post-process). The CPU path rasterizes the commands recorded so far,
        // then blurs that rectangle in place; the GXM path cannot read the backdrop, so it
        // darkens it instead (the modal panels also draw their own dimming image).
        const float strength=WNUM(w,"BlurStrength",0);
        if (strength>0.001f) {
            int px0=std::max(0,int(std::floor(x0*scale))), py0=std::max(0,int(std::floor(y0*scale)));
            int px1=std::min(width,int(std::ceil(x1*scale))), py1=std::min(height,int(std::ceil(y1*scale)));
            if (px1>px0 && py1>py0) {
                if (!gfx::backend()) {
                    // R054: a full-screen modal blur (Settings) used to re-rasterize the title
                    // behind it and box-blur 960x540 on every frame (~110 ms/frame on the PC
                    // CPU backend). Cache the blurred full-screen backdrop and refresh it every
                    // 15 frames; the ordinary blur math stays exact (integer reciprocal).
                    struct BlurCache {
                        const void* owner=nullptr;
                        int width=0,height=0,px0=0,py0=0,px1=0,py1=0;
                        std::uint32_t strength=0,scaleBits=0,opacityBits=0;
                        std::uint64_t signature=0;
                        std::vector<Byte> image;
                    };
                    static BlurCache cache;
                    auto bits=[](float v) { std::uint32_t b=0; std::memcpy(&b,&v,4); return b; };
                    const bool full=px0==0 && py0==0 && px1==width && py1==height;
                    const std::size_t fullBytes=std::size_t(width)*std::size_t(height)*4;
                    const std::uint32_t sb=bits(strength), scb=bits(scale), ob=bits(opacity);
                    std::uint64_t sig=1469598103934665603ull;
                    auto mix=[&sig](std::uint64_t v) { sig^=v; sig*=1099511628211ull; };
                    for (auto& v:viewport) mix(reinterpret_cast<std::uintptr_t>(v.second));
                    for (char ch:language) mix(static_cast<unsigned char>(ch));
                    if (rec) {
                        mix(rec->commands.size());
                        for (auto& cmd:rec->commands) mix(std::uint64_t(cmd.kind));
                    }
                    const bool same=full && cache.owner==this && cache.width==width && cache.height==height &&
                        cache.px0==px0 && cache.py0==py0 && cache.px1==px1 && cache.py1==py1 &&
                        cache.strength==sb && cache.scaleBits==scb && cache.opacityBits==ob &&
                        cache.signature==sig && cache.image.size()==fullBytes;
                    if (same) {
                        if (rec) rec->commands.clear();
                        std::copy(cache.image.begin(),cache.image.end(),rgba);
                    } else {
                    {
                        pv::watchdog::Scope rasterScope("umg/blur-raster");
                        if (rec) {
                            if (!rec->commands.empty()) {
                                gfx::cpu::execute(*rec,rgba,width,height);
                                rec->commands.clear();
                            }
                        }
                    }
                    pv::watchdog::Scope blurScope("umg/blur");
                    const int wpx=px1-px0, hpx=py1-py0;
                    int r=gfx::blurRadius(strength*scale*opacity);
                    r=std::min(r,std::min((wpx-1)/2,(hpx-1)/2));
                    if (r>0) {
                        static std::vector<Byte> tmp;
                        tmp.resize(std::size_t(wpx)*std::size_t(hpx)*4);
                        const int inv=2*r+1;
                        const std::uint64_t recip=((std::uint64_t(1)<<32)+std::uint64_t(inv)-1)/std::uint64_t(inv);
                        auto divInv=[inv,recip](int sum)->Byte {
                            std::uint64_t q=(std::uint64_t(sum)*recip)>>32;
                            if (q*std::uint64_t(inv)>std::uint64_t(sum)) --q;
                            return Byte(q);
                        };
                        auto clampi=[&](int v,int lo,int hi) { return v<lo ? lo : v>hi ? hi : v; };
                        for (int pass=0;pass<2;++pass) {
                            for (int y=py0;y<py1;++y) {
                                const Byte* src=rgba+(std::size_t(y)*width)*4;
                                Byte* dst=tmp.data()+std::size_t(y-py0)*wpx*4;
                                int sum[4]={0,0,0,0};
                                for (int x=px0-r;x<=px0+r;++x) {
                                    const int cx=clampi(x,px0,px1-1);
                                    for (int c=0;c<4;++c) sum[c]+=src[std::size_t(cx)*4+c];
                                }
                                for (int x=px0;x<px1;++x) {
                                    for (int c=0;c<4;++c) dst[std::size_t(x-px0)*4+c]=divInv(sum[c]);
                                    const int add=clampi(x+r+1,px0,px1-1), rem=clampi(x-r,px0,px1-1);
                                    for (int c=0;c<4;++c) sum[c]+=src[std::size_t(add)*4+c]-src[std::size_t(rem)*4+c];
                                }
                            }
                            for (int x=px0;x<px1;++x) {
                                int sum[4]={0,0,0,0};
                                for (int y=py0-r;y<=py0+r;++y) {
                                    const int cy=clampi(y,py0,py1-1);
                                    const Byte* p=tmp.data()+(std::size_t(cy-py0)*wpx+std::size_t(x-px0))*4;
                                    for (int c=0;c<4;++c) sum[c]+=p[c];
                                }
                                for (int y=py0;y<py1;++y) {
                                    Byte* to=rgba+(std::size_t(y)*width+x)*4;
                                    for (int c=0;c<4;++c) to[c]=divInv(sum[c]);
                                    const int add=clampi(y+r+1,py0,py1-1), rem=clampi(y-r,py0,py1-1);
                                    const Byte* pa=tmp.data()+(std::size_t(add-py0)*wpx+std::size_t(x-px0))*4;
                                    const Byte* pr=tmp.data()+(std::size_t(rem-py0)*wpx+std::size_t(x-px0))*4;
                                    for (int c=0;c<4;++c) sum[c]+=pa[c]-pr[c];
                                }
                            }
                        }
                    }
                    if (full) {
                        cache.owner=this; cache.width=width; cache.height=height;
                        cache.px0=px0; cache.py0=py0; cache.px1=px1; cache.py1=py1;
                        cache.strength=sb; cache.scaleBits=scb; cache.opacityBits=ob;
                        cache.signature=sig;
                        cache.image.assign(rgba,rgba+fullBytes);
                    }
                    }
                } else if (rec) {
                    // R055: the GXM backend blurs the backdrop region of its current render
                    // target (same radius as the CPU path) instead of darkening it.
                    gfx::Quad2D q;
                    q.kind=gfx::QuadKind::Solid;
                    q.backgroundBlur=true; q.blurStrength=strength; q.blurOpacity=opacity;
                    q.x0=x0; q.y0=y0; q.x1=x1; q.y1=y1; q.scale=scale;
                    q.clipX0=0; q.clipY0=0; q.clipX1=width; q.clipY1=height;
                    rec->addQuad(std::move(q));
                } else {
                    static const Value plain{};
                    fill(&plain,Color{0,0,0,std::min(0.5f,0.12f*strength*opacity)},x0,y0,x1,y1);
                }
            }
        }
        return;
    }
    // A disabled widget paints with half the opacity, a button with its Disabled brush instead
    // (measured on the title "Continue" of the original, R083).
    const float shared=opacity;
    if (gUmgDisabled && n!="Button") opacity*=0.5f;
    if (n=="Image") {
        static const Value plain{};             // FSlateBrush defaults: white box, drawn as image
        const Value* brush=get(w,"Brush");
        fill(brush ? brush : &plain,colorOf(get(w,"ColorAndOpacity"),{1,1,1,1},gUmgForeground),
             std::min(x0,x1),std::min(y0,y1),std::max(x0,x1),std::max(y0,y1));
    } else if (n=="Border") {
        fill(get(w,"Background"),colorOf(get(w,"BrushColor"),{1,1,1,1},gUmgForeground),x0,y0,x1,y1);
    } else if (n=="Slider") {
        // USlider/SSlider: the bar (NormalBar/HoveredBar/DisabledBar brush) has BarThickness
        // and is centred in the widget; the thumb (NormalThumb/HoveredThumb/DisabledThumb
        // brush) is centred at the value inside the travel along the orientation.
        const Value* style=get(w,"WidgetStyle");
        const bool enabled=WNUM(w,"bIsEnabled",1)!=0;
        const Value* barBrush=field(style,enabled ? "NormalBarImage" : "DisabledBarImage");
        if (!barBrush && enabled) barBrush=field(style,"NormalBarImage");
        const Value* thumbBrush=field(style,enabled ? "NormalThumbImage" : "DisabledThumbImage");
        if (!thumbBrush && enabled) thumbBrush=field(style,"NormalThumbImage");
        Color barColor=colorOf(get(w,"SliderBarColor"),{1,1,1,1},gUmgForeground);
        Color handleColor=colorOf(get(w,"SliderHandleColor"),{1,1,1,1},gUmgForeground);
        // Navigated volume row (UINavSlider): the highlighted row recolours its slider with
        // HandleHoverColor / BarHoverColor (the original's selected row shows the bright bar).
        for (Widget* row=w.parent; row && machine; row=row->parent) {
            if (row->classObject<0 || machine->nativeClass(row->classObject)!="BCS_SettingVolumeRow") continue;
            if (row==navCurrent) {
                if (const Value* v=get(*row,"BarHoverColor")) barColor=colorOf(v,barColor,gUmgForeground);
                if (const Value* v=get(*row,"HandleHoverColor")) handleColor=colorOf(v,handleColor,gUmgForeground);
                // While left/right change it: AdjustHandleColor / AdjustBarColor keep native defaults
                // that are not in the asset (R078-EYE: the pink of the menus on white).
                if (const Value* v=get(*row,"@adjusting"); v && vm::truth(*v)) { handleColor={1,0.02f,0.19f,1}; barColor={1,1,1,1}; }
            }
            break;
        }
        float tw=0, th=0;
        if (thumbBrush) {
            const Value* isz=thumbBrush->field("ImageSize");
            tw=num(field(isz,"X"),0); th=num(field(isz,"Y"),0);
        }
        if (tw<=0) tw=18;
        if (th<=0) th=26;
        float barThick=WNUM(w,"BarThickness",0);
        if (barThick<=0) {
            const Value* isz=barBrush ? barBrush->field("ImageSize") : nullptr;
            barThick=num(field(isz,"Y"),0);
            if (barThick<=0) barThick=8;
        }
        const float minV=WNUM(w,"MinValue",0), maxV=WNUM(w,"MaxValue",1);
        float p=maxV>minV ? (WNUM(w,"Value",0)-minV)/(maxV-minV) : 0;
        p=std::max(0.0f,std::min(1.0f,p));
        const bool indent=WNUM(w,"IndentHandle",1)!=0;
        const bool vert=int(WNUM(w,"Orientation",0))==1;
        static const Value plain{};                  // FSlateBrush default: white box
        const Value* bar=barBrush ? barBrush : &plain;
        const Value* thumb=thumbBrush ? thumbBrush : &plain;
        const float cx=(x0+x1)/2, cy=(y0+y1)/2;
        if (!vert) {
            const float tws=tw*sx, ths=th*sy, bts=barThick*sy;
            const float start=x0+(indent ? tws/2 : 0);
            const float len=std::max(0.0f,(x1-x0)-(indent ? tws : 0));
            if (barColor.a>0) fill(bar,barColor,start,cy-bts/2,start+len,cy+bts/2);
            const float at=start+p*len;
            fill(thumb,handleColor,at-tws/2,cy-ths/2,at+tws/2,cy+ths/2);
        } else {
            const float tws=tw*sx, ths=th*sy, bts=barThick*sx;
            const float start=y0+(indent ? ths/2 : 0);
            const float len=std::max(0.0f,(y1-y0)-(indent ? ths : 0));
            if (barColor.a>0) fill(bar,barColor,cx-bts/2,start,cx+bts/2,start+len);
            const float at=start+p*len;
            fill(thumb,handleColor,cx-tws/2,at-ths/2,cx+tws/2,at+ths/2);
        }
    } else if (n=="ProgressBar") {
        // WidgetStyle.BackgroundImage over the bar, FillImage over Percent of it by BarFillType
        // (LeftToRight, RightToLeft, FillFromCenter, FillFromCenterHorizontal, FillFromCenterVertical,
        // TopToBottom, BottomToTop), tinted by FillColorAndOpacity. The fill image is scaled into the
        // filled part, not clipped (assumption: the game's fills are plain or stretchable).
        const Value* style=get(w,"WidgetStyle");
        fill(field(style,"BackgroundImage"),colorOf(nullptr),x0,y0,x1,y1);
        const float p=std::max(0.0f,std::min(1.0f,float(WNUM(w,"Percent",0))));
        float fx0=x0, fy0=y0, fx1=x1, fy1=y1;
        const float cx=(x0+x1)/2, cy=(y0+y1)/2;
        switch (int(WNUM(w,"BarFillType",0))) {
        case 1: fx0=x1-(x1-x0)*p; break;
        case 2: fx0=cx-(x1-x0)*p/2; fx1=cx+(x1-x0)*p/2; fy0=cy-(y1-y0)*p/2; fy1=cy+(y1-y0)*p/2; break;
        case 3: fx0=cx-(x1-x0)*p/2; fx1=cx+(x1-x0)*p/2; break;
        case 4: fy0=cy-(y1-y0)*p/2; fy1=cy+(y1-y0)*p/2; break;
        case 5: fy1=y0+(y1-y0)*p; break;
        case 6: fy0=y1-(y1-y0)*p; break;
        default: fx1=x0+(x1-x0)*p; break;
        }
        if (p>0) fill(field(style,"FillImage"),colorOf(get(w,"FillColorAndOpacity"),{1,1,1,1},gUmgForeground),fx0,fy0,fx1,fy1);
    } else if (n=="Button") {
        const Value* style=get(w,"WidgetStyle");
        const Value* brush=gUmgDisabled ? field(style,"Disabled") : nullptr;
        fill(brush ? brush : field(style,"Normal"),colorOf(get(w,"BackgroundColor"),{1,1,1,1},gUmgForeground),x0,y0,x1,y1);
    } else if (n=="TextBlock" || n=="RichTextBlock") {
        const Value* t=get(w,"Text");
        const std::string s=t ? text(*t) : std::string();
        if (!s.empty()) {
            const Value* font=get(w,"Font");
            auto fonts=fontFor(font,s);
            const bool fitted=w.fitSize>0;                      // BCS_FitTextBlock, see fitText
            const float designSize=fitted ? w.fitSize : fontSize(font);
            const float spacing=num(field(font,"LetterSpacing"),0);
            const bool perChar=WNUM(w,"WrappingPolicy",0)!=0;
            const float wrapWidth=fitted ? w.fitWrap : textWrap(WNUM(w,"WrapTextAt",0),WNUM(w,"AutoWrapText",0)!=0,w.rect.w);
            const auto& lines=wrappedLines(fonts,s,designSize,wrapWidth,spacing,perChar);
            float down=0;                                       // FitVerticalAlignment, centre by default
            if (fitted && !fonts.empty()) {
                const float tall=float(lines.size())*float(fonts[0]->ascent-fonts[0]->descent)*fonts[0]->scale(designSize*96.0f/72.0f)*
                                 WNUM(w,"LineHeightPercentage",1);
                const int at=int(WNUM(w,"FitVerticalAlignment",2));
                const float free=std::max(0.0f,w.rect.h-tall)*sy;
                down=at==2 ? free/2 : at==3 ? free : 0;
            }
            const float size=designSize*sy*scale;
            // A scale of the width alone or of the height alone ("Challenge Bonus" is 1 x 0.85) also
            // changes the shape of the letters. Steps of 1/64 keep a moving scale from making a
            // new set of letters every frame.
            const float ratio=sy!=0 ? std::fabs(sx/sy) : 1.0f;
            const float wide=std::fabs(ratio-1)<0.008f ? 1.0f : std::max(1.0f,std::round(std::min(ratio,8.0f)*64))/64;
            const int just=int(WNUM(w,"Justification",0));
            // Text outline/glow (R040): Font.OutlineSettings + Font.FontMaterial (M_FontGlow
            // with MI_FontGlow_Outline: Glow Color, GlowMax/GlowMin; OutlineSize 4/6 in data).
            const Value* os=font ? font->field("OutlineSettings") : nullptr;
            const float outlineSize=os ? num(os->field("OutlineSize"),0) : 0;
            Color outlineColor=os ? colorOf(os->field("OutlineColor"),{0,0,0,0},gUmgForeground) : Color{0,0,0,0};
            MatProps fm;
            bool fmBlend=false; int fmTex=-1;
            const float skew=font ? num(field(font,"SkewAmount"),0.0f) : 0.0f;
            const Value* fontMat=font ? font->field("FontMaterial") : nullptr;
            if (fontMat && fontMat->object>=0) readChain(fontMat->object,fm,fmTex,fmBlend);
            Color oc=outlineColor;
            if (fm.glow) oc=fm.glowColor;
            else if (oc.a<=0.001f && (oc.r>0.001f || oc.g>0.001f || oc.b>0.001f)) oc.a=1.0f;
            int outlinePx=0;
            if (outlineSize>0.001f || fm.glow) {
                const float radius=std::max(outlineSize,fm.glow ? 1.0f : 0.0f);
                outlinePx=std::max(1,int(std::lround(radius*std::fabs(sy)*scale)));
            }
            TextStyle ost;
            ost.size=size;
            ost.color[0]=Byte(srgb(oc.r)); ost.color[1]=Byte(srgb(oc.g)); ost.color[2]=Byte(srgb(oc.b));
            ost.color[3]=Byte(std::min(1.0f,oc.a*opacity)*255);
            if (outlinePx>0 && ost.color[3]==0) ost.color[3]=Byte(std::min(1.0f,opacity)*255);
            if (!fonts.empty()) for (std::size_t li=0;li<lines.size();++li) {
                const std::string& line=lines[li];
                const float widthText=measuredWidth(fonts,line,size,spacing)*wide;
                float px=x0*scale;
                if (just==1) px=(x0+x1)/2*scale-widthText/2;
                else if (just==2) px=x1*scale-widthText;
                const FontFile* f=fonts[0];
                const float lineHeight=float(f->ascent-f->descent)*f->scale(size*96.0f/72.0f)*WNUM(w,"LineHeightPercentage",1);
                const float baseline=(y0+down)*scale+float(li)*lineHeight+float(f->ascent)*f->scale(size*96.0f/72.0f);
                Color c=colorOf(get(w,"ColorAndOpacity"),{1,1,1,1},gUmgForeground);
                const Color shadow=colorOf(get(w,"ShadowColorAndOpacity"),{0,0,0,0},gUmgForeground);
                TextStyle st;
                st.size=size;
                if (shadow.a>0) {
                    st.color[0]=Byte(srgb(shadow.r)); st.color[1]=Byte(srgb(shadow.g)); st.color[2]=Byte(srgb(shadow.b));
                    st.color[3]=Byte(std::min(1.0f,shadow.a*opacity)*255);
                    if (rec) recordText(*rec,fonts,line,st,width,height,px+WNUM(w,"ShadowOffset.X",1)*sx*scale,baseline+WNUM(w,"ShadowOffset.Y",1)*sy*scale,nullptr,0,false,spacing,skew,wide);
                }
                st.color[0]=Byte(srgb(c.r)); st.color[1]=Byte(srgb(c.g)); st.color[2]=Byte(srgb(c.b));
                st.color[3]=Byte(std::min(1.0f,c.a*opacity)*255);
                if (rec) recordText(*rec,fonts,line,st,width,height,px,baseline,
                                    outlinePx>0 ? &ost : nullptr,outlinePx,fm.glow,spacing,skew,wide);
            }
        }
    }
    opacity=shared;
    if (w.tree) paint(*w.tree,rgba,width,height,scale,opacity,sx,sy,tx,ty);
    if (n=="WidgetSwitcher") {
        if (w.activeIndex>=0 && std::size_t(w.activeIndex)<w.children.size())
            paint(*w.children[std::size_t(w.activeIndex)],rgba,width,height,scale,opacity,sx,sy,tx,ty);
        return;
    }
    if (n=="ScaleBox" && w.boxScale!=1 && !w.children.empty()) {
        const Rect& r=w.children[0]->rect;
        const float s=w.boxScale;
        paint(*w.children[0],rgba,width,height,scale,opacity,sx*s,sy*s,tx+sx*(r.x-r.x*s),ty+sy*(r.y-r.y*s));
        return;
    }
    for (auto& c:w.children) paint(*c,rgba,width,height,scale,opacity,sx,sy,tx,ty);
}
void Screen::draw(const Widget& root,Byte* rgba,int width,int height,float scale) {
    pv::watchdog::Scope paintScope("umg/paint");
    pv::watchdog::setWidget(root.cls.c_str(),root.name(o).c_str());
    if (gfx::Frame* frame=gfx::current()) {
        // R092: a new window appears whole, when all its pictures are there, not piece by piece;
        // the game no longer stands still while they are read from the card.
        constexpr int kHeld=45;
        const std::size_t before=frame->commands.size();
        trimPictures();
        mayBeLate=Mount::aheadPossible();
        lateCount=0;
        paint(root,rgba,width,height,scale,1,1,1,0,0);
        mayBeLate=false;
        if (lateCount && root.held>=0 && root.held<kHeld) {
            ++root.held;
            frame->commands.erase(frame->commands.begin()+std::ptrdiff_t(before),frame->commands.end());
        } else root.held=-1;
        return;
    }
    gfx::Frame frame;
    frame.reset(width,height);
    {
        gfx::Scope scope(frame);
        paint(root,rgba,width,height,scale,1,1,1,0,0);
    }
    gfx::cpu::execute(frame,rgba,width,height);
}
void Screen::drawToBuffer(const Widget& root,Byte* rgba,int width,int height,float scale) {
    gfx::Frame frame;
    frame.reset(width,height);
    {
        gfx::Scope scope(frame);
        paint(root,rgba,width,height,scale,1,1,1,0,0);
    }
    gfx::cpu::execute(frame,rgba,width,height);
}
}
