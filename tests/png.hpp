// RGBA8 PNG writer for test output (stored deflate blocks). Local diagnostics only.
#pragma once
#include "core/iostore.hpp"
#include <algorithm>
#include <cstdio>
#include <vector>
namespace pvtest {
using pv::io::Byte;
using pv::io::U;
inline U crc(const Byte* p,std::size_t n,U c=0) {
    c=~c;
    for (std::size_t i=0;i<n;++i) {
        c^=p[i];
        for (int k=0;k<8;++k) c=(c>>1)^(0xedb88320u&(0u-(c&1)));
    }
    return ~c;
}
inline void be(std::vector<Byte>& o,U v) { for (int k=3;k>=0;--k) o.push_back(Byte(v>>(8*k))); }
inline void chunk(std::vector<Byte>& o,const char* type,const std::vector<Byte>& data) {
    be(o,U(data.size()));
    const std::size_t at=o.size();
    o.insert(o.end(),type,type+4);
    o.insert(o.end(),data.begin(),data.end());
    be(o,crc(o.data()+at,o.size()-at));
}
// RGBA8 PNG with stored (uncompressed) deflate blocks.
inline bool png(const char* path,const Byte* rgba,U w,U h) {
    std::vector<Byte> raw;
    for (U y=0;y<h;++y) { raw.push_back(0); raw.insert(raw.end(),rgba+std::size_t(y)*w*4,rgba+std::size_t(y+1)*w*4); }
    std::vector<Byte> z={0x78,0x01};
    for (std::size_t p=0;p<raw.size();) {
        const std::size_t n=std::min<std::size_t>(65535,raw.size()-p);
        z.push_back(p+n==raw.size());
        z.push_back(Byte(n)); z.push_back(Byte(n>>8)); z.push_back(Byte(~n)); z.push_back(Byte((~n)>>8));
        z.insert(z.end(),raw.begin()+std::ptrdiff_t(p),raw.begin()+std::ptrdiff_t(p+n));
        p+=n;
    }
    U a=1,b=0;
    for (Byte c:raw) { a=(a+c)%65521; b=(b+a)%65521; }
    be(z,(b<<16)|a);
    std::vector<Byte> o={0x89,'P','N','G',0x0d,0x0a,0x1a,0x0a}, ihdr;
    be(ihdr,w); be(ihdr,h);
    for (int c:{8,6,0,0,0}) ihdr.push_back(Byte(c));
    chunk(o,"IHDR",ihdr);
    chunk(o,"IDAT",z);
    chunk(o,"IEND",{});
    std::FILE* f=std::fopen(path,"wb");
    if (!f) return false;
    const bool ok=std::fwrite(o.data(),1,o.size(),f)==o.size();
    std::fclose(f);
    return ok;
}
}

