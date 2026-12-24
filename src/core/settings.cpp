// Settings screen and BCS_Setting*/UserSettings natives (R035, task_settings).
// The native classes of the original (x64 1.0.1.3088) are reproduced by behaviour:
//   BCS_UserSettingsSubsystem  - OpenSettingMenu/RunSettingMenuScript, OpenGameMenu, languages
//   BCS_ViewModel_Setting      - edit buffer over the item values, options, defaults, commit
//   BCS_GameUserSettings       - getters/setters of the saved values
//   BCS_SettingMenuWidget      - WB_Setting screen: tabs, rows, language buttons, popups
//   BCS_SettingVolumeRow/OptionRow/TabButton/ChoiceButton/ConfirmDialog - row widgets
// Persistence: text file "settings.bin" next to the save file (PV_SAVE / ux0:data/PukeyVita/).
#include "core/settings.hpp"
#include "core/collect.hpp"
#include "core/umg.hpp"
#include "core/vm.hpp"
#include "core/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace pv::settings {
using namespace pv::vm;
using namespace pv::io;
using namespace pv::ui;

namespace {
const char* kSettingPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting";
const char* kVolRowPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_VolumeRow";
const char* kOptRowPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_OptionRow";
const char* kTabPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_TabButton";
const char* kLangBtnPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_ChoiceButtonLang";
const char* kChoicePkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_ChoiceButton";
const char* kOptionListPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_OptionList";
const char* kConfirmPkg = "/Game/Bacchus/Art/UI/Setting/WB_Setting_Confirm";
const char* kGameMenuWidget = "/Game/Bacchus/Art/UI/GameMenu/WB_GameMenu";

struct LangEntry { std::string culture; std::string displayKey; };

struct Vals {
    int quality=2;          // 0 Low, 1 Medium, 2 High
    int windowMode=1;       // UI index: 0 Windowed, 1 Fullscreen, 2 Borderless
    int resolution=2;       // index into resolutionLabels
    int frameRate=1;        // 0 30FPS, 1 60FPS
    int textSpeed=1;        // 0 Slow, 1 Normal, 2 Fast, 3 MAX
    int volMaster=100, volBgm=100, volSe=100, volVoice=100;
    int language=0;
    int lookSens=5;         // 1..10 (UI slider 10..100)
    int invertLook=0;       // 0 Off, 1 On
    int keyboard=0;         // 0 QWERTY, 1 COLEMAK, 2 DVORAK, 3 AZERTY
    int specialFx=1;        // 0 Off, 1 On
    int searchFov=80;       // 70..110
    int searchSpeed=100;    // 50..130
};

bool sameVals(const Vals& a,const Vals& b) {
    return a.quality==b.quality && a.windowMode==b.windowMode && a.resolution==b.resolution &&
           a.frameRate==b.frameRate && a.textSpeed==b.textSpeed && a.volMaster==b.volMaster &&
           a.volBgm==b.volBgm && a.volSe==b.volSe && a.volVoice==b.volVoice &&
           a.language==b.language && a.lookSens==b.lookSens && a.invertLook==b.invertLook &&
           a.keyboard==b.keyboard && a.specialFx==b.specialFx && a.searchFov==b.searchFov &&
           a.searchSpeed==b.searchSpeed;
}

const char* const kPresetNames[4]={"QWERTY","COLEMAK","DVORAK","AZERTY"};
const char* const kResolutions[4]={"1280\xC3\x97" "720","1600\xC3\x97" "900","1920\xC3\x97" "1080","2560\xC3\x97" "1440"};
const int kResolutionCount=4;

Value uiText(const char* key) {
    Value v;
    v.kind=Kind::text;
    v.type="DA_LocalizeTextData_UI";
    v.s=key;
    return v;
}

Widget* child(Screen& s,Widget* root,const char* name) {
    return root ? s.find(*root,name) : nullptr;
}
int wint(Screen& s,const Widget& w,const char* name,int def) {
    const Value* v=s.get(w,name);
    if (!v || v->kind==Kind::unknown) return def;
    return int(integer(*v));
}

void wput(Widget& w,const char* name,Value v) {
    v.name=name;
    w.values[name]=std::move(v);
    w.touch();
}
void iput(Instance& w,const char* name,Value v) {
    v.name=name;
    w.values[name]=std::move(v);
}
Value nameValue(const std::string& s) {
    Value v;
    v.kind=Kind::name;
    v.s=s;
    return v;
}
void setText(Widget* w,const Value& text) {
    if (w) wput(*w,"Text",text);
}

std::string settingsPath() {
    if (const char* env=std::getenv("PV_SAVE")) {
        const std::string save(env);
        if (!save.empty()) {
            const auto slash=save.find_last_of("/\\");
            const std::string dir=slash==std::string::npos ? std::string() : save.substr(0,slash+1);
            return dir+"settings.bin";
        }
    }
#ifdef __vita__
    return "ux0:data/PukeyVita/settings.bin";
#else
    return std::string();
#endif
}

struct State;
State* stateOf(Machine* m);
std::map<Machine*,std::shared_ptr<State>> g_states;

struct State {
    Machine* vm=nullptr;
    Screen* screen=nullptr;
    std::string settingMenuWidgetClass=kSettingPkg;
    std::string gameMenuWidgetClass=kGameMenuWidget;
    std::vector<LangEntry> languages;
    Vals applied, edit;
    bool menuUp=false;
    bool gameMenuUp=false;
    bool loadedFromFile=false;
    bool loadReported=false;
    std::string loadedPath;
    int languageIndex=0;
    double nextOpenTime=-1;

    // menu widgets
    Widget* menu=nullptr;
    Widget* gameMenu=nullptr;
    Widget* switcher=nullptr;
    Widget* description=nullptr;
    Widget* tabWidgets[3]{nullptr,nullptr,nullptr};
    Widget* decideProxy=nullptr;
    Widget* backProxy=nullptr;
    Widget* defaultProxy=nullptr;
    Widget* navFocus=nullptr;
    std::vector<Widget*> tabs;
    std::map<int,Widget*> rows;
    std::vector<Widget*> langButtons;
    std::vector<Widget*> proxies;
    int tab=0;

    // triggers: a fake WB_Setting_VolumeRow_C instance whose PreConstruct calls
    // Label->SetText; the TextBlock.SetText wrapper reads @settingsAction.
    int triggerClass=-1;
    int proxyClass=-1;
    std::vector<std::unique_ptr<Instance>> triggers;

    // modal popups
    enum class Modal { none, option, confirm };
    Modal modal=Modal::none;
    Widget* optionList=nullptr;
    std::vector<Widget*> optionButtons;
    int optionItem=-1;
    Widget* confirmDialog=nullptr;
    bool confirmApply=true;
    int adjusting=-1;                       // slider row changed by left/right until confirm or back
    std::function<void(Widget&,const std::string&)> menuButton;     // gamemenu.cpp
    std::function<void(Widget&)> menuShown;

