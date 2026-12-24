#pragma once
// Sampling profiler of the calling thread for the PC tools (R078): a helper thread suspends
// it about every millisecond, unwinds the stack and counts functions. Reports self and
// inclusive shares; samples whose stack contains one of the `skip` substrings are dropped
// (Media Foundation decoding has no counterpart on the console's main thread).
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib,"dbghelp.lib")
#pragma comment(lib,"winmm.lib")

namespace pvtest {
class Sampler {
public:
    std::atomic<bool> enabled{false};
    void start() {
        DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),&target,0,FALSE,DUPLICATE_SAME_ACCESS);
        timeBeginPeriod(1);
        stacks.reserve(1u<<20);
        worker=std::thread([this] { loop(); });
    }
    void stop(const std::string& path,const std::vector<std::string>& skip) {
        if (!worker.joinable()) return;
        quit=true;
        worker.join();
        timeEndPeriod(1);
        report(path,skip);
    }
private:
    static constexpr int kDepth=96;
    HANDLE target=nullptr;
    std::thread worker;
    std::atomic<bool> quit{false};
    std::vector<DWORD64> stacks;            // 0-terminated runs, innermost first
    void loop() {
        DWORD64 pcs[kDepth];
        while (!quit) {
            if (!enabled) { Sleep(1); continue; }
            LARGE_INTEGER f,a,b;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            do { YieldProcessor(); QueryPerformanceCounter(&b); } while ((b.QuadPart-a.QuadPart)*4000<f.QuadPart);   // 0.25 ms
            if (SuspendThread(target)==DWORD(-1)) continue;
            // No allocation while the target may hold the heap lock.
            CONTEXT c{};
            c.ContextFlags=CONTEXT_CONTROL|CONTEXT_INTEGER;
            int n=0;
            if (GetThreadContext(target,&c)) {
                while (n<kDepth && c.Rip) {
                    pcs[n++]=c.Rip;
                    DWORD64 base=0;
                    PRUNTIME_FUNCTION fn=RtlLookupFunctionEntry(c.Rip,&base,nullptr);
                    if (!fn) {
                        c.Rip=*reinterpret_cast<DWORD64*>(c.Rsp);
                        c.Rsp+=8;
                        continue;
                    }
                    void* handler=nullptr;
                    DWORD64 frame=0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER,base,c.Rip,fn,&c,&handler,&frame,nullptr);
                }
            }
            ResumeThread(target);
            if (!n || stacks.size()+std::size_t(n)+1>stacks.capacity()) continue;
            stacks.insert(stacks.end(),pcs,pcs+n);
            stacks.push_back(0);
        }
    }
    static void shorten(std::string& n) {
        const std::pair<const char*,const char*> subs[]={
            {"std::basic_string<char,std::char_traits<char>,std::allocator<char> >","string"},
            {"`anonymous namespace'::",""},{"std::",""}};
        for (auto& [from,to]:subs)
            for (std::size_t at;(at=n.find(from))!=std::string::npos;) n.replace(at,std::strlen(from),to);
        if (n.size()>110) n=n.substr(0,70)+"..."+n.substr(n.size()-37);
    }
    void report(const std::string& path,const std::vector<std::string>& skip) {
        const HANDLE process=GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME|SYMOPT_DEFERRED_LOADS|SYMOPT_LOAD_LINES);
        SymInitialize(process,nullptr,TRUE);
        std::map<DWORD64,std::string> names;
        auto nameOf=[&](DWORD64 pc)->const std::string& {
            auto it=names.find(pc);
            if (it!=names.end()) return it->second;
            char raw[sizeof(SYMBOL_INFO)+512]{};
            auto* s=reinterpret_cast<SYMBOL_INFO*>(raw);
            s->SizeOfStruct=sizeof(SYMBOL_INFO);
            s->MaxNameLen=511;
            DWORD64 off=0;
            std::string n=SymFromAddr(process,pc,&off,s) ? std::string(s->Name) : std::string("?");
            shorten(n);
            return names.emplace(pc,std::move(n)).first->second;
        };
        std::map<std::string,int> self,total;
        std::map<std::string,std::map<std::string,int>> callers;
        int kept=0,dropped=0;
        for (std::size_t i=0;i<stacks.size();) {
            std::vector<std::string> frames;
            for (;i<stacks.size() && stacks[i];++i) frames.push_back(nameOf(stacks[i]-(frames.empty() ? 0 : 1)));
            ++i;
            bool drop=false;
            for (auto& f:frames) for (auto& s:skip) if (f.find(s)!=std::string::npos) drop=true;
            if (drop || frames.empty()) { ++dropped; continue; }
            ++kept;
            ++self[frames[0]];
            std::set<std::string> seen(frames.begin(),frames.end());
            for (auto& f:seen) ++total[f];
            for (std::size_t k=1;k<frames.size();++k)
                if (frames[k]!=frames[0]) { ++callers[frames[0]][frames[k]]; break; }
        }
        std::FILE* out=std::fopen(path.c_str(),"w");
        if (!out) return;
        std::fprintf(out,"samples %d dropped %d\n",kept,dropped);
        auto sorted=[](const std::map<std::string,int>& m) {
            std::vector<std::pair<int,std::string>> v;
            for (auto& [n,c]:m) v.push_back({c,n});
            std::sort(v.rbegin(),v.rend());
            return v;
        };
        const double all=kept ? kept : 1;
        std::fprintf(out,"\n== self ==\n");
        int line=0;
        for (auto& [c,n]:sorted(self)) {
            if (++line>60) break;
            std::fprintf(out,"%5.1f%% %6d  %s",100.0*c/all,c,n.c_str());
            int k=0;
            for (auto& [cc,cn]:sorted(callers[n])) { if (++k>3) break; std::fprintf(out,"  <- %s %d",cn.c_str(),cc); }
            std::fprintf(out,"\n");
        }
        std::fprintf(out,"\n== inclusive ==\n");
        line=0;
        for (auto& [c,n]:sorted(total)) { if (++line>130) break; std::fprintf(out,"%5.1f%% %6d  %s\n",100.0*c/all,c,n.c_str()); }
        std::fclose(out);
    }
};
}
#endif
