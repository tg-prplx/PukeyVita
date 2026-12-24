// Save data of BCS_PlayerProgressSubsystem (R035): AsyncSaveData, DoesSaveDataExist, DeleteSaveData,
// RequestCreateInitialSaveData, PrepareNormalContinueFromTitle, GetLastSavedTime, IsLoading and the
// load of the save file at start.
// The original keeps the fields in BCS_SaveGame; here they are the values of the progress
// subsystem (BCS_PlayerProgressSubsystem) and of the soul/key subsystem (BCS_SoulSubsystem), written
// to our own portable text format (not the original .sav). File: MainGame::savePath, else $PV_SAVE.
#include "core/maingame.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value makeName(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }

bool invokeNative(Machine& m,Instance* self,const std::string& key,std::vector<Value> values,Value& result) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return false;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
    return true;
}

// ---- text format: one field per line, first line "PVSAVE <format version>" ------------------
struct SavedField {
    std::string type;
    std::int64_t number=0;
    std::vector<std::int64_t> numbers;
    std::vector<std::string> texts;
    std::vector<std::pair<std::int64_t,std::int64_t>> intMap;
    std::vector<std::pair<std::string,std::int64_t>> nameMap;
};
using SavedFields=std::map<std::string,SavedField>;

std::string encodeToken(const std::string& s) {
    if (s.empty()) return "\\e";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c:s) {
        switch (c) {
        case '\\': out+="\\\\"; break;
        case ' ': out+="\\s"; break;
        case '\n': out+="\\n"; break;
        case '\r': out+="\\r"; break;
        case '\t': out+="\\t"; break;
        default: out+=char(c); break;
        }
    }
    return out;
}

bool decodeToken(const std::string& t,std::string& out) {
    out.clear();
    for (std::size_t i=0;i<t.size();++i) {
        if (t[i]!='\\') { out+=t[i]; continue; }
        if (++i>=t.size()) return false;
        switch (t[i]) {
        case '\\': out+='\\'; break;
        case 's': out+=' '; break;
        case 'n': out+='\n'; break;
        case 'r': out+='\r'; break;
        case 't': out+='\t'; break;
        case 'e': if (t.size()!=2) return false; break;
        default: return false;
        }
    }
    return true;
}

bool parseInt(const std::string& s,std::int64_t& out) {
    if (s.empty()) return false;
    char* end=nullptr;
    const long long v=std::strtoll(s.c_str(),&end,10);
    if (end==s.c_str() || *end!='\0') return false;
    out=std::int64_t(v);
    return true;
}

void splitTokens(const std::string& line,std::vector<std::string>& out) {
    out.clear();
    for (std::size_t i=0;i<line.size();) {
        while (i<line.size() && (line[i]==' ' || line[i]=='\t')) ++i;
        if (i>=line.size()) break;
        std::size_t j=i;
        while (j<line.size() && line[j]!=' ' && line[j]!='\t') ++j;
        out.push_back(line.substr(i,j-i));
        i=j;
    }
}

bool parseSaveText(const std::string& data,SavedFields& out,std::string& error) {
    out.clear();
    bool header=false;
    std::vector<std::string> t;
    for (std::size_t pos=0;pos<data.size();) {
        std::size_t end=data.find('\n',pos);
        if (end==std::string::npos) end=data.size();
        std::string line=data.substr(pos,end-pos);
        pos=end<data.size() ? end+1 : data.size();
        if (!line.empty() && line.back()=='\r') line.pop_back();
        if (line.empty()) continue;
        if (!header) {
            if (line!="PVSAVE 1") { error="bad header"; return false; }
            header=true;
            continue;
        }
        splitTokens(line,t);
        if (t.size()<3) { error="short line"; return false; }
        const std::string& type=t[0];
        const std::string& name=t[1];
        SavedField f;
        f.type=type;
        if (type=="int") {
            if (t.size()!=3 || !parseInt(t[2],f.number)) { error="bad int"; return false; }
        } else if (type=="bool") {
            if (t.size()!=3 || !parseInt(t[2],f.number) || (f.number!=0 && f.number!=1)) { error="bad bool"; return false; }
        } else if (type=="name") {
            std::string s;
            if (t.size()!=3 || !decodeToken(t[2],s)) { error="bad name"; return false; }
            f.texts.push_back(std::move(s));
        } else if (type=="ints" || type=="names" || type=="objs" || type=="mapii" || type=="mapni") {
            std::int64_t n=0;
            if (!parseInt(t[2],n) || n<0 || n>100000) { error="bad count"; return false; }
            const std::size_t pairs=(type=="ints" || type=="names" || type=="objs") ? std::size_t(n) : std::size_t(n)*2;
            if (t.size()!=3+pairs) { error="wrong field count"; return false; }
            std::size_t k=3;
            if (type=="ints") {
                for (std::int64_t i=0;i<n;++i) { std::int64_t x=0; if (!parseInt(t[k++],x)) { error="bad number"; return false; } f.numbers.push_back(x); }
            } else if (type=="names" || type=="objs") {
                for (std::int64_t i=0;i<n;++i) { std::string s; if (!decodeToken(t[k++],s)) { error="bad token"; return false; } f.texts.push_back(std::move(s)); }
            } else if (type=="mapii") {
                for (std::int64_t i=0;i<n;++i) {
                    std::int64_t a=0,b=0;
                    if (!parseInt(t[k++],a) || !parseInt(t[k++],b)) { error="bad map entry"; return false; }
                    f.intMap.emplace_back(a,b);
                }
            } else {
                for (std::int64_t i=0;i<n;++i) {
                    std::string s; std::int64_t b=0;
                    if (!decodeToken(t[k++],s) || !parseInt(t[k++],b)) { error="bad name map entry"; return false; }
                    f.nameMap.emplace_back(std::move(s),b);
                }
            }
        } else {
            error="unknown type";
            return false;
        }
        out[name]=std::move(f);
    }
    if (!header) { error="empty file"; return false; }
    return true;
}

// Power lost between the removal of the old file and the rename (writeSaveText) leaves only the
// finished .tmp: it becomes the save.
std::FILE* openSave(const std::string& path) {
    std::FILE* f=std::fopen(path.c_str(),"rb");
    if (!f && std::rename((path+".tmp").c_str(),path.c_str())==0) f=std::fopen(path.c_str(),"rb");
    return f;
}
bool readSaveText(const std::string& path,SavedFields& out,std::string& error) {
    std::FILE* f=openSave(path);
    if (!f) { error="open failed"; return false; }
    std::string data;
    char buffer[4096];
    for (;;) {
        const std::size_t n=std::fread(buffer,1,sizeof(buffer),f);
        if (n>0) data.append(buffer,n);
        if (n<sizeof(buffer)) break;
        if (data.size()>4*1024*1024) { std::fclose(f); error="file too large"; return false; }
    }
    const bool good=!std::ferror(f);
    std::fclose(f);
    if (!good) { error="read failed"; return false; }
    return parseSaveText(data,out,error);
}

