#pragma once
#include "core/chobi.hpp"
#include "core/collision.hpp"
#include "core/umg.hpp"
#include "core/vm.hpp"
#include "core/scene.hpp"
#include "core/gfx.hpp"
#include <array>
#include <functional>
#include <map>
#include <set>

// The main game (R022, R023): a state machine of Blueprint gameplay abilities (GA_MainGameState_*)
// driven by native Bacchus subsystems. Here: abilities (each activation is its own instance, several
// run at once), ability tasks (latent nodes), loose gameplay tags and events, spawned actors and the
// native functions the states call. Behaviour comes from the data and the x64 code (docs/LOG.md R023);
// values that only the native code knows and were not read are assumptions (DECISIONS 47).
namespace pv::game {
// What the look of a game level does to the picture now (maingame_look.cpp, R083).
struct LookGrade {
    bool on=false;
    int kind=0;                                 // 2..4
    double time=0;
    double drop[3]{}, gain[3]{};                // out = (c - drop) (1 + gain)
    double fam[3]{1,1,1}, famGrey=0;            // tint of Fam, already divided by the above
    double smoke[3]{}, screen[3]{};             // added to the room
    double tintScale=1, darkAdd=-1;             // of the scene tone; -1: its own
};
void forgetDrawn(const pv::vm::Marker& m);                  // what the drawing keeps by the address of an object
class MainGame {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,Chobi& c);
    void tick(double dt);
    void start();                                           // StartMainGame
    bool startPhase(pv::vm::Instance* subsystem=nullptr,bool eventScene=false); // StartGamePhase / Start(EventScene)
    void clearWorld();                                      // new world: abilities, tasks, tags end (R031)
    // Blueprint actors of the loaded levels and spawned ones (DECISIONS 46): main game actors
    // receive BeginPlay.
    std::vector<pv::vm::Instance*> actors;
    std::set<int> hiddenActors;                             // objects of actors hidden in game (SetActorHiddenInGame)
    std::string savePath;                                   // save file (platform sets; empty: no saving)
    struct CoveredPainting { double at[3]{}; std::set<int> pictures; int material=-1; };
    std::vector<CoveredPainting> coveredPaintings;          // paintings of the search not uncovered yet
    double roomDim() const { return boardGlow.dim; }        // the skull of the board glows (maingame_boardfx.cpp)
    std::string counts() const;                             // diagnostics: what grows with the length of a game
    void mark(pv::vm::Marker& m);                           // collect.cpp
    void sweep(pv::vm::Marker& m,std::vector<std::unique_ptr<pv::vm::Instance>>& dead);
    std::size_t made=0;                                     // objects so far
    unsigned paintingsVersion=0;
    // ---- ChobiScript fx commands (maingame_fx.cpp, R035) ----
    void attachFx();
    void tickFx(double dt);
    double fxClock() const { return now; }   // clock of the screen effects (gfx::ScreenEffects::time)
    void applyShake(pv::scene::Camera& c) const;
    bool fxShakeActive() const { return shakeTime>0 && shakeDuration>0; }
    bool fxInSearch() const;                                // BCS_SearchModeSubsystem.bIsGamePhase
    std::map<std::string,bool> subLevels;                   // sublevel package -> visible
    std::uint64_t subLevelVersion=0, passageVersion=~0ull;
    bool boardHidden=false;
    // Far edge of the bar counter (Game::loadScene): what Fam hides behind it.
    struct CounterEdge { bool valid=false; double y=0, z=0; } counter;
    // ---- Scoreboard: its moves and the previews on it (maingame_scoreboard.cpp, R083) ----
    void attachScoreboard();
    void tickScoreboard(double dt);
    pv::vm::Instance* scoreboard();
    pv::vm::Instance* drinkerStatus(const char* who);       // "Player" or "Bartender"
    void setDrinkerAlcohol(const char* who,std::int64_t value,bool animated);
    bool preparePreview();
    // The things to pick up turn to the player and rise under the gaze (R083). Fills the places of
    // their pictures; true when one of them rose or sank since the last call.
    bool turnKeyImages(const pv::scene::Camera& camera,std::map<int,std::array<double,12>>& places);
    std::map<int,std::array<double,12>> boardMoved;         // its components away from their place in the level
    std::set<int> boardPartsHidden;                         // its components that are not visible now
    struct BoardTilt { bool on=false, moving=false; double time=0, base[3]{}; } boardTilt;
    struct BoardPreview { bool on=false, shown=false; std::int64_t player=0, fam=0, gauge=0, extra=0; } boardPreview;
    // ---- The look of the levels 2 to 4 (maingame_look.cpp, R083) ----
    int levelLookOf(std::int64_t level);
    void tickLook(double dt);
    LookGrade lookGrade() const;
    void drawLook(pv::io::Mount& mount,pv::gfx::Frame& frame,int width,int height);     // smoke and glow behind the actors
    struct Look { int kind=0, level=0; bool search=false; double fade=0, time=0; } look;    // level: the override of a script
    std::map<std::int64_t,int> lookOfLevel;
    // ---- Flipbooks of the actors, the actors that turn to the camera (maingame_flipbook.cpp, R083) ----
    void attachFlipbooks();
    bool tickFlipbooks();                                   // true when a picture on the screen has changed
    int prepareBooks(pv::io::Mount& mount);                 // PC tools: files of the cache for all pictures of Fam (R085)
    void tickActors(double dt);
    bool levelShown(const pv::vm::Instance* actor) const;   // the sublevel of the actor was shown
    double bookLength(int book) const;
    double bookTime(const pv::vm::Instance* component,int book) const;
    int bookFrame(int book,double time) const;              // its sprite at this time, -1: an empty frame
    // The numbers of the player in the pause menu and in the result of a soul (0x144E61FA0).
    struct Readout { std::int64_t alcohol=0, alcoholBonus=0, lives=0, hand=0, handBonus=0, limit=0, limitBonus=0; bool battle=false; };
    Readout readout();
    int bookOf(pv::vm::Instance* component) const;
    std::int64_t famTableLevel() const;                     // GetFamTableGameLevel (maingame_fam.cpp)
    struct ShownBook { pv::vm::Instance* component=nullptr; int book=-1, frame=-1; };
    std::vector<ShownBook> shownBooks;                      // drawn by drawActors in the last frame
    std::vector<pv::vm::Instance*> books, turning;          // books that end, actors with a ReceiveTick
    mutable std::map<int,double> bookLengths;
    double tickCamera[3]{1e30,1e30,1e30};
    bool bookChanged=false;                                 // the picture has to be drawn again
    // The black over the screen around the movie of a trick, and whether something of this frame moves by itself (R087).
    double blackout() const { return trickFade.alpha; }
    bool selfMoving() const { return trickFade.moving || !cardUses.empty() || !curveTasks.empty() || famCamera.kind!=0 || famMoving || mouths.held<0.04 || liquidsMoving(); }
    // ---- Level sequences of the scripts and the call of a deadly ending (maingame_sequence.cpp, R083) ----
    void attachSequence();
    void tickSequence(double dt);
    bool sequenceCamera(pv::scene::Camera& c) const;        // the shot of the running sequence
    struct SequenceSound { double at=0; pv::io::Value sound; bool done=false; };
    struct SequenceEvent { double at=0; std::string function; bool done=false; };
    struct Sequence {
        bool active=false;
        double time=0, length=0, cutFrom=0, fov=0, before=0;    // before: the camera fade it started from
        pv::io::Value place[3], turn[3], fade;
        bool hasFade=false;
        std::vector<SequenceSound> sounds;
        std::vector<SequenceEvent> events;
        struct Shake { double from=0, to=0, scale=0; };
        std::vector<Shake> shakes;
        pv::vm::Instance* director=nullptr;
    } sequence;
    // Actors moved by a LevelSequencePlayer (LS_GlassShuffle, R086): each part follows its transform
    // tracks around the actor it is attached to and goes home at the end.
    struct ActorScene {
        struct Part {
            pv::vm::Instance* actor=nullptr, *root=nullptr;
            pv::io::Value place[3], home;
            struct Track { std::string setter; pv::io::Value curve; double last=1e30; };
            std::vector<Track> tracks;                      // properties set through their Set... function
        };
        double time=0, length=0;
        std::vector<Part> parts;
        std::vector<SequenceEvent> events;
        pv::vm::Instance* director=nullptr;
    };
    std::vector<ActorScene> actorScenes;
    double playActors(pv::vm::Instance* player);            // MovieSceneSequencePlayer.Play: its length, seconds
    bool tickActorScenes(double dt);                        // true while something moves
    int sceneOf(int asset,double& rate,double& length) const;   // MovieScene of a LevelSequence
    std::vector<int> sceneSections(int track,const char* key) const;
    void sceneEvents(int track,double rate,std::vector<SequenceEvent>& out) const;
    pv::vm::Instance* sceneDirector(int asset);
    pv::ui::Widget* deathCall=nullptr;
    pv::ui::Widget* deathText=nullptr;
    double deathTime=0, deathScale=1, deathScaleTime=0;
    // BCS_NegaPulseSubsystem (maingame_fx.cpp): the negative of the screen when the player drinks.
    struct NegaTrack { bool on=false; double in=0, hold=0, out=0, peak=0, inExp=1, outExp=1; int inEase=0, outEase=0; double length() const { return on ? in+hold+out : 0; } double at(double t) const; };
    struct NegaPulse {
        bool armed=false, playing=false, bust=false;
        int anchor=0;
        double start=0, since=0, time=0, scale=1, contrast=1, gap=0, gapLeft=0;
        NegaTrack picture, zoom;
        float light[3]{}, dark[3]{};
        pv::io::Value sound;
    } nega;
    double negaAmount() const { return nega.playing ? nega.scale*nega.picture.at(nega.time) : 0; }
    bool negaPending() const { return nega.armed || nega.playing || nega.gapLeft>0; }
    std::map<std::string,std::string> coinFlip;             // BCS_CoinFlipAssetSettings of DefaultGame.ini
    double screenDark=0;                                    // SetScreenDark DarkAdd (blended, post effect)
    double vignette=0, dof=0, radial=0, radialCenterX=0.5, radialCenterY=0.5;
    double vignetteWeight=0;                                // share of `vignette` over the one of the scene
    bool vignetteMoving() const { return vignetteDuration>0; }
    bool drunkEnabled=false;
    int drunkLevel=0;
    // Fam trick cut-in (PlayFamTrickCutIn): WB_ShowImageCommand widget over the viewport whose
    // Image_31 texture follows the flipbook KeyFrames.
    struct CutInFrame { double at=0; int texture=-1; };
    pv::ui::Widget* cutInWidget=nullptr;
    std::vector<CutInFrame> cutInFrames;
    int cutInTexture=-1;
    bool cutInLoop=false;
    double cutInTime=0, cutInDuration=0;
    void tickCutIn(double dt);
    void removeCutIn();
    std::set<std::string> activeEffects;                    // SpawnEffect names until StopEffect
    bool famVisible=true;
    bool playerAnimActive=false;
    std::string playerAnimAsset;
    int playerAnimMax=0, playerAnimFrame=0, playerAnimYaw=0;
    bool playerAnimLoop=false, playerAnimAutoRemove=false, playerAnimMirror=false;
    double playerAnimTime=0;
    void playPlayerAnim(const std::string& path,int maxFrame,bool loop,bool autoRemove);
    pv::ui::Widget* playerAnimWidget=nullptr;
    pv::vm::Instance* playerAnimMID=nullptr;
    int playerAnimTex=-1;
    // ---- actor drawing (maingame_draw.cpp) ----
    // Spawned and level Blueprint actors over the 3D background (glasses, drinks, Fam): called by
    // Game::render after the scene, before the UI.
    void drawActors(pv::io::Mount& mount,const pv::scene::Camera& camera,pv::io::Byte* rgba,int width,int height,int layer=0);
    std::function<bool(int texture,int& width,int& height)> textureSize;     // full size of a texture (R083)
    std::function<void()> boardScene;                       // R081: draws the frame of the scoreboard; drawActors calls it once
    // R067: preload on the loading screen what the board and the Change frame need: the
    // packages the match resolves later, the board/drink textures and the choice UI images.
    void preload(pv::io::Mount& mount);
    // R091: small packages of what comes later in the evening, one at a time while nothing moves.
    void preloadNext(double dt);
    std::vector<std::string> comingPackages;                       // "*" before one: only its code
    std::vector<std::string> comingParts;                          // R092: read by the thread, one loaded per frame
    double comingWait=0;
    void addPointPackages(std::vector<std::string>& out) const;
    void addSoulPackages(std::vector<std::string>& out) const;
    // ---- end actor drawing ----
    void spawn(const std::vector<std::string>& packages);
    void spawnSubLevel(const std::string& package);
    pv::vm::Instance* spawnActor(int classObject,bool finish);
    void finishSpawning(pv::vm::Instance* actor);
    void destroy(pv::vm::Instance* actor);

