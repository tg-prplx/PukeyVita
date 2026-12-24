#pragma once
// Blueprint bytecode as readable pseudo-code (R023). PC development tool: prints one line per
// statement with its logical address; jumps refer to those addresses. Mirrors Machine::expr.
#include "core/vm.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace pvtest {
using pv::io::Byte;
using pv::io::U;
struct Pseudo {
    const pv::io::Objects& objects;
    const pv::vm::Function& f;
    U p=0;
    bool bad=false;
    static U le(const Byte* q) { return q[0]|(U(q[1])<<8)|(U(q[2])<<16)|(U(q[3])<<24); }
    const Byte* code() const { return f.script.code+p; }
    U u32() { const U v=le(code()); p+=4; return v; }
    std::string name() {
        const U i=u32()&0x3fffffff, n=u32();
        std::string s=i<f.tables->names.size() ? f.tables->names[i] : std::string("?");
        if (n) s+="_"+std::to_string(n-1);
        return s;
    }
    std::string object() {
        const std::int32_t index=std::int32_t(u32());
        const auto& t=*f.tables;
        if (index>0 && U(index)<=t.exports) return objects.all[std::size_t(t.base+index-1)].name;
        if (index<0) {
            const U slot=U(-std::int64_t(index))-1;
            if (slot<t.imports.size()) {
                if (t.imports[slot].object>=0) {
                    const auto& ob=objects.all[std::size_t(t.imports[slot].object)];
                    return (ob.cls=="Function" && ob.outer>=0 ? objects.all[std::size_t(ob.outer)].name+"." : std::string())+ob.name;
                }
                const std::string& s=t.imports[slot].path;
                const auto dot=s.find('.');
                return dot==std::string::npos ? s : s.substr(dot+1);
            }
        }
        return "null";
    }
    std::string path() {
        std::string last;
        for (U k=u32();k;--k) last=name();
        p+=4;
        return last;
    }
    std::string list(Byte end) {
        std::string s;
        while (!bad && p<f.script.bytes && *code()!=end) { if (!s.empty()) s+=", "; s+=expr(); }
        ++p;
        return s;
    }
    std::string expr() {
        if (bad || p>=f.script.bytes) { bad=true; return "<end>"; }
        const Byte op=*code();
        ++p;
        char b[64];
        switch (op) {
        case 0x00: case 0x48: case 0x6c: return path();
        case 0x01: return "self."+path();
        case 0x02: return "default."+path();
        case 0x04: { const std::string v=expr(); return "return "+v; }
        case 0x06: std::snprintf(b,sizeof(b),"goto %u",u32()); return b;
        case 0x07: { const U t=u32(); const std::string c=expr(); return "ifnot ("+c+") goto "+std::to_string(t); }
        case 0x4c: std::snprintf(b,sizeof(b),"push %u",u32()); return b;
        case 0x4d: return "pop";
        case 0x4f: return "popifnot ("+expr()+")";
        case 0x4e: return "goto computed "+expr();
        case 0x53: return "end";
        case 0x09: p+=3; return "assert "+expr();
        case 0x0b: case 0x15: return "nothing";
        case 0x0c: p+=4; return "nothing";
        case 0x0f: { path(); const std::string d=expr(); return d+" = "+expr(); }
        case 0x14: case 0x5f: case 0x60: case 0x44: case 0x43: { const std::string d=expr(); return d+" = "+expr(); }
        case 0x64: { const std::string d=path(); return "frame."+d+" = "+expr(); }
        case 0x1d: return std::to_string(std::int32_t(u32()));
        case 0x1e: { float v; std::memcpy(&v,code(),4); p+=4; std::snprintf(b,sizeof(b),"%gf",double(v)); return b; }
        case 0x37: { double v; std::memcpy(&v,code(),8); p+=8; std::snprintf(b,sizeof(b),"%g",v); return b; }
        case 0x35: case 0x36: { const std::uint64_t lo=u32(); const std::uint64_t hi=u32(); return std::to_string(std::int64_t(lo|(hi<<32))); }
        case 0x24: case 0x2c: return std::to_string(int(f.script.code[p++]));
        case 0x25: return "0";
        case 0x26: return "1";
        case 0x27: return "true";
        case 0x28: return "false";
        case 0x2a: case 0x2d: return "none";
        case 0x17: return "self";
        case 0x5b: return "skip"+std::to_string(u32());
        case 0x1f: { std::string s="\""; while (p<f.script.bytes && *code()) s+=char(f.script.code[p++]); ++p; return s+"\""; }
        case 0x34: { std::string s="L\""; while (p+1<f.script.bytes) { const U u=code()[0]|(U(code()[1])<<8); p+=2; if (!u) break; s+=u<128 ? char(u) : '?'; } return s+"\""; }
        case 0x21: return "'"+name()+"'";
        case 0x20: return "@"+object();
        case 0x67: return "soft "+expr();
        case 0x33: case 0x6d: return "field "+path();
        case 0x11: { const std::string n=path(); return n+":"+std::to_string(int(f.script.code[p++])); }
        case 0x22: case 0x23: { double d[3]; std::memcpy(d,code(),24); p+=24; std::snprintf(b,sizeof(b),"%s(%g, %g, %g)",op==0x22 ? "rot" : "vec",d[0],d[1],d[2]); return b; }
        case 0x41: { float d[3]; std::memcpy(d,code(),12); p+=12; std::snprintf(b,sizeof(b),"vec3f(%g, %g, %g)",double(d[0]),double(d[1]),double(d[2])); return b; }
        case 0x2b: { double d[10]; std::memcpy(d,code(),80); p+=80; std::string s="transform("; for (double v:d) { std::snprintf(b,sizeof(b),"%g ",v); s+=b; } return s+")"; }
        case 0x29: {
            const Byte kind=f.script.code[p++];
            if (kind==0 || kind==0xff) return "text()";
            if (kind==1) { const std::string s=expr(); expr(); expr(); return "text("+s+")"; }
            if (kind==2 || kind==3) return "text("+expr()+")";
            if (kind==4 || kind==5) { object(); const std::string t=expr(); return "text("+t+", "+expr()+")"; }
            bad=true;
            return "text?";
        }
        case 0x2f: { const std::string t=object(); p+=4; return t+"{"+list(0x30)+"}"; }
        case 0x31: { const std::string d=expr(); return d+" = ["+list(0x32)+"]"; }
        case 0x39: case 0x3b: { const std::string d=expr(); p+=4; return d+" = {"+list(op==0x39 ? 0x3a : 0x3c)+"}"; }
        case 0x65: case 0x3d: path(); p+=4; return "["+list(op==0x65 ? 0x66 : 0x3e)+"]";
        case 0x3f: path(); path(); p+=4; return "{"+list(0x40)+"}";
        case 0x42: { const std::string n=path(); return expr()+"."+n; }
        case 0x6b: { const std::string a=expr(); return a+"["+expr()+"]"; }
        case 0x38: { const int k=f.script.code[p++]; return k==0x47 || k==0x49 ? "bool("+expr()+")" : "cast"+std::to_string(k)+"("+expr()+")"; }
        case 0x2e: case 0x13: case 0x52: case 0x54: case 0x55: { const std::string c=object(); return "cast<"+c+">("+expr()+")"; }
        case 0x19: case 0x1a: case 0x12: { const std::string c=expr(); p+=4; path(); return c+"->"+expr(); }
        case 0x51: return expr();
        case 0x1b: case 0x45: { const std::string n=name(); return n+"("+list(0x16)+")"; }
        case 0x1c: case 0x46: case 0x68: { const std::string n=object(); return n+"("+list(0x16)+")"; }
        case 0x4b: return "delegate '"+name()+"'";
        case 0x61: { const std::string n=name(); const std::string d=expr(); return d+" = bind("+expr()+", "+n+")"; }
        case 0x5c: case 0x62: { const std::string d=expr(); return d+(op==0x5c ? " += " : " -= ")+expr(); }
        case 0x5d: return "clear "+expr();
        case 0x63: { object(); const std::string d=expr(); return d+".broadcast("+list(0x16)+")"; }
        case 0x69: {
            const U count=code()[0]|(U(code()[1])<<8);
            p+=6;
            std::string s="switch("+expr()+") {";
            for (U k=0;k<count && !bad;++k) { s+=expr()+": "; p+=4; s+=expr()+"; "; }
            return s+"default: "+expr()+"}";
        }
        case 0x18: p+=4; return expr();
        case 0x5a: case 0x5e: case 0x50: return "trace";
        case 0x6a: { const Byte k=f.script.code[p++]; if (k==4) name(); return "instrument"; }
        default: bad=true; std::snprintf(b,sizeof(b),"<opcode %02x>",op); return b;
        }
    }
    void print() {
        std::printf("\n== %s.%s(",f.owner.c_str(),f.name.c_str());
        bool first=true;
        for (auto& q:f.props) if (q.flags&0x80) {
            std::printf("%s%s%s",first ? "" : ", ",q.flags&0x400 ? "return " : (q.flags&0x100) && !(q.flags&2) ? "out " : "",q.name.c_str());
            first=false;
        }
        std::printf(")\n");
        while (!bad && p<f.script.bytes) {
            U logical=0;
            for (auto& s:f.starts) if (s.second==p) { logical=s.first; break; }
            const std::string line=expr();
            if (line!="trace" && line!="instrument" && line!="nothing") std::printf("%6u  %s\n",logical,line.c_str());
        }
    }
};
}