    void trace(const std::string& s) { if (vm && vm->trace) vm->trace(s); }
};

State* stateOf(Machine* m) {
    auto it=g_states.find(m);
    return it==g_states.end() ? nullptr : it->second.get();
}

void syncGus(State& st) {
    Instance* gus=st.vm->wrap(std::string("BCS_GameUserSettings"));
    if (!gus) return;
    auto putInt=[&](const char* n,int v) { Value x=makeInt(v); x.name=n; gus->values[n]=std::move(x); };
    auto putBool=[&](const char* n,bool v) { Value x=makeBool(v); x.name=n; gus->values[n]=std::move(x); };
    putInt("SoundVolumeMaster",st.applied.volMaster);
    putInt("SoundVolumeBGM",st.applied.volBgm);
    putInt("SoundVolumeSE",st.applied.volSe);
    putInt("SoundVolumeVoice",st.applied.volVoice);
    {
        Value x=makeInt(st.applied.textSpeed);
        x.kind=Kind::byte; x.name="TextSpeedType";
        gus->values["TextSpeedType"]=std::move(x);
    }
    putInt("LookSensitivityMouse",st.applied.lookSens);
    putInt("LookSensitivityGamepad",st.applied.lookSens);
    putBool("bSpecialScreenEffect",st.applied.specialFx!=0);
    putInt("SearchFieldOfView",st.applied.searchFov);
    putInt("SearchMoveSpeedPercent",st.applied.searchSpeed);
    putBool("bInvertLookYMouse",st.applied.invertLook!=0);
    putBool("bInvertLookYGamepad",st.applied.invertLook!=0);
    {
        Value x=nameValue(st.applied.keyboard>=0 && st.applied.keyboard<4 ? kPresetNames[st.applied.keyboard] : "QWERTY");
        x.name="MoveKeyPreset";
        gus->values["MoveKeyPreset"]=std::move(x);
    }
    {
        // UGameUserSettings fields used by the BP getters.
        Value wm=makeInt(st.applied.windowMode==1 ? 0 : st.applied.windowMode==2 ? 1 : 2);
        wm.kind=Kind::byte; wm.name="FullscreenMode";
        gus->values["@windowModeRaw"]=std::move(wm);
        Value fr=makeFloat(st.applied.frameRate==0 ? 30.0 : 60.0);
        fr.name="FrameRateLimit";
        gus->values["FrameRateLimit"]=std::move(fr);
    }
    if (Instance* sub=st.vm->wrap(std::string("BCS_UserSettingsSubsystem"))) {
        sub->values["@languageIndex"]=makeInt(st.applied.language);
    }
    pv::audio::mixer().setUserVolumes(st.applied.volMaster,st.applied.volBgm,st.applied.volSe,st.applied.volVoice);
}

void applyPreview(State& st) {
    pv::audio::mixer().setUserVolumes(st.edit.volMaster,st.edit.volBgm,st.edit.volSe,st.edit.volVoice);
}

bool loadSettings(State& st) {
    const std::string path=settingsPath();
    if (path.empty()) return false;
    std::FILE* f=std::fopen(path.c_str(),"rb");
    if (!f) return false;
    std::string data;
    char buf[4096];
    for (size_t n;(n=std::fread(buf,1,sizeof(buf),f))>0;) data.append(buf,n);
    std::fclose(f);
    Vals v=st.applied;
    std::size_t pos=0;
    bool header=false;
    while (pos<data.size()) {
        std::size_t end=data.find('\n',pos);
        if (end==std::string::npos) end=data.size();
        std::string line=data.substr(pos,end-pos);
        pos=end<data.size() ? end+1 : data.size();
        if (!line.empty() && line.back()=='\r') line.pop_back();
        if (line.empty()) continue;
        if (!header) { header=line=="PVSET 1"; continue; }
        const auto sp=line.find(' ');
        if (sp==std::string::npos) continue;
        const std::string key=line.substr(0,sp), val=line.substr(sp+1);
        const int n=std::atoi(val.c_str());
        if (key=="quality") v.quality=n;
        else if (key=="windowMode") v.windowMode=n;
        else if (key=="resolution") v.resolution=n;
        else if (key=="frameRate") v.frameRate=n;
        else if (key=="textSpeed") v.textSpeed=n;
        else if (key=="volMaster") v.volMaster=n;
        else if (key=="volBgm") v.volBgm=n;
        else if (key=="volSe") v.volSe=n;
        else if (key=="volVoice") v.volVoice=n;
        else if (key=="language") v.language=n;
        else if (key=="lookSens") v.lookSens=n;
        else if (key=="invertLook") v.invertLook=n;
        else if (key=="keyboard") v.keyboard=n;
        else if (key=="specialFx") v.specialFx=n;
        else if (key=="searchFov") v.searchFov=n;
        else if (key=="searchSpeed") v.searchSpeed=n;
    }
    if (!header) return false;
    v.quality=std::max(0,std::min(2,v.quality));
    v.windowMode=std::max(0,std::min(2,v.windowMode));
    v.resolution=std::max(0,std::min(kResolutionCount-1,v.resolution));
    v.frameRate=std::max(0,std::min(1,v.frameRate));
    v.textSpeed=std::max(0,std::min(3,v.textSpeed));
    for (int* p:{&v.volMaster,&v.volBgm,&v.volSe,&v.volVoice}) *p=std::max(0,std::min(100,*p));
    if (!st.languages.empty()) v.language=std::max(0,std::min(int(st.languages.size())-1,v.language));
    v.lookSens=std::max(1,std::min(10,v.lookSens));
    v.invertLook=v.invertLook?1:0;
    v.keyboard=std::max(0,std::min(3,v.keyboard));
    v.specialFx=v.specialFx?1:0;
    v.searchFov=std::max(70,std::min(110,v.searchFov));
    v.searchSpeed=std::max(50,std::min(130,v.searchSpeed));
    st.applied=v; st.edit=v;
    st.loadedFromFile=true; st.loadedPath=path;
    st.trace("settings loaded "+path+" volumes "+std::to_string(v.volMaster)+"/"+std::to_string(v.volBgm)+
             "/"+std::to_string(v.volSe)+"/"+std::to_string(v.volVoice));
    return true;
}

bool saveSettings(State& st) {
    const std::string path=settingsPath();
    if (path.empty()) {
        st.trace("settings save skipped");
        return false;
    }
    const Vals& v=st.applied;
    std::string data="PVSET 1\n";
    auto add=[&](const char* k,int n) { data+=k; data+=' '; data+=std::to_string(n); data+='\n'; };
    add("quality",v.quality); add("windowMode",v.windowMode); add("resolution",v.resolution);
    add("frameRate",v.frameRate); add("textSpeed",v.textSpeed);
    add("volMaster",v.volMaster); add("volBgm",v.volBgm); add("volSe",v.volSe); add("volVoice",v.volVoice);
    add("language",v.language); add("lookSens",v.lookSens); add("invertLook",v.invertLook);
    add("keyboard",v.keyboard); add("specialFx",v.specialFx);
    add("searchFov",v.searchFov); add("searchSpeed",v.searchSpeed);
    const std::string tmp=path+".tmp";
    std::FILE* f=std::fopen(tmp.c_str(),"wb");
    if (!f) { st.trace("settings save failed "+path+" (open)"); return false; }
    bool ok=std::fwrite(data.data(),1,data.size(),f)==data.size() && std::fflush(f)==0;
    ok=std::fclose(f)==0 && ok;
    if (!ok) { std::remove(tmp.c_str()); st.trace("settings save failed "+path+" (write)"); return false; }
    if (std::rename(tmp.c_str(),path.c_str())!=0) {
        std::remove(path.c_str());
        if (std::rename(tmp.c_str(),path.c_str())!=0) { std::remove(tmp.c_str()); st.trace("settings save failed "+path+" (rename)"); return false; }
    }
    st.trace("settings saved "+path+" volumes "+std::to_string(v.volMaster)+"/"+std::to_string(v.volBgm)+
             "/"+std::to_string(v.volSe)+"/"+std::to_string(v.volVoice)+
             " textSpeed "+std::to_string(v.textSpeed)+" language "+std::to_string(v.language));
    return true;
}

int itemOptions(const State& st,int item);

int getEditIndex(const State& st,int item) {
    switch (item) {
    case 0: return st.edit.quality;
    case 1: return st.edit.windowMode;
    case 2: return st.edit.resolution;
    case 3: return st.edit.frameRate;
    case 4: return st.edit.textSpeed;
    case 5: return st.edit.volMaster;
    case 6: return st.edit.volBgm;
    case 7: return st.edit.volSe;
    case 8: return st.edit.volVoice;
    case 9: return st.edit.language;
    case 10: return st.edit.lookSens*10;
    case 11: return st.edit.invertLook;
    case 12: return st.edit.keyboard;
    case 13: return st.edit.specialFx;
    case 14: return st.edit.searchFov;
    case 15: return st.edit.searchSpeed;
    default: return 0;
    }
}

bool isSliderItem(int item) {
    return item==5 || item==6 || item==7 || item==8 || item==10 || item==14 || item==15;
}
bool isOptionItem(int item) {
    return item==0 || item==1 || item==2 || item==3 || item==4 || item==9 || item==11 || item==12 || item==13;
}

int sliderMin(int item) {
    switch (item) { case 10: return 10; case 14: return 70; case 15: return 50; default: return 0; }
}
int sliderMax(int item) {
    switch (item) { case 10: return 100; case 14: return 110; case 15: return 130; default: return 100; }
}
int sliderStep(int item) {
    switch (item) { case 10: return 10; case 15: return 10; default: return 1; }
}

Value optionText(const State& st,int item,int index) {
    auto key=[&](const char* k) { return uiText(k); };
    switch (item) {
    case 0: {
        const char* keys[3]={"SYS_05BTN_SET_075","SYS_05BTN_SET_076","SYS_05BTN_SET_077"};
        return key(keys[std::max(0,std::min(2,index))]);
    }
    case 1: {
        const char* keys[3]={"SYS_05BTN_SET_078","SYS_05BTN_SET_079","SYS_05BTN_SET_080"};
        return key(keys[std::max(0,std::min(2,index))]);
    }
    case 2: return makeString(kResolutions[std::max(0,std::min(kResolutionCount-1,index))]);
    case 3: return key(index==0 ? "SYS_05BTN_SET_081" : "SYS_05BTN_SET_082");
    case 4: {
        const char* keys[4]={"SYS_05BTN_SET_084","SYS_05BTN_SET_085","SYS_05BTN_SET_086","SYS_05BTN_SET_087"};
        return key(keys[std::max(0,std::min(3,index))]);
    }
    case 9: {
        if (st.languages.empty()) return makeString("");
        const auto& l=st.languages[std::size_t(std::max(0,std::min(int(st.languages.size())-1,index)))];
        return key(l.displayKey.c_str());
    }
    case 11: case 13: return key(index==0 ? "SYS_05BTN_SET_038" : "SYS_05BTN_SET_037");
    case 12: {
        const char* keys[4]={"SYS_05BTN_SET_071","SYS_05BTN_SET_072","SYS_05BTN_SET_073","SYS_05BTN_SET_074"};
        return key(keys[std::max(0,std::min(3,index))]);
    }
    default: return makeString("");
    }
}

int itemOptions(const State& st,int item) {
    switch (item) {
    case 0: return 3;
    case 1: return 3;
    case 2: return kResolutionCount;
    case 3: return 2;
    case 4: return 4;
    case 9: return int(st.languages.size());
    case 11: case 13: return 2;
    case 12: return 4;
    default: return 0;
    }
}

Value valueText(const State& st,int item) {
    if (isOptionItem(item)) return optionText(st,item,getEditIndex(st,item));
    return makeString(std::to_string(getEditIndex(st,item))+(item==15 ? "%" : ""));
}


void refreshMenu(State& st);

void notifyPending(State& st) {
    refreshMenu(st);
    Instance* vmObj=st.vm->wrap(std::string("BCS_ViewModel_Setting"));
    if (vmObj) {
        auto it=vmObj->values.find("OnPendingChanged");
        if (it!=vmObj->values.end()) st.vm->broadcast(it->second);
    }
}

void setCulture(State& st,const std::string& culture);
void refreshGameMenu(State& st);
void setSelectedIndex(State& st,int item,int value) {
    const int before=getEditIndex(st,item);
    switch (item) {
    case 0: st.edit.quality=std::max(0,std::min(2,value)); break;
    case 1: st.edit.windowMode=std::max(0,std::min(2,value)); break;
    case 2: st.edit.resolution=std::max(0,std::min(kResolutionCount-1,value)); break;
    case 3: st.edit.frameRate=std::max(0,std::min(1,value)); break;
    case 4: st.edit.textSpeed=std::max(0,std::min(3,value)); break;
    case 5: st.edit.volMaster=std::max(0,std::min(100,value)); break;
    case 6: st.edit.volBgm=std::max(0,std::min(100,value)); break;
    case 7: st.edit.volSe=std::max(0,std::min(100,value)); break;
    case 8: st.edit.volVoice=std::max(0,std::min(100,value)); break;
    case 9:
        if (!st.languages.empty()) {
            st.edit.language=std::max(0,std::min(int(st.languages.size())-1,value));
            setCulture(st,st.languages[std::size_t(st.edit.language)].culture);
        }
        break;
    case 10: {
        int v=value;
        if (v>10 && v<=100) v=(v+5)/10;
        st.edit.lookSens=std::max(1,std::min(10,v));
        break;
    }
    case 11: st.edit.invertLook=value?1:0; break;
    case 12: st.edit.keyboard=std::max(0,std::min(3,value)); break;
    case 13: st.edit.specialFx=value?1:0; break;
    case 14: st.edit.searchFov=std::max(70,std::min(110,value)); break;
    case 15: st.edit.searchSpeed=std::max(50,std::min(130,value)); break;
    default: break;
    }
    if (item>=5 && item<=8) {
        applyPreview(st);
        st.trace("settings preview master "+std::to_string(st.edit.volMaster)+" bgm "+std::to_string(st.edit.volBgm)+
                 " se "+std::to_string(st.edit.volSe)+" voice "+std::to_string(st.edit.volVoice));
    }
    st.trace("settings item "+std::to_string(item)+" index "+std::to_string(getEditIndex(st,item))+
             " value "+st.screen->text(valueText(st,item)));
    // BCS_SettingVolumeRow.HandleValueChanged (x64 0x144E7BCB0): the step of a slider sounds.
    if (isSliderItem(item) && getEditIndex(st,item)!=before)
        for (auto& [i,row]:st.rows) if (i==item && row) pv::audio::uiSound(*st.vm,st.vm->get(row,"ValueChangedSound"));
    notifyPending(st);
}

void resetTabDefaults(State& st,int tab) {
    if (tab==0) {
        st.edit.quality=2;
        st.edit.windowMode=1;
        st.edit.resolution=2;
        st.edit.frameRate=1;
        st.edit.textSpeed=1;
        st.edit.lookSens=5;
        st.edit.invertLook=0;
        st.edit.keyboard=0;
        st.edit.specialFx=1;
        st.edit.searchFov=80;
        st.edit.searchSpeed=100;
    } else if (tab==1) {
        st.edit.volMaster=100; st.edit.volBgm=100; st.edit.volSe=100; st.edit.volVoice=100;
        applyPreview(st);
    } else if (tab==2) {
        st.edit.language=0;
    }
    st.trace("settings reset tab "+std::to_string(tab));
    notifyPending(st);
}

// R045: live culture preview/apply. Machine/Screen language change repaints every FText
// value; OnCultureChanged lets widgets swap culture fonts and rebuild formatted strings.
void setCulture(State& st,const std::string& culture) {
    if (!st.vm || culture.empty()) return;
    st.vm->language=culture;
    if (st.screen) st.screen->setLanguage(culture);
    if (Instance* prog=st.vm->wrap(std::string("BCS_PlayerProgressSubsystem"))) {
        auto it=prog->values.find("OnCultureChanged");
        if (it!=prog->values.end()) {
            Value arg=makeString(culture);
            st.vm->broadcast(it->second,{&arg});
        }
    }
    refreshGameMenu(st);
}
void commitValues(State& st) {
    st.applied=st.edit;
    if (!st.languages.empty() && st.applied.language>=0 && st.applied.language<int(st.languages.size()))
        setCulture(st,st.languages[std::size_t(st.applied.language)].culture);
    syncGus(st);
    saveSettings(st);
    st.trace("settings applied master "+std::to_string(st.applied.volMaster)+" bgm "+std::to_string(st.applied.volBgm)+
             " se "+std::to_string(st.applied.volSe)+" voice "+std::to_string(st.applied.volVoice)+
             " textSpeed "+std::to_string(st.applied.textSpeed)+" quality "+std::to_string(st.applied.quality)+
             " windowMode "+std::to_string(st.applied.windowMode)+" language "+std::to_string(st.applied.language));
}

// ---- menu construction / refresh -------------------------------------------------------
Widget* findRow(State& st,int item) {
    auto it=st.rows.find(item);
    return it==st.rows.end() ? nullptr : it->second;
}

void selectTab(State& st,int tab,bool trace=true) {
    tab=std::max(0,std::min(2,tab));
    st.tab=tab;
    if (st.switcher) {
        st.switcher->activeIndex=tab;
        st.switcher->touch();
        // The pages of a switcher are constructed when they are shown (R067).
        if (std::size_t(tab)<st.switcher->children.size()) st.screen->constructWidget(*st.switcher->children[std::size_t(tab)]);
    }
    for (int i=0;i<3;++i) if (st.tabWidgets[i]) {
        Widget* btn=st.tabWidgets[i];
        Widget* sel=child(*st.screen,btn,"SelectedImage");
        wput(*btn,"@selected",makeBool(i==tab));
        if (sel) wput(*sel,"Visibility",makeInt(i==tab ? 3 : 1));
    }
    if (st.description) {
        const char* key=tab==0 ? "SYS_05BTN_SET_020" : tab==1 ? "SYS_05BTN_SET_021" : "SYS_05BTN_SET_022";
        setText(st.description,uiText(key));
    }
    if (trace) st.trace("settings tab "+std::to_string(tab)+" at "+std::to_string(st.vm->now));
}

void refreshRows(State& st) {
    for (auto& [item,row]:st.rows) {
        if (!row) continue;
        if (isOptionItem(item)) {
            Widget* vt=child(*st.screen,row,"ValueText");
            if (!vt) vt=child(*st.screen,row,"ValueText_0");
            if (vt) setText(vt,valueText(st,item));
        } else if (isSliderItem(item)) {
            Widget* nt=child(*st.screen,row,"NavText");
            if (nt) setText(nt,valueText(st,item));
            Widget* slider=child(*st.screen,row,"Slider");
            if (slider) {
                const int lo=sliderMin(item), hi=sliderMax(item);
                const double p=hi>lo ? double(getEditIndex(st,item)-lo)/double(hi-lo) : 0.0;
                wput(*slider,"Value",makeFloat(std::max(0.0,std::min(1.0,p))));
                wput(*slider,"@min",makeFloat(lo));
                wput(*slider,"@max",makeFloat(hi));
            }
        }
    }
    for (int i=0;i<int(st.langButtons.size());++i) {
        Widget* b=st.langButtons[std::size_t(i)];
        if (!b) continue;
        const bool on=i==st.edit.language;
        wput(*b,"@selected",makeBool(on));
        Widget* sel=child(*st.screen,b,"SelectedImage");
        if (sel) wput(*sel,"Visibility",makeInt(on ? 3 : 1));
    }
}

void refreshMenu(State& st) {
    refreshRows(st);
    if (st.description) {
        const char* key=st.tab==0 ? "SYS_05BTN_SET_020" : st.tab==1 ? "SYS_05BTN_SET_021" : "SYS_05BTN_SET_022";
        setText(st.description,uiText(key));
    }
}

void setPressAction(State& st,Widget& w,const std::string& action);

void makeLanguageButtons(State& st) {
    if (!st.menu) return;
    Widget* panel=child(*st.screen,st.menu,"LanguageButtonPanel");
    if (!panel) return;
    st.screen->clearChildren(*panel);
    st.langButtons.clear();
    const int btnClass=st.vm->classOf("WB_Setting_ChoiceButtonLang_C");
    for (int i=0;i<int(st.languages.size());++i) {
        const auto& l=st.languages[std::size_t(i)];
        int cls=btnClass;
        if (cls<0) cls=st.vm->classOf("WB_Setting_ChoiceButton_C");
        Widget* b=cls>=0 ? st.screen->createWidget(cls) : nullptr;
        if (!b) continue;
        if (Widget* text=child(*st.screen,b,"NavText")) setText(text,uiText(l.displayKey.c_str()));
        if (Widget* button=child(*st.screen,b,"NavButton")) {
            Value v=makeBool(true); wput(*button,"bIsEnabled",v);
        }
        // A wrapper BNCS button is navigable itself (BCS_SettingChoiceButton : UINavComponent).
        setPressAction(st,*b,"lang:"+std::to_string(i));
        st.screen->adopt(*panel,*b,"UniformGridSlot");
        // R047: the original language grid has four columns (03_settings_language.jpg),
        // in the SupportedLanguages order; UniformGridSlot carries Row/Column.
        iput(b->slotInstance,"Row",makeInt(i/4));
        iput(b->slotInstance,"Column",makeInt(i%4));
        st.langButtons.push_back(b);
    }
    st.trace("settings language buttons "+std::to_string(st.langButtons.size()));
}

void rebuildFocus(State& st);


void handleAction(State& st,const std::string& action);
void openSettings(State& st);
void openGameMenu(State& st);
void closeGameMenu(State& st);
void refreshGameMenu(State& st);

void openOptionList(State& st,int item) {
    Widget* row=findRow(st,item);
    const int count=itemOptions(st,item);
    if (!row || count<=0) return;
    st.vm->require(kOptionListPkg);
    st.vm->require(kChoicePkg);
    int listClass=st.vm->classOf("WB_Setting_OptionList_C");
    if (listClass<0) { st.trace("settings option list class missing"); return; }
    Widget* list=st.screen->createWidget(listClass);
    if (!list) { st.trace("settings option list create failed"); return; }
    Widget* panel=child(*st.screen,list,"ItemPanel");
    if (!panel) panel=child(*st.screen,list,"ListRoot");
    st.screen->clearChildren(*panel);
    st.optionButtons.clear();
    const int btnClass=st.vm->classOf("WB_Setting_ChoiceButton_C");
    for (int i=0;i<count;++i) {
        Widget* b=btnClass>=0 ? st.screen->createWidget(btnClass) : nullptr;
        if (!b) continue;
        if (Widget* text=child(*st.screen,b,"NavText")) setText(text,optionText(st,item,i));
        const bool sel=i==getEditIndex(st,item);
        wput(*b,"@optionSelected",makeBool(sel));
        if (Widget* img=child(*st.screen,b,"SelectedImage")) wput(*img,"Visibility",makeInt(sel ? 3 : 1));
        setPressAction(st,*b,"opt:"+std::to_string(i));
        st.screen->adopt(*panel,*b,"VerticalBoxSlot");
        st.optionButtons.push_back(b);
    }
    // Place the popup over the row (after layout the row rect is known; the popup is
    // re-laid out each frame so the position is set from the current row rectangle).
    if (Widget* slot=child(*st.screen,list,"CanvasPanelSlot_0")) {
        wput(*slot,"LayoutData",[&] {
            Value ld;
            ld.kind=Kind::structure;
            ld.type="AnchorData";
            Value offsets;
            offsets.kind=Kind::structure;
            offsets.type="Margin";
            Value def; // Right 0 Bottom 0
            Value l=makeFloat(row->rect.x), t=makeFloat(row->rect.y+std::max(0.0f,row->rect.h));
            l.name="Left"; t.name="Top"; def.name="Right";
            Value r=makeFloat(0.0); r.name="Right"; offsets.items={l,t,r};
            offsets.name="Offsets";
            Value anchors; anchors.kind=Kind::structure; anchors.name="Anchors";
            ld.items={offsets};
            return ld;
        }());
    }
    st.optionItem=item;
    st.optionList=list;
    st.modal=State::Modal::option;
    st.screen->addToViewport(*list,kMenuOrder+2);
    st.trace("settings option list item "+std::to_string(item)+" count "+std::to_string(count));
}

void closeOptionList(State& st) {
    if (st.optionList) st.screen->removeFromViewport(*st.optionList);
    st.optionList=nullptr;
    st.optionButtons.clear();
    st.optionItem=-1;
    st.modal=State::Modal::none;
    if (st.navFocus) st.screen->navigateTo(st.navFocus);
}

void openConfirm(State& st,bool applyOnYes) {
    st.vm->require(kConfirmPkg);
    const int cls=st.vm->classOf("WB_Setting_Confirm_C");
    if (cls<0) { st.trace("settings confirm class missing"); return; }
    Value window;
    window.kind=Kind::object;
    window.object=cls;
    st.confirmDialog=st.screen->openConfirm(nullptr,window,uiText("SYS_05BTN_SET_060"),makeString("settings"),kMenuOrder+3);
    if (!st.confirmDialog) return;
    st.confirmApply=applyOnYes;
    st.modal=State::Modal::confirm;
    State* stp=&st;
    st.screen->settingsAnswered=[stp](bool yes) { handleAction(*stp,yes ? "confirm:yes" : "confirm:no"); };
    st.trace("settings confirm dialog");
}
void closeConfirm(State& st) {
    if (st.confirmDialog) st.screen->removeFromViewport(*st.confirmDialog);
    st.confirmDialog=nullptr;
    st.modal=State::Modal::none;
}

void closeSettings(State& st,bool apply) {
    if (apply) commitValues(st);
    else {
        st.edit=st.applied;
        if (!st.languages.empty() && st.applied.language>=0 && st.applied.language<int(st.languages.size()))
            setCulture(st,st.languages[std::size_t(st.applied.language)].culture);
        syncGus(st);
    }
    if (st.menu) st.screen->removeFromViewport(*st.menu);
    st.menu=nullptr; st.menuUp=false; st.switcher=nullptr; st.description=nullptr; st.adjusting=-1;
    st.tabWidgets[0]=st.tabWidgets[1]=st.tabWidgets[2]=nullptr;
    st.decideProxy=st.backProxy=st.defaultProxy=nullptr;
    st.navFocus=nullptr; st.rows.clear(); st.tabs.clear(); st.langButtons.clear();
    st.optionList=nullptr; st.optionButtons.clear(); st.optionItem=-1;
    st.confirmDialog=nullptr; st.modal=State::Modal::none;
    st.screen->navCurrent=nullptr;
    st.trace(std::string("settings closed ")+(apply ? "applied" : "discarded"));
}

void commitAndClose(State& st) {
    closeConfirm(st);
    closeSettings(st,true);
}

void rebuildFocus(State& st) {
    // virtual focus order: tabs, controls of the current page, footer buttons
    std::vector<Widget*> order;
    for (auto* t:st.tabs) if (t) order.push_back(t);
    for (auto& [item,row]:st.rows) {
        if (!row) continue;
        const int rowTab=(item<=4 || item==10 || item==11 || item==12 || item==13 || item==14 || item==15) ? 0 : 1;
        if (rowTab==st.tab) order.push_back(row);
    }
    if (st.tab==2) for (auto* b:st.langButtons) if (b) order.push_back(b);
    for (Widget* p:{st.decideProxy,st.backProxy,st.defaultProxy}) if (p) order.push_back(p);
    if (st.navFocus) {
        bool found=false;
        for (auto* w:order) found|=w==st.navFocus;
        if (!found) st.navFocus=nullptr;
    }
    if (!st.navFocus) {
        if (!st.tabs.empty()) st.navFocus=st.tabs[0];
        else if (!order.empty()) st.navFocus=order.front();
    }
    st.trace("settings focus order "+std::to_string(order.size()));
}

void setAdjusting(State& st,int item) {
    if (st.adjusting==item) return;
    for (int k:{st.adjusting,item}) if (Widget* row=k>=0 ? findRow(st,k) : nullptr) wput(*row,"@adjusting",makeBool(k==item));
    st.adjusting=item;
    if (item<0) st.trace("settings slider done");
    else st.trace("settings slider item "+std::to_string(item)+" at "+std::to_string(getEditIndex(st,item)));
}
void handleAction(State& st,const std::string& action) {
    st.trace("settings action "+action+" at "+std::to_string(st.vm->now));
    if (action.rfind("tab:",0)==0) {
        const int i=std::atoi(action.c_str()+4);
        selectTab(st,i);
        rebuildFocus(st);
        // Enter the page: focus its first control.
        Widget* first=nullptr;
        for (auto& [item,row]:st.rows) {
            if (!row) continue;
            const int rowTab=(item<=4 || item==10 || item==11 || item==12 || item==13 || item==14 || item==15) ? 0 : 1;
            if (rowTab==st.tab) { first=row; break; }
        }
        if (st.tab==2 && !st.langButtons.empty()) first=st.langButtons.front();
        if (first) { st.navFocus=first; st.screen->navigateTo(first); }
    } else if (action.rfind("row:",0)==0) {
        const int item=std::atoi(action.c_str()+4);
        if (isSliderItem(item)) {
            // BCS_SettingVolumeRow: confirm starts and ends the adjusting, left/right change it.
            setAdjusting(st,st.adjusting==item ? -1 : item);
        } else if (isOptionItem(item)) {
            openOptionList(st,item);
        }
    } else if (action.rfind("opt:",0)==0) {
        const int idx=std::atoi(action.c_str()+4);
        const int item=st.optionItem;
        closeOptionList(st);
        if (item>=0) setSelectedIndex(st,item,idx);
    } else if (action.rfind("lang:",0)==0) {
        const int idx=std::atoi(action.c_str()+5);
        setSelectedIndex(st,9,idx);
    } else if (action.rfind("confirm:",0)==0) {
        const bool yes=action=="confirm:yes";
        closeConfirm(st);
        if (yes) closeSettings(st,st.confirmApply);
        else closeSettings(st,false);
    } else if (action=="decide") {
        commitAndClose(st);
    } else if (action=="back") {
        if (!sameVals(st.edit,st.applied)) openConfirm(st,true);
        else closeSettings(st,false);
    } else if (action=="default") {
        resetTabDefaults(st,st.tab);
    } else if (action=="gamemenu:settings") {
        openSettings(st);
    } else if (action=="gamemenu:close") {
        closeGameMenu(st);
    } else if (action.rfind("gamemenu:",0)==0 && st.gameMenu && st.menuButton) {
        st.menuButton(*st.gameMenu,action.substr(9));
    }
}

void setPressAction(State& st,Widget& w,const std::string& action) {
    if (st.triggerClass<0) {
        st.vm->require(kVolRowPkg);
        st.triggerClass=st.vm->classOf("WB_Setting_VolumeRow_C");
    }
    if (st.triggerClass<0) return;
    Widget* label=st.screen->createNative("TextBlock");
    if (!label) return;
    wput(*label,"@settingsAction",makeString(action));
    auto inst=std::make_unique<Instance>();
    inst->classObject=st.triggerClass;
    inst->cls="WB_Setting_VolumeRow_C";
    inst->values["Label"]=makeObject(label);
    {
        Value txt=makeString("");
        txt.name="LabelText";
        inst->values["LabelText"]=std::move(txt);
    }
    Instance* raw=inst.get();
    st.triggers.push_back(std::move(inst));
    Value d;
    d.kind=Kind::delegate;
    d.instance=raw;
    d.s="PreConstruct";
    auto it=w.values.find("OnPressed");
    if (it!=w.values.end() && it->second.kind==Kind::inlineMulticast) it->second.items.push_back(d);
    else {
        Value multi;
        multi.kind=Kind::inlineMulticast;
        multi.name="OnPressed";
        multi.items.push_back(d);
        w.values["OnPressed"]=std::move(multi);
    }
}

bool containsWidget(const std::vector<Widget*>& list,Widget* w) {
    for (auto* x:list) if (x==w) return true;
    return false;
}

void ensureSetup(State& st) {
    if (!st.menu) return;
    if (st.switcher && st.description && st.tabs.size()==3 && st.rows.size()>=8) return;
    Screen& sc=*st.screen;
    st.switcher=child(sc,st.menu,"UINavSwitcher");
    st.description=child(sc,st.menu,"DescriptionText");
    const char* tabNames[3]={"TabBasic","TabSound","TabLanguage"};
    for (int i=0;i<3;++i) st.tabWidgets[i]=child(sc,st.menu,tabNames[i]);
    static const char* const rowNames[]={
        "Row_Quality","Row_WindowMode","Row_Resolution","Row_FrameRate","Row_SpecialScreenEffect",
        "Row_TextSpeed","Row_LookSensitivity","Row_LookInvert","Row_SearchFieldOfView",
        "Row_KeyboardLayout","Row_SearchMoveSpeed","Row_VolumeMaster","Row_VolumeBGM",
        "Row_VolumeSE","Row_VolumeVoice"
    };
    static const int rowItems[]={0,1,2,3,13,4,10,11,14,12,15,5,6,7,8};
    st.rows.clear();
    for (int i=0;i<15;++i) {
        Widget* row=child(sc,st.menu,rowNames[i]);
        if (!row) continue;
        int item=wint(sc,*row,"Item",rowItems[i]);
        if (item<0 || item>15) item=rowItems[i];
        st.rows[item]=row;
        setPressAction(st,*row,"row:"+std::to_string(item));
    }
    // Proxy tab components: UINav components placed inside the tab widgets so the pad can
    // reach the tabs (the native tab buttons are UINavSectionButton, not components).
    st.tabs.clear();
    if (st.proxyClass<0) st.proxyClass=st.vm->classOf("WB_Setting_ChoiceButton_C");
    for (int i=0;i<3;++i) {
        Widget* tab=st.tabWidgets[i];
        if (!tab) continue;
        Widget* p=sc.createNative("UserWidget");
        if (!p) continue;
        sc.adopt(*tab,*p,"PanelSlot");
        if (st.proxyClass>=0) { p->classObject=st.proxyClass; p->cls="WB_Setting_ChoiceButton_C"; }
        setPressAction(st,*p,"tab:"+std::to_string(i));
        st.proxies.push_back(p);
        st.tabs.push_back(p);
    }
    // Footer buttons (WB_UINavButton_Text_C) are UINav components themselves: bind the
    // accept action directly on the button widget (no proxy child needed).
    auto footerButton=[&](const char* widgetName,const char* action)->Widget* {
        Widget* btn=child(sc,st.menu,widgetName);
        if (!btn) return nullptr;
        setPressAction(st,*btn,action);
        return btn;
    };
    st.decideProxy=footerButton("DecideButton","decide");
    st.backProxy=footerButton("BackButton","back");
    st.defaultProxy=footerButton("DefaultButton","default");
    // Tab but the title: selected highlight on WB_Setting_TabButton_C.
    for (int i=0;i<3;++i) if (st.tabWidgets[i]) {
        Widget* sel=child(sc,st.tabWidgets[i],"SelectedImage");
        if (sel) wput(*sel,"Visibility",makeInt(1));
    }
    selectTab(st,0,false);
    refreshMenu(st);
    st.trace("settings menu setup rows "+std::to_string(st.rows.size())+
             " lang "+std::to_string(st.langButtons.size())+" tabs "+std::to_string(st.tabs.size()));
}

void parseIni(State& st,const std::string& ini) {
    std::string section;
    std::size_t pos=0;
    while (pos<ini.size()) {
        std::size_t end=ini.find('\n',pos);
        if (end==std::string::npos) end=ini.size();
        std::string line=ini.substr(pos,end-pos);
        pos=end<ini.size() ? end+1 : ini.size();
        if (!line.empty() && line.back()=='\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0]=='[') { section=line; continue; }
        // +SupportedLanguages=(CultureName="en",DisplayName=LOCTABLE("NS", "KEY"),SteamLanguage="english")
        if (line.rfind("+SupportedLanguages=",0)==0) {
            auto field=[&](const char* name)->std::string {
                const std::string pat=std::string(name)+"=\"";
                auto at=line.find(pat);
                if (at==std::string::npos) return std::string();
                at+=pat.size();
                auto q=line.find('"',at);
                return q==std::string::npos ? std::string() : line.substr(at,q-at);
            };
            LangEntry l;
            l.culture=field("CultureName");
            auto loc=line.find("LOCTABLE");
            if (loc!=std::string::npos) {
                auto q1=line.find('"',loc);
                if (q1!=std::string::npos) {
                    q1++;
                    auto q2=line.find('"',q1);
                    if (q2!=std::string::npos) {
                        auto q3=line.find('"',q2+1);
                        if (q3!=std::string::npos) {
                            q3++;
                            auto q4=line.find('"',q3);
                            if (q4!=std::string::npos) l.displayKey=line.substr(q3,q4-q3);
                        }
                    }
                }
            }
            if (!l.culture.empty()) st.languages.push_back(std::move(l));
            continue;
        }
        if (section=="[/Script/Bacchus.BCS_DeveloperSettings_UserSettings]") {
            const auto eq=line.find('=');
            if (eq==std::string::npos) continue;
            const std::string key=line.substr(0,eq), value=line.substr(eq+1);
            if (key=="SettingMenuWidgetClass") {
                const auto dot=value.rfind('.');
                st.settingMenuWidgetClass=dot==std::string::npos ? value : value.substr(0,dot);
            } else if (key=="GameMenuWidgetClass") {
                const auto dot=value.rfind('.');
                st.gameMenuWidgetClass=dot==std::string::npos ? value : value.substr(0,dot);
            }
        }
    }
    if (st.languages.empty()) {
        st.languages.push_back({"en","SYS_05BTN_LNG_000"});
        st.languages.push_back({"ja","SYS_05BTN_LNG_010"});
    }
}

void openSettings(State& st) {
    if (st.menuUp && st.menu) return;
    if (st.loadedFromFile && !st.loadReported) {
        st.loadReported=true;
        st.trace("settings loaded "+st.loadedPath+" volumes "+std::to_string(st.applied.volMaster)+"/"+
                 std::to_string(st.applied.volBgm)+"/"+std::to_string(st.applied.volSe)+"/"+
                 std::to_string(st.applied.volVoice)+" quality "+std::to_string(st.applied.quality)+
                 " language "+std::to_string(st.applied.language));
    }
    // cooldown as x64 OpenSettingMenu (0.3 s)
    if (st.vm->now < st.nextOpenTime) return;
    for (const char* pkg:{kSettingPkg,kVolRowPkg,kOptRowPkg,kTabPkg,kLangBtnPkg,kChoicePkg,kOptionListPkg,kConfirmPkg})
        st.vm->require(pkg);
    st.proxyClass=st.vm->classOf("WB_Setting_ChoiceButton_C");
    st.triggerClass=st.vm->classOf("WB_Setting_VolumeRow_C");
    if (st.proxyClass<0) st.trace("settings proxy class missing");
    if (st.triggerClass<0) st.trace("settings trigger class missing");
    auto up=st.screen->create(st.settingMenuWidgetClass);
    if (!up) { st.trace("settings widget create failed "+st.settingMenuWidgetClass); return; }
    Widget* raw=up.get();
    st.screen->created.push_back(std::move(up));
    st.menu=raw;
    st.menuUp=true;
    // Subsystem fields (BCS_UserSettingsSubsystem): open widget, open state.
    if (Instance* sub=st.vm->wrap(std::string("BCS_UserSettingsSubsystem"))) {
        sub->values["@settingMenuOpen"]=makeBool(true);
    }
    st.edit=st.applied;
    if (Instance* vmObj=st.vm->wrap(std::string("BCS_ViewModel_Setting"))) {
        Instance* gus=st.vm->wrap(std::string("BCS_GameUserSettings"));
        vmObj->values["GameUserSettings"]=makeObject(gus);
        if (Instance* menuInst=raw) menuInst->values["ViewModel"]=makeObject(vmObj);
    }
    st.screen->addToViewport(*raw,kMenuOrder+1);
    ensureSetup(st);
    makeLanguageButtons(st);
    refreshMenu(st);
    rebuildFocus(st);
    st.nextOpenTime=st.vm->now+0.3;
    st.trace("settings open "+st.settingMenuWidgetClass+" tab "+std::to_string(st.tab));
}

void tickSettings(State& st) {
    if (!st.menu) return;
    Screen& sc=*st.screen;
    // menu still in viewport?
    bool inView=false;
    for (auto& v:sc.viewport) inView|=v.second==st.menu;
    if (!inView) {
        st.menu=nullptr; st.menuUp=false; st.navFocus=nullptr; st.modal=State::Modal::none;
        st.optionList=nullptr; st.optionButtons.clear();
        st.confirmDialog=nullptr;
        return;
    }
    if (!sc.viewport.empty() && sc.viewport.back().second!=st.menu) {
        // Modal popup on top: its own navigation works; nothing to do until it closes.
        if (st.modal==State::Modal::option && st.optionList) return;
        if (st.modal==State::Modal::confirm && st.confirmDialog) return;
    }
    if (st.modal!=State::Modal::none) return;
    std::vector<Widget*> actual=sc.navComponents(*sc.viewport.back().second);
    if (actual.empty()) return;
    if (!st.navFocus || !containsWidget(actual,st.navFocus)) {
        rebuildFocus(st);
        if (st.navFocus) { sc.navigateTo(st.navFocus); }
        return;
    }
    Widget* cur=sc.navCurrent;
    if (cur && cur!=st.navFocus) {
        // The screen chose the next focus (2D grid via UINav geometry, or a linear step from
        // a test): accept it. Stepping onto a tab selects that page.
        for (int i=0;i<int(st.tabs.size());++i) if (st.tabs[std::size_t(i)]==cur && st.tab!=i)
            selectTab(st,i,true);
        st.navFocus=cur;
    }
    if (st.navFocus && sc.navCurrent!=st.navFocus) sc.navigateTo(st.navFocus);
}

// R045: BCS_GameMenuWidget native population (pause menu texts, bonus formats, glass icon,
// soul popup). The widget template holds designer placeholder values (LEVEL1, 155, 24 (+5),
// Japanese soul preview); the game fills them from the progress/subsystems and localizes them.
bool callGameMenuNative(State& st,const std::string& key,Instance* self,std::vector<Value*> args,Value& result) {
    auto it=st.vm->natives.find(key);
    if (it==st.vm->natives.end()) return false;
    const std::string name=key.substr(key.find('.')+1);
    Call c{*st.vm,self,args,result,name,&it->first};
    it->second(c);
    return true;
}
std::string gameMenuLoc(State& st,const char* key) {
    Value v=uiText(key);
    std::string out;
    if (st.vm->objects.localize(v,st.vm->language,out)) return out;
    if (st.vm->objects.localize(v,"en",out)) return out;
    return key;
}
std::string gameMenuFormat(std::string fmt,const std::string& a) {
    const auto at=fmt.find("{0}");
    if (at!=std::string::npos) fmt.replace(at,3,a);
    return fmt;
}
void refreshGameMenu(State& st) {
    if (!st.gameMenu || !st.screen || !st.vm) return;
    Screen& sc=*st.screen;
    Machine& m=*st.vm;
    auto putText=[&](const char* name,const Value& v) {
        if (Widget* w=sc.find(*st.gameMenu,name)) wput(*w,"Text",v);
    };
    auto putStr=[&](const char* name,const std::string& s) {
        Value v; v.kind=Kind::str; v.s=s;
        putText(name,v);
    };
    Instance* prog=m.wrap(std::string("BCS_PlayerProgressSubsystem"));
    auto num=[&](Instance* i,const char* n,std::int64_t def)->std::int64_t {
        const Value* v=i ? m.get(i,n) : nullptr;
        return v && v->kind!=Kind::unknown ? integer(*v) : def;
    };
    auto callInt=[&](const char* key,Instance* self,std::int64_t def)->std::int64_t {
        Value r; std::vector<Value*> noargs;
        if (callGameMenuNative(st,key,self,noargs,r) && r.kind!=Kind::unknown) return integer(r);
        return def;
    };
    // Coins and level
    const std::int64_t coins=callInt("BCS_PlayerProgressSubsystem.GetCoin",prog,num(prog,"CurrentCoins",0));
    putStr("CoinText",std::to_string(coins));
    const std::int64_t level=callInt("BCS_PlayerProgressSubsystem.GetPlayerLevel",prog,num(prog,"CurrentPlayerLevel",1));
    const std::int64_t maxLevel=callInt("BCS_PlayerProgressSubsystem.GetMaxPlayerLevel",prog,20);
    putStr("PlayerLevelText",std::to_string(level));
    putStr("PlayerLevelMaxText","/"+std::to_string(maxLevel));
    // XP bar and text
    Value xpProg=makeInt(0), xpNeed=makeInt(0);
    std::vector<Value*> xpargs{&xpProg,&xpNeed};
    Value xres;
    callGameMenuNative(st,"BCS_PlayerProgressSubsystem.GetXPProgressInCurrentLevel",prog,xpargs,xres);
    const std::int64_t curXP=integer(xpProg), needXP=integer(xpNeed);
    putStr("XPText",std::to_string(curXP)+"/"+std::to_string(needXP));
    if (Widget* bar=sc.find(*st.gameMenu,"XPBar"))
        wput(*bar,"Percent",makeFloat(needXP>0 ? double(curXP)/double(needXP) : 0.0));
    // Level / round and turn
    std::string levelLabel;
    Value lr; std::vector<Value*> noargs;
    if (callGameMenuNative(st,"BCS_LevelRoundBannerWidget.GetLevelLabelText",st.gameMenu,noargs,lr) &&
        lr.kind!=Kind::unknown && !lr.s.empty()) levelLabel=lr.s;
    if (levelLabel.empty()) levelLabel=gameMenuFormat(gameMenuLoc(st,"SYS_05BTN_TURN_000"),std::to_string(level));
    Instance* sub=m.wrap(std::string("BCS_MainGameSubsystem"));
    const std::int64_t round=callInt("BCS_MainGameSubsystem.GetCurrentRoundNumber",sub,num(prog,"CurrentRound",1));
    const std::string roundText=gameMenuFormat(gameMenuLoc(st,"SYS_05BTN_TURN_010"),std::to_string(round));
    putStr("GameLevelRoundText",levelLabel+" "+roundText);
    const std::int64_t turn=num(sub,"CurrentTurn",0)+1;
    putStr("TurnText",gameMenuLoc(st,"SYS_05BTN_TURN_020")+" "+std::to_string(turn));
    // Glass icon: visible default is 3 (HitTestInvisible); texture comes from the template.
    if (Widget* glass=sc.find(*st.gameMenu,"GlassIcon")) {
        if (const Value* v=sc.get(*glass,"Visibility"); !v || v->kind==Kind::unknown || integer(*v)!=0)
            wput(*glass,"Visibility",makeInt(3));
    }
    if (st.menuShown) st.menuShown(*st.gameMenu);
}
void openGameMenu(State& st) {
    if (st.gameMenuUp && st.gameMenu) return;
    if (!st.vm->require(st.gameMenuWidgetClass)) {
        st.trace("game menu package failed "+st.gameMenuWidgetClass);
        return;
    }
    auto up=st.screen->create(st.gameMenuWidgetClass);
    if (!up) { st.trace("game menu create failed "+st.gameMenuWidgetClass); return; }
    Widget* raw=up.get();
    st.screen->created.push_back(std::move(up));
    st.gameMenu=raw;
    st.gameMenuUp=true;
    st.screen->addToViewport(*raw,kMenuOrder);
    refreshGameMenu(st);
    for (const auto& [name,action]:{std::pair<const char*,const char*>{"TrickListButton","tricks"},{"SettingButton","settings"},
                                    {"TitleButton","title"},{"QuitButton","quit"},{"BackButton","close"}})
        if (Widget* btn=child(*st.screen,raw,name)) setPressAction(st,*btn,std::string("gamemenu:")+action);
    if (Instance* sub=st.vm->wrap(std::string("BCS_UserSettingsSubsystem")))
        sub->values["@gameMenuOpen"]=makeBool(true);
    st.trace("game menu open "+st.gameMenuWidgetClass);
}

void closeGameMenu(State& st) {
    if (st.gameMenu) st.screen->removeFromViewport(*st.gameMenu);
    st.gameMenu=nullptr;
    st.gameMenuUp=false;
    if (Instance* sub=st.vm->wrap(std::string("BCS_UserSettingsSubsystem")))
        sub->values["@gameMenuOpen"]=makeBool(false);
    st.trace("game menu closed");
}

// Run a ChobiScript asset through the existing CBS_ScriptLibrary.RunScript native (chobi.cpp).
void runScript(State& st,const Value& script) {
    auto it=st.vm->natives.find("CBS_ScriptLibrary.RunScript");
    if (it==st.vm->natives.end()) return;
    Value self=makeObject(st.vm->wrap(std::string("BCS_UserSettingsSubsystem")));
    Value world=makeObject(nullptr);
    Value scr=script;
    std::vector<Value*> args{&world,&scr};
    Value result;
    Call call{*st.vm,nullptr,args,result,"RunScript",nullptr};
    it->second(call);
}

std::string textArg(const State& st,const Value& v) {
    if (v.kind==Kind::text) {
        std::string out;
        if (st.vm->objects.localize(v,"en",out)) return out;
        return v.s;
    }
    return v.s;
}

void registerNatives(std::shared_ptr<State> sp) {
    State* stp=sp.get();
    Machine& m=*sp->vm;
    auto n=[&](const char* key,Native fn) { m.natives[key]=std::move(fn); };
    auto getIntArg=[&](Call& c,std::size_t i,int def)->int {
        return i<c.args.size() && c.args[i] ? int(integer(*c.args[i])) : def;
    };
    auto boolArg=[&](Call& c,std::size_t i,bool def)->bool {
        return i<c.args.size() && c.args[i] ? truth(*c.args[i]) : def;
    };

    // ---- BCS_GameUserSettings ----
    n("BCS_GameUserSettings.GetBacchusUserSettings",[stp](Call& c) {
        c.result=makeObject(stp->vm->wrap(std::string("BCS_GameUserSettings")));
    });
    n("BCS_GameUserSettings.GetLookSensitivity",[stp,getIntArg](Call& c) {
        c.result=makeInt(stp->applied.lookSens);
    });
    n("BCS_GameUserSettings.SetLookSensitivity",[stp,getIntArg,boolArg](Call& c) {
        const int v=std::max(1,std::min(10,getIntArg(c,1,5)));
        stp->applied.lookSens=v; stp->edit.lookSens=v; syncGus(*stp);
    });
    n("BCS_GameUserSettings.SetLookSensitivityAll",[stp,getIntArg](Call& c) {
        const int v=std::max(1,std::min(10,getIntArg(c,0,5)));
        stp->applied.lookSens=v; stp->edit.lookSens=v; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetLookSensitivityScale",[stp](Call& c) {
        c.result=makeFloat(stp->applied.lookSens*0.1f);
    });
    n("BCS_GameUserSettings.IsLookYInverted",[stp](Call& c) {
        c.result=makeBool(stp->applied.invertLook!=0);
    });
    n("BCS_GameUserSettings.SetLookYInverted",[stp,getIntArg,boolArg](Call& c) {
        const bool v=boolArg(c,1,false);
        stp->applied.invertLook=v?1:0; stp->edit.invertLook=stp->applied.invertLook; syncGus(*stp);
    });
    n("BCS_GameUserSettings.SetLookYInvertedAll",[stp](Call& c) {
        const bool v=c.args.size()>0 && c.args[0] && truth(*c.args[0]);
        stp->applied.invertLook=v?1:0; stp->edit.invertLook=stp->applied.invertLook; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetSearchFieldOfView",[stp](Call& c) {
        c.result=makeInt(stp->applied.searchFov);
    });
    n("BCS_GameUserSettings.SetSearchFieldOfView",[stp,getIntArg](Call& c) {
        const int v=std::max(70,std::min(110,getIntArg(c,0,80)));
        stp->applied.searchFov=v; stp->edit.searchFov=v; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetSearchMoveSpeedPercent",[stp](Call& c) {
        c.result=makeInt(stp->applied.searchSpeed);
    });
    n("BCS_GameUserSettings.SetSearchMoveSpeedPercent",[stp,getIntArg](Call& c) {
        const int v=std::max(50,std::min(130,getIntArg(c,0,100)));
        stp->applied.searchSpeed=v; stp->edit.searchSpeed=v; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetTextRevealIntervalSeconds",[stp](Call& c) {
        static const float scale[4]={1.5f,1.0f,0.6f,0.25f};
        const float base=0.04f;
        c.result=makeFloat(base*scale[std::max(0,std::min(3,stp->applied.textSpeed))]);
    });
    n("BCS_GameUserSettings.GetTextSpeedParam",[stp](Call& c) {
        Value v;
        v.kind=Kind::structure;
        v.type="BCS_TextSpeedParam";
        Value a=makeFloat(stp->applied.textSpeed==0 ? 0.1 : stp->applied.textSpeed==2 ? 0.03 : stp->applied.textSpeed==3 ? 0.01 : 0.05);
        a.name="Interval";
        Value b=makeInt(stp->applied.textSpeed);
        b.name="Type";
        Value d=makeBool(stp->applied.textSpeed==3);
        d.name="bInstant";
        v.items={a,b,d};
        c.result=std::move(v);
    });
    n("BCS_GameUserSettings.GetQualityIndex",[stp](Call& c) { c.result=makeInt(stp->applied.quality); });
    n("BCS_GameUserSettings.SetQualityIndex",[stp,getIntArg](Call& c) {
        stp->applied.quality=std::max(0,std::min(2,getIntArg(c,0,2)));
        stp->edit.quality=stp->applied.quality; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetWindowModeIndex",[stp](Call& c) { c.result=makeInt(stp->applied.windowMode); });
    n("BCS_GameUserSettings.SetWindowModeIndex",[stp,getIntArg](Call& c) {
        stp->applied.windowMode=std::max(0,std::min(2,getIntArg(c,0,1)));
        stp->edit.windowMode=stp->applied.windowMode; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetFrameRateIndex",[stp](Call& c) { c.result=makeInt(stp->applied.frameRate); });
    n("BCS_GameUserSettings.SetFrameRateIndex",[stp,getIntArg](Call& c) {
        stp->applied.frameRate=std::max(0,std::min(1,getIntArg(c,0,1)));
        stp->edit.frameRate=stp->applied.frameRate; syncGus(*stp);
    });
    n("BCS_GameUserSettings.GetBorderlessRenderResolution",[stp](Call& c) {
        Value v;
        v.kind=Kind::structure;
        v.type="IntPoint";
        Value x=makeInt(1920), y=makeInt(1080);
        x.name="X"; y.name="Y";
        v.items={x,y};
        c.result=std::move(v);
    });
    n("BCS_GameUserSettings.SetBorderlessRenderResolution",[stp](Call&) {
        // stored resolution index is chosen by the settings screen
    });
    n("BCS_GameUserSettings.GetMoveKeyPreset",[stp](Call& c) {
        c.result=nameValue(stp->applied.keyboard>=0 && stp->applied.keyboard<4 ? kPresetNames[stp->applied.keyboard] : "QWERTY");
    });
    n("BCS_GameUserSettings.GetMoveKeyPresetIndex",[stp](Call& c) { c.result=makeInt(stp->applied.keyboard); });
    n("BCS_GameUserSettings.SetMoveKeyPreset",[stp](Call& c) {
        const std::string name=c.args.size()>0 && c.args[0] ? c.args[0]->s : std::string();
        for (int i=0;i<4;++i) if (name==kPresetNames[i]) { stp->applied.keyboard=i; stp->edit.keyboard=i; }
        syncGus(*stp);
    });
    n("BCS_GameUserSettings.SetMoveKeyPresetByIndex",[stp,getIntArg](Call& c) {
        const int i=std::max(0,std::min(3,getIntArg(c,0,0)));
        stp->applied.keyboard=i; stp->edit.keyboard=i; syncGus(*stp);
    });
    n("BCS_GameUserSettings.IsSpecialScreenEffectEnabled",[stp](Call& c) {
        c.result=makeBool(stp->applied.specialFx!=0);
    });
    n("BCS_GameUserSettings.SetSpecialScreenEffectEnabled",[stp](Call& c) {
        const bool v=c.args.size()>0 && c.args[0] && truth(*c.args[0]);
        stp->applied.specialFx=v?1:0; stp->edit.specialFx=stp->applied.specialFx; syncGus(*stp);
    });
    n("BCS_GameUserSettings.ApplySettings",[stp](Call&) {
        syncGus(*stp);
        stp->trace("settings gus apply settings");
    });
    n("BCS_GameUserSettings.SaveSettings",[stp](Call& c) {
        saveSettings(*stp);
        c.result=makeBool(true);
    });
    n("BCS_GameUserSettings.GetTextSpeedType",[stp](Call& c) { c.result=makeInt(stp->applied.textSpeed); });
    n("BCS_GameUserSettings.SetTextSpeedType",[stp,getIntArg](Call& c) {
        stp->applied.textSpeed=std::max(0,std::min(3,getIntArg(c,0,1)));
        stp->edit.textSpeed=stp->applied.textSpeed; syncGus(*stp);
    });
    n("BCS_GameUserSettings.RunQualityBenchmark",[stp](Call& c) { c.result=makeInt(-1); });

    // ---- BCS_UserSettingsSubsystem ----
    n("BCS_UserSettingsSubsystem.OpenSettingMenu",[stp](Call& c) {
        openSettings(*stp);
        c.result=makeObject(stp->menu);
    });
    n("BCS_UserSettingsSubsystem.RunSettingMenuScript",[stp](Call& c) {
        if (c.args.size()>1 && c.args[1]) runScript(*stp,*c.args[1]);
        c.result=makeBool(true);
    });
    n("BCS_UserSettingsSubsystem.OpenGameMenu",[stp](Call& c) {
        openGameMenu(*stp);
        c.result=makeObject(stp->gameMenu);
    });
    n("BCS_GameMenuOpenButton.OpenGameMenu",[stp](Call& c) {
        openGameMenu(*stp);
        c.result=makeObject(stp->gameMenu);
    });
    n("BCS_GameMenuOpenButton.HandleOpenButtonClicked",[stp](Call& c) {
        openGameMenu(*stp);
        c.result=makeObject(stp->gameMenu);
    });
    n("BCS_UserSettingsSubsystem.RunGameMenuScript",[stp](Call& c) {
        if (c.args.size()>1 && c.args[1]) runScript(*stp,*c.args[1]);
        c.result=makeBool(true);
    });
    n("BCS_UserSettingsSubsystem.IsSettingMenuOpen",[stp](Call& c) { c.result=makeBool(stp->menuUp && stp->menu!=nullptr); });
    n("BCS_UserSettingsSubsystem.IsGameMenuOpen",[stp](Call& c) { c.result=makeBool(stp->gameMenuUp && stp->gameMenu!=nullptr); });
    n("BCS_UserSettingsSubsystem.CanOpenGameMenu",[stp](Call& c) { c.result=makeBool(!stp->menuUp && !stp->gameMenuUp); });
    n("BCS_UserSettingsSubsystem.AddGameMenuBlock",[stp](Call& c) { c.result=makeBool(true); });
    n("BCS_UserSettingsSubsystem.RemoveGameMenuBlock",[stp](Call& c) { c.result=makeBool(true); });
    n("BCS_UserSettingsSubsystem.GetSavedSoundVolumes",[stp](Call& c) {
        Value v; v.kind=Kind::structure; v.type="BCS_SoundVolumes";
        auto add=[&](const char* name,int val) { Value f=makeInt(val); f.name=name; v.items.push_back(f); };
        add("Master",stp->applied.volMaster); add("BGM",stp->applied.volBgm);
        add("SE",stp->applied.volSe); add("Voice",stp->applied.volVoice);
        c.result=std::move(v);
    });
    n("BCS_UserSettingsSubsystem.ApplySavedSoundVolumes",[stp](Call&) {
        pv::audio::mixer().setUserVolumes(stp->applied.volMaster,stp->applied.volBgm,stp->applied.volSe,stp->applied.volVoice);
        stp->trace("settings apply saved volumes "+std::to_string(stp->applied.volMaster)+"/"+
                   std::to_string(stp->applied.volBgm)+"/"+std::to_string(stp->applied.volSe)+"/"+
                   std::to_string(stp->applied.volVoice));
    });
    n("BCS_UserSettingsSubsystem.ApplySoundVolumes",[stp](Call& c) {
        const Value& v=c.args.size()>0 && c.args[0] ? *c.args[0] : Value{};
        auto vol=[&](const char* f,int def) { const Value* x=v.kind==Kind::structure ? v.field(f) : nullptr; return x ? int(integer(*x)) : def; };
        if (v.kind==Kind::structure) {
            const int ma=vol("Master",100), bg=vol("BGM",100), se=vol("SE",100), vo=vol("Voice",100);
            stp->edit.volMaster=ma; stp->edit.volBgm=bg; stp->edit.volSe=se; stp->edit.volVoice=vo;
            pv::audio::mixer().setUserVolumes(ma,bg,se,vo);
            stp->trace("settings apply sound volumes "+std::to_string(ma)+"/"+std::to_string(bg)+"/"+
                       std::to_string(se)+"/"+std::to_string(vo));
        }
    });
    n("BCS_UserSettingsSubsystem.GetCurrentLanguageIndex",[stp](Call& c) {
        c.result=makeInt(stp->applied.language);
    });
    n("BCS_UserSettingsSubsystem.SetLanguageByIndex",[stp,getIntArg](Call& c) {
        const int i=getIntArg(c,0,0);
        if (i>=0 && i<int(stp->languages.size())) {
            stp->applied.language=i; stp->edit.language=i;
            setCulture(*stp,stp->languages[std::size_t(i)].culture);
            stp->trace("settings language index "+std::to_string(i)+" culture "+stp->languages[std::size_t(i)].culture);
        }
    });
    n("BCS_UserSettingsSubsystem.GetDefaultCulture",[stp](Call& c) {
        c.result=makeString(stp->languages.empty() ? std::string("en") : stp->languages[0].culture);
    });
    n("BCS_UserSettingsSubsystem.DeleteSavedLanguage",[stp](Call&) {
        stp->trace("settings delete saved language");
    });
    n("BCS_UserSettingsSubsystem.SaveCurrentLanguageIfNotSaved",[stp](Call&) {
        stp->trace("settings save language "+std::to_string(stp->applied.language));
    });
    n("BCS_UserSettingsSubsystem.NeedsFirstLanguageSelect",[stp](Call& c) {
        c.result=makeBool(stp->applied.language<0);
    });

    // ---- BCS_ViewModel_Setting ----
    n("BCS_ViewModel_Setting.Initialize",[stp](Call&) {
        stp->edit=stp->applied; applyPreview(*stp); notifyPending(*stp);
    });
    n("BCS_ViewModel_Setting.BeginEdit",[stp](Call&) {
        stp->edit=stp->applied; applyPreview(*stp); notifyPending(*stp);
    });
    n("BCS_ViewModel_Setting.Commit",[stp](Call&) { commitValues(*stp); });
    n("BCS_ViewModel_Setting.Discard",[stp](Call&) {
        stp->edit=stp->applied; syncGus(*stp); notifyPending(*stp);
    });
    n("BCS_ViewModel_Setting.HasPendingChanges",[stp](Call& c) { c.result=makeBool(!sameVals(stp->edit,stp->applied)); });
    n("BCS_ViewModel_Setting.GetSelectedIndex",[stp,getIntArg](Call& c) {
        c.result=makeInt(getEditIndex(*stp,getIntArg(c,0,0)));
    });
    n("BCS_ViewModel_Setting.SetSelectedIndex",[stp,getIntArg](Call& c) {
        setSelectedIndex(*stp,getIntArg(c,0,0),getIntArg(c,1,0));
    });
    n("BCS_ViewModel_Setting.StepSelectedIndex",[stp,getIntArg](Call& c) {
        const int item=getIntArg(c,0,0), step=getIntArg(c,1,0);
        if (isOptionItem(item)) {
            const int n=itemOptions(*stp,item);
            if (n>0) setSelectedIndex(*stp,item,((getEditIndex(*stp,item)+step)%n+n)%n);
        } else if (isSliderItem(item)) {
            const int lo=sliderMin(item), hi=sliderMax(item), st=sliderStep(item);
            setSelectedIndex(*stp,item,std::max(lo,std::min(hi,getEditIndex(*stp,item)+step*st)));
        }
    });
    n("BCS_ViewModel_Setting.GetValueText",[stp,getIntArg](Call& c) {
        c.result=valueText(*stp,getIntArg(c,0,0));
    });
    n("BCS_ViewModel_Setting.GetOptionTexts",[stp,getIntArg](Call& c) {
        const int item=getIntArg(c,0,0);
        Value out; out.kind=Kind::array;
        const int n=itemOptions(*stp,item);
        for (int i=0;i<n;++i) out.items.push_back(optionText(*stp,item,i));
        c.result=std::move(out);
    });
    n("BCS_ViewModel_Setting.GetTextSpeedOptions",[stp](Call& c) {
        Value out; out.kind=Kind::array;
        for (int i=0;i<4;++i) out.items.push_back(optionText(*stp,4,i));
        c.result=std::move(out);
    });
    n("BCS_ViewModel_Setting.GetFramerateOptions",[stp](Call& c) {
        Value out; out.kind=Kind::array;
        for (int i=0;i<2;++i) out.items.push_back(optionText(*stp,3,i));
        c.result=std::move(out);
    });
    n("BCS_ViewModel_Setting.GetWindowModeOptions",[stp](Call& c) {
        Value out; out.kind=Kind::array;
        for (int i=0;i<3;++i) out.items.push_back(optionText(*stp,1,i));
        c.result=std::move(out);
    });
    n("BCS_ViewModel_Setting.GetScreenResolutionOptions",[stp](Call& c) {
        Value out; out.kind=Kind::array;
        for (int i=0;i<kResolutionCount;++i) out.items.push_back(makeString(kResolutions[i]));
        c.result=std::move(out);
    });
    n("BCS_ViewModel_Setting.GetCurrentFramerate",[stp](Call& c) {
        c.result=makeString(stp->applied.frameRate==0 ? "30FPS" : "60FPS");
    });
    n("BCS_ViewModel_Setting.GetCurrentScreenResolution",[stp](Call& c) {
        c.result=makeString(kResolutions[std::max(0,std::min(kResolutionCount-1,stp->applied.resolution))]);
    });
    n("BCS_ViewModel_Setting.GetCurrentTextSpeed",[stp](Call& c) {
        static const char* names[4]={"Slow","Normal","Fast","MAX"};
        c.result=makeString(names[std::max(0,std::min(3,stp->applied.textSpeed))]);
    });
    n("BCS_ViewModel_Setting.GetCurrentWindowMode",[stp](Call& c) {
        static const char* names[3]={"WINDOWED","FULLSCREEN","BORDERLESS"};
        c.result=makeString(names[std::max(0,std::min(2,stp->applied.windowMode))]);
    });
    n("BCS_ViewModel_Setting.IsItemEnabled",[stp](Call& c) { c.result=makeBool(true); });
    n("BCS_ViewModel_Setting.ResetTabToDefaults",[stp,getIntArg](Call& c) {
        resetTabDefaults(*stp,getIntArg(c,0,0));
    });
    n("BCS_ViewModel_Setting.OnApplySettings",[stp](Call&) { syncGus(*stp); });
    n("BCS_ViewModel_Setting.OnUserSettingsChanged",[stp](Call&) { applyPreview(*stp); });
    n("BCS_ViewModel_Setting.OnChangedFramerate",[stp,getIntArg](Call& c) {
        if (c.args.size()>0 && c.args[0]) {
            const std::string s=textArg(*stp,*c.args[0]);
            setSelectedIndex(*stp,3,s=="30FPS" ? 0 : 1);
        }
    });
    n("BCS_ViewModel_Setting.OnChangedWindowMode",[stp](Call& c) {
        if (c.args.size()>0 && c.args[0]) {
            const std::string s=textArg(*stp,*c.args[0]);
            setSelectedIndex(*stp,1,s=="WINDOWED" ? 0 : s=="BORDERLESS" ? 2 : 1);
        }
    });
    n("BCS_ViewModel_Setting.OnChangedTextSpeed",[stp](Call& c) {
        if (c.args.size()>0 && c.args[0]) {
            const std::string s=textArg(*stp,*c.args[0]);
            setSelectedIndex(*stp,4,s=="Slow" ? 0 : s=="Normal" ? 1 : s=="Fast" ? 2 : 3);
        }
    });
    n("BCS_ViewModel_Setting.OnChangedScreenResolution",[stp](Call& c) {
        if (c.args.size()>0 && c.args[0]) {
            const std::string s=textArg(*stp,*c.args[0]);
            for (int i=0;i<kResolutionCount;++i) if (s==kResolutions[i]) setSelectedIndex(*stp,2,i);
        }
    });

    // ---- BCS_SettingMenuWidget ----
    n("BCS_SettingMenuWidget.GetSettingViewModel",[stp](Call& c) {
        c.result=makeObject(stp->vm->wrap(std::string("BCS_ViewModel_Setting")));
    });
    n("BCS_SettingMenuWidget.GetCurrentTab",[stp](Call& c) { c.result=makeInt(stp->tab); });
    n("BCS_SettingMenuWidget.Decide",[stp](Call&) { commitAndClose(*stp); });
    n("BCS_SettingMenuWidget.RequestClose",[stp](Call&) {
        if (!sameVals(stp->edit,stp->applied)) openConfirm(*stp,true);
        else closeSettings(*stp,false);
    });
    n("BCS_SettingMenuWidget.ResetCurrentTabToDefaults",[stp](Call&) { resetTabDefaults(*stp,stp->tab); });
    n("BCS_SettingMenuWidget.HandleTabClicked",[stp,getIntArg](Call& c) {
        selectTab(*stp,getIntArg(c,0,0)); rebuildFocus(*stp);
    });
    n("BCS_SettingMenuWidget.HandlePendingChanged",[stp](Call&) { refreshMenu(*stp); });
    n("BCS_SettingMenuWidget.HandleKeyboardInputTypeChanged",[](Call&) {});
    n("BCS_SettingMenuWidget.OpenControllerConfig",[stp](Call&) { stp->trace("settings controller config"); });
    n("BCS_SettingMenuWidget.OnSettingValuesChanged",[stp](Call&) { refreshMenu(*stp); });

    // ---- rows and buttons ----
    n("BCS_SettingVolumeRow.HandleLeftArrowClicked",[stp](Call& c) {
        if (c.self) {
            const int item=int(c.self->values.count("Item") ? integer(c.self->values["Item"]) : 10);
            setSelectedIndex(*stp,item,getEditIndex(*stp,item)-sliderStep(item));
        }
    });
    n("BCS_SettingVolumeRow.HandleRightArrowClicked",[stp](Call& c) {
        if (c.self) {
            const int item=int(c.self->values.count("Item") ? integer(c.self->values["Item"]) : 10);
            setSelectedIndex(*stp,item,getEditIndex(*stp,item)+sliderStep(item));
        }
    });
    n("BCS_SettingVolumeRow.HandleValueChanged",[stp](Call& c) {
        if (c.self) {
            const int item=int(c.self->values.count("Item") ? integer(c.self->values["Item"]) : 10);
            if (isSliderItem(item)) setSelectedIndex(*stp,item,getEditIndex(*stp,item));
        }
    });
    n("BCS_SettingVolumeRow.OnAdjustingChanged",[stp](Call&) {});
    n("BCS_SettingTabButton.HandleSectionHovered",[stp](Call& c) { if (c.self) iput(*c.self,"@hover",makeBool(true)); });
    n("BCS_SettingTabButton.HandleSectionUnhovered",[stp](Call& c) { if (c.self) iput(*c.self,"@hover",makeBool(false)); });
    n("BCS_SettingTabButton.SetTabSelected",[stp](Call& c) {
        if (!c.self) return;
        const bool on=c.args.size()>0 && c.args[0] && truth(*c.args[0]);
        iput(*c.self,"@selected",makeBool(on));
        if (Widget* sw=dynamic_cast<Widget*>(c.self))
            if (Widget* sel=child(*stp->screen,sw,"SelectedImage"))
                wput(*sel,"Visibility",makeInt(on ? 3 : 1));
    });
    n("BCS_SettingChoiceButton.IsChoiceSelected",[stp](Call& c) {
        const bool on=c.self && c.self->values.count("@selected") && truth(c.self->values["@selected"]);
        c.result=makeBool(on);
    });
    n("BCS_SettingChoiceButton.SetChoiceSelected",[stp](Call& c) {
        if (!c.self) return;
        const bool on=c.args.size()>0 && c.args[0] && truth(*c.args[0]);
        iput(*c.self,"@selected",makeBool(on));
        if (Widget* sw=dynamic_cast<Widget*>(c.self))
            if (Widget* sel=child(*stp->screen,sw,"SelectedImage"))
                wput(*sel,"Visibility",makeInt(on ? 3 : 1));
    });
    n("BCS_SettingConfirmDialog.SetMessage",[stp](Call& c) {
        if (!c.self || c.args.empty() || !c.args[0]) return;
        if (Widget* dlg=dynamic_cast<Widget*>(c.self))
            if (Widget* msg=child(*stp->screen,dlg,"MessageText")) setText(msg,*c.args[0]);
    });
    n("BCS_SettingConfirmDialog.SubmitAnswer",[stp](Call& c) {
        const bool yes=c.args.size()>0 && c.args[0] && truth(*c.args[0]);
        closeConfirm(*stp);
        if (yes) closeSettings(*stp,stp->confirmApply);
        else closeSettings(*stp,false);
    });
}

} // namespace

void mark(Machine& m,pv::vm::Marker& marker) {
    State* st=stateOf(&m);
    if (!st) return;
    for (Widget* w:{st->menu,st->gameMenu,st->switcher,st->description,st->tabWidgets[0],st->tabWidgets[1],st->tabWidgets[2],
                    st->decideProxy,st->backProxy,st->defaultProxy,st->navFocus,st->optionList,st->confirmDialog}) marker.add(w);
    for (const auto* list:{&st->tabs,&st->langButtons,&st->proxies,&st->optionButtons}) for (Widget* w:*list) marker.add(w);
    for (auto& [row,w]:st->rows) marker.add(w);
    for (auto& t:st->triggers) marker.add(t.get());
}
void attach(Machine& m,Screen& s,const std::string& defaultGameIni) {
    auto st=std::make_shared<State>();
    st->vm=&m; st->screen=&s;
    parseIni(*st,defaultGameIni);
    // Match the running language to the supported language index.
    for (int i=0;i<int(st->languages.size());++i) if (st->languages[std::size_t(i)].culture==m.language) st->languageIndex=i;
    st->applied.language=st->languageIndex;
    st->edit=st->applied;
    g_states[&m]=st;
    // Wrap the TextBlock.SetText native so our trigger instances can route a button press.
    auto it=m.natives.find("TextBlock.SetText");
    Native prev=it!=m.natives.end() ? it->second : Native();
    m.natives["TextBlock.SetText"]=[st,prev](Call& c) {
        if (auto* w=dynamic_cast<Widget*>(c.self)) {
            auto a=w->values.find("@settingsAction");
            if (a!=w->values.end() && a->second.kind==Kind::str) {
                if (st->menu || st->gameMenu) handleAction(*st,a->second.s);
                return;
            }
        }
        if (prev) prev(c);
    };
    registerNatives(st);
    // Load persisted settings (if a settings file exists next to the save) and apply volumes.
    loadSettings(*st);
    syncGus(*st);
    // Suspend/resume the open menu from the frame ticker.
    m.tickers.push_back([st](double) { tickSettings(*st); });
}

// Unified pad actions of the original menus (IMC_Menu/IMC_SettingMenu, R061). The game
// core calls these before generic screen navigation: Back/Cancel (MenuReturn), L/R tabs
// (MenuNext/MenuPrevious) and Pause (OpenSettingMenu).
bool uiOpen(Machine& m) {
    State* st=stateOf(&m);
    return st && ((st->menu && st->menuUp) || (st->gameMenu && st->gameMenuUp));
}
Widget* gameMenu(Machine& m) {
    State* st=stateOf(&m);
    return st && st->gameMenuUp ? st->gameMenu : nullptr;
}
void closeMenu(Machine& m) { if (gameMenu(m)) closeGameMenu(*stateOf(&m)); }
void updateMenu(Machine& m) { if (gameMenu(m)) refreshGameMenu(*stateOf(&m)); }
void onMenuButton(Machine& m,std::function<void(Widget&,const std::string&)> f) { if (State* st=stateOf(&m)) st->menuButton=std::move(f); }
void onMenuShown(Machine& m,std::function<void(Widget&)> f) { if (State* st=stateOf(&m)) st->menuShown=std::move(f); }
bool pause(Machine& m) {
    State* st=stateOf(&m);
    if (!st || !st->screen) return false;
    if (st->menu && st->menuUp) return true;              // settings open: Start does nothing
    if (st->gameMenu && st->gameMenuUp) {                 // a window over the menu closes first
        if (!st->screen->closeDialog(false)) closeGameMenu(*st);
        return true;
    }
    bool hud=false;
    for (auto& v:st->screen->viewport) if (v.second && v.second->cls=="WB_MainGame_C") hud=true;
    if (!hud) return false;
    openGameMenu(*st);
    return true;
}
bool back(Machine& m) {
    State* st=stateOf(&m);
    if (!st || !st->screen) return false;
    if (st->menu && st->menuUp) {
        if (st->adjusting>=0) { setAdjusting(*st,-1); return true; }
        if (st->modal==State::Modal::option) { closeOptionList(*st); return true; }
        if (st->modal==State::Modal::confirm) {
            closeConfirm(*st);
            if (st->navFocus) st->screen->navigateTo(st->navFocus);
            return true;
        }
        if (!sameVals(st->edit,st->applied)) { openConfirm(*st,true); return true; }
        closeSettings(*st,false);
        return true;
    }
    if (st->gameMenu && st->gameMenuUp) {
        if (!st->screen->closeDialog(false)) closeGameMenu(*st);
        return true;
    }
    return false;
}
bool tabStep(Machine& m,int delta) {
    State* st=stateOf(&m);
    if (!st || !st->screen || !st->menu || !st->menuUp) return false;
    if (st->modal!=State::Modal::none) return true;
    int tab=((st->tab+delta)%3+3)%3;
    selectTab(*st,tab);
    rebuildFocus(*st);
    Widget* focus=tab<int(st->tabs.size()) ? st->tabs[std::size_t(tab)] : st->navFocus;
    if (focus) { st->navFocus=focus; st->screen->navigateTo(focus); }
    return true;
}
// 2D grid navigation of the settings screen: tabs in a row, the current page's rows (or the
// 4-column language grid), and the footer buttons (R061). Uses the actual laid-out widget
// rectangles, including the visible tab buttons behind the UINav proxy components.
bool gridMove(Machine& m,int dx,int dy) {
    State* st=stateOf(&m);
    if (!st || !st->screen || !st->menu || !st->menuUp) return false;
    if (st->modal!=State::Modal::none) return false;
    Screen& sc=*st->screen;
    if (!sc.viewport.empty() && sc.viewport.back().second!=st->menu) return false;
    if (st->adjusting>=0) {
        if (dx) { setSelectedIndex(*st,st->adjusting,getEditIndex(*st,st->adjusting)+dx*sliderStep(st->adjusting)); return true; }
        setAdjusting(*st,-1);
    }
    struct Cand { Widget* nav; Rect r; };
    std::vector<Cand> cands;
    auto add=[&](Widget* nav,const Rect& r) {
        if (!nav || r.w<=0 || r.h<=0) return;
        cands.push_back({nav,r});
    };
    for (int i=0;i<3;++i) {
        Widget* proxy=i<int(st->tabs.size()) ? st->tabs[std::size_t(i)] : nullptr;
        if (proxy) {
            const Rect& r=st->tabWidgets[i] && st->tabWidgets[i]->rect.w>0 ? st->tabWidgets[i]->rect : proxy->rect;
            add(proxy,r);
        }
    }
    for (auto& [item,row]:st->rows) {
        if (!row) continue;
        const int rowTab=(item<=4 || item==10 || item==11 || item==12 || item==13 || item==14 || item==15) ? 0 : 1;
        if (rowTab==st->tab) add(row,row->rect);
    }
    if (st->tab==2) for (auto* b:st->langButtons) if (b) add(b,b->rect);
    for (Widget* p:{st->decideProxy,st->backProxy,st->defaultProxy}) if (p) add(p,p->rect);
    if (cands.empty()) return false;
    int at=-1;
    for (int i=0;i<int(cands.size());++i) if (cands[std::size_t(i)].nav==sc.navCurrent) { at=i; break; }
    if (at<0) {
        for (int i=0;i<int(cands.size());++i) if (cands[std::size_t(i)].nav==st->navFocus) { at=i; break; }
    }
    if (at<0) {
        Widget* target=cands.front().nav;
        st->navFocus=target;
        sc.navigateTo(target);
        return true;
    }
    const Rect& cr=cands[std::size_t(at)].r;
    const float cx=cr.x+cr.w*0.5f, cy=cr.y+cr.h*0.5f;
    int best=-1;
    double bestScore=1e30;
    for (int i=0;i<int(cands.size());++i) {
        if (i==at) continue;
        const Rect& r=cands[std::size_t(i)].r;
        const float wx=r.x+r.w*0.5f, wy=r.y+r.h*0.5f;
        if (dx) {
            const double along=(wx-cx)*dx;
            if (along<=0.5) continue;
            const double across=std::fabs(double(wy-cy));
            if (across>0.75*double(std::max(cr.h,r.h))+8.0) continue;
            const double score=across*4.0+along;
            if (score<bestScore) { bestScore=score; best=i; }
        } else if (dy) {
            const double along=(wy-cy)*dy;
            if (along<=0.5) continue;
            const double across=std::fabs(double(wx-cx));
            const bool overlap=std::min(cr.x+cr.w,r.x+r.w)>std::max(cr.x,r.x);
            const double score=overlap ? along+across*0.1 : 1e6+across*3.0+along;
            if (score<bestScore) { bestScore=score; best=i; }
        }
    }
    if (best<0) return true;
    Widget* target=cands[std::size_t(best)].nav;
    for (int i=0;i<int(st->tabs.size());++i) if (st->tabs[std::size_t(i)]==target && st->tab!=i) {
        selectTab(*st,i);
        rebuildFocus(*st);
        break;
    }
    st->navFocus=target;
    sc.navigateTo(target);
    return true;
}
bool adjusting(Machine& m) {
    State* st=stateOf(&m);
    return st && st->adjusting>=0;
}
// Mouse or touch over the settings screen, in layout units. The controls are UINav proxies, so
// the visible widgets are tested: tabs, rows with their arrows and slider, languages, footer.
bool pointer(Machine& m,double x,double y,bool press) {
    State* st=stateOf(&m);
    if (!st || !st->screen || !st->menu || !st->menuUp || st->screen->viewport.empty()) return false;
    Screen& sc=*st->screen;
    auto inside=[&](const Widget* w) {
        return w && w->rect.w>0 && w->rect.h>0 && x>=w->rect.x && y>=w->rect.y && x<w->rect.x+w->rect.w && y<w->rect.y+w->rect.h;
    };
    auto use=[&](Widget* nav) {
        if (sc.navCurrent!=nav) sc.navigateTo(nav);
        if (press && sc.navCurrent==nav) sc.accept();
    };
    if (st->modal==State::Modal::option) {
        for (auto* b:st->optionButtons) if (inside(b)) { use(b); return true; }
        if (press) closeOptionList(*st);
        return true;
    }
    if (st->modal==State::Modal::confirm) {
        const char* const names[2]={"YesButton","NoButton"};
        for (const char* name:names)
            if (Widget* b=st->confirmDialog ? child(sc,st->confirmDialog,name) : nullptr; b && inside(b)) { use(b); return true; }
        return true;
    }
    if (sc.viewport.back().second!=st->menu) return false;
    for (int i=0;i<3;++i) if (inside(st->tabWidgets[i])) {
        if (press) { setAdjusting(*st,-1); handleAction(*st,"tab:"+std::to_string(i)); }
        return true;
    }
    for (auto& [item,row]:st->rows) {
        const int rowTab=(item<=4 || item==10 || item==11 || item==12 || item==13 || item==14 || item==15) ? 0 : 1;
        if (rowTab!=st->tab || !inside(row)) continue;
        if (st->adjusting>=0 && st->adjusting!=item) setAdjusting(*st,-1);
        if (!isSliderItem(item)) { st->navFocus=row; use(row); return true; }
        st->navFocus=row;
        if (sc.navCurrent!=row) sc.navigateTo(row);
        if (!press) return true;
        const Widget* bar=child(sc,row,"Slider");
        if (inside(child(sc,row,"LeftArrowButton"))) setSelectedIndex(*st,item,getEditIndex(*st,item)-sliderStep(item));
        else if (inside(child(sc,row,"RightArrowButton"))) setSelectedIndex(*st,item,getEditIndex(*st,item)+sliderStep(item));
        else if (inside(bar)) {
            const double at=std::max(0.0,std::min(1.0,(x-bar->rect.x-9)/std::max(1.0,bar->rect.w-18.0)));
            const int lo=sliderMin(item), step=sliderStep(item);
            setSelectedIndex(*st,item,lo+int(std::lround(at*(sliderMax(item)-lo)/step))*step);
        }
        return true;
    }
    if (st->tab==2) for (auto* b:st->langButtons) if (inside(b)) { st->navFocus=b; use(b); return true; }
    for (Widget* p:{st->decideProxy,st->backProxy,st->defaultProxy}) if (inside(p)) { st->navFocus=p; use(p); return true; }
    return true;
}
void nativeConstruct(Screen& s,Widget& w,const std::string& nativeClass) {
    (void)s; (void)w; (void)nativeClass;
}

} // namespace pv::settings