// Write to a temporary file in the same directory, then rename over the target. std::rename does
// not replace an existing file on Windows, so the target is removed and the rename retried once.
bool writeSaveText(const std::string& path,const std::string& data,std::string& error) {
    const std::string tmp=path+".tmp";
    std::FILE* f=std::fopen(tmp.c_str(),"wb");
    if (!f) { error="temp open failed"; return false; }
    const bool written=std::fwrite(data.data(),1,data.size(),f)==data.size() && std::fflush(f)==0;
    const bool closed=std::fclose(f)==0;
    if (!written || !closed) { std::remove(tmp.c_str()); error="write failed"; return false; }
    if (std::rename(tmp.c_str(),path.c_str())!=0) {
        std::remove(path.c_str());
        if (std::rename(tmp.c_str(),path.c_str())!=0) { std::remove(tmp.c_str()); error="rename failed"; return false; }
    }
    return true;
}

bool fileExists(const std::string& path) {
    std::FILE* f=openSave(path);
    if (!f) return false;
    std::fclose(f);
    return true;
}

void addInt(std::string& out,std::size_t& count,const char* name,std::int64_t value) {
    out+="int "; out+=name; out+=' '; out+=std::to_string(value); out+='\n';
    ++count;
}
void addBool(std::string& out,std::size_t& count,const char* name,bool value) {
    out+="bool "; out+=name; out+=(value ? " 1\n" : " 0\n");
    ++count;
}
void addInts(std::string& out,std::size_t& count,const char* name,const std::vector<std::int64_t>& values) {
    out+="ints "; out+=name; out+=' '; out+=std::to_string(values.size());
    for (auto v:values) { out+=' '; out+=std::to_string(v); }
    out+='\n';
    ++count;
}
void addTokens(std::string& out,std::size_t& count,const char* type,const char* name,const std::vector<std::string>& values) {
    out+=type; out+=' '; out+=name; out+=' '; out+=std::to_string(values.size());
    for (auto& s:values) { out+=' '; out+=encodeToken(s); }
    out+='\n';
    ++count;
}
void addIntMap(std::string& out,std::size_t& count,const char* name,const std::vector<std::pair<std::int64_t,std::int64_t>>& values) {
    out+="mapii "; out+=name; out+=' '; out+=std::to_string(values.size());
    for (auto& [k,v]:values) { out+=' '; out+=std::to_string(k); out+=' '; out+=std::to_string(v); }
    out+='\n';
    ++count;
}
void addNameIntMap(std::string& out,std::size_t& count,const char* name,const std::vector<std::pair<std::string,std::int64_t>>& values) {
    out+="mapni "; out+=name; out+=' '; out+=std::to_string(values.size());
    for (auto& [k,v]:values) { out+=' '; out+=encodeToken(k); out+=' '; out+=std::to_string(v); }
    out+='\n';
    ++count;
}

std::int64_t nowTicks() {
    using namespace std::chrono;
    const auto now=system_clock::now().time_since_epoch();
    const std::int64_t unix100ns=duration_cast<duration<std::int64_t,std::ratio<1,10000000>>>(now).count();
    return unix100ns+62135596800LL*10000000LL;      // FDateTime: 100 ns ticks since 0001-01-01
}

// Fields of the progress subsystem and their defaults for a save written before their first use.
struct IntDefault { const char* name; std::int64_t value; };
const IntDefault progressInts[]={
    {"CurrentCoins",100},
    {"CurrentTotalXP",0},
    {"CurrentPlayerLevel",1},
    {"CurrentGameLevel",1},
    {"CurrentRound",1},
    {"ClearedRound",0},
    {"CurrentLevelWinCount",0},
    {"CurrentAlcoholMax",0},
    {"PersistentAlcoholMaxBonus",0},
    {"CurrentLP",0},
    {"CurrentMaxLP",0},
    {"CurrentRunAlcoholConsumed",0},
    {"InitialActiveTrickCount",0},
    {"InitialActiveTrickCountBonus",0},
    {"BaseHandLimit",0},
    {"CurrentSoulCapacity",0},
    {"CurrentSoulVariety",0},
    {"@oneNightCount",0},
    {"ChallengeMaxStartedInternalLevel",0},
    {"ChallengeBattleRound",0},
    {"ChallengeBGMGameLevel",0},
};

// The run besides its numbers.
const char* const runFlags[]={"bIsMultipleOfTenRound","@coins","@drinks","@levelApplied","@famWon","@famInRoom",
                              "@famRoomMorningTalk","bChallengeBattleUsesLevel4"};
// What both slots share (R087): the original always reads and writes these in the normal save.
const char* const sharedFlags[]={"@hasAcquiredRabbitMemo","@allRabbitMemosAcquired","bHasSeenFirstPlayHelp",
                                 "bHasSeenDrinkDeckHelp","bHasSeenFamTrickHelp","bHasSeenLevelHelp","bHasPressedChallengeButton"};
const char* const sharedLists[]={"AchievedEndingIDs","AcquiredTipIDs","ReadTipIDs","SeenPaintingIDs"};

std::string objectPathOf(const Machine& m,const Value& v) {
    int obj=v.object;
    if (obj<0 && v.instance) obj=v.instance->object;
    if (obj>=0 && std::size_t(obj)<m.objects.all.size()) {
        const auto& ob=m.objects.all[std::size_t(obj)];
        return ob.package+"."+ob.name;
    }
    return v.s;
}

std::int64_t difficultyOf(const Instance* p) {
    if (!p) return 0;
    auto parse=[](const Value& v)->std::int64_t {
        if (v.kind==Kind::str || v.kind==Kind::name || v.kind==Kind::text || v.kind==Kind::enumeration) {
            if (!v.s.empty()) {
                if (v.s.find("Hard")!=std::string::npos) return 1;
                if (v.s.find("Normal")!=std::string::npos) return 0;
                char* end=nullptr;
                const long n=std::strtol(v.s.c_str(),&end,10);
                if (end!=v.s.c_str() && *end=='\0') return n==1 ? 1 : 0;
                return 0;
            }
        }
        return integer(v)==1 ? 1 : 0;
    };
    auto it=p->values.find("@Difficulty");
    if (it!=p->values.end() && it->second.kind!=Kind::unknown) return parse(it->second);
    it=p->values.find("Difficulty");
    if (it!=p->values.end() && it->second.kind!=Kind::unknown) return parse(it->second);
    return 0;
}
}

