#pragma once
#include "core/chobi.hpp"
#include "core/gamemenu.hpp"
#include "core/handcheck.hpp"
#include "core/help.hpp"
#include "core/maingame.hpp"
#include "core/media.hpp"
#include "core/scene.hpp"
#include "core/staffroll.hpp"
#include "core/souls.hpp"
#include "core/tips.hpp"
#include "core/umg.hpp"

// The game session (R022): the original start map's level script (Boot_C) runs on the
// Blueprint VM; widgets it creates are drawn from the viewport. Shared by the PC test
// (tests/check_ui --boot) and the Vita loader.
namespace pv::game {
class Game {
public:
    // Input actions of the original gamepad layout (IMC_Common/IMC_Menu/IMC_MainGame/
    // IMC_SettingMenu, R061). The platform layer maps its buttons to these actions.
    // Tests without a stick: a confirm sends the event the script waits for, as if the player had
    // walked there (DECISIONS 43).
    bool eventByConfirm=false;
    enum class Action { Up, Down, Left, Right, Confirm, Back, PrevTab, NextTab, Pause, Skip,
                        ViewHand, ViewStatus };
    void action(Action a);
    // Pointer (mouse, touch) at canvas pixels: hovering moves the focus, a press works as a click.
    void pointer(double x,double y,bool press);
    // Keyboard Escape: back in a menu, the pause menu otherwise.
    void escape();
    void wheel(int steps);                          // mouse wheel, up is positive
    // The direction held on the pad or the keyboard (nullptr: none), every frame. It repeats
    // while a slider is being adjusted and in the credits.
    void hold(const Action* direction,double dt);
    // Walking in the bar: the pointer turns the view instead of pointing.
    bool walking() const { return mainGame.fxInSearch() && !statusWidget && !help.open() && !chobi.windowOpen(); }
    bool canWalk();                                 // the sticks move the player now (R084)
    std::vector<std::pair<pv::ui::Widget*,std::int64_t>> statusHidden;   // windows under it and their Visibility
    bool quit=false;                                // KismetSystemLibrary.QuitGame
    // save: file of the save data (MainGame::savePath); empty: PV_SAVE or no saving.
    Game(pv::io::Mount& mount,const std::string& language,const std::string& save={});
    // ReceiveBeginPlay of the level script actor of /Game/Bacchus/Maps/Boot.
    bool start();
    // Other cards, glasses and coins than in the last run; any number will do (R086).
    void reseed(std::uint64_t entropy);
    // Advances time by dt seconds: latent actions, media, animations, ReceiveTick.
    // True when the picture may have changed.
    bool update(double dt);
    // Any key / button pressed (InputKeyEvent AnyKey of the level script).
    void anyKey();
    // Menu input: UINav navigation of the topmost widget, else AnyKey.
    void move(int step);
    void accept();
    void back();
    void pause();
    void skip();
    // Analog sticks [-1..1] for the current frame (search mode walk and look, R035).
    void stick(double lx,double ly,double rx,double ry) { stickLx=lx; stickLy=ly; stickRx=rx; stickRy=ry; }
    // Lays the viewport out at 1920x1080 and draws it, scaled, into an RGBA8 canvas.
    void render(pv::io::Byte* rgba,int width,int height,float scale);
    pv::vm::Machine machine;
    pv::ui::Screen screen;
    pv::vm::Media media;
    Chobi chobi;
    MainGame mainGame;
    Help help;
    StaffRoll roll;
    GameMenu gameMenu;
    Tips tips;
    SoulResult souls;
    pv::io::Instance* level=nullptr;               // level script actor of the current map
    std::vector<pv::io::Instance*> actors;          // Blueprint actors of the persistent level
    std::string map, options;                       // current map package, travel options
    // OpenLevel: the map is changed at the start of the next update (as a travel is).
    void open(const std::string& path,const std::string& travelOptions);
    double time=0;
    // 3D scene of the current map (always-loaded sublevels), drawn behind the UI after a
    // ChobiScript FadeIn; camera at the OP_SitChair warp point (assumption, DECISIONS 41).
    std::unique_ptr<pv::scene::Scene> scene;
    std::unique_ptr<pv::scene::Scene> lastScene;    // the bar while the title is shown: it is entered again (R087)
    std::vector<std::string> scenePackages;         // of the one or the other
    pv::scene::Camera camera;
    // Deletes what nothing refers to any more (collect.cpp); now: at once, not at a quiet moment.
    void collect(bool now=false);
    std::size_t collections=0, collected=0;
    double collectTime=0;                           // milliseconds of the last one
    // Read-only state for tests/autoplay (R040): a map travel is pending at the next update.
    bool travelling() const { return !pending.empty(); }
private:
    pv::io::Mount& mount;
    std::vector<std::unique_ptr<pv::io::Instance>> dead;    // found by collect(), deleted a few in a frame
    std::size_t madeBefore=0;
    std::uint32_t collectRound=0;
    std::vector<pv::io::Byte> background;           // cached scene picture (CPU backend)
    std::vector<pv::io::Byte> backdrop;             // background with DOF/tone baked (CPU)
    int backgroundW=0, backgroundH=0;
    int backgroundPixW=0, backgroundPixH=0;
    int backdropW=0, backdropH=0;
    int backdropPixW=0, backdropPixH=0;
    double backdropDof=-1;
    std::uint64_t backdropToneGeneration=~0ull;
    std::uint64_t toneGeneration=0;
    double gradedVignette=0;
    std::uint64_t sceneVersion=0;           // number of the recorded scene commands (gfx::Backdrop)
    pv::scene::Camera backgroundCamera;             // camera of the cached CPU background
    double backgroundDepth=250;                     // nominal scene depth for camera-move pan/zoom
    bool backgroundStale=false;                     // camera moved; exact refresh after it stops
    pv::gfx::Frame sceneFrame;                      // cached scene command list (R035)
    pv::gfx::Frame frame;                           // per-frame actors/effects/UI command list
    void loadScene(const std::string& package);
    void syncSubLevels();
    void showSubLevel(const std::string& name,bool on);
    void syncTone();
    pv::gfx::SceneTone sceneTone;                   // active PostProcessVolume / fog tone (R051)
    std::uint64_t toneVersion=~0ull, toneSubLevel=0;
    int toneLook=0;                         // the level look of the tone (R083)
    bool boardLight=false;                  // the light sublevel of the board is shown
    std::string eventLight;                                 // package of the visible Light_Event000 (R081)
    std::string toneMap;
    std::uint64_t subLevelVersion=0;
    std::set<std::string> loadedSubLevels;
    unsigned paintingsShown=0;                              // the covered paintings put into the scene
    std::size_t paintedDraws=0;
    std::set<int> boardForeground;                  // BP_Board / BP_DrinkBoard actor objects (sharp foreground)
    std::set<int> bpBoardOwners;                    // BP_Board actor objects (scene meshes drawn sharp after DOF)
    double stickLx=0, stickLy=0, stickRx=0, stickRy=0;
    int held=-1;                                    // direction being held, seconds to its next repeat
    double heldLeft=0;
    pv::io::U lastCalls=0;
    std::string pending, pendingOptions;
    bool enter(const std::string& package);
    int canvasW=960, canvasH=540;                   // of the last render
    enum class Target { None, Component, Help, Hand, Status, Menu, Skip };
    Target targetAt(double x,double y,pv::ui::Widget*& hit);
    void direction(int dx,int dy);
    void boardButton(bool hand);
    void closeStatus();
    pv::ui::Widget* findVisible(const char* cls);
    pv::ui::Widget* statusWidget=nullptr;           // View Status / View Hand overlay (R061)
    pv::ui::Widget* statusFocus=nullptr;            // what had the focus under it
    HandCheck handCheck;
    bool skipping=false;                            // held Skip button: advance the event script until it hides (R061)
};
}
