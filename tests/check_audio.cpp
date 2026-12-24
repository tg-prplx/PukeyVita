// check_audio <audio dir> <path> [--wav out.wav] [--mix sec]
// check_audio <audio dir> --bgm-layers
// check_audio <audio dir> --volumes [--asset <path>]
// check_audio <audio dir> --cue <package SoundCue> [--int name=v] [--float name=v]
//          [--paks <Paks dir>] [--schema <schema.txt>]
// Headless audio check (R038/R039): decodes a manifest asset, exercises the mixer's two BGM
// layers (priority Event over Base, requester checks, return to Base, same-sound update),
// checks Master/category volume scaling (Master 0.5 = -6 dB) and evaluates SoundCue nodes
// (SoundNodeSwitch/Random/Modulator/Mixer/Concatenator/Looping/Delay) through the Paks objects.
#include "core/audio.hpp"
#include "core/mount.hpp"
#include "core/vm.hpp"
#include <chrono>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

void writeWav(const std::string& path, const std::int16_t* pcm, std::size_t frames, int channels,
              int rate) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    const std::uint32_t dataBytes = std::uint32_t(frames * std::size_t(channels) * 2);
    const std::uint32_t riffSize = 36 + dataBytes;
    const std::uint32_t fmtSize = 16;
    const std::uint16_t format = 1, ch = std::uint16_t(channels), bits = 16;
    const std::uint32_t r = std::uint32_t(rate), byteRate = r * ch * 2;
    const std::uint16_t align = std::uint16_t(ch * 2);
    auto w32 = [&](std::uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto w16 = [&](std::uint16_t v) { std::fwrite(&v, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f);
    w32(riffSize);
    std::fwrite("WAVEfmt ", 1, 8, f);
    w32(fmtSize);
    w16(format);
    w16(ch);
    w32(r);
    w32(byteRate);
    w16(align);
    w16(bits);
    std::fwrite("data", 1, 4, f);
    w32(dataBytes);
    if (dataBytes) std::fwrite(pcm, 1, dataBytes, f);
    std::fclose(f);
}

void stats(const std::vector<std::int16_t>& pcm, double& peak, double& rms) {
    int peakAbs = 0;
    double sum = 0.0;
    for (std::int16_t s : pcm) {
        const int a = s < 0 ? -int(s) : int(s);
        if (a > peakAbs) peakAbs = a;
        sum += double(s) * double(s);
    }
    peak = double(peakAbs);
    rms = pcm.empty() ? 0.0 : std::sqrt(sum / double(pcm.size()));
}

double db(double v) { return v > 0.0 ? 20.0 * std::log10(v / 32768.0) : -200.0; }

double mixDb(pv::audio::Mixer& m, const std::shared_ptr<pv::audio::Decoded>& data,
             pv::audio::Category cat, double seconds) {
    m.play(data, cat, 1.0f, true, 0.0, {}, {});
    const int frames = int(std::llround(seconds * pv::audio::kRate));
    std::vector<float> mix(960 * 2);
    double sum = 0.0;
    int count = 0;
    for (int done = 0; done < frames;) {
        const int chunk = std::min(960, frames - done);
        m.mix(mix.data(), chunk);
        for (int i = 0; i < chunk * 2; ++i) {
            const double v = double(mix[std::size_t(i)]) * 32768.0;
            sum += v * v;
            ++count;
        }
        done += chunk;
    }
    m.stopAll(0.0);
    m.mix(mix.data(), 960);  // flush stopped voices
    if (count == 0) return -200.0;
    const double rms = std::sqrt(sum / double(count));
    return rms > 0.0 ? 20.0 * std::log10(rms / 32768.0) : -200.0;
}

std::vector<std::string> manifestBgmKeys(const std::string& dir) {
    std::vector<std::string> keys;
    const std::string file =
        dir + (dir.empty() || dir.back() == '/' || dir.back() == '\\' ? "" : "/") + "manifest.tsv";
    std::ifstream f(file);
    std::string line;
    bool first = true;
    while (std::getline(f, line)) {
        if (first) { first = false; continue; }
        if (line.empty() || line[0] == '#') continue;
        const auto tab = line.find('\t');
        std::string key = line.substr(0, tab);
        if (key.find("Audio/BGM/") != std::string::npos) keys.push_back(key);
    }
    auto has = [&](const char* key) { return std::find(keys.begin(), keys.end(), key) != keys.end(); };
    const char* preferred[] = {"Bacchus/Audio/BGM/bgm010", "Bacchus/Audio/BGM/bgm020-1",
                               "Bacchus/Audio/BGM/bgm020-2"};
    for (const char* p : preferred)
        if (has(p)) {
            keys.erase(std::remove(keys.begin(), keys.end(), p), keys.end());
            keys.insert(keys.begin(), p);
        }
    return keys;
}

bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) <= eps; }