std::string MainGame::saveFile(bool challenge) const {
    const char* env=savePath.empty() ? std::getenv("PV_SAVE") : nullptr;
    std::string path=env ? std::string(env) : savePath;
    if (!challenge || path.empty()) return path;
    const std::size_t dot=path.find_last_of('.'), slash=path.find_last_of("/\\");
    const bool extension=dot!=std::string::npos && (slash==std::string::npos || dot>slash);
    return path.insert(extension ? dot : path.size(),"_challenge");
}
bool MainGame::saveExists(bool challenge) const {
    const std::string path=saveFile(challenge);
    return !path.empty() && fileExists(path);
}
bool MainGame::savedChallengeWins(std::int64_t& wins) const {
    SavedFields fields;
    std::string error;
    const std::string path=saveFile(true);
    if (path.empty() || !fileExists(path) || !readSaveText(path,fields,error)) return false;
    const auto it=fields.find("CurrentLevelWinCount");
    wins=it!=fields.end() ? it->second.number : 0;
    return true;
}
bool MainGame::saveSwitch(bool challenge,bool load) {
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    std::map<std::string,Value> kept;
    auto keep=[&](const char* n) { if (auto it=p->values.find(n); it!=p->values.end()) kept[n]=it->second; };
    for (const char* n:sharedFlags) keep(n);
    for (const char* n:sharedLists) keep(n);
    for (const char* n:{"@acquiredTipIDs","bHasAcquiredRabbitMemo"}) keep(n);
    saveClear();
    p->values.erase("@challengeContinue");
    challengeSlot=challenge;
    const bool ok=!load || (saveExists(challenge) && saveLoad());
    for (auto& [n,v]:kept) p->values[n]=std::move(v);
    soulRecomputePassives();
    if (vm->trace) vm->trace(std::string("save slot ")+(challenge ? "challenge" : "normal")+(load ? ok ? ", loaded" : ", not loaded" : ""));
    return ok;
}
// The shared fields as they are now replace those of the normal file; the rest of it stays.
bool MainGame::saveShared() {
    const std::string path=saveFile(false);
    std::FILE* f=path.empty() ? nullptr : openSave(path);
    if (!f) return false;
    std::string old;
    char buffer[4096];
    for (std::size_t n;(n=std::fread(buffer,1,sizeof(buffer),f))>0;) old.append(buffer,n);
    std::fclose(f);
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    auto value=[p](const char* n)->const Value* {
        auto it=p->values.find(n);
        return it!=p->values.end() && it->second.kind!=Kind::unknown ? &it->second : nullptr;
    };
    std::string fresh;
    std::set<std::string> names;
    std::size_t count=0;
    for (const char* n:sharedFlags) if (const Value* v=value(n)) { addBool(fresh,count,n,truth(*v)); names.insert(n); }
    for (const char* n:sharedLists) {
        const Value* v=value(n);
        if (!v || v->kind!=Kind::array) continue;
        names.insert(n);
        std::vector<std::int64_t> numbers;
        std::vector<std::string> texts;
        for (auto& e:v->items) { numbers.push_back(integer(e)); if (!e.s.empty()) texts.push_back(e.s); }
        if (std::string(n)=="AchievedEndingIDs") addInts(fresh,count,n,numbers);
        else addTokens(fresh,count,"names",n,texts);
    }
    std::string data;
    for (std::size_t pos=0;pos<old.size();) {
        const std::size_t end=std::min(old.find('\n',pos),old.size()-1)+1;
        const std::string line=old.substr(pos,end-pos);
        pos=end;
        const std::size_t a=line.find(' '), b=a==std::string::npos ? a : line.find(' ',a+1);
        if (b!=std::string::npos && names.count(line.substr(a+1,b-a-1))) continue;
        data+=line;
    }
    if (!data.empty() && data.back()!='\n') data+='\n';
    data+=fresh;
    std::string error;
    const bool ok=data==old || writeSaveText(path,data,error);
    if (vm->trace && data!=old) vm->trace("save shared "+path+(ok ? "" : " failed ("+error+")"));
    return ok;
}

void MainGame::saveClear() {
    if (!vm) return;
    if (Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"))) {
        for (auto& d:progressInts) p->values.erase(d.name);
        for (const char* n:runFlags) p->values.erase(n);
        for (const char* n:{"@hasAcquiredRabbitMemo","bHasAcquiredRabbitMemo","@allRabbitMemosAcquired",
                            "bHasPressedChallengeButton","@Difficulty","Difficulty","UnlockedDrinks","UnlockedSkillItems","CurrentSkillItems",
                            "RetiredSkillItems","CurrentEachRoundWinCounts","SkillItemRanks","SeenSkillRanks",
                            "AcquiredTipIDs","@acquiredTipIDs","ReadTipIDs","SeenPaintingIDs",
                            "AchievedEndingIDs","EndingIDsReachedThisRun"})
            p->values.erase(n);
        for (const char* n:{"@retryFromSearch","@retrySnapshotValid","@rsWin","@rsCanSearch","@rsMaxSearch",
                            "@rsPlayerAlcohol","@rsFamAlcohol","@rsBarDrink","@rsRabbitSpot","@rsRabbitSpotName",
                            "@rsSoulAssignments","@rsRabbitAssignments","@rsFamRoomDocumentsRead","@rsFromPrevious",
                            "@rsGameLevel","@rsLevelWinCount","@rsClearedRound","@rsCoins","@rsTotalXP","@rsPlayerLevel",
                            "@lsSoulAssignments","@lsRabbitAssignments","@lsRabbitSpotName","@lsRabbitSpot",
                            "@lsFamRoomDocumentsRead","@lastSearchValid"})
            p->values.erase(n);
    }
    if (Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"))) {
        for (const char* n:{"AcquiredSoulCounts","OwnedKeyItemIDs","EverAcquiredKeyItemIDs",
                            "KeyItemsReturnedThisWin","KeyItemsSpitThisWin","PendingNextRoundSoulIDs",
                            "RecentAcquiredSoulIDs","SearchAssignments","LastAcquireTrickChanges"})
            soul->values.erase(n);
        soulRecomputePassives();                    // counts are gone: passive totals back to zero
    }
    vm->wrap(std::string("BCS_MainGameSubsystem"))->values.erase("@startBonus");
    saveLoaded=false;
    saveInitial=false;
    saveReported=false;
    saveFields=0;
    saveTime=0;
}

// The trace hook of check_ui is installed after the Game constructor, so the load done in
// attachSave reports itself on the first save native called by the title screen.
void MainGame::saveReport() {
    if (!saveLoaded || saveReported || !vm || !vm->trace) return;
    const std::string path=saveFile();
    if (!path.empty()) vm->trace("save loaded "+path+" ("+std::to_string(saveFields)+" fields)");
    saveReported=true;
}

