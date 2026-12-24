#pragma once
#include <functional>
#include "core/umg.hpp"
#include "core/vm.hpp"

// ChobiScript (R022): the game's event script plugin. A CBS_ScriptAsset holds compiled
// commands (CBS_Command objects); RunScriptAsync starts an instance that runs them in order.
// Commands of the plugin and of the game module (BCS_ChobiCommand_*) are native: each one
// supported here reproduces its visible behaviour; others are traced and skipped.
namespace pv::game {
class Chobi {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s);
    void tick(double dt);
    // Input while a dialogue waits for the next line: true when consumed.
    bool next();
    // ShowLevelUp: BCS_GrowthScreenWidget.NotifyGrowthFinished of the growth screen it shows.
    void growthFinished(pv::ui::Widget* w);
    // A gameplay event (tag name): runs blocked in WaitEvent on it continue. True when one was.
    bool sendEvent(const std::string& tag);
    // WaitChoice: moves the choice marker (-1/+1); true while a choice is shown.
    bool choose(int step);
    // Pointer (R078): focuses the choice of a component, or a glass of a script by its drink.
    bool pointChoice(const pv::ui::Widget* component);
    bool pointGlass(int drink);
    // Runs a script asset object (CBS_ScriptLibrary.RunScript), without an async action.
    // args: CBS_ScriptArgs (Tags, Ints, Bools by name) read by the conditions CBS_Condition_Arg*.
    // aside: the script of an animation of Fam; it runs next to the others and nobody waits for it.
    pv::vm::Instance* start(int script,pv::io::Value args={},bool aside=false);
    bool alive(const pv::vm::Instance* script) const;   // still running (WaitScriptFinished)
    static pv::io::Value intArg(const char* key,std::int64_t value);    // CBS_ScriptArgs with one number
    std::function<void()> startMainGame;        // StartMainGame command (MainGame)
    std::function<void()> endMainGame;          // EndMainGame command
    std::function<void()> restartMainGame;      // RestartMainGame command (draw)
    // Persistent command widgets of the current script run (reset() clears them).
    pv::ui::Widget* guideWidget=nullptr;        // ShowInputGuide widget (WB_InteractInputButton)
    pv::ui::Widget* soulWidget=nullptr;         // ShowSoulResult widget (status or trick)
    pv::ui::Widget* skillWidget=nullptr;        // PlaySkillMovie widget (WB_MainGame_RunSkill)
    pv::ui::Widget* overkillWidget=nullptr;     // ShowOverkillBonus / HideOverkillBonus (WB_OverkillBonus)
    pv::ui::Widget* roundBanner=nullptr;        // ShowLevelRoundBanner (WB_MainGame_RountTurnCount)
    double roundBannerLeft=0;                   // DisplaySeconds left before FadeOut/remove
    // WhiteOut / HideWhiteOut overlay (x64 d5cdc0/d5ccc0): full-screen colour above the UI,
    // drawn after UI in MainGame::drawPlayerAnimOverlay; blended over whiteOutDuration seconds.
    double whiteOutOpacity=0, whiteOutFrom=0, whiteOutTo=0, whiteOutTime=0, whiteOutDuration=0;
    float whiteOutColor[4]={0,0,0,1};
    // Fullscreen movie (PlayFullscreenMovie/WaitFullscreenMovie/HideFullscreenMovie): the movie
    // runs on the comic MediaPlayer/MediaTexture and is shown by an ImageWidgetClass widget.
    pv::ui::Widget* fullscreenMovieWidget=nullptr;
    bool fullscreenKeepOnEnd=false;
    // ShowScreenImage/HideScreenImage and ShowGlowImage/HideGlowImages overlays.
    pv::ui::Widget* screenImageView=nullptr;
    std::vector<pv::ui::Widget*> glowImageViews;    // ShowGlowImage: each stays until HideGlowImages
    double commandWait=0;                       // set by a command of the game: seconds the script waits
    double inputLock=0;                         // LockInput: seconds left without input
    double cameraFadeLeft() const { return cameraFadeLength>cameraFadeTime ? cameraFadeLength-cameraFadeTime : 0; }
    // Fades the opacity of a widget; leave also takes it off the screen after the given time.
    void fadeOpacity(pv::ui::Widget* w,double to,double seconds) { fade(w,"RenderOpacity",to,seconds); }
    void leave(pv::ui::Widget* w,double seconds);
    std::vector<pv::ui::Widget*> comicOverlays; // ShowComicFlipbook/ShowComicImageOverlay until EndComic
    // ShowNoise/HideNoise: procedural monochrome noise above the UI (drawn in MainGame).
    double noiseOpacity=0, noiseFrom=0, noiseTo=0, noiseTime=0, noiseDuration=0, noiseFps=30;
    double skillTimer=0;
    // CBS_Command_Random: fixed xorshift stream (same seed as Machine::random) kept separate so
    // script random barks do not shift the main-game random sequence.
    std::uint64_t scriptRandom=0x9E3779B97F4A7C15ull;
    // Game-module conditions and commands (BCS_ChobiCondition_* / BCS_ChobiCommand_*) answered
    // by the main game: true when handled (value = the condition before bNegate).
    std::function<bool(const std::string& cls,int object,bool& value)> gameCondition;
    std::function<bool(const std::string& cls,int object)> gameCommand;
    // Main-game progression commands (maingame_progress.cpp): 0 not handled, 1 done, -1 a
    // terminal screen that the script never returns from (ShowGrowthScreen).
    std::function<int(const std::string& cls,int object)> progressCommand;
    std::function<void(bool win,bool eventScene)> startSearchMode;   // StartSearchMode command (R033)
    std::function<void()> saveGame;
    std::function<void(bool)> playerControl;    // EnablePlayerControl / DisablePlayerControl
    std::function<bool()> helpOpen;             // a help window is open (help.cpp)
    std::function<bool(int cls,int dialog)> showTips;   // ShowTipsList (tips.cpp)
    std::function<bool(pv::ui::Widget& window,bool trick)> soulResult;  // ShowSoulResult: OK of the window
    std::function<bool()> windowOpen;           // one of these windows is open
    std::function<bool()> challengeMode;        // the last level is played (maingame_challenge.cpp)
    std::function<void()> paintingSeen;         // MarkPaintingSeen: the next painting is uncovered
    std::function<std::string()> rabbitMemo;    // tip ID the current rabbit carries, if any
    std::function<void(const std::string&)> rabbitMemoRead;     // its window was closed
    std::function<bool(int data,double fade,bool keep)> playRoll;   // PlayStaffRoll (staffroll.cpp)
    std::function<bool()> rollPlaying;
    std::function<void(int drink)> glassHover;  // WaitSelectGlass: highlighted glass by DrinkID, -1 none
    bool running() const {
        for (const auto* list:{&runs,&queued}) for (const auto& r:*list) if (!r.aside) return true;
        return false;
    }
    // ---- read-only state for tests/autoplay (R040) ----
    bool waitingInput() const { for (const auto& r:runs) if (r.waitInput || r.waitReveal) return true; return false; }
    bool waitingReveal() const { for (const auto& r:runs) if (r.waitReveal) return true; return false; }
    bool waitingChoice() const { for (const auto& r:runs) if (!r.choices.empty()) return true; return false; }
    int choiceCount() const { for (const auto& r:runs) if (!r.choices.empty()) return int(r.choices.size()); return 0; }
    int choiceCurrent() const { for (const auto& r:runs) if (!r.choices.empty()) return r.choice; return -1; }
    bool choiceWidgetShown() const { for (const auto& r:runs) if (!r.choices.empty() && r.choiceWidget) return true; return false; }
    bool waitingGlassSelect() const { for (const auto& r:runs) if (r.waitingGlass) return true; return false; }
    int glassChoiceCount() const { for (const auto& r:runs) if (r.waitingGlass) return int(r.glassChoices.size()); return 0; }
    int glassChoiceCurrent() const { for (const auto& r:runs) if (r.waitingGlass) return r.glassChoice; return 0; }
    bool waitingGrowth() const { return growth!=nullptr; }
    pv::vm::Instance* rewardObject();                   // the soul or the prize a script talks about
    bool waitingGrowthDialog() const { return growthDialog!=nullptr; }
    bool waitingMovie() const { for (const auto& r:runs) if (r.waitMovie) return true; return false; }
    bool waitingItemGet() const { return itemGet!=nullptr; }
    bool waitingConfirm() const { for (const auto& r:runs) if (r.waitConfirm) return true; return false; }   // a YES / NO question
    bool waitingModal() const { for (const auto& r:runs) if (r.waitWidget && r.waitInput) return true; return false; }
    bool blockedOnEvent() const { return !waitingFor.empty(); }
    void playerWalked();                       // the input guide with HideOnMove goes away
    std::string blockedEvent() const { return waitingFor; }
    int scriptCount() const { return int(runs.size()+queued.size()); }
    void reset();                                // world change: running scripts end, choice widget closed
    void mark(pv::vm::Marker& m);                // collect.cpp
    void sweep(pv::vm::Marker& m,std::vector<std::unique_ptr<pv::vm::Instance>>& dead);
    // [/Script/Bacchus.BCS_ChobiSettings] of DefaultGame.ini (widget classes of commands).
    std::map<std::string,std::string> settings;
    std::map<std::string,int> skipped;          // unsupported command classes
    // Camera fade: black over the 3D picture and under the UI. The scene is not drawn while it
    // is fully black (view3D false).
    void cameraFade(double from,double to,double seconds,bool hold=true);
    double cameraBlack=1;
    bool view3D=false;
    // Player pawn pose set by SetPlayerLocation/SetPlayerRotation (x, y, z, yaw); moved when changed.
    double player[4]{0,0,95,-90};
    // Eye height above the pawn, pitch and field of view of the view: seated values (assumptions,
    // DECISIONS 41); the search mode sets its own (DECISIONS 59).
    double playerEye=65, playerPitch=-25, playerFov=60;
    bool playerMoved=false;
    // CameraPositionOffset / rotation offset of SetCameraOffset in camera space (X forward, Y right, Z up;
    // pitch, yaw, roll), blended over Duration (r035_camera.md); SetCameraFOV overrides the FOV (0: rig).
    double camOffset[6]{}, camFrom[6]{}, camTo[6]{}, camTime=0, camLength=0, camFov=0;
    bool camSmooth=false;
    void resetCamera();                         // offsets and FOV override cleared (new camera rig)
    void peek(bool on);                         // the status window looks past the offset, then gives it back
    std::function<void(const std::string&)> warpPlayer;   // WarpPlayer command (warp point tag)
    std::string waitingFor;                     // gameplay tag of a WaitEvent, if blocked there
    void dialogue(const pv::io::Value* text);           // the current line, null clears it
    std::int64_t dialogueId=0;                          // number of that line (DialogueRequestId)
    bool waitsForNext() const;                          // a line stays until a key is pressed
private:
    double cameraFrom=1, cameraTo=1, cameraFadeTime=0, cameraFadeLength=0;
    double peekKeep[6]{};                       // the offset to return to
    bool peeking=false;
    bool cameraHold=true;                       // stays faded at the end
    struct Frame { std::vector<int> commands; std::size_t pc=0; bool root=false; }; // pg: root = script asset's root command list for Jump
    struct Run {
        pv::vm::Instance* action=nullptr;       // CBS_AsyncAction_RunScript object
        std::vector<Frame> stack;               // root script, then If branches and RunScript
        double wait=0;                          // seconds left of the current command
        double time=0;                          // since the script started (WaitScriptTime)
        bool waitInput=false;
        bool waitReveal=false;                  // dialogue text still being revealed
        double after=0;                         // wait after the reveal (auto dialogue)
        double voiceEnd=0;                      // time of the script when the voice of the line is over
        bool blocked=false;                     // WaitEvent: until the event is sent
        bool growth=false;                      // ShowLevelUp: until the growth screen is closed
        bool roll=false;                        // PlayStaffRoll: until the roll ends or is skipped
        bool window=false;                      // ShowTipsList, ShowSoulResult: until the window is closed
        std::int64_t resultIndex=0;             // CBS_ExecutionContext.ResultIndex (1-based choice)
        pv::io::Value args;                     // CBS_ExecutionContext.Args
        std::vector<std::string> choices;       // WaitChoice shown
        int choice=0;
        std::vector<pv::io::Value> choiceTexts; // FText choices passed to the widget (WaitChoice)
        std::vector<int> choiceHelp;            // EBCS_HelpKind per choice (WaitChoiceWithHelp)
        std::vector<pv::ui::Widget*> choiceButtons;  // navigable component per choice index
        pv::ui::Widget* choiceWidget=nullptr;   // WB_ChoiseSimple / WB_Choise on screen
        bool choiceBP=false;                    // widget implements ChobiSetChoices in Blueprint
        double choiceTimeout=0;                 // WaitChoice.MaxWaitSeconds left (0: no timeout)
        std::vector<int> glassChoices;          // pg: BCS_ChobiCommand_AddGlass DrinkIDs (event230)
        int glassChoice=0;
        bool waitingGlass=false;                // WaitSelectGlass: until a glass is chosen
        double maxWait=0;                       // MaxWaitSeconds left of a modal window (0: no limit)
        std::string memo;                       // ShowRabbitMemo: acquired when the window closes
        bool started=false;
        pv::vm::Instance* pending=nullptr;      // Blueprint command until FinishExecute
        bool waitMovie=false;                   // PlaySkillMovie: Next skips the remaining wait
        pv::ui::Widget* waitWidget=nullptr;     // ShowTipsList/ShowSoulResult/ShowTutorial removed on next
        bool waitTutorial=false;                // waitWidget is ShowTutorial (no close on direction)
        bool waitConfirm=false;                 // WaitConfirm: until YES (ResultIndex 1) or NO (2)
        bool keepDialogue=false;                // ChoiceDialogue/AcceptDialogue line survives the run
        bool aside=false, spoke=false;          // of an animation of Fam; it has shown a line
    };
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    pv::ui::Widget* comic=nullptr;              // WB_ComicEvent while a comic is shown
    pv::ui::Widget* itemGet=nullptr;            // WB_ItemGet of ShowItemGet until confirmed
    pv::ui::Widget* growth=nullptr;             // WB_GameOver of ShowLevelUp (level up only)
    pv::ui::Widget* growthDialog=nullptr;       // WB_LevelUpOk until confirmed
    double growthFade=0.5, growthLeft=-1;       // FadeSeconds; fade-out time left (-1: none)
    bool growthEnded=false;                     // finished while the level help was open
    struct Fade { pv::ui::Widget* w; std::string prop; double from,to,time,length; };
    std::vector<Fade> fades;
    // BCS_ComicEventWidget image transform: MoveComicImage animates Image/ImageFull
    // RenderTransform.Translation/Scale (x64 0x144D80020/0x144D95900/0x144D93AA0).
    struct ImageMove {
        pv::ui::Widget* first=nullptr;
        pv::ui::Widget* second=nullptr;
        double fx=0, fy=0, fs=1, tx=0, ty=0, ts=1, time=0, length=0;
        bool smooth=false, active=false;
    };
    ImageMove imageMove;
    double comicX=0, comicY=0, comicScale=1;
    bool comicPositionSet=false;
    int comicShadowVisibility=0;
    pv::io::Value comicDialogueSlot;            // original WB_MainGame_DialogueText slot values
    bool comicDialogueSlotSaved=false;
    bool comicDialogueShadowSaved=false;
    void applyImageMove();
    void updateImageMove(double dt);
    pv::ui::Widget* comicWidget();
    std::vector<std::unique_ptr<pv::vm::Instance>> actions;
    std::vector<Run> runs;
    std::vector<Run> queued;                    // started while runs are stepped (no reallocation under a Run&)
    bool step(Run& r);                          // false when the run has to wait
    bool condition(Run& r,int object);
    std::vector<int> commandsOf(const pv::io::Value* list) const;
    int asset(int command,const char* property);   // object of a CBS_AssetSource_Asset field
    void showChoices(Run& r);
    bool showChoiceWidget(Run& r,int command);  // WaitChoice widget; false: dialogue fallback
    void closeChoiceWidget(Run& r);
    void focusChoice(Run& r,int index);
    int choiceIndex(Run& r,int fallback);
    void fade(pv::ui::Widget* w,const char* prop,double to,double seconds);
    std::vector<std::pair<pv::ui::Widget*,double>> leaving;
    pv::vm::Instance* dialogues();
    pv::ui::Widget* viewportClass(int classObject) const;
    pv::ui::Widget* findDescendant(pv::ui::Widget* root,const char* cls) const;
    int resolveClass(const std::string& path) const;
    pv::vm::Instance* progressSubsystem();
    bool addProgressName(const char* field,const std::string& name);
    std::string dialogueTextFor(const char* field);
    void showSoulResultWidget(Run& r,int command);
    void showTipsListWidget(Run& r,int command);
    void showTutorialWidget(Run& r,int command);
    void closeMemo(Run& r);
    pv::ui::Widget* showImageWidget(int textureObject,double posX,double posY,
                                     double height,double fadeSeconds);
    void showInputGuideWidget(int command);
    void hideInputGuideWidget();
};
}