int bgmLayers(pv::audio::Mixer& m, const std::string& dir) {
    auto keys = manifestBgmKeys(dir);
    if (keys.size() < 3) {
        std::printf("bgm-layers FAIL: need 3 BGM assets in manifest, found %zu\n", keys.size());
        return 1;
    }
    const std::string base = keys[0], ev1 = keys[1], ev2 = keys[2];
    bool ok = true;
    auto check = [&](bool cond, const char* what) {
        std::printf("bgm-layers %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond) ok = false;
    };
    auto countVoices = [&](int layer, bool stopping) {
        int n = 0;
        for (const auto& v : m.voices())
            if (v.category == pv::audio::Category::BGM && v.layer == layer && v.stopping == stopping) ++n;
        return n;
    };
    m.clear();
    m.setUserVolumes(100, 100, 100, 100);
    m.setBgmVolume(1.0f, 0.0);
    m.setBgm(0, base, 0.0f, 0.0f, false, 1.0f, "base");
    check(m.layerBgm(0) == base, "Base layer set");
    check(m.layerBgm(1).empty(), "Event layer empty");
    check(m.currentBgm() == base, "CurrentBGM = Base");
    check(m.isBgmPlaying(), "IsBGMPlaying true after SetBGM");
    check(countVoices(0, false) == 1, "one active BGM voice on layer 0");
    std::vector<float> mix(960 * 2);
    m.mix(mix.data(), 960);
    std::size_t posBefore = 0;
    for (const auto& v : m.voices())
        if (v.category == pv::audio::Category::BGM && !v.stopping) posBefore = v.pos;
    check(posBefore > 0, "Base voice advanced");
    m.setBgm(0, base, 0.0f, 0.0f, false, 0.5f, "base");
    check(countVoices(0, false) == 1, "same Sound on SetBGM does not restart");
    bool volOk = false, posOk = false;
    for (const auto& v : m.voices())
        if (v.category == pv::audio::Category::BGM && !v.stopping) {
            volOk = near(v.volume, 0.5, 1e-5);
            posOk = v.pos == posBefore;
        }
    check(volOk, "same Sound updates VolumeMultiplier");
    check(posOk, "same Sound keeps playback position");

    // Event layer overrides Base and fades the Base out.
    m.setBgm(1, ev1, 0.0f, 0.05f, false, 1.0f, "ev");
    check(m.layerBgm(0) == base && m.layerBgm(1) == ev1, "both layers stored");
    check(m.currentBgm() == ev1, "Event layer has priority over Base");
    check(countVoices(1, false) == 1, "Event voice active");
    check(countVoices(0, true) == 1, "Base voice fades out");
    m.clearBgm(1, 0.0, "other");
    check(m.layerBgm(1) == ev1 && m.currentBgm() == ev1, "ClearBGM wrong requester ignored");
    m.clearBgm(1, 0.05, "ev");
    check(m.layerBgm(1).empty(), "ClearBGM matching requester clears Event");
    check(m.currentBgm() == base, "ClearBGM Event returns to Base");
    for (int k = 0; k < 8; ++k) m.mix(mix.data(), 960);
    check(countVoices(0, false) == 1, "Base restarted after ClearBGM Event");
    check(countVoices(1, false) == 0, "Event voice gone after ClearBGM");

    // Clearing Base while Event is effective must not change the current sound.
    m.clearBgm(0, 0.0, "wrong");
    check(m.layerBgm(0) == base, "ClearBGM Base wrong requester ignored");
    m.setBgm(1, ev2, 0.0f, 0.0f, false, 1.0f, "ev2");
    check(m.currentBgm() == ev2, "second Event replaces first");
    m.clearBgm(0, 0.0, "");
    check(m.layerBgm(0).empty() && m.layerBgm(1) == ev2, "Base cleared under Event");
    check(m.currentBgm() == ev2, "Event stays current after Base clear");
    m.clearBgm(1, 0.0, "ev2");
    check(m.layerBgm(1).empty(), "Event cleared");
    check(m.currentBgm().empty(), "no Base and no Event -> CurrentBGM empty");
    m.mix(mix.data(), 960);
    check(!m.isBgmPlaying(), "IsBGMPlaying false after both layers cleared");

    // Chobi wrappers operate on the Event layer.
    m.setBgm(0, base, 0.0f, 0.0f, false, 1.0f, "base");
    m.playBgm(ev1, 0.0f, 0.0f, 1.0f);
    check(m.layerBgm(1) == ev1 && m.currentBgm() == ev1, "playBgm maps to Event layer");
    m.stopBgm(0.0);
    check(m.layerBgm(1).empty() && m.currentBgm() == base, "stopBgm clears Event");
    m.clear();
    std::printf("bgm-layers %s (base %s, event %s/%s)\n", ok ? "PASS" : "FAIL", base.c_str(),
                ev1.c_str(), ev2.c_str());
    return ok ? 0 : 1;
}

int volumesCheck(pv::audio::Mixer& m, const std::string& dir, const std::string& asset) {
    (void)dir;
    std::string key = asset.empty() ? std::string("Bacchus/Audio/SE/ClickButton") : asset;
    if (!m.entry(key)) {
        std::printf("volumes FAIL: asset %s not in manifest\n", key.c_str());
        return 1;
    }
    pv::audio::Decoded dec;
    if (!m.decodeAsset(key, dec)) {
        std::printf("volumes FAIL: decode %s\n", key.c_str());
        return 1;
    }
    auto data = std::make_shared<pv::audio::Decoded>(dec);
    bool ok = true;
    auto check = [&](bool cond, const char* what) {
        std::printf("volumes %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond) ok = false;
    };
    auto run = [&](int master, int bgm, int se, int voice, pv::audio::Category cat) {
        m.clear();
        m.setUserVolumes(master, bgm, se, voice);
        m.setBgmVolume(1.0f, 0.0f);
        return mixDb(m, data, cat, 0.12);
    };
    const double baseSe = run(100, 100, 100, 100, pv::audio::Category::SE);
    const double halfMaster = run(50, 100, 100, 100, pv::audio::Category::SE);
    const double deltaMaster = halfMaster - baseSe;
    std::printf("volumes master 1.0 %.2f dB, master 0.5 %.2f dB, delta %.3f dB\n", baseSe,
                halfMaster, deltaMaster);
    check(baseSe > -80.0, "SE audible at default 100/100");
    check(near(deltaMaster, -6.0206, 0.05), "Master 0.5 = -6 dB");
    const double halfSe = run(100, 100, 50, 100, pv::audio::Category::SE);
    check(near(halfSe - baseSe, -6.0206, 0.05), "SE 50 = -6 dB");
    const double halfBgm = run(100, 50, 100, 100, pv::audio::Category::BGM);
    const double fullBgm = run(100, 100, 100, 100, pv::audio::Category::BGM);
    check(near(halfBgm - fullBgm, -6.0206, 0.05), "BGM 50 = -6 dB");
    const double halfVoice = run(100, 100, 100, 50, pv::audio::Category::Voice);
    const double fullVoice = run(100, 100, 100, 100, pv::audio::Category::Voice);
    check(near(halfVoice - fullVoice, -6.0206, 0.05), "Voice 50 = -6 dB");
    const double meHalf = run(100, 100, 50, 100, pv::audio::Category::ME);
    const double meFull = run(100, 100, 100, 100, pv::audio::Category::ME);
    check(near(meHalf - meFull, -6.0206, 0.05), "ME follows SE 50 = -6 dB");
    const double muted = run(0, 100, 100, 100, pv::audio::Category::SE);
    check(muted <= -199.0, "Master 0 = silence");
    m.clear();
    std::printf("volumes %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int battleCheck(int gameLevel, int alcohol, int challenge, const std::string& paksArg,
                const std::string& schemaArg) {
    std::string paks = paksArg;
    if (paks.empty()) if (const char* e = std::getenv("PV_PAKS"); e && e[0]) paks = e;
    if (paks.empty())
        paks = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\PUKEY_GODDESS_SHOT_TRICK\\"
               "PUKEY_GODDESS_SHOT_TRICK\\Content\\Paks";
    std::string schema = schemaArg.empty() ? std::string("build/schema.txt") : schemaArg;
    bool haveSchema = false;
    if (std::FILE* sf = std::fopen(schema.c_str(), "rb")) { haveSchema = true; std::fclose(sf); }
    static pv::io::Mount mount;
    mount.begin(paks.c_str(), haveSchema ? schema.c_str() : nullptr);
    while (mount.step()) {}
    if (mount.report().phase != pv::io::Phase::mounted || !mount.objects()) {
        std::printf("battle FAIL: mount %s\n", paks.c_str());
        return 1;
    }
    pv::vm::Machine vm(mount);
    vm.require("/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule");
    pv::io::Instance* progress = vm.wrap(std::string("BCS_PlayerProgressSubsystem"));
    progress->values["CurrentGameLevel"] = pv::vm::makeInt(gameLevel);
    int storedChallenge = 0;
    if (challenge > 0) {
        const bool accepted = pv::audio::setChallengeBgmLevel(vm, challenge);
        storedChallenge = pv::audio::challengeBgmLevel(vm);
        std::printf("battle setChallengeBgmLevel(%d) at level %d -> %s, GetChallengeBGMGameLevel=%d\n",
                    challenge, gameLevel, accepted ? "accepted" : "rejected", storedChallenge);
    }
    pv::io::Instance* sub = vm.wrap(std::string("BCS_MainGameSubsystem"));
    pv::io::Instance* player = vm.wrap(std::string("PlayerFake"));
    pv::io::Instance* status = vm.wrap(std::string("StatusFake"));
    status->values["AlcoholCurrent"] = pv::vm::makeInt(alcohol);
    player->values["DrinkerStatus"] = pv::vm::makeObject(status);
    sub->values["Player"] = pv::vm::makeObject(player);
    std::string path;
    int levelUsed = 0, alcoholUsed = 0;
    if (!pv::audio::selectBattleBgm(vm, path, &levelUsed, &alcoholUsed)) {
        std::printf("battle FAIL: no BattleBGMByAlcohol for level %d alcohol %d\n", gameLevel, alcohol);
        return 1;
    }
    std::printf("battle level %d alcohol %d challenge %d -> %s (levelUsed %d)\n", gameLevel,
                alcohol, storedChallenge, path.c_str(), levelUsed);
    return 0;
}

int cueCheck(const std::string& dir, const std::string& cueArg, const std::vector<std::pair<std::string, int>>& ints,
             const std::vector<std::pair<std::string, float>>& floats, const std::string& paksArg,
             const std::string& schemaArg) {
    std::string paks = paksArg;
    if (paks.empty()) {
        if (const char* e = std::getenv("PV_PAKS"); e && e[0]) paks = e;
    }
    if (paks.empty())
        paks = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\PUKEY_GODDESS_SHOT_TRICK\\"
               "PUKEY_GODDESS_SHOT_TRICK\\Content\\Paks";
    std::string schema = schemaArg.empty() ? std::string("build/schema.txt") : schemaArg;
    bool haveSchema = false;
    if (std::FILE* f = std::fopen(schema.c_str(), "rb")) { haveSchema = true; std::fclose(f); }
    static pv::io::Mount mount;
    mount.begin(paks.c_str(), haveSchema ? schema.c_str() : nullptr);
    while (mount.step()) {}
    if (mount.report().phase != pv::io::Phase::mounted || !mount.objects()) {
        std::printf("cue FAIL: mount %s (phase %d)\n", paks.c_str(), int(mount.report().phase));
        return 1;
    }
    pv::vm::Machine vm(mount);
    std::string pkg = cueArg;
    const auto dot = pkg.rfind('.');
    if (dot != std::string::npos && dot > pkg.rfind('/')) pkg.erase(dot);
    const auto slash = pkg.rfind('/');
    const std::string leaf = slash == std::string::npos ? pkg : pkg.substr(slash + 1);
    if (!vm.require(pkg)) {
        std::printf("cue FAIL: require %s\n", pkg.c_str());
        return 1;
    }
    int obj = vm.objects.find(pkg, leaf);
    if (obj < 0) {
        std::printf("cue FAIL: object %s not found in %s\n", leaf.c_str(), pkg.c_str());
        return 1;
    }
    pv::audio::CueParams params;
    for (const auto& kv : ints) params.ints[kv.first] = kv.second;
    for (const auto& kv : floats) params.floats[kv.first] = kv.second;
    pv::audio::CueSelection sel;
    std::string why;
    if (!pv::audio::cueSelect(vm, obj, &params, sel, why)) {
        std::printf("cue %s -> no SoundWave selected (%s)\n", pkg.c_str(), why.c_str());
        return 1;
    }
    auto& m = pv::audio::mixer();
    m.setDir(dir);
    const bool inManifest = m.entry(sel.asset) != nullptr;
    std::printf("cue %s -> asset %s volume %.3f loop %d delay %.3f manifest %s\n", pkg.c_str(),
                sel.asset.c_str(), sel.volume, int(sel.loop), sel.delay,
                inManifest ? "present" : "absent");
    return 0;
}

// R085: a short sound decoded by the loader thread: the same samples as the direct way, a stop by
// name and by owner that comes before they are ready, and the second play from the cache.
int laterCheck(pv::audio::Mixer& m, const std::string& asset) {
#ifdef _WIN32
    _putenv_s("PV_TEXAHEAD", "1");
#else
    setenv("PV_TEXAHEAD", "1", 1);
#endif
    std::vector<float> block(960 * 2);
    // Everything mixed from the first sound on, until the voices are gone.
    auto listen = [&](int& waited) {
        std::vector<float> out;
        waited = 0;
        for (int k = 0; k < 20000; ++k) {
            m.collect();
            if (!m.activeVoices()) break;
            bool pending = false;
            for (const auto& v : m.voices()) pending = pending || v.pending;
            m.mix(block.data(), 960);
            if (pending) {
                ++waited;
                for (float v : block) if (v != 0.0f) { std::puts("later FAIL: a pending voice is heard"); return out; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            out.insert(out.end(), block.begin(), block.end());
        }
        return out;
    };
    const auto se = pv::audio::Category::SE;
    int waited = 0, again = 0, unused = 0;
    m.playAsset(asset, se, 1.0f, false, 0.0, "one", "me");
    const bool pended = m.voices().size() == 1 && m.voices()[0].pending;
    m.stopNamed("one", 0.0);
    const bool stopped = listen(unused).empty() && m.activeVoices() == 0;
    m.playAsset(asset, se, 1.0f, false, 0.0, "one", "me");
    m.playAsset(asset, se, 1.0f, false, 0.0, "one", "me");      // the same record starts over: one voice
    m.stopOwner("someone else", 0.0);
    const auto first = listen(waited);
    m.playAsset(asset, se, 1.0f, false, 0.0, "one", "me");
    const auto second = listen(again);
    pv::audio::Decoded direct;
    const bool ok = m.decodeAsset(asset, direct);
    std::vector<float> want;
    m.play(std::make_shared<pv::audio::Decoded>(direct), se, 1.0f, false, 0.0, {}, {});
    want = listen(unused);
    const bool same = ok && !want.empty() && first == want && second == want;
    std::printf("later: pending %d, stopped while pending %d, blocks waited %d, from the cache %d, same samples %d (%zu)\n",
                int(pended), int(stopped), waited, int(again == 0), int(same), want.size() / 2);
    const bool pass = pended && stopped && again == 0 && same;
    std::printf("later: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    // Headless check: never open an audio device from the test tool.
#ifdef _WIN32
    _putenv_s("PV_AUDIO_OFF", "1");
#else
    setenv("PV_AUDIO_OFF", "1", 1);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::puts("usage: check_audio <audio dir> <path> [--wav out.wav] [--mix sec]\n"
                  "       check_audio <audio dir> --bgm-layers\n"
                  "       check_audio <audio dir> --volumes [--asset <path>]\n"
                  "       check_audio <audio dir> --cue <SoundCue package> [--int name=v] [--float name=v]\n"
                  "                  [--paks <Paks dir>] [--schema <schema.txt>]\n"
                  "       check_audio <audio dir> --battle-bgm <gameLevel> <alcohol> [--challenge <n>]\n"
                  "                  [--paks <Paks dir>] [--schema <schema.txt>]");
        return 0;
    }
    const std::string dir = argv[1];
    std::string asset;
    std::string wavOut;
    double mixSeconds = 0.0;
    bool layerMode = false, volumesMode = false, battleMode = false, laterMode = false;
    int battleLevel = 1, battleAlcohol = 0, battleChallenge = 0;
    std::string cuePkg;
    std::vector<std::pair<std::string, int>> cueInts;
    std::vector<std::pair<std::string, float>> cueFloats;
    std::string paksArg, schemaArg;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--wav") == 0 && i + 1 < argc) wavOut = argv[++i];
        else if (std::strcmp(argv[i], "--mix") == 0 && i + 1 < argc) mixSeconds = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--bgm-layers") == 0) layerMode = true;
        else if (std::strcmp(argv[i], "--volumes") == 0) volumesMode = true;
        else if (std::strcmp(argv[i], "--later") == 0) laterMode = true;
        else if (std::strcmp(argv[i], "--cue") == 0 && i + 1 < argc) cuePkg = argv[++i];
        else if (std::strcmp(argv[i], "--battle-bgm") == 0 && i + 2 < argc) {
            battleMode = true;
            battleLevel = std::atoi(argv[++i]);
            battleAlcohol = std::atoi(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--challenge") == 0 && i + 1 < argc) battleChallenge = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--asset") == 0 && i + 1 < argc) asset = argv[++i];
        else if (std::strcmp(argv[i], "--paks") == 0 && i + 1 < argc) paksArg = argv[++i];
        else if (std::strcmp(argv[i], "--schema") == 0 && i + 1 < argc) schemaArg = argv[++i];
        else if (std::strcmp(argv[i], "--int") == 0 && i + 1 < argc) {
            std::string kv = argv[++i];
            const auto eq = kv.find('=');
            if (eq != std::string::npos) cueInts.push_back({kv.substr(0, eq), std::atoi(kv.c_str() + eq + 1)});
        } else if (std::strcmp(argv[i], "--float") == 0 && i + 1 < argc) {
            std::string kv = argv[++i];
            const auto eq = kv.find('=');
            if (eq != std::string::npos) cueFloats.push_back({kv.substr(0, eq), float(std::atof(kv.c_str() + eq + 1))});
        } else if (argv[i][0] != '-' && asset.empty()) asset = argv[i];
    }
    auto& m = pv::audio::mixer();
    m.setDir(dir);
    if (layerMode) return bgmLayers(m, dir);
    if (volumesMode) return volumesCheck(m, dir, asset);
    if (battleMode) return battleCheck(battleLevel, battleAlcohol, battleChallenge, paksArg, schemaArg);
    if (!cuePkg.empty()) return cueCheck(dir, cuePkg, cueInts, cueFloats, paksArg, schemaArg);
    if (asset.empty()) {
        std::puts("usage: check_audio <audio dir> <path> [--wav out.wav] [--mix sec] [--later]");
        return 1;
    }
    if (laterMode) return laterCheck(m, asset);
    const pv::audio::ManifestEntry* entry = m.entry(asset);
    if (!entry) {
        std::printf("missing %s\n", pv::audio::assetKey(asset).c_str());
        return 1;
    }
    std::printf("asset %s file %s manifest channels %d samples %llu delay %d\n", entry->path.c_str(),
                entry->file.c_str(), entry->channels,
                static_cast<unsigned long long>(entry->samples), entry->delay);
    pv::audio::Decoded dec;
    if (!m.decodeAsset(asset, dec)) {
        std::printf("decode failed %s\n", entry->path.c_str());
        return 1;
    }
    double peak = 0.0, rms = 0.0;
    stats(dec.pcm, peak, rms);
    std::printf("decoded channels %d samples %zu peak %.0f (%.2f dB) rms %.1f (%.2f dB)\n", dec.channels,
                dec.frames(), peak, db(peak), rms, db(rms));
    if (dec.frames() != entry->samples)
        std::printf("WARN sample count %zu != manifest %llu\n", dec.frames(),
                    static_cast<unsigned long long>(entry->samples));
    if (mixSeconds <= 0.0) {
        if (!wavOut.empty()) {
            writeWav(wavOut, dec.pcm.data(), dec.frames(), dec.channels, pv::audio::kRate);
            std::printf("wrote %s (decoded, %zu frames, %d ch)\n", wavOut.c_str(), dec.frames(), dec.channels);
        }
        return 0;
    }
    m.clear();
    auto data = std::make_shared<pv::audio::Decoded>(dec);
    const pv::audio::Category cat = entry->category;
    m.play(data, cat, 1.0f, cat == pv::audio::Category::BGM, 0.0, {}, {});
    const std::size_t frames = std::size_t(std::llround(mixSeconds * pv::audio::kRate));
    std::vector<float> mix(std::size_t(960) * 2);
    std::vector<std::int16_t> out;
    out.reserve(frames * 2);
    std::size_t done = 0;
    while (done < frames) {
        const int chunk = int(std::min<std::size_t>(960, frames - done));
        m.mix(mix.data(), chunk);
        for (int i = 0; i < chunk * 2; ++i) {
            float v = mix[std::size_t(i)] * 32767.0f;
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            out.push_back(std::int16_t(std::lrint(v)));
        }
        done += std::size_t(chunk);
    }
    double mp = 0.0, mr = 0.0;
    stats(out, mp, mr);
    std::printf("mix %.3f s frames %zu peak %.0f (%.2f dB) rms %.1f (%.2f dB)\n", mixSeconds, frames, mp,
                db(mp), mr, db(mr));
    if (!wavOut.empty()) {
        writeWav(wavOut, out.data(), frames, 2, pv::audio::kRate);
        std::printf("wrote %s (mix, %zu frames, 2 ch)\n", wavOut.c_str(), frames);
    }
    return 0;
}