// Load the file at saveFile() into the subsystem values (BCS_SaveGame read side, 0x144E11AD0 and
// BCS_SoulSubsystem::ReadFromSaveData 0x144E31F30). False when there is no readable file.
bool MainGame::saveLoad() {
    if (!vm) return false;
    const std::string path=saveFile();
    if (path.empty()) return false;
    SavedFields fields;
    std::string error;
    if (!readSaveText(path,fields,error)) {
        if (vm->trace) vm->trace("save load failed "+path+(error.empty() ? std::string() : " ("+error+")"));
        return false;
    }
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    bool hasProgress=false;
    for (auto& d:progressInts) {
        auto it=fields.find(d.name);
        if (it==fields.end() || it->second.type!="int") continue;
        Value v=makeInt(it->second.number);
        v.name=d.name;
        p->values[d.name]=std::move(v);
        hasProgress=true;
    }
    auto loadFlag=[&](const char* n) {
        auto it=fields.find(n);
        if (it==fields.end() || it->second.type!="bool") return;
        Value v=makeBool(it->second.number!=0);
        v.name=n;
        p->values[n]=std::move(v);
    };
    for (const char* n:runFlags) loadFlag(n);
    for (const char* n:sharedFlags) loadFlag(n);
    // The drink at the bar before the next match (bBarDrinkBonusPending).
    if (auto it=fields.find("bBarDrinkBonusPending"); it!=fields.end()) {
        Value v=makeBool(it->second.number!=0);
        v.name="@startBonus";
        vm->wrap(std::string("BCS_MainGameSubsystem"))->values["@startBonus"]=std::move(v);
    }
    auto diffIt=fields.find("@Difficulty");
    if (diffIt==fields.end() || diffIt->second.type!="int") diffIt=fields.find("Difficulty");
    if (diffIt!=fields.end() && diffIt->second.type=="int") {
        Value v=makeInt(diffIt->second.number);
        v.name="@Difficulty";
        p->values["@Difficulty"]=std::move(v);
    }

    auto resolveObject=[this](const std::string& path)->Instance* {
        if (path.empty()) return nullptr;
        Value ref;
        ref.kind=Kind::softObject;
        ref.s=path;
        return vm->instance(ref);
    };
    auto loadObjects=[&](const char* name,bool cards) {
        auto it=fields.find(name);
        if (it==fields.end() || it->second.type!="objs") return;
        std::vector<Value> items;
        for (auto& path:it->second.texts) {
            Instance* asset=resolveObject(path);
            if (!asset) continue;
            if (!cards) {
                Value v=makeObject(asset);
                v.name.clear();
                items.push_back(std::move(v));
                continue;
            }
            Value assetValue=makeObject(asset);
            Value source=makeObject(nullptr);
            Value result;
            if (invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.MakeSkillItemInstance",{assetValue,source},result) &&
                (result.instance || result.object>=0)) {
                result.name.clear();
                items.push_back(std::move(result));
                continue;
            }
            // Same copy as MakeSkillItemInstance when that native is not registered.
            Instance* copy=make(asset->object,asset->classObject,asset->cls);
            copy->values=asset->values;
            copy->outer=p;
            Value src=makeObject(nullptr);
            src.name="Source";
            copy->values["Source"]=std::move(src);
            Value v=makeObject(copy);
            v.name.clear();
            items.push_back(std::move(v));
        }
        Value v;
        v.kind=Kind::array;
        v.name=name;
        v.items=std::move(items);
        p->values[name]=std::move(v);
        hasProgress=true;
    };
    loadObjects("UnlockedDrinks",false);
    loadObjects("UnlockedSkillItems",false);
    loadObjects("CurrentSkillItems",true);
    loadObjects("RetiredSkillItems",false);

    auto loadNames=[&](const char* field,std::initializer_list<const char*> targets) {
        auto it=fields.find(field);
        if (it==fields.end() || it->second.type!="names") return;
        std::vector<Value> items;
        for (auto& s:it->second.texts) if (!s.empty()) {
            Value v=makeName(s);
            v.name.clear();
            items.push_back(std::move(v));
        }
        for (const char* t:targets) {
            Value v;
            v.kind=Kind::array;
            v.name=t;
            v.items=items;
            p->values[t]=std::move(v);
        }
    };
    loadNames("AcquiredTipIDs",{"AcquiredTipIDs","@acquiredTipIDs"});
    loadNames("ReadTipIDs",{"ReadTipIDs"});
    loadNames("SeenPaintingIDs",{"SeenPaintingIDs"});

    auto loadInts=[&](const char* field) {
        auto it=fields.find(field);
        if (it==fields.end() || it->second.type!="ints") return;
        std::vector<Value> items;
        for (auto v:it->second.numbers) items.push_back(makeInt(v));
        Value v;
        v.kind=Kind::array;
        v.name=field;
        v.items=std::move(items);
        p->values[field]=std::move(v);
    };
    loadInts("AchievedEndingIDs");
    loadInts("EndingIDsReachedThisRun");

    auto loadIntMap=[&](const char* field) {
        auto it=fields.find(field);
        if (it==fields.end() || it->second.type!="mapii") return;
        Value m;
        m.kind=Kind::map;
        m.name=field;
        for (auto& [k,v]:it->second.intMap) {
            Value pair;
            Value kv=makeInt(k);
            kv.name.clear();
            Value vv=makeInt(v);
            vv.name.clear();
            pair.items.push_back(std::move(kv));
            pair.items.push_back(std::move(vv));
            m.items.push_back(std::move(pair));
        }
        p->values[field]=std::move(m);
    };
    loadIntMap("CurrentEachRoundWinCounts");
    loadIntMap("SkillItemRanks");
    loadIntMap("SeenSkillRanks");

    // The lazy initializers of the match check these flags; a loaded progress must not be replaced
    // by the defaults of a new game on the first getter call.
    auto forceFlag=[&](const char* n) {
        Value v=makeBool(true);
        v.name=n;
        p->values[n]=std::move(v);
    };
    if (fields.find("CurrentCoins")!=fields.end()) forceFlag("@coins");
    if (fields.find("UnlockedDrinks")!=fields.end()) forceFlag("@drinks");
    if (hasProgress) forceFlag("@levelApplied");

    // BCS_SoulSubsystem::ReadFromSaveData: clear the runtime lists, restore from the save.
    if (Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"))) {
        for (const char* n:{"AcquiredSoulCounts","OwnedKeyItemIDs","EverAcquiredKeyItemIDs",
                            "KeyItemsReturnedThisWin","KeyItemsSpitThisWin","PendingNextRoundSoulIDs",
                            "RecentAcquiredSoulIDs","SearchAssignments","LastAcquireTrickChanges"})
            soul->values.erase(n);
        auto setSoulNames=[&](const char* field) {
            std::vector<std::string> ids;
            auto it=fields.find(field);
            if (it!=fields.end() && it->second.type=="names") ids=it->second.texts;
            if (std::string(field)=="RecentAcquiredSoulIDs" && ids.size()>5) ids.erase(ids.begin(),ids.end()-5);
            std::vector<Value> items;
            for (auto& s:ids) if (!s.empty()) {
                Value v=makeName(s);
                v.name.clear();
                items.push_back(std::move(v));
            }
            Value v;
            v.kind=Kind::array;
            v.name=field;
            v.items=std::move(items);
            soul->values[field]=std::move(v);
        };
        setSoulNames("OwnedKeyItemIDs");
        setSoulNames("EverAcquiredKeyItemIDs");
        setSoulNames("PendingNextRoundSoulIDs");
        setSoulNames("RecentAcquiredSoulIDs");
        Value counts;
        counts.kind=Kind::map;
        counts.name="AcquiredSoulCounts";
        auto countsIt=fields.find("AcquiredSoulCounts");
        if (countsIt!=fields.end() && countsIt->second.type=="mapni") for (auto& [id,n]:countsIt->second.nameMap) {
            Value pair;
            Value kv=makeName(id);
            kv.name.clear();
            Value vv=makeInt(n);
            vv.name.clear();
            pair.items.push_back(std::move(kv));
            pair.items.push_back(std::move(vv));
            counts.items.push_back(std::move(pair));
        }
        soul->values["AcquiredSoulCounts"]=std::move(counts);
        if (auto changed=soul->values.find("OnKeyItemsChanged"); changed!=soul->values.end() && changed->second.kind!=Kind::unknown)
            vm->broadcast(changed->second);
        if (auto mods=soul->values.find("OnSoulModifiersChanged"); mods!=soul->values.end() && mods->second.kind!=Kind::unknown)
            vm->broadcast(mods->second);
    }

    // SearchState (ReadFromSaveData -> SaveData.SearchState, 0x280): a save written during the
    // search resumes it via CanResumeFromSave / ResumeFromSave (CS_Search_Continue).
    auto getIntField=[&](const char* n,std::int64_t def) {
        auto it=fields.find(n);
        return it!=fields.end() && it->second.type=="int" ? it->second.number : def;
    };
    auto getBoolField=[&](const char* n,bool def) {
        auto it=fields.find(n);
        return it!=fields.end() && it->second.type=="bool" ? it->second.number!=0 : def;
    };
    auto getIntsField=[&](const char* n) {
        std::vector<std::int64_t> out;
        auto it=fields.find(n);
        if (it!=fields.end() && it->second.type=="ints") out=it->second.numbers;
        return out;
    };
    auto getNamesField=[&](const char* n) {
        std::vector<std::string> out;
        auto it=fields.find(n);
        if (it!=fields.end() && it->second.type=="names") out=it->second.texts;
        return out;
    };
    if (getBoolField("SearchInProgress",false)) {
        const bool win=getBoolField("SearchWin",true);
        const std::int64_t remaining=getIntField("SearchRemaining",1);
        const std::int64_t maximum=getIntField("SearchMax",1);
        const std::int64_t playerAlcohol=getIntField("SearchPlayerAlcohol",0);
        const std::int64_t famAlcohol=getIntField("SearchFamAlcohol",0);
        const bool docs=getBoolField("SearchFamRoomDocumentsRead",false);
        const bool bar=getBoolField("SearchBarDrinkUsed",false);
        const int rabbitSpot=int(getIntField("SearchRabbitSpot",0));
        const auto soulSpots=getIntsField("SearchSoulSpots");
        const auto soulIds=getNamesField("SearchSoulIDs");
        Value souls;
        souls.kind=Kind::array;
        const std::size_t soulCount=std::min(soulSpots.size(),soulIds.size());
        for (std::size_t i=0;i<soulCount;++i) {
            Value entry;
            entry.kind=Kind::structure;
            entry.type="BCS_SearchSavedSoulAssignment";
            Value si=makeInt(soulSpots[i]); si.name="SpotID";
            Value id=makeName(soulIds[i]); id.name="SoulID";
            entry.items={std::move(si),std::move(id)};
            souls.items.push_back(std::move(entry));
        }
        const auto rabbitSpots=getIntsField("SearchRabbitSpots");
        const auto rabbitFounds=getIntsField("SearchRabbitFounds");
        const auto rabbitMemos=getNamesField("SearchRabbitMemos");
        const auto rabbitRules=getNamesField("SearchRabbitRules");
        Value rabbits;
        rabbits.kind=Kind::array;
        for (std::size_t i=0;i<rabbitSpots.size();++i) {
            Value entry;
            entry.kind=Kind::structure;
            entry.type="BCS_SearchSavedRabbitAssignment";
            Value si=makeInt(rabbitSpots[i]); si.name="SpotID";
            Value mi=makeName(i<rabbitMemos.size() ? rabbitMemos[i] : std::string()); mi.name="MemoID";
            Value rn=makeName(i<rabbitRules.size() ? rabbitRules[i] : std::string()); rn.name="RuleName";
            Value bf=makeBool(i<rabbitFounds.size() && rabbitFounds[i]!=0); bf.name="bFound";
            entry.items={std::move(si),std::move(mi),std::move(rn),std::move(bf)};
            rabbits.items.push_back(std::move(entry));
        }
        auto put=[&](const char* n,Value v) { v.name=n; p->values[n]=std::move(v); };
        put("@retryFromSearch",makeBool(true));
        put("@retrySnapshotValid",makeBool(true));
        put("@rsWin",makeBool(win));
        put("@rsCanSearch",makeInt(remaining));
        put("@rsMaxSearch",makeInt(maximum));
        put("@rsPlayerAlcohol",makeInt(playerAlcohol));
        put("@rsFamAlcohol",makeInt(famAlcohol));
        put("@rsBarDrink",makeBool(bar));
        put("@rsFamRoomDocumentsRead",makeBool(docs));
        put("@rsRabbitSpot",makeInt(rabbitSpot));
        put("@rsRabbitSpotName",makeName(std::string()));
        put("@rsSoulAssignments",std::move(souls));
        put("@rsRabbitAssignments",std::move(rabbits));
        hasProgress=true;
    }

    auto timeIt=fields.find("LastSavedTime");
    saveTime=(timeIt!=fields.end() && timeIt->second.type=="int") ? timeIt->second.number : 0;
    saveLoaded=true;
    saveInitial=true;
    saveReported=false;
    saveFields=fields.size();
    saveReport();
    return true;
}