    // Abilities: a record per activation; asc is the ability system component it runs on.
    struct Ability { pv::vm::Instance* self=nullptr; pv::vm::Instance* asc=nullptr; bool active=false; std::vector<std::string> tags; std::int64_t level=1; };
    std::vector<Ability> abilities;                        // handle = index + 1
    int activate(int classObject,pv::vm::Instance* asc,const pv::io::Value* eventData=nullptr,std::int64_t level=1);
    void end(pv::vm::Instance* ability,bool cancelled=false);
    void clearAbilities(pv::vm::Instance* asc);
    Ability* record(pv::vm::Instance* ability);
    pv::vm::Instance* directorAsc();

    // Ability tasks: a gate (what the task waits for), then delegates fired in order.
    enum class Gate { none, forever, script, event, abilityEnd, tagRemoved, nega };
    struct Stage { double delay=0; std::string delegate; std::vector<pv::io::Value> args; };
    struct Task {
        pv::vm::Instance* task=nullptr, *owner=nullptr, *ability=nullptr;
        Gate gate=Gate::none;
        std::string tag;
        bool ready=false, open=false;
        bool repeat=false;                                  // WaitGameplayEvent without OnlyTriggerOnce
        bool tagWatch=false, tagInit=false, tagLast=false;  // BCS_AbilityTask_HasGameplayTag transitions
        double from=0, until=0;                             // until: WaitNegaPulse time limit
        double limit=0;                                     // WaitScriptFinished: seconds at most from its start
        std::vector<Stage> stages;
        std::size_t next=0;
        std::vector<std::string> addedTags, removedTags;   // AddGameplayTags/RemoveGameplayTags undone at the end
    };
    std::vector<Task> pending;
    Task* taskOf(pv::vm::Instance* t);

