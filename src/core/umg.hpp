#pragma once
#include "core/mount.hpp"
#include "core/font.hpp"
#include "core/vm.hpp"
#include <map>
#include <memory>
#include <string>
#include <vector>

// UMG widgets of the original game (R022): instances built from WidgetTree templates, Slate
// layout (desired size, arrange) and a CPU renderer into an RGBA8 canvas. Values come from the
// cooked objects; native defaults of UMG classes (C++ constructors) are written here, and the
// Blueprint runtime changes instance values through Widget::set.
namespace pv::ui {
using pv::io::Value;
using pv::io::Objects;
struct Rect { float x=0, y=0, w=0, h=0; };
struct Widget : pv::io::Instance {
    int slot=-1;                    // slot template in the parent panel
    std::string native;             // the UMG class it derives from
    Widget* parent=nullptr;
    pv::io::Instance slotInstance;  // the panel slot (values over the slot template)
    std::vector<std::unique_ptr<Widget>> children;
    std::unique_ptr<Widget> tree;   // UserWidget: root of its own WidgetTree
    float desiredW=0, desiredH=0;
    Rect rect;                      // arranged, layout units
    int activeIndex=0;              // WidgetSwitcher
    float boxScale=1;               // ScaleBox: scale of its child, from the child's top left
    float fitSize=0, fitWrap=0;     // BCS_FitTextBlock: the font size and the wrap width it chose
    bool fitDirty=false;            // they changed after the text was measured
    std::string fitKey;             // the text and the box they were chosen for
    bool constructed=false;         // R067: PreConstruct/Construct ran for this subtree node
    std::uint64_t treeRevision=0;   // per-widget-tree change counter (cached widget textures)
    mutable int held=0;             // R092: frames a new window waited for its pictures, -1: it was shown
    mutable int shownTexture=-1;    // Image: the picture drawn last, stays while the next one is prepared
    const std::string& name(const Objects& o) const;
};
class Screen;
// Moves the focus by the laid-out rectangles; without proxies the HelpNav* components are left out.
bool navigate2D(Screen& sc,int dx,int dy,bool proxies=true);
// Value of a movie scene channel (float or double) at a time; false without keys and default.
bool channelValue(const pv::io::Value& channel,double seconds,double& out);
class Screen {
public:
    Screen(pv::io::Mount& mount,const std::string& language);
    // Instance of a Widget Blueprint class package, e.g. /Game/Bacchus/Art/UI/Title/WB_Title.
    std::unique_ptr<Widget> create(const std::string& package);
    // Layout in a viewport of width x height layout units (1920x1080 for the game's design).
    void layout(Widget& root,float width,float height);
    // Draw into rgba (width x height pixels), layout units scaled by scale.
    void draw(const Widget& root,pv::io::Byte* rgba,int width,int height,float scale);
    // Always renders into rgba via a local command frame (offscreen texture for 3D WidgetComponents).
    void drawToBuffer(const Widget& root,pv::io::Byte* rgba,int width,int height,float scale);
    const Value* get(const Widget& w,const char* name) const;
    const Value* slotValue(const Widget& w,const char* name) const;
    // Layout cache: layoutViewport is skipped while no widget value, animation or viewport
    // membership changed since the previous pass.
    void touchLayout() { layoutDirty=true; ++revision; }
    Widget* find(Widget& root,const std::string& name);
    std::string text(const Value& v) const;      // localized text value
    void setLanguage(const std::string& lang) {
        language=lang; touchLayout();
        fontCache.clear(); wrapCache.clear(); widthCache.clear();
    }   // R045: live culture change
    // Blueprint side: variable binding, UMG natives, then OnInitialized, PreConstruct and
    // Construct of every user widget, children before parents (UUserWidget::OnWidgetRebuilt).
    void attach(pv::vm::Machine& machine);
    void construct(Widget& root);
    pv::vm::Machine* machine=nullptr;
    // Widget animations (UWidgetAnimation / MovieScene float, 2D transform tracks).
    // mode: 0 forward, 1 reverse, 2 ping-pong; loops 0 plays forever.
    struct Player {
        Widget* owner=nullptr;
        int animation=-1;
        double time=0, start=0, end=0, speed=1;
        int loops=1, mode=0, played=0;
        bool reverse=false, done=false;
        pv::io::Instance* proxy=nullptr;      // WidgetAnimationPlayCallbackProxy, Finished
    };
    Player* play(Widget& owner,int animation,double startAt,int loops,int mode,double speed);
    void stop(Widget& owner,int animation);
    bool playing(const Widget& owner,int animation) const;
    // Advances animations and latent actions by dt seconds. True when something changed.
    bool tick(double dt);
    // BCS_StatusCheckButton: whether the button of a phase (hand or status) may be used now.
    enum class ButtonState { Hidden, Disabled, Ready };
    std::function<ButtonState(bool hand)> statusButton;
    std::function<bool()> menuButton;       // whether the pause menu button is shown
    bool animating() const;
    std::vector<Player> players;
    // Viewport (R022): widgets created by CreateWidget are owned here; AddToViewport runs
    // PreConstruct/Construct and adds them in ZOrder. drawViewport draws them in order.
    Widget* createWidget(int classObject);
    // Bare native panel widget (HorizontalBox) for runtime layouts built in code.
    Widget* createNative(const char* nativeClass);
    // Navigation of UINav widgets (UINavigation plugin, native): components of the topmost
    // viewport widget in tree order; the current one shows its navigated look.
    std::vector<Widget*> navComponents(Widget& root);
    bool navigate(int step);                  // -1 previous, +1 next; false without components
    bool navigateTo(Widget* target);          // focus a specific navigable component
    bool accept();                            // OnPressed, OnReleased, OnClicked of the current one
    // BCS_MenuRootWidget windows (confirm, difficulty, credits) over the menu that opened them.
    Widget* openDialog(pv::io::Instance* owner,const pv::io::Value& cls,int zOrder);
    Widget* openConfirm(pv::io::Instance* owner,const pv::io::Value& cls,const pv::io::Value& message,const pv::io::Value& request,int zOrder);
    bool closeDialog(bool yes,int choice=0);  // answers the topmost one; false when there is none
    void dimBehindChoice(Widget& menu,bool on);          // ChoiceDialogDim of the menu under a choice
    // BCS_ChoiceListWidget::SetChoices: a button per text in ChoicePanel, with a help button when its kind is not 6.
    bool fillChoices(Widget& list,const std::vector<pv::io::Value>& texts,const std::vector<int>& help,std::vector<Widget*>& buttons);
    std::function<void(Widget& menu,const std::string& request,bool yes)> answered;    // menus without a Blueprint handler
    std::function<void(bool yes)> scriptAnswered;                  // a question of a ChobiScript (no menu behind it)
    std::function<void(bool)> settingsAnswered;          // "Apply settings?" of the settings screen
    std::function<void(Widget&)> openedDialog;    // BCS_CreditsDialog: fills the roll
    Widget* navCurrent=nullptr;
    void bindComponents(Widget& w);
    // Native widgets of the game module (Bacchus) reproduced by their visible behaviour.
    void bacchusPreConstruct(Widget& w,const std::string& nativeClass);
    void refreshGlyph(Widget& w);
    void difficultyRefresh(Widget& dialog);
    bool bacchusAccept(Widget& top,Widget& current);           // ComponentDelegateBinding of the widget's class
    void addToViewport(Widget& w,int zOrder);
    // PreConstruct and Construct of a user widget tree, children first (on AddToViewport or
    // when added to a panel at run time).
    void constructWidget(Widget& w);
    // Panel children at run time (PanelWidget.AddChild*): a created widget moves into the panel
    // with a new slot of slotClass; ClearChildren moves them back to created (they stay alive).
    Widget* adopt(Widget& panel,Widget& child,const std::string& slotClass);
    // Takes a widget with its slot out of its panel into another one, at a place among its children.
    Widget* transplant(Widget& panel,Widget& child,std::size_t at);
    void clearChildren(Widget& panel);
    void removeFromViewport(Widget& w);
    void layoutViewport(float width,float height);
    // R067: warm a texture asset by name at the render scale of the fixed 960x544 canvas
    // (0.5), including all slices of a Texture2DArray, so the first paint of a widget does
    // not decode it during gameplay.
    void preloadTexture(const std::string& name);
    // R081: asks for all frames of an animation in the background; does nothing on the PC.
    void prepareSlices(int texture);
    // R092: the same for a picture and for all pictures of a flipbook that a window shows one by one.
    void preparePicture(int texture);
    void prepareBook(int flipbook);
    // True when the last layoutViewport changed any widget rect (a second pass for
    // auto-wrapped text is only needed then).
    bool layoutChanged=false;
    bool layoutDirty=true;
    float lastLayoutW=0, lastLayoutH=0;
    // Bumped on any widget value/layout change: cached widget textures (drawToBuffer) compare it.
    std::uint64_t revision=0;
    void drawViewport(pv::io::Byte* rgba,int width,int height,float scale);
    std::vector<std::pair<int,Widget*>> viewport;
    // A message over all windows (the autosave one): laid out and drawn last, takes no input or focus.
    Widget* notice=nullptr;
    void showNotice(Widget& w);
    void hideNotice();
    // Read-only view of the topmost viewport widget (R040).
    Widget* topWidget() const { return viewport.empty() ? nullptr : viewport.back().second; }
    std::vector<std::unique_ptr<Widget>> created;
    std::vector<std::unique_ptr<pv::io::Instance>> proxies;
    std::vector<std::string> missing;            // diagnostics: classes without layout, assets
    std::string counts() const;
    void mark(pv::vm::Marker& m);                // collect.cpp
    void sweep(pv::vm::Marker& m,std::vector<std::unique_ptr<pv::io::Instance>>& dead);
    std::size_t made=0;                          // widgets so far
    // Looping timers of windows that were taken off a minute ago stop: the garbage collector of the engine
    // takes such a window with its timers, here it lives on (R087: 67 of them after 25 minutes).
    void dropOrphanTimers();
    double orphansAt=0;
private:
    pv::io::Mount& mount;
    const Objects& o;
    std::string language;
    struct Image { int w=0, h=0, fullW=0, fullH=0; std::vector<pv::io::Byte> rgba; mutable std::uint32_t used=0; };   // decoded mip, top mip size
    std::map<int,Image> images;
    std::uint32_t drawTick=0;                       // windows drawn so far
    std::map<int,std::vector<int>> books;           // pictures of the flipbooks asked for
    void trimPictures();                            // drops the ones not drawn for a while (R092)
    std::map<int,std::unique_ptr<pv::io::FontFile>> faces;
    struct FontCacheEntry { const Value* font=nullptr; std::string text; std::vector<const pv::io::FontFile*> faces; };
    std::vector<FontCacheEntry> fontCache;
    struct WrapCacheEntry {
        const pv::io::FontFile* primary=nullptr; int fontCount=0;
        std::string text; float size=0, wrap=0, spacing=0; bool perChar=false;
        std::vector<std::string> lines;
    };
    std::vector<WrapCacheEntry> wrapCache;
    struct WidthCacheEntry {
        const pv::io::FontFile* primary=nullptr; int fontCount=0;
        std::string text; float size=0, spacing=0, width=0;
    };
    std::vector<WidthCacheEntry> widthCache;
    const std::vector<std::string>& wrappedLines(const std::vector<const pv::io::FontFile*>& fonts,
        const std::string& text,float size,float wrap,float spacing,bool perChar);
    float measuredWidth(const std::vector<const pv::io::FontFile*>& fonts,
        const std::string& text,float size,float spacing);
    std::unique_ptr<Widget> instance(int object,Widget* parent);
    void nativePreConstruct(Widget& w);
    void apply(const Player& p);
    int treeOf(int classObject) const;
    void measure(Widget& w);
    void arrange(Widget& w,Rect r);
    void markAllDirty(Widget& w);
    void markWidthDirty(Widget& w);
    bool markFitDirty(Widget& w);
    bool fitText(Widget& w);                        // true when the size changed
    bool settleFit(const std::vector<std::pair<int,Widget*>>& roots,float width,float height);
    bool fitPending=false;
    void layoutPass(Widget& root,float width,float height);
    void paint(const Widget& w,pv::io::Byte* rgba,int width,int height,float scale,float opacity,
               float sx,float sy,float tx,float ty);
    const Image* image(int texture,float scale,int slice=0);
    // Copies of a picture halved `level` times (alpha weighted) for places where it is drawn much
    // smaller than it is: one filtered sample per pixel would leave ragged edges (R083).
    const Image* halved(int texture,const Image& source,int level);
    std::map<std::pair<int,int>,Image> halvedImages;
    // Texture2DArray slices (animation frames), at most sliceLimit kept, oldest dropped.
    std::map<std::pair<int,int>,Image> sliceImages;
    std::vector<std::pair<int,int>> sliceOrder;
#ifdef __vita__
    std::size_t sliceLimit=64;                      // half a megabyte each at full size
#else
    std::size_t sliceLimit=96;
#endif
    // R092: while a window is drawn a picture may come from the thread of Mount some frames later;
    // lateCount grows with every one that is not there yet.
    bool mayBeLate=false;
    int lateCount=0;
    int shownSlice=0;                               // R081: of the picture image() returned
    std::map<int,int> lastSlice;                    // by texture
    std::vector<int> slicesOf(int texture);         // the ones its frame map uses, in order
    std::map<int,pv::io::U> sliceCounts;
    std::vector<std::unique_ptr<pv::vm::Instance>> dynamic;   // MaterialInstanceDynamic objects
    std::vector<const pv::io::FontFile*> fontFor(const Value* font,const std::string& text);
    const pv::io::FontFile* face(int fontFace);
    float fontSize(const Value* font) const;
};
}