// AsyncSaveData (x64 0x144E06580 with bSave=true): copy the progress and soul values into the
// SaveData fields and save the slot synchronously.
bool MainGame::saveWrite() {
    const std::string path=saveFile();
    if (path.empty()) {
        if (vm->trace) vm->trace("save skipped");
        return false;
    }
    if (saveBusy) return false;
    saveBusy=true;
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));

    // The original 0x144E09DA0 fills UnlockedDrinks from the rule when empty; our lazy initializers
    // do the same on their first getter call.
    Value unused;
    if (!p->values.count("@levelApplied")) invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetLP",{},unused);
    if (!p->values.count("@coins")) invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetCoin",{},unused);
    if (!p->values.count("@drinks") || !p->values.count("UnlockedDrinks"))
        invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetUnlockedDrinks",{},unused);

    auto findVal=[p](const char* n)->const Value* {
        auto it=p->values.find(n);
        return it!=p->values.end() && it->second.kind!=Kind::unknown ? &it->second : nullptr;
    };
    auto getInt=[&](const char* n,std::int64_t def) {
        const Value* v=findVal(n);
        return v ? integer(*v) : def;
    };
    auto getBool=[&](const char* n) {
        const Value* v=findVal(n);
        return v ? truth(*v) : false;
    };
    auto objectPaths=[&](const char* n) {
        std::vector<std::string> out;
        const Value* v=findVal(n);
        if (v && v->kind==Kind::array) for (auto& e:v->items) {
            std::string path=objectPathOf(*vm,e);
            if (!path.empty()) out.push_back(std::move(path));
        }
        return out;
    };
    auto nameList=[&](const char* n) {
        std::vector<std::string> out;
        const Value* v=findVal(n);
        if (v && v->kind==Kind::array) for (auto& e:v->items) if (!e.s.empty()) out.push_back(e.s);
        return out;
    };
    auto intList=[&](const char* n) {
        std::vector<std::int64_t> out;
        const Value* v=findVal(n);
        if (v && v->kind==Kind::array) for (auto& e:v->items) out.push_back(integer(e));
        return out;
    };
    auto intMap=[&](const char* n) {
        std::vector<std::pair<std::int64_t,std::int64_t>> out;
        const Value* v=findVal(n);
        if (v && (v->kind==Kind::map || v->kind==Kind::array || v->kind==Kind::structure))
            for (auto& e:v->items) if (e.items.size()==2) out.emplace_back(integer(e.items[0]),integer(e.items[1]));
        return out;
    };
    auto soulNames=[soul](const char* n) {
        std::vector<std::string> out;
        if (!soul) return out;
        auto it=soul->values.find(n);
        if (it==soul->values.end() || it->second.kind!=Kind::array) return out;
        for (auto& e:it->second.items) if (!e.s.empty()) out.push_back(e.s);
        return out;
    };
    auto soulCounts=[soul]() {
        std::vector<std::pair<std::string,std::int64_t>> out;
        if (!soul) return out;
        auto it=soul->values.find("AcquiredSoulCounts");
        if (it==soul->values.end() || it->second.kind==Kind::unknown) return out;
        for (auto& e:it->second.items) if (e.items.size()==2) {
            std::string key=e.items[0].s;
            if (key.empty()) key=e.items[0].name;
            if (!key.empty()) out.emplace_back(std::move(key),integer(e.items[1]));
        }
        return out;
    };
    // BCS_SoulSubsystem::WriteToSaveData: keys returned on this win are not persistent Owned.
    auto ownedKeys=soulNames("OwnedKeyItemIDs");
    const auto returned=soulNames("KeyItemsReturnedThisWin");
    if (!returned.empty()) {
        std::set<std::string> skip(returned.begin(),returned.end());
        ownedKeys.erase(std::remove_if(ownedKeys.begin(),ownedKeys.end(),[&](const std::string& id){ return skip.count(id)>0; }),ownedKeys.end());
    }
    auto tips=[&]() {
        std::vector<std::string> out;
        auto add=[&](const char* n) {
            for (auto& s:nameList(n)) if (std::find(out.begin(),out.end(),s)==out.end()) out.push_back(s);
        };
        add("@acquiredTipIDs");
        add("AcquiredTipIDs");
        return out;
    };

    const std::int64_t ticks=nowTicks();
    std::string data="PVSAVE 1\n";
    std::size_t count=0;
    addInt(data,count,"SaveDataVersion",19);
    addInt(data,count,"LastSavedTime",ticks);
    for (auto& d:progressInts) addInt(data,count,d.name,getInt(d.name,d.value));
    for (const char* n:runFlags) addBool(data,count,n,getBool(n));
    if (getBool("bHasAcquiredRabbitMemo")) p->values["@hasAcquiredRabbitMemo"]=makeBool(true);
    for (const char* n:sharedFlags) addBool(data,count,n,getBool(n));
    {
        const auto& main=vm->wrap(std::string("BCS_MainGameSubsystem"))->values;
        const auto it=main.find("@startBonus");
        addBool(data,count,"bBarDrinkBonusPending",it!=main.end() && truth(it->second));
    }
    addInt(data,count,"@Difficulty",difficultyOf(p));
    addTokens(data,count,"objs","UnlockedDrinks",objectPaths("UnlockedDrinks"));
    addTokens(data,count,"objs","UnlockedSkillItems",objectPaths("UnlockedSkillItems"));
    addTokens(data,count,"objs","CurrentSkillItems",objectPaths("CurrentSkillItems"));
    addTokens(data,count,"objs","RetiredSkillItems",objectPaths("RetiredSkillItems"));
    addTokens(data,count,"names","AcquiredTipIDs",tips());
    if (findVal("ReadTipIDs")) addTokens(data,count,"names","ReadTipIDs",nameList("ReadTipIDs"));
    if (findVal("SeenPaintingIDs")) addTokens(data,count,"names","SeenPaintingIDs",nameList("SeenPaintingIDs"));
    if (findVal("AchievedEndingIDs")) addInts(data,count,"AchievedEndingIDs",intList("AchievedEndingIDs"));
    if (findVal("EndingIDsReachedThisRun")) addInts(data,count,"EndingIDsReachedThisRun",intList("EndingIDsReachedThisRun"));
    addIntMap(data,count,"CurrentEachRoundWinCounts",intMap("CurrentEachRoundWinCounts"));
    addIntMap(data,count,"SkillItemRanks",intMap("SkillItemRanks"));
    addIntMap(data,count,"SeenSkillRanks",intMap("SeenSkillRanks"));
    addNameIntMap(data,count,"AcquiredSoulCounts",soulCounts());
    addTokens(data,count,"names","OwnedKeyItemIDs",ownedKeys);
    addTokens(data,count,"names","EverAcquiredKeyItemIDs",soulNames("EverAcquiredKeyItemIDs"));
    addTokens(data,count,"names","PendingNextRoundSoulIDs",soulNames("PendingNextRoundSoulIDs"));
    addTokens(data,count,"names","RecentAcquiredSoulIDs",soulNames("RecentAcquiredSoulIDs"));

    // BCS_SaveGame.SearchState (0x280): WriteSearchState (0x144E20F30) runs from WriteSaveData
    // (0x144E06580) while the search phase is active and is not an event scene. ResumeFromSave
    // holds the guard (+0x1F1): during the resume Start the state of the snapshot (@rs*) stays.
    Instance* search=vm->wrap(std::string("BCS_SearchModeSubsystem"));
    const bool resuming=search && search->values.count("@resumingSearch") && truth(search->values["@resumingSearch"]);
    const bool inSearch=search && truth(*vm->get(search,"bIsGamePhase")) && !truth(*vm->get(search,"bIsEventScene"));
    if (inSearch) {
        struct SearchState {
            bool win=true, docs=false, bar=false;
            std::int64_t playerAlcohol=0, famAlcohol=0, remaining=1, maximum=1, rabbitSpot=0;
            std::vector<std::int64_t> soulSpots, rabbitSpots, rabbitFounds;
            std::vector<std::string> soulIds, rabbitMemos, rabbitRules;
        } st;
        auto appendSouls=[&st](const Value* arr) {
            if (!arr || arr->kind!=Kind::array) return;
            for (auto& e:arr->items) {
                const Value* id=e.field("SoulID");
                const Value* sp=e.field("SpotID");
                if (!id || id->s.empty() || !sp) continue;
                st.soulSpots.push_back(integer(*sp));
                st.soulIds.push_back(id->s);
            }
        };
        auto appendRabbits=[&st](const Value* arr) {
            if (!arr || arr->kind!=Kind::array) return;
            for (auto& e:arr->items) {
                const Value* sp=e.field("SpotID");
                if (!sp) continue;
                st.rabbitSpots.push_back(integer(*sp));
                const Value* memo=e.field("MemoID");
                st.rabbitMemos.push_back(memo ? memo->s : std::string());
                const Value* ruleName=e.field("RuleName");
                st.rabbitRules.push_back(ruleName ? ruleName->s : std::string());
                const Value* found=e.field("bFound");
                st.rabbitFounds.push_back(found && truth(*found) ? 1 : 0);
            }
        };
        if (resuming) {
            auto rs=[p](const char* name)->const Value* {
                auto it=p->values.find(std::string("@rs")+name);
                return it!=p->values.end() ? &it->second : nullptr;
            };
            if (const Value* v=rs("Win")) st.win=truth(*v);
            if (const Value* v=rs("FamRoomDocumentsRead")) st.docs=truth(*v);
            if (const Value* v=rs("BarDrink")) st.bar=truth(*v);
            if (const Value* v=rs("PlayerAlcohol")) st.playerAlcohol=integer(*v);
            if (const Value* v=rs("FamAlcohol")) st.famAlcohol=integer(*v);
            if (const Value* v=rs("CanSearch")) st.remaining=integer(*v);
            if (const Value* v=rs("MaxSearch")) st.maximum=integer(*v);
            if (const Value* v=rs("RabbitSpot")) st.rabbitSpot=integer(*v);
            appendSouls(rs("SoulAssignments"));
            appendRabbits(rs("RabbitAssignments"));
        } else {
            const std::string prefix="@ss";
            snapshotSearchState(prefix.c_str());
            auto take=[p,&prefix](const char* name)->const Value* {
                auto it=p->values.find(prefix+name);
                return it!=p->values.end() ? &it->second : nullptr;
            };
            auto alcohol=[this](const char* slot)->std::int64_t {
                Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
                const Value* dRef=main ? vm->get(main,slot) : nullptr;
                Instance* drinker=dRef ? vm->instance(*dRef) : nullptr;
                const Value* stRef=drinker ? vm->get(drinker,"DrinkerStatus") : nullptr;
                Instance* status=stRef ? vm->instance(*stRef) : nullptr;
                return status ? integer(*vm->get(status,"AlcoholCurrent")) : 0;
            };
            st.win=truth(*vm->get(search,"bIsWon"));
            const Value* docs=take("FamRoomDocumentsRead");
            st.docs=docs && truth(*docs);
            st.bar=truth(*vm->get(search,"bBarDrinkUsed"));
            st.playerAlcohol=alcohol("Player");
            st.famAlcohol=alcohol("Bartender");
            st.remaining=integer(*vm->get(search,"CurrentCanSearchCount"));
            st.maximum=integer(*vm->get(search,"MaxSearchCount"));
            const Value* rabbitSpot=take("RabbitSpot");
            st.rabbitSpot=rabbitSpot ? integer(*rabbitSpot) : 0;
            appendSouls(take("SoulAssignments"));
            appendRabbits(take("RabbitAssignments"));
            for (const char* n:{"FamRoomDocumentsRead","SoulAssignments","RabbitAssignments","RabbitSpotName","RabbitSpot"})
                p->values.erase(prefix+n);
        }
        addBool(data,count,"SearchInProgress",true);
        addBool(data,count,"SearchWin",st.win);
        addInt(data,count,"SearchPlayerAlcohol",st.playerAlcohol);
        addInt(data,count,"SearchFamAlcohol",st.famAlcohol);
        addInt(data,count,"SearchRemaining",st.remaining);
        addInt(data,count,"SearchMax",st.maximum);
        addBool(data,count,"SearchFamRoomDocumentsRead",st.docs);
        addBool(data,count,"SearchBarDrinkUsed",st.bar);
        addInt(data,count,"SearchRabbitSpot",st.rabbitSpot);
        addInts(data,count,"SearchSoulSpots",st.soulSpots);
        addTokens(data,count,"names","SearchSoulIDs",st.soulIds);
        addInts(data,count,"SearchRabbitSpots",st.rabbitSpots);
        addInts(data,count,"SearchRabbitFounds",st.rabbitFounds);
        addTokens(data,count,"names","SearchRabbitMemos",st.rabbitMemos);
        addTokens(data,count,"names","SearchRabbitRules",st.rabbitRules);
    }

    std::string error;
    const bool ok=writeSaveText(path,data,error);
    saveBusy=false;
    if (!ok) {
        if (vm->trace) vm->trace("save failed "+path+(error.empty() ? std::string() : " ("+error+")"));
        return false;
    }
    saveLoaded=true;
    saveInitial=true;
    saveReported=true;
    saveFields=count;
    saveTime=ticks;
    if (challengeSlot) saveShared();
    if (vm->trace) vm->trace("save written "+path+" ("+std::to_string(count)+" fields)");
    return true;
}