    // Loose gameplay tags (one set for the whole match, a simplification), tag watchers, events.
    std::map<std::string,int> tags;
    bool hasTag(const std::string& tag) const;
    void addTag(const std::string& tag);
    void removeTag(const std::string& tag);
    // The hand over its limit (maingame_discard.cpp).
    std::vector<pv::ui::Widget*> handCards(pv::ui::Widget& hand);
    void discardOpen(pv::ui::Widget& hand);
    void discardRefresh(pv::ui::Widget& hand);
    void discardClose(pv::ui::Widget& hand);
    void endTask(std::size_t index);                    // place in the list of pending tasks
    struct Watch { std::string tag; pv::io::Value delegate; };
    std::vector<Watch> watches;
    void sendEvent(const std::string& tag,const pv::io::Value& payload);
    std::vector<pv::vm::Instance*> afterSkillMovie;        // skill effects with bActivateAfterSkillMovie

    // Glass selection with the pad (stands for the cursor over the 3D glasses, DECISIONS 47).
    bool selecting=false;
    pv::vm::Instance* focus=nullptr;
    bool move(int step);
    bool accept();
    // Glasses as drawn by the last frame, for the pointer: centre and pixels per unit in the canvas.
    struct GlassSpot { pv::vm::Instance* glass; double x, y, scale; };
    std::vector<GlassSpot> glassSpots;
    bool pointGlass(pv::vm::Instance* glass);
    // The cursor over an actor: its own events and those bound to it (the scoreboard shows the drink).
    void cursorOver(pv::vm::Instance* actor,bool on);
    // Bottles on the shelf as drawn by the last frame, from left to right, in 1920 x 1080 (R088).
    struct BottleSpot { pv::vm::Instance* drink; double x, y, w, h; };
    std::vector<BottleSpot> bottleSpots;
    pv::vm::Instance* bottle=nullptr;                       // the one under the cursor or the pad
    void pointBottle(pv::vm::Instance* drink);
    std::vector<pv::vm::Instance*> glasses();               // on the board, left to right
    bool endPhase(pv::vm::Instance* subsystem);              // EndGamePhase (base 0x144DD6EF0)
    // Roll of the match camera rig (CR_FirstPerson_MainGame_Far_BeforeStart: -15) plus the
    // SetCameraOffset rotation offset (applied by Game::update).
    double cameraRoll=0;

    // Search mode (R033, maingame_search.cpp): the pad moves the focus between the interact points.
    bool playerControl=true;                                // EnablePlayerControl/DisablePlayerControl
    void startSearch(bool win,bool eventScene);             // BCS_SearchModeSubsystem.Start
    bool searchMove(int step);
    bool searchAccept();
    // ---- walk (R035): search mode walking, look and gaze targeting ----
    void searchStick(double lx,double ly,double rx,double ry);  // per-frame stick axes [-1..1]
    void setWalkCollision(pv::collision::World world);

