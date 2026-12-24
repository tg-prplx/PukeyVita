#include "core/player.hpp"
#include <cstdio>
#include <cstring>

namespace pv {
namespace {
bool label(char* dst, const char* text, std::size_t limit) {
    std::size_t n = 0;
    auto p = reinterpret_cast<const unsigned char*>(text);
    while (*p) {
        if (++n > limit) return false;
        if (*p == 0xd0 && p[1] >= 0x90 && p[1] <= 0xaf) p += 2;
        else if (*p == ' ' || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) ++p;
        else return false;
    }
    if (!n) return false;
    std::memcpy(dst,text,std::strlen(text)+1);
    return true;
}
}

bool Script::parse(const char* body, std::size_t length) {
    count = 0;
    if (!body || length < 6 || length > 4096 || std::memchr(body,0,length)) return false;
    char copy[4097];
    std::memcpy(copy,body,length);
    copy[length] = 0;
    int parsed = 0;
    char* line = copy;
    bool header = true;
    while (*line) {
        char* next = std::strchr(line,'\n');
        if (next) *next++ = 0;
        else next = line+std::strlen(line);
        const auto n = std::strlen(line);
        if (n && line[n-1] == '\r') line[n-1] = 0;
        if (header) {
            if (std::strcmp(line,"PV03")) return false;
            header = false;
        } else {
            if (parsed == 10) return false;
            auto& item = nodes[parsed++];
            char* fields[6]{line};
            for (int i=1;i<6;++i) {
                char* split = std::strchr(fields[i-1],'|');
                if (!split) return false;
                *split = 0;
                fields[i] = split+1;
            }
            if (std::strlen(fields[0]) != 1 || fields[0][0]<'0' || fields[0][0]>'3') return false;
            item.art = fields[0][0]-'0';
            if (!label(item.line,fields[1],46)) return false;
            for (int i=0;i<2;++i) {
                if (!label(item.labels[i],fields[2+2*i],28)) return false;
                const char* dest = fields[3+2*i];
                if (std::strlen(dest)!=1) return false;
                if (*dest=='M') item.target[i] = -1;
                else if (*dest>='0' && *dest<='9') item.target[i] = *dest-'0';
                else return false;
            }
        }
        line = next;
    }
    for (int i=0;i<parsed;++i)
        for (int target : nodes[i].target) if (target>=parsed) return false;
    count = parsed;
    return count>0;
}

bool Script::load(const char* path) {
    count = 0;
    if (!path) return false;
    auto* f = std::fopen(path,"rb");
    if (!f) return false;
    char body[4097];
    const auto length = std::fread(body,1,sizeof(body),f);
    const bool valid = !std::ferror(f) && length <= 4096;
    std::fclose(f);
    return valid && parse(body,length);
}

void Player::show(Screen next) {
    screen = next;
    selected = 0;
    node = 0;
    ++revision;
}

void Player::advance(std::uint64_t elapsed, Input input) {
    const bool confirm = input.pause && !last.pause;
    const bool back = input.back && !last.back;
    const bool move = input.dy && input.dy!=last.dy;
    last = input;
    if (screen == Screen::quit) return;
    if (elapsed>250000) {
        ++revision;
        if (screen==Screen::probe) engine.advance(elapsed,{});
        return;
    }
    if (back) {
        if (screen != Screen::menu) show(Screen::menu);
        else { selected = 2; ++revision; }
        return;
    }
    if (screen == Screen::probe) { engine.advance(elapsed,input); return; }
    if (screen == Screen::error) { if (confirm) show(Screen::menu); return; }
    if (move) {
        const int rows = screen == Screen::menu ? 3 : 2;
        selected = (selected+rows+(input.dy>0 ? 1 : -1))%rows;
        ++revision;
    }
    if (!confirm) return;
    if (screen == Screen::menu) {
        if (selected == 0) show(script.count ? Screen::scene : Screen::error);
        else if (selected == 1) {
            show(Screen::probe);
            engine.previous = input;
        } else show(Screen::quit);
    } else {
        const int dest = script.nodes[node].target[selected];
        if (dest < 0) show(Screen::menu);
        else if (dest >= script.count) show(Screen::error);
        else { node = dest; selected = 0; ++revision; }
    }
}
}