// WriteSaveData (x64 0x144E06510, dl = announce): OnAutoSaveCompleted brings the message of
// BCS_AutoSaveToastSubsystem (0x144E69C40). The match start, a read tip and a challenge save silently.
bool MainGame::autosave(bool announce) {
    if (!saveWrite()) return false;
    if (!announce || !screen) return true;
    if (!saveNotice) {
        Instance* rules=mainRule();
        const Value* cls=rules ? vm->get(rules,"AutoSaveToastClass") : nullptr;
        const int c=cls && cls->kind!=Kind::unknown ? vm->resolve(*cls) : -1;
        if (c<0) { if (vm->trace) vm->trace("save notice: no class"); return true; }
        saveNotice=screen->createWidget(c);
        if (!saveNotice) return true;
    }
    // ShowToast (0x144E6A080): a message still on screen only stays longer.
    if (screen->notice!=saveNotice) { screen->showNotice(*saveNotice); saveNoticeState=0; }
    auto animation=[this](const char* n) { const Value* v=vm->get(saveNotice,n); return v ? v->object : -1; };
    if (saveNoticeState!=1) {
        screen->stop(*saveNotice,animation("Out"));
        screen->play(*saveNotice,animation("In"),0,1,0,1);
        saveNoticeState=1;
    }
    const Value* seconds=vm->get(saveNotice,"DisplaySeconds");
    saveNoticeTime=seconds && seconds->kind!=Kind::unknown ? number(*seconds) : 2.5;
    return true;
}
void MainGame::tickSaveNotice(double dt) {
    if (!saveNotice || !saveNoticeState || !screen) return;
    if (screen->notice!=saveNotice) { saveNoticeState=0; return; }
    if ((saveNoticeTime-=dt)>0) return;
    if (saveNoticeState==1) {                           // 0x144E69EB0
        auto animation=[this](const char* n) { const Value* v=vm->get(saveNotice,n); return v ? v->object : -1; };
        screen->stop(*saveNotice,animation("In"));
        screen->play(*saveNotice,animation("Out"),0,1,0,1);
        saveNoticeState=2;
        saveNoticeTime=0.3;                             // the length of Out: 18000 ticks of 60000
        return;
    }
    screen->hideNotice();
    saveNoticeState=0;
}