    // Game-module ChobiScript conditions (value before bNegate) and commands by class name, through
    // the Chobi hooks gameCondition/gameCommand (R035); any maingame*.cpp adds its own.
    std::map<std::string,std::function<bool(int object)>> chobiConditions;
    std::map<std::string,std::function<void(int object)>> chobiCommands;

    std::vector<std::unique_ptr<pv::vm::Instance>> owned;   // abilities, tasks, spawned actors, drink copies
    pv::vm::Instance* make(int object,int classObject,const std::string& cls);
    void createComponents(pv::vm::Instance* actor,int classObject);   // SCS nodes and timelines of a spawned actor
    // ---- trick cards: ranks and the alcohol they need (maingame_tricks.cpp) ----
    std::int64_t trickId(pv::vm::Instance* item);
    std::int64_t trickRank(pv::vm::Instance* item);         // reached in the progress
    std::int64_t trickEffectiveRank(pv::vm::Instance* item,pv::vm::Instance* drinker);
    std::int64_t playerAlcoholMax();                        // of the progress, with the souls
    // ---- The deck of a round (maingame_deck.cpp, R083) ----
    struct DrinkDraw {
        std::vector<pv::vm::Instance*> options, extra;      // unlocked drinks, those a skill of Fam lends
        std::vector<pv::io::Value> turns;                   // BCS_DrinkTransformRule
        std::vector<std::int64_t> allowed;                  // AllowedAlcohols, empty: any
        pv::vm::Instance* rule=nullptr;
        double specialRate=1;
        bool noCommonMinimum=false;
        bool allows(std::int64_t alcohol) const;
    };
    struct DrinkPool { std::vector<pv::vm::Instance*> common, special; std::vector<double> weight; double commonShare=0; };
    DrinkDraw drinkDraw();
    DrinkPool drinkPool(const DrinkDraw& d,bool strong);
    pv::vm::Instance* drawDrink(const DrinkDraw& d,bool strong);
    std::vector<pv::vm::Instance*> drawDeck();
    void followBartender(pv::vm::Instance* drink);          // drinks as strong as Fam is drunk
    const pv::io::Value* hardModifiers();                   // null when they do not work now
    double hardModifier(const char* name);                  // a number of them, else 1
    std::int64_t trickThreshold(pv::vm::Instance* item,std::int64_t alcoholMax,std::int64_t rank);
    std::int64_t trickRequired(pv::vm::Instance* item,pv::vm::Instance* drinker,std::int64_t rank);
    const pv::io::Value* trickRankData(const pv::io::Value& skill,std::int64_t rank) const;
    bool trickUnlocked(pv::vm::Instance* item);
    bool trickRankNew(pv::vm::Instance* item,std::int64_t rank);    // not seen in the list yet
    // Memos (tips): the first one has two names, "RabbitMemo" and "Memo000" (0x144E0BDB0).
    bool tipAcquired(const std::string& id);
    bool tipRead(const std::string& id);
    void markTipRead(const std::string& id);
    void trickSeen(pv::vm::Instance* item);
    std::vector<pv::vm::Instance*> trickItems(std::int64_t first=1,std::int64_t last=10);
    struct TrickChange { pv::vm::Instance* item=nullptr; bool unlocked=false; std::int64_t from=0, to=0; };
    std::vector<TrickChange> soulTrickChanges(pv::vm::Instance* soul,bool related);
    pv::vm::Instance* soulOffered();                        // null without a soul on offer
    bool coinAsked();                                       // a trick or a search choice costs coins now
private:
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    Chobi* chobi=nullptr;
    double now=0;
    // ---- fx blend state (maingame_fx.cpp) ----
    double vignetteFrom=0, vignetteTo=0, vignetteTime=0, vignetteDuration=0;
    double vignetteWeightFrom=0, vignetteWeightTo=0;
    double screenDarkFrom=0, screenDarkTo=0, screenDarkTime=0, screenDarkDuration=0;
    void negaPlay(const char* why);
    void negaTick(double dt);
    // CountUpFamAlcoholMax: Fam's limit on the board runs from the one before the level advance.
    struct FamCount { bool active=false; std::int64_t from=0, to=0, shown=0; int sounds=0, maxSounds=0; double time=0, length=0; pv::io::Value sound; };
    FamCount famCount;
    using PlayerCount=FamCount;
    PlayerCount playerCount;                                // ShowBoardPlayerAlcoholMaxPreview
    void showFamCount(std::int64_t value);
    double dofFrom=0, dofTo=0, dofTime=0, dofDuration=0;
    double radialFrom=0, radialTo=0, radialTime=0, radialDuration=0;
    double radialHoldLeft=0;
    bool radialPulse=false;
    double shakeTime=0, shakeDuration=0, shakeAmp=0;
    int shakeKind=0;
    std::map<std::string,pv::vm::Instance*> namedActors;
    void updatePlayerAnimMid();
    // ---- end fx ----
    // Camera rig of the match by BCS_MainGameSubsystem.GetCameraMode (x64 0x144DE74D0, DECISIONS 90).
    int cameraMode=-1;
    double cameraFrom[3]{}, cameraTo[3]{}, cameraTime=0, cameraLength=0;
    double cameraRollFrom=0, cameraRollTo=0;
    void cameraRig(double dt);
    int cameraModeNow() const;
    void patchEventSceneCommands();                         // data adapter for chobi.cpp StartMainGame(EventScene=true)
    std::size_t patchedObjects=0;
    bool task(pv::vm::Call& c);                             // AbilityTask factories
    std::map<pv::vm::Instance*,pv::vm::Instance*> targetTasks; // by ability: its ended AbilityTask_PerformTargeting
    void ready(pv::vm::Instance* t);
    void fire(Task& t,const Stage& s);
    void attachBoard();                                     // deck, glasses, drinkers (maingame_board.cpp)
    void setupMatch();                                      // subsystem references after the level actors
    std::int64_t drinkId=1;
    std::uint32_t random(std::uint32_t n);
    void attachSearch();
    // ---- souls and rabbits (maingame_soul.cpp) ----
    void attachSoul();
    void activateSouls(bool win);                           // end of ActivateInteractPointsByWin/Lose
    void attachRabbits();                                   // rabbits (maingame_rabbit.cpp)
    void activateRabbits(bool win);
    void rabbitPart(pv::vm::Instance* rabbit,const char* name,bool on);                         // after activateSouls
    pv::vm::Instance* soulSub();
    pv::vm::Instance* soulProgress();
    pv::vm::Instance* mainRule();
    pv::vm::Instance* currentLevel();
    pv::vm::Instance* soulFindByID(const std::string& id);
    std::vector<pv::vm::Instance*> soulAll();
    void soulInit();
    std::int64_t soulEffectiveCoin(pv::vm::Instance* soul);
    bool soulCanAppear(pv::vm::Instance* soul,std::int64_t level,std::int64_t winCount);
    bool soulCanAcquire(const std::string& id);
    bool soulAcquire(const std::string& id);
    void soulRecomputePassives();
    void soulHandleSearchStarted(bool win);
    void soulBuildAssignments(bool win,std::vector<std::pair<int,std::string>>& out);
    void soulApplyPoints(bool win,const std::vector<std::pair<int,std::string>>& list);
    void soulTick();
    void soulGrantKeyItem(const std::string& id);
    bool soulHasKeyItem(const std::string& id);
    std::int64_t soulAlcoholMaxBonus();
    std::int64_t soulHandLimitBonus();
    std::int64_t soulFreeChangeBonus();
    void soulStartRound();                                  // effects of the souls taken before the round
    void soulEndRound();
    std::map<std::string,int> soulCache;
    bool soulCacheLoaded=false;
    // ---- end souls ----
    // ---- key items (maingame_keys.cpp) ----
    void attachKeys();
    void refreshKeyItems();                                 // RefreshKeyItemDisplays
    // ---- end key items ----
    // ---- Fam rule gauge (maingame_rule.cpp) ----
    void attachRule();
    // ---- end Fam rule ----
    // ---- native Fam skill abilities (maingame_famskill.cpp) ----
    struct FamSkillState {
        pv::vm::Instance* ability=nullptr;
        std::string cls;
        std::int64_t magnitude=1;
        bool active=false;
        pv::vm::Instance* attachedStatus=nullptr;
        pv::vm::Instance* attachedEffect=nullptr;
        std::map<pv::vm::Instance*,std::int64_t> savedAlcohol;
        std::vector<pv::vm::Instance*> cards;
        std::int64_t halvedTo=0;
        std::int64_t maxDown=10;
        std::int64_t seenTurn=-1;
        std::int64_t playerGain=0,famGain=0;
        bool playerSeen=false,famSeen=false,triggered=false;
        std::int64_t lockedSkillId=-1;
    };
    std::vector<FamSkillState> famSkillStates;
    bool famSkillWrapped=false,famSkillForceUsed=false,famSkillExtraUsed=false;
    void attachFamSkills();
    void activateFamSkillNative(pv::vm::Instance* ability,const std::string& cls,std::int64_t magnitude);
    void famSkillsEndAll(const char* reason);
    void famSkillsOnReset();
    void famSkillEndState(FamSkillState& st,const char* reason);
    void famSkillHandChanged();
    std::int64_t changeTricksRandom();                      // ChangeAllCurrentSkillItemsByRandom
    void famSkillOnDrink(pv::vm::Instance* status,std::int64_t delta);
    void famSkillBanDrinksUsedThisTurn();
    void famSkillApplyDeckMultiplier();
    void famSkillApplyDrinkMultiplier(pv::vm::Instance* drink);
    std::int64_t famSkillAdjustRequiredAlcohol(pv::vm::Instance* sub,std::int64_t base);
    std::int64_t famSkillRestrictionRefusal(pv::vm::Instance* sub,pv::vm::Instance* card);
    std::int64_t famSkillTrickUseCoinCost(pv::vm::Instance* sub);
    bool famSkillDrinkDrawable(pv::vm::Instance* drink);
    bool famSkillDrinkBanned(std::int64_t drinkId);
    std::int64_t famSkillBlessCount(std::int64_t drinkId);
    std::int64_t famSkillBlessDrink(std::int64_t drinkId);
    void famSkillApplyBlessingToDrink(pv::vm::Instance* drink,std::int64_t count);
    bool famSkillBlessingActive();
    // ---- end Fam skill abilities ----
    // ---- progression (maingame_progress.cpp) ----
    void attachProgress();
    void attachConditions();                                // script conditions of the run (maingame_conditions.cpp)
    // ---- the challenge mode and the paintings (maingame_challenge.cpp) ----
    void attachChallenge();
    bool challengeMode();                               // the last level of the rule is played
    bool endingAchieved(std::int64_t id);
    void startChallengeRound();
    void endChallengeRound();
    pv::vm::Instance* progressSubsystem() const;
    void refreshPaintings();                            // which paintings of the search are covered
    pv::vm::Instance* pointAsset(std::int64_t spot);    // BCS_InteractPointDataAsset of a point
    bool progressRetryFromSearchReset();                // ResetProgressForNewGame: retry from search snapshot
    bool resumeSearchFromSnapshot();                    // ResumeSearchMode / ResumeFromSave
    void progressHideEnding();
    void progressStartMainGame(pv::vm::Instance* s);    // pg: StartGamePhase — advance game level, flags (+0x45A/+0x45C)
    void progressTick(double dt);                       // pg: PV_PG test driver (auto search)
    bool progressAutoSearch();                          // pg: one automatic search step (PV_PG_AUTO_SEARCH)
    std::function<bool()> progressAdvanceLevel;         // pg: TryAdvanceGameLevelOnRoundStart
    pv::ui::Widget* progressEndingWidget=nullptr;       // WB_Ending while ShowEnding is on screen
public:
    // ---- read-only state for tests/autoplay (R040) ----
    bool searchMode() { return searchActive(); }
    bool walkActive();                                  // the sticks move the player (R084)
    bool eventVolume(double at[3]);                     // middle of the box that sends the event
    // Tests without a stick: up/down and confirm choose among the interact points from afar.
    bool padFocus=false;
    bool glassSelecting() const { return selecting; }
    pv::vm::Instance* glassFocus() const { return focus; }
    std::vector<pv::vm::Instance*> glassList() { return glasses(); }
    pv::vm::Instance* searchFocusPoint() const { return searchFocus; }
    std::vector<pv::vm::Instance*> searchPointList() { return searchPoints(); }
    bool searchPointLocation(pv::vm::Instance* a,double out[3]) const { return actorLocation(a,out); }
    double walkPosX() const { return walkX; }
    double walkPosY() const { return walkY; }
    double walkPosZ() const { return walkZ; }
    double walkYawAngle() const { return walkYaw; }
    double walkPitchAngle() const { return walkPitch; }
    bool walkActive() const { return walkInit; }
    bool gazeLooking() const { return gazeMode; }
    pv::ui::Widget* endingWidget() const { return progressEndingWidget; }
    pv::ui::Widget* growthScreenWidget() const { return progressGrowthWidget; }
    std::string matchState() const {
        for (auto it=abilities.rbegin();it!=abilities.rend();++it)
            if (it->active && it->self && it->self->cls.rfind("GA_MainGameState_",0)==0) return it->self->cls;
        return {};
    }
private:
    pv::ui::Widget* progressGrowthWidget=nullptr;       // WB_GameOver of ShowGrowthScreen (ending)
    bool progressAutoTrigger=false;                     // pg: internal auto search calls searchAccept
    bool progressSearchInit=false;                      // pg: per-search auto state
    double progressSearchTimer=0;                       // pg: delay before the next auto interaction
    std::set<pv::vm::Instance*> progressSearchTried;    // pg: points already used this search
    // ---- polish: search snapshot layout (x64 SearchState 0x144E20F30 / ResumeFromSave 0x144E1E0B0) ----
    void snapshotSearchState(const char* prefix);       // polish: Soul/RabbitAssignments, RabbitSpotName, bFamRoomDocumentsRead
    // ---- end polish ----
    // ---- end progression ----
    // ---- Fam animations (maingame_fam.cpp) ----
    void attachFam();
    void tickFam(double dt);                            // OnPlayed/OnFinished/OnResumed and @famAnimationTime
    void famActivate(pv::vm::Instance* action);         // Activate of the async action, also for the ability task
    void famPreopen(pv::vm::Instance* task);            // BCS_AbilityTask_PreOpenFamMovie
    std::string famNextMovie;                           // to open ahead (drawActors)
    pv::vm::Instance* famBartender();                   // BP_BT0000_C actor (MainGameSubsystem.Bartender)
    struct TimelineKey { double time=0,value=0,arrive=0,leave=0; int interp=0; };
    struct FamPlayback {
        pv::vm::Instance* action=nullptr;
        pv::vm::Instance* actor=nullptr;
        std::string asset,path;
        double duration=0,elapsed=0,resumeAt=-1,waited=0;
        int delayFrames=0;
        int dataAsset=-1;                               // its AnimationObjects start with the first frame
        bool loop=false,played=false,resumed=false,done=false,superseded=false;
        bool keepCamera=false,noObjects=false;
        pv::io::Value scriptArgs;                       // CBS_ScriptArgs of its script
        // PlayFamAnimNoVoice/KeepCamera extras applied with the first frame (HandlePlayed).
        int script=-1;
        std::string playerAnimPath;
        int playerAnimMaxFrame=0;
        bool playerAnimAutoRemove=false;
        bool cameraOffsetOnPlay=false;
        double cameraOffset[3]{0,0,0};
    };
    std::vector<FamPlayback> famPlaybacks;
    std::vector<pv::vm::Instance*> famFailed;               // tasks without an animation: their events come next frame
    // AnimationObjects of the data asset (R087): what the ability of each of them does to Fam.
    struct FamObject {
        int kind=0;                                         // 1 BP_FamAnim_Offset, 2 _Timeline, 3 DisplayTransform
        bool keep=false, loop=false;                        // bKeepAliveUntilNextPlayback, bLoop
        double time=0, length=0, offset[3]{};
        double start=0, end=0, in=0, out=0, scale=1;
        std::vector<std::vector<TimelineKey>> keys;
    };
    std::vector<FamObject> famObjects;
    FamObject famCamera;                                    // Play Camera Offset Animation: kind 4 while it runs
    double famShift[3]{}, famPart[3]{}, famScale=1;         // of the actor, of its picture components
    void famObjectsStart(const FamPlayback& p);
    bool famMoving=false;
    void famObjectsTick(double dt);
    bool famPictureLate=false;                              // R081: drawActors has no picture of the new clip yet
    double famPictureWait=0.6;                              // and so long the clip waits for it at most
    bool picturesLate=false;                                // R085: something drawn was not ready, draw again
    // ---- end Fam animations ----
    // ---- transforms (maingame_transform.cpp) ----
    void attachTransforms();
    void placeGlass(pv::vm::Instance* glass,pv::vm::Instance* handler);   // world place of its slot
    void placeAround(pv::vm::Instance* actor,pv::vm::Instance* root,const double from[3]);
    // ---- end transforms ----
    // ---- drink and draw effects (maingame_effects.cpp) ----
    void attachEffects();
    std::int64_t drinkResultEffects(pv::vm::Instance* status,const pv::vm::Value& drinks,std::int64_t sum,bool apply);
    std::int64_t applyDrinkEffect(pv::vm::Instance* effect,std::int64_t value);        // BP or native GetApplyResultToAlcohol
    std::int64_t applyDrinkEffectNative(pv::vm::Instance* effect,std::int64_t value);  // native implementation of the effect class
    void postDrinkEffect(pv::vm::Instance* effect);                                   // BP or native PostApply
    void postDrinkEffectNative(pv::vm::Instance* effect);
    void bustDrinker(pv::vm::Instance* status);                                       // BCS_DrinkerStatusComponent.Bust
    pv::vm::Instance* playerDrinkerStatus();
    pv::vm::Instance* spawnEffectInstance(const pv::io::Value& classArg,const pv::io::Value& outerArg);
    // ---- end effects ----
    // ---- save data (maingame_save.cpp) ----
    void attachSave();
    std::string saveFile() const { return saveFile(challengeSlot); }
    std::string saveFile(bool challenge) const;         // the challenge has a file of its own
    bool saveExists(bool challenge) const;
    bool saveSwitch(bool challenge,bool load);          // the other slot; what both share stays
    bool saveShared();                                  // what both share goes to the normal file
    bool savedChallengeWins(std::int64_t& wins) const;
    bool challengeSlot=false;
    bool saveLoad();
    bool saveWrite();
    bool autosave(bool announce=true);                  // saveWrite, then WB_AutoSaveToast
    void tickSaveNotice(double dt);
    pv::ui::Widget* saveNotice=nullptr;
    int saveNoticeState=0;                              // 1 shown, 2 leaving
    double saveNoticeTime=0;
    void saveClear();
    void saveReport();
    bool saveLoaded=false, saveInitial=false, saveBusy=false, saveReported=false;
    std::size_t saveFields=0;
    std::int64_t saveTime=0;
    // ---- end save data ----
    // ---- timelines (maingame_timeline.cpp) ----
    struct TimelineTrack { std::string property; int kind=0; std::vector<std::vector<TimelineKey>> channels; };
    struct TimelineEvent { double time=0; std::string function; pv::vm::Instance* target=nullptr; };
    // BCS_AbilityTask_TimelineFloat / TimelineVector: a curve asset played once (0x144D46C50, 0x144D46DA0).
    struct CurveTask { pv::vm::Instance* task=nullptr; std::vector<std::vector<TimelineKey>> keys; double time=0, length=0; };
    std::vector<CurveTask> curveTasks;
    void curveTaskStart(pv::vm::Instance* task);
    void tickCurveTasks(double dt);
    // The use of a trick card and the black around its movie (maingame_trickfade.cpp).
    struct CardUse {
        struct Part { pv::ui::Widget* widget=nullptr; int kind=0; double opacity=1; pv::io::Value transform; };    // 0 the card, 1 beside it, 2 frame
        pv::vm::Instance* task=nullptr;
        double time=0, rest=0;
        std::vector<Part> parts;
    };
    std::vector<CardUse> cardUses;
    // The liquid in the tubes of the scoreboard and its eyes (maingame_boardfx.cpp).
    struct BoardLiquid {
        double fill=0, speed=0, target=0;                   // share of the limit
        double slope[2]{}, slopeSpeed[2]{}, agitation=0, spin=0;
        double at[12]{}, from[12]{}, flow[3]{};             // place of the tube now and a tick before
        int way=0;
        bool placed=false, known=false;
        // NS_BoardLiquidBubbles: they rise along the side the camera sees (R088).
        struct Bubble { double age, low, speed, phase, turn, across, size; };
        std::vector<Bubble> bubbles;
        double due=0, burst=0, burstLeft=0;
        bool warm=false;
        void bubble(double dt);
        double wave() const;
        double surface(double x,double y,double time) const;
    } boardLiquids[2];                                      // Fam, player
    double liquidTime=0, boardSeen=-1, sloshAt=-10, sloshScale=1, eyesMoveUntil=0;
    double eyeShownAt[3]={-1,-1,-1};                        // left, center, right; -1: dark
    double eyeGoneAt[3]={-1,-1,-1};                         // when it went dark: it fades for 0.12 s (R088)
    // The skull glows while Fam offers a rule and the room gets darker (BCS_FamTrickGlowSettings).
    struct BoardGlow {
        bool on=false, changed=false, activated=false, flashed=false, dimDone=false;
        double start=0, flashAt=-1, flashStrength=0, pulseAt=-1, nextPulse=-1;
        double dim=0, dimFrom=0, dimOutAt=-1;               // 1: the room keeps 0.6 of its light
    } boardGlow;
    void beginBoardGlow();
    void endBoardGlow();
    void activateBoardGlow();
    void flashBoard(double strength);
    void tickBoardGlow();
    double boardGlowDelay() const;                          // UIExtraDelay
    double boardHalo() const;                               // of the flash or the pulse; 1 is the usual one
    double eyeBoost() const;
    pv::vm::Instance* eyesBoard=nullptr;                    // the board told of the rule gauge
    std::int64_t eyesGauge=-1;
    int sloshWay=-1;
    struct BoardGlass;                                      // maingame_draw.cpp
    void sloshLiquids(double strength);
    void tickLiquids(double dt);
    bool liquidsMoving() const;
    // Lip sync of Fam (maingame_lips.cpp, BCS_FamLipSyncComponent).
    struct MouthShape { std::vector<int> textures, y, variants; int image[2]{}, at[2]{}, extent[2]{}; };
    struct MouthClip { std::string source; int size[2]{}, frames=0, rate=0; MouthShape shapes[2]; };
    struct Mouths {
        bool loaded=false;
        double smallOpen=0.15, smallClose=0.1, largeOpen=0.5, largeClose=0.4, hold=1.0/12, ahead=0;
        std::vector<MouthClip> clips;
        std::string line;                                   // the voice asset being spoken
        std::vector<float> level, time;
        std::map<std::string,std::pair<std::vector<float>,std::vector<float>>> lines;
        double peak=0, held=1, seen=0;                      // seen: her movie has a mouth to move
        int shape=0;                                        // 0 closed, 1 a little open, 2 wide
    } mouths;
    void loadMouths();
    void tickLips(double dt);
    int mouthPicture(const std::string& source,double seconds,double place[4]);
    std::vector<int> mouthPictures(const std::string& source) const;
    struct TrickFade {
        double alpha=0, from=0, target=0, time=0, length=0, black=0, shown=0;
        bool moving=false, cardUse=false, opened=false, finishing=false;
        std::string phase, queued;
        pv::vm::Instance* movie=nullptr;
        std::vector<pv::vm::Instance*> collapse;
    } trickFade;
    std::vector<pv::vm::Instance*> fadeTasks;
    void cardUseStart(pv::vm::Instance* task);
    void cardUsePose(CardUse& use);
    void trickFadeStart(double target,const std::string& phase,double seconds);
    void trickFadeOut(const std::string& phase,double seconds=-1);
    void trickFadeIn(const std::string& phase);
    bool trickFadeCollapses(pv::vm::Instance* widget);
    void tickTrickFade(double dt);
    void finishTask(pv::vm::Instance* task,const char* event);
    void dialogueShade();                                   // WB_SharedDialogue.Tick
    pv::ui::Widget *shadeOwner=nullptr, *shadeText=nullptr, *shade=nullptr;
    struct TimelineState {
        pv::vm::Instance* comp=nullptr;
        pv::vm::Instance* actor=nullptr;
        pv::vm::Instance* updateTarget=nullptr;
        pv::vm::Instance* finishedTarget=nullptr;
        std::string name,updateFunc,finishedFunc,directionProp;
        std::vector<TimelineTrack> tracks;
        std::vector<TimelineEvent> events;
        double length=5.0,playRate=1.0,position=0.0;
        int lengthMode=0;
        bool playing=false,reverse=false,loop=false,autoPlay=false;
    };
    std::map<pv::vm::Instance*,TimelineState> timelines;
    std::uint32_t timelineTick=0;
    pv::HashCache<char> notTasks;       // classes known not to be ability tasks (task())
    std::uint32_t taskVersion=0;
    bool timelineInit(pv::vm::Instance* comp,TimelineState& st);
    bool timelineDecodeCurve(int object,int kind,std::vector<std::vector<TimelineKey>>& channels);
    TimelineState* timelineOf(pv::vm::Instance* comp);
    double timelineEval(const std::vector<TimelineKey>& keys,double t) const;
    void timelineApply(TimelineState& st);
    void timelineEvents(TimelineState& st,double from,double to);
    void timelineDirection(TimelineState& st);
    void timelineSetPosition(TimelineState& st,double next,bool fireEvents,bool fireUpdate);
    void timelineStart(TimelineState& st,double position,bool reverse,const char* how);
    void timelineRecomputeLength(TimelineState& st);
    void attachTimelines();
    void tickTimelines(double dt);
    // ---- end timelines ----
    pv::vm::Instance* searchSubsystem();
    bool searchActive();
    void walkVolumes();                                     // boxes the player walks into (R084)
    bool playerInside(pv::vm::Instance* actor);             // the capsule of the player touches its box
    // Messages at the doors and at the things under the gaze (maingame_approach.cpp).
    void approachMessage(pv::vm::Instance* owner,const pv::io::Value* text);
    void tickApproach(bool near);
    void tickApproachWidget(double dt);
    bool approachFacing(pv::vm::Instance* actor);
    void approachShow(pv::vm::Instance* actor);
    void approachGone(pv::vm::Instance* actor);
    struct Approach {
        pv::ui::Widget *owner=nullptr, *widget=nullptr, *text=nullptr;
        std::string shown;                                  // the words that are there or come in
        double now=0,from=0,to=0,at=0,length=0;
    } nearText;
    std::vector<pv::vm::Instance*> searchPoints();          // enabled interact objects, nearest first
    bool actorLocation(pv::vm::Instance* actor,double out[3]) const;
    double actorYaw(pv::vm::Instance* actor) const;
    void searchLook();                          // search view: from the search player to the focus
    void warpPlayer(const std::string& tag);
    void recountSearch();
    void activatePoints(bool win);
    void advanceClearedRound();
    void endSearch();
    void tickSearch(double dt);
    pv::vm::Instance* searchFocus=nullptr;
    std::vector<pv::vm::Instance*> effects;                 // reward effects running their script
    std::int64_t searchAlcohol=-1;
    std::int64_t targeting=0;                               // TargetingRequestHandle counter
    // ---- walk (R035) ----
    void walkReset();
    void walkApply(bool force=false);
    void tickWalk(double dt);
    void walkCollisionCheck(double dx,double dy);
    void footstep(bool won);
    void tickFocusLift(double dt);
    double stepWait=0;                                     // seconds to the next footstep
    bool stepRight=false;
    bool focusLifted=false;
    pv::vm::Instance* searchTarget();
    pv::vm::Instance* updateGazeFocus();
    pv::collision::World walkWorld;
    double walkX=0, walkY=0, walkZ=94.0, walkYaw=-90, walkPitch=0;
    double walkLast[4]{0,0,0,0}, walkEye=89.0;
    double stickLx=0, stickLy=0, stickRx=0, stickRy=0;
    double walkLog=0;
    bool walkInit=false, gazeMode=false;
};
std::vector<std::string> tagNames(const pv::io::Value& v);    // tag names in a tag or container value
}