void MainGame::attachSave() {
    Machine& m=*vm;
    m.tickers.push_back([this](double dt) { tickSaveNotice(dt); });
    if (chobi) chobi->saveGame=[this] { autosave(); };
    m.natives["BCS_PlayerProgressSubsystem.AsyncSaveData"]=[this](Call& c) {
        c.result=makeBool(autosave());
    };
    m.natives["BCS_PlayerProgressSubsystem.DoesSaveDataExist"]=[this](Call& c) {
        const std::string path=saveFile(false);         // the normal slot whichever is played (0x144E09B70)
        bool exists=false;
        if (!path.empty()) {
            SavedFields fields;
            std::string error;
            exists=readSaveText(path,fields,error);
            if (exists) saveReport();
            if (vm->trace) vm->trace("save exists "+path+" "+(exists ? "true" : "false"));
        }
        c.result=makeBool(exists);
    };
    m.natives["BCS_PlayerProgressSubsystem.DeleteSaveData"]=[this](Call& c) {
        if (saveBusy) { c.result=makeBool(false); return; }
        // Both slots go (0x144E09660); the normal one becomes the current.
        challengeSlot=false;
        if (saveExists(true)) std::remove(saveFile(true).c_str());
        const std::string path=saveFile();
        bool existed=false;
        if (!path.empty()) {
            std::remove((path+".tmp").c_str());
            if (fileExists(path)) {
                existed=true;
                if (std::remove(path.c_str())!=0) {
                    if (vm->trace) vm->trace("save delete failed "+path);
                    c.result=makeBool(false);
                    return;
                }
            }
        }
        saveClear();
        if (!path.empty() && vm->trace) vm->trace("save deleted "+path+(existed ? "" : " (missing)"));
        c.result=makeBool(existed);
    };
    // x64 0x144E09400: only when no save data is in memory; creates the initial progress (the level
    // row of CurrentPlayerLevel) and writes SaveData in memory (0x144E06580 with bSave=false), no file.
    m.natives["BCS_PlayerProgressSubsystem.RequestCreateInitialSaveData"]=[this](Call&) {
        if (saveLoaded || saveInitial) return;
        Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        Value unused;
        invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetLP",{},unused);
        invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetCoin",{},unused);
        invokeNative(*vm,p,"BCS_PlayerProgressSubsystem.GetUnlockedDrinks",{},unused);
        saveInitial=true;
        saveTime=nowTicks();
        if (vm->trace) vm->trace("initial save data created");
    };
    // x64 0x144E0E370: normal slot is already active; refuse while saving; load the normal slot
    // if it is not in memory and report whether continuing is possible.
    m.natives["BCS_PlayerProgressSubsystem.PrepareNormalContinueFromTitle"]=[this](Call& c) {
        if (saveBusy) { c.result=makeBool(false); return; }
        const std::string path=saveFile();
        bool ok=false;
        if (!path.empty()) {
            ok=saveLoaded;
            if (!ok && fileExists(path)) ok=saveLoad();
        }
        if (ok) {
            saveReport();
            soulRecomputePassives();               // ReadFromSaveData recomputes the soul passives
        }
        if (vm->trace) vm->trace(std::string("prepare normal continue ")+(ok ? "ok" : "failed"));
        c.result=makeBool(ok);
    };
    // x64 0x144E0B0A0: SaveData->LastSavedTime (FDateTime ticks), 0 without a save.
    m.natives["BCS_PlayerProgressSubsystem.GetLastSavedTime"]=[this](Call& c) {
        Value v;
        v.kind=Kind::structure;
        v.type="DateTime";
        Value ticks=makeInt(0);
        ticks.kind=Kind::int64;
        ticks.i=(saveLoaded || saveInitial) ? saveTime : 0;
        ticks.name="Ticks";
        v.items.push_back(std::move(ticks));
        c.result=std::move(v);
    };
    m.natives["BCS_PlayerProgressSubsystem.IsLoading"]=[](Call& c) { c.result=makeBool(false); };
    m.natives["BCS_PlayerProgressSubsystem.IsSaving"]=[](Call& c) { c.result=makeBool(false); };

    // ResetRunState of BCS_SoulSubsystem (0x144E34520) also clears the soul lists on a new game;
    // attachKeys wraps this native afterwards to clear the key item lists.
    auto reset=m.natives.find("BCS_PlayerProgressSubsystem.ResetProgressForNewGame");
    if (reset!=m.natives.end()) {
        Native previous=reset->second;
        m.natives["BCS_PlayerProgressSubsystem.ResetProgressForNewGame"]=[this,previous](Call& c) {
            previous(c);
            if (Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"))) {
                for (const char* n:{"AcquiredSoulCounts","PendingNextRoundSoulIDs","RecentAcquiredSoulIDs",
                                    "SearchAssignments","LastAcquireTrickChanges"})
                    soul->values.erase(n);
                soulRecomputePassives();
            }
        };
    }

    const std::string path=saveFile();
    if (!path.empty() && fileExists(path)) saveLoad();
}
}
