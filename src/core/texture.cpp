#include "core/texture.hpp"
#include <cstring>

namespace pv::io {
namespace {
U le32(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t le64(const Byte* p) { return le32(p)|(std::uint64_t(le32(p+4))<<32); }

struct Cursor {
    const Byte* d;
    U end, p;
    bool ok=true;
    const std::function<U(U,U)>* need=nullptr;
    void skip(U k) { if (!ok || k>end-p) ok=false; else p+=k; }
    const Byte* take(U k) {
        if (!ok || k>end-p) { ok=false; return nullptr; }
        if (need && !(*need)(p,p+k)) { ok=false; return nullptr; }
        const Byte* r=d+p;
        p+=k;
        return r;
    }
    U u32() { const Byte* r=take(4); return r ? le32(r) : 0; }
    std::uint64_t u64() { const Byte* r=take(8); return r ? le64(r) : 0; }
    std::string fstring() {
        const auto len=std::int32_t(u32());
        if (len<=0 || len>256) { if (len) ok=false; return {}; }
        const Byte* r=take(U(len));
        return r ? std::string(reinterpret_cast<const char*>(r),U(len)-1) : std::string();
    }
};
}

// The map sits right before ImportedPublicExportHashes: i64 byte size, then 32-byte entries.
bool bulkMap(const Byte* d,U n,std::vector<BulkEntry>& out) {
    out.clear();
    if (!d || n<64) return false;
    const U hashAt=le32(d+24);
    if (hashAt>n || hashAt<68) return false;
    for (U k=0;8+32*k<=hashAt-60;++k) {
        const U at=hashAt-8-32*k;
        if (le64(d+at)!=32ull*k) continue;
        for (U e=0;e<k;++e) {
            const Byte* p=d+at+8+32*e;
            out.push_back({le64(p),le64(p+8),le64(p+16),le32(p+24)});
        }
        return true;
    }
    return false;
}

// Layout measured on this build (UE 5.8, see docs/LOG.md R022): UObject GUID flag, two strip-flag pairs, cooked
// flag, a second flag, then per platform: FName pixel format, i64 skip offset, 16-byte
// derived-data placeholder, FTexturePlatformData (size, packed slices and flags, format string,
// optional ext data, first mip, mips), and bIsVirtual. Each mip: i32 bulk map index, the inline
// payload if the entry is inline, then size X, Y, Z.
bool parseTexture(const Byte* d,U n,U body,U size,U tail,const std::vector<BulkEntry>& bulk,
                  Texture& t,std::string* why,bool array,const std::function<U(U,U)>* need) {
    t={};
    auto fail=[&](const char* w) { if (why) *why=w; return false; };
    if (!d || body>n || size>n-body || tail>size) return fail("bounds");
    Cursor c{d,body+size,body+tail};
    c.need=need;
    if (c.u32()) c.take(16);                       // UObject: serialized GUID flag and GUID
    c.take(4);                                     // strip flags of UObject/UTexture and UTexture2D
    const U cooked=c.u32();
    // Texture2DArray (measured on T2DArray_Choise_Wait): no second flag after the cooked flag.
    if (!array) c.u32();
    if (!c.ok || cooked!=1) return fail("not cooked");
    c.u64();                                       // pixel format FName
    const std::uint64_t skip=c.u64();
    const U platformEnd=c.p-8;
    if (!c.ok || skip>c.end-platformEnd) return fail("skip offset");
    c.take(16);
    t.width=c.u32();
    t.height=c.u32();
    const U packed=c.u32();
    t.slices=packed&0x3fffffff;
    t.cube=(packed>>31)!=0;
    t.format=c.fstring();
    if (packed&(1u<<30)) { c.u32(); c.u32(); }    // ExtData, NumMipsInTail
    t.firstMip=c.u32();
    const U mips=c.u32();
    if (!c.ok || !t.width || !t.height || mips>16 || t.format.empty()) return fail("platform data");
    for (U m=0;m<mips;++m) {
        TextureMip mip;
        mip.bulk=c.u32();
        if (!c.ok || mip.bulk>=bulk.size()) return fail("bulk index");
        const BulkEntry& b=bulk[mip.bulk];
        if (b.inlined()) {
            if (b.size>c.end-c.p) return fail("inline payload");
            mip.at=c.p;
            c.skip(U(b.size));
        }
        mip.width=c.u32();
        mip.height=c.u32();
        mip.depth=c.u32();
        if (!c.ok) return fail("mip");
        t.mips.push_back(mip);
    }
    t.virtualTexture=c.u32()!=0;
    // The skip offset points past this platform's data to the next pixel format FName (None).
    if (!c.ok || c.p!=platformEnd+U(skip)) return fail("platform end");
    c.u64();
    return true;
}

namespace {
enum class Kind { dxt1, dxt5, bc4, bc5, bc7, bgra, rgba, gray };
struct Format { const char* name; U blockBytes; U texelBytes; Kind kind; };
constexpr Format formats[]={
    {"PF_DXT1",8,0,Kind::dxt1},{"PF_DXT5",16,0,Kind::dxt5},{"PF_BC4",8,0,Kind::bc4},{"PF_BC5",16,0,Kind::bc5},
    {"PF_BC7",16,0,Kind::bc7},{"PF_B8G8R8A8",0,4,Kind::bgra},{"PF_R8G8B8A8",0,4,Kind::rgba},{"PF_G8",0,1,Kind::gray}};
const Format* formatOf(const std::string& s) {
    for (auto& f:formats) if (s==f.name) return &f;
    return nullptr;
}
}
U mipBytes(const std::string& format,U w,U h) {
    const Format* f=formatOf(format);
    if (!f) return 0;
    return f->blockBytes ? ((w+3)/4)*((h+3)/4)*f->blockBytes : w*h*f->texelBytes;
}
bool decodable(const std::string& format) { return formatOf(format)!=nullptr; }

namespace {
// 4x4 blocks: out receives 16 RGBA texels.
void color565(U c,Byte* o) {
    const U r=(c>>11)&31,g=(c>>5)&63,b=c&31;
    o[0]=Byte((r<<3)|(r>>2)); o[1]=Byte((g<<2)|(g>>4)); o[2]=Byte((b<<3)|(b>>2)); o[3]=255;
}
void bc1(const Byte* s,Byte* out,bool alwaysFour) {
    const U c0=s[0]|(s[1]<<8), c1=s[2]|(s[3]<<8), bits=le32(s+4);
    Byte pal[4][4];
    color565(c0,pal[0]);
    color565(c1,pal[1]);
    if (c0>c1 || alwaysFour) {
        for (int k=0;k<3;++k) {
            pal[2][k]=Byte((2*pal[0][k]+pal[1][k]+1)/3);
            pal[3][k]=Byte((pal[0][k]+2*pal[1][k]+1)/3);
        }
        pal[2][3]=pal[3][3]=255;
    } else {
        for (int k=0;k<3;++k) { pal[2][k]=Byte((pal[0][k]+pal[1][k]+1)/2); pal[3][k]=0; }
        pal[2][3]=255; pal[3][3]=0;
    }
    for (U i=0;i<16;++i) std::memcpy(out+4*i,pal[(bits>>(2*i))&3],4);
}
// BC3 alpha / BC4 / BC5 channel block into byte channel ch of 16 RGBA texels.
void channel(const Byte* s,Byte* out,int ch) {
    U v[8];
    v[0]=s[0]; v[1]=s[1];
    if (v[0]>v[1]) for (U k=1;k<7;++k) v[k+1]=((7-k)*v[0]+k*v[1]+3)/7;
    else {
        for (U k=1;k<5;++k) v[k+1]=((5-k)*v[0]+k*v[1]+2)/5;
        v[6]=0; v[7]=255;
    }
    std::uint64_t bits=0;
    for (int k=7;k>=2;--k) bits=(bits<<8)|s[k];
    for (U i=0;i<16;++i) out[4*i+ch]=Byte(v[(bits>>(3*i))&7]);
}

// BC7 tables: partition masks (2 subsets: bit i set = subset 1; 3 subsets: 2 bits per texel)
// and anchor texels, from the BC7 format specification.
constexpr std::uint16_t partition2[64]={
    0xCCCC,0x8888,0xEEEE,0xECC8,0xC880,0xFEEC,0xFEC8,0xEC80,0xC800,0xFFEC,0xFE80,0xE800,0xFFE8,0xFF00,0xFFF0,0xF000,
    0xF710,0x008E,0x7100,0x08CE,0x008C,0x7310,0x3100,0x8CCE,0x088C,0x3110,0x6666,0x366C,0x17E8,0x0FF0,0x718E,0x399C,
    0xAAAA,0xF0F0,0x5A5A,0x33CC,0x3C3C,0x55AA,0x9696,0xA55A,0x73CE,0x13C8,0x324C,0x3BDC,0x6996,0xC33C,0x9966,0x0660,
    0x0272,0x04E4,0x4E40,0x2720,0xC936,0x936C,0x39C6,0x639C,0x9336,0x9CC6,0x817E,0xE718,0xCCF0,0x0FCC,0x7744,0xEE22};
constexpr Byte partition3[64][16]={
    {0,0,1,1,0,0,1,1,0,2,2,1,2,2,2,2},{0,0,0,1,0,0,1,1,2,2,1,1,2,2,2,1},{0,0,0,0,2,0,0,1,2,2,1,1,2,2,1,1},{0,2,2,2,0,0,2,2,0,0,1,1,0,1,1,1},
    {0,0,0,0,0,0,0,0,1,1,2,2,1,1,2,2},{0,0,1,1,0,0,1,1,0,0,2,2,0,0,2,2},{0,0,2,2,0,0,2,2,1,1,1,1,1,1,1,1},{0,0,1,1,0,0,1,1,2,2,1,1,2,2,1,1},
    {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2},{0,0,0,0,1,1,1,1,1,1,1,1,2,2,2,2},{0,0,0,0,1,1,1,1,2,2,2,2,2,2,2,2},{0,0,1,2,0,0,1,2,0,0,1,2,0,0,1,2},
    {0,1,1,2,0,1,1,2,0,1,1,2,0,1,1,2},{0,1,2,2,0,1,2,2,0,1,2,2,0,1,2,2},{0,0,1,1,0,1,1,2,1,1,2,2,1,2,2,2},{0,0,1,1,2,0,0,1,2,2,0,0,2,2,2,0},
    {0,0,0,1,0,0,1,1,0,1,1,2,1,1,2,2},{0,1,1,1,0,0,1,1,2,0,0,1,2,2,0,0},{0,0,0,0,1,1,2,2,1,1,2,2,1,1,2,2},{0,0,2,2,0,0,2,2,0,0,2,2,1,1,1,1},
    {0,1,1,1,0,1,1,1,0,2,2,2,0,2,2,2},{0,0,0,1,0,0,0,1,2,2,2,1,2,2,2,1},{0,0,0,0,0,0,1,1,0,1,2,2,0,1,2,2},{0,0,0,0,1,1,0,0,2,2,1,0,2,2,1,0},
    {0,1,2,2,0,1,2,2,0,0,1,1,0,0,0,0},{0,0,1,2,0,0,1,2,1,1,2,2,2,2,2,2},{0,1,1,0,1,2,2,1,1,2,2,1,0,1,1,0},{0,0,0,0,0,1,1,0,1,2,2,1,1,2,2,1},
    {0,0,2,2,1,1,0,2,1,1,0,2,0,0,2,2},{0,1,1,0,0,1,1,0,2,0,0,2,2,2,2,2},{0,0,1,1,0,1,2,2,0,1,2,2,0,0,1,1},{0,0,0,0,2,0,0,0,2,2,1,1,2,2,2,1},
    {0,0,0,0,0,0,0,2,1,1,2,2,1,2,2,2},{0,2,2,2,0,0,2,2,0,0,1,2,0,0,1,1},{0,0,1,1,0,0,1,2,0,0,2,2,0,2,2,2},{0,1,2,0,0,1,2,0,0,1,2,0,0,1,2,0},
    {0,0,0,0,1,1,1,1,2,2,2,2,0,0,0,0},{0,1,2,0,1,2,0,1,2,0,1,2,0,1,2,0},{0,1,2,0,2,0,1,2,1,2,0,1,0,1,2,0},{0,0,1,1,2,2,0,0,1,1,2,2,0,0,1,1},
    {0,0,1,1,1,1,2,2,2,2,0,0,0,0,1,1},{0,1,0,1,0,1,0,1,2,2,2,2,2,2,2,2},{0,0,0,0,0,0,0,0,2,1,2,1,2,1,2,1},{0,0,2,2,1,1,2,2,0,0,2,2,1,1,2,2},
    {0,0,2,2,0,0,1,1,0,0,2,2,0,0,1,1},{0,2,2,0,1,2,2,1,0,2,2,0,1,2,2,1},{0,1,0,1,2,2,2,2,2,2,2,2,0,1,0,1},{0,0,0,0,2,1,2,1,2,1,2,1,2,1,2,1},
    {0,1,0,1,0,1,0,1,0,1,0,1,2,2,2,2},{0,2,2,2,0,1,1,1,0,2,2,2,0,1,1,1},{0,0,0,2,1,1,1,2,0,0,0,2,1,1,1,2},{0,0,0,0,2,1,1,2,2,1,1,2,2,1,1,2},
    {0,2,2,2,0,1,1,1,0,1,1,1,0,2,2,2},{0,0,0,2,1,1,1,2,1,1,1,2,0,0,0,2},{0,1,1,0,0,1,1,0,0,1,1,0,2,2,2,2},{0,0,0,0,0,0,0,0,2,1,1,2,2,1,1,2},
    {0,1,1,0,0,1,1,0,2,2,2,2,2,2,2,2},{0,0,2,2,0,0,1,1,0,0,1,1,0,0,2,2},{0,0,2,2,1,1,2,2,1,1,2,2,0,0,2,2},{0,0,0,0,0,0,0,0,0,0,0,0,2,1,1,2},
    {0,0,0,2,0,0,0,1,0,0,0,2,0,0,0,1},{0,2,2,2,1,2,2,2,0,2,2,2,1,2,2,2},{0,1,0,1,2,2,2,2,2,2,2,2,2,2,2,2},{0,1,1,1,2,0,1,1,2,2,0,1,2,2,2,0}};
constexpr Byte anchor2[64]={
    15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15, 2, 8, 2, 2, 8, 8,15, 2, 8, 2, 2, 8, 8, 2, 2,
    15,15, 6, 8, 2, 8,15,15, 2, 8, 2, 2, 2,15,15, 6, 6, 2, 6, 8,15,15, 2, 2,15,15,15,15,15, 2, 2,15};
constexpr Byte anchor3a[64]={
     3, 3,15,15, 8, 3,15,15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8,15, 3, 3, 6,10, 5, 8, 8, 6, 8, 5,15,15,
     8,15, 3, 5, 6,10, 8,15,15, 3,15, 5,15,15,15,15, 3,15, 5, 5, 5, 8, 5,10, 5,10, 8,13,15,12, 3, 3};
constexpr Byte anchor3b[64]={
    15, 8, 8, 3,15,15, 3, 8,15,15,15,15,15,15,15, 8,15, 8,15, 3,15, 8,15, 8, 3,15, 6,10,15,15,10, 8,
    15, 3,15,10,10, 8, 9,10, 6,15, 8,15, 3, 6, 6, 8,15, 3,15,15,15,15,15,15,15,15,15,15, 3,15,15, 8};
constexpr Byte weights2[4]={0,21,43,64};
constexpr Byte weights3[8]={0,9,18,27,37,46,55,64};
constexpr Byte weights4[16]={0,4,9,13,17,21,26,30,34,38,43,47,51,55,60,64};
const Byte* weightsOf(U bits) { return bits==2 ? weights2 : bits==3 ? weights3 : weights4; }

struct Bits {
    // R065: a BC7 block is 16 bytes (128 bits); fetch fields with 64-bit shifts instead of
    // one bit at a time (each block reads ~100-200 bits, so this dominated BC7 decode).
    std::uint64_t lo=0,hi=0;
    U p=0;
    explicit Bits(const Byte* s) {
        std::memcpy(&lo,s,8);
        std::memcpy(&hi,s+8,8);
    }
    U get(U n) {
        if (!n) return 0;
        std::uint64_t v=0;
        if (p<64) { v=lo>>p; if (p && p<64) v|=hi<<(64-p); }
        else if (p<128) v=hi>>(p-64);
        p+=n;
        return U(v & ((1u<<n)-1u));
    }
};
struct Mode { U subsets, partBits, rotBits, selBits, colorBits, alphaBits, endpointP, sharedP, index, index2; };
constexpr Mode modes[8]={
    {3,4,0,0,4,0,1,0,3,0},{2,6,0,0,6,0,0,1,3,0},{3,6,0,0,5,0,0,0,2,0},{2,6,0,0,7,0,1,0,2,0},
    {1,0,2,1,5,6,0,0,2,3},{1,0,2,0,7,8,0,0,2,2},{1,0,0,0,7,7,1,0,4,0},{2,6,0,0,5,5,1,0,2,0}};

U subsetOf(const Mode& m,U part,U texel) {
    if (m.subsets==2) return (partition2[part]>>texel)&1;
    if (m.subsets==3) return partition3[part][texel];
    return 0;
}
bool anchor(const Mode& m,U part,U texel) {
    if (texel==0) return true;
    if (m.subsets==2) return texel==anchor2[part];
    if (m.subsets==3) return texel==anchor3a[part] || texel==anchor3b[part];
    return false;
}
void bc7(const Byte* s,Byte* out) {
    Bits b(s);
    U mode=0;
    while (mode<8 && !b.get(1)) ++mode;
    if (mode==8) { std::memset(out,0,64); return; }
    const Mode& m=modes[mode];
    const U part=b.get(m.partBits), rotation=b.get(m.rotBits), selector=b.get(m.selBits);
    U e[6][4]{};
    const U ends=2*m.subsets;
    for (U ch=0;ch<3;++ch) for (U k=0;k<ends;++k) e[k][ch]=b.get(m.colorBits);
    if (m.alphaBits) for (U k=0;k<ends;++k) e[k][3]=b.get(m.alphaBits);
    U pbit[6]{};
    if (m.endpointP) for (U k=0;k<ends;++k) pbit[k]=b.get(1);
    if (m.sharedP) for (U k=0;k<m.subsets;++k) pbit[2*k]=pbit[2*k+1]=b.get(1);
    const bool hasP=m.endpointP || m.sharedP;
    for (U k=0;k<ends;++k) for (U ch=0;ch<4;++ch) {
        U bits=ch<3 ? m.colorBits : m.alphaBits;
        if (!bits) { e[k][ch]=255; continue; }
        U v=e[k][ch];
        if (hasP) { v=(v<<1)|pbit[k]; ++bits; }
        e[k][ch]=(v<<(8-bits))|(v>>(2*bits-8));
    }
    U primary[16]{}, secondary[16]{};
    for (U i=0;i<16;++i) primary[i]=b.get(m.index-(anchor(m,part,i) ? 1 : 0));
    if (m.index2) for (U i=0;i<16;++i) secondary[i]=b.get(m.index2-(i==0 ? 1 : 0));
    if (m.subsets==1) {
        // R065 fast path (modes 4, 5, 6): one endpoint pair, so precompute the interpolated
        // palette once per block instead of 4 channels x 16 texels of multiplies.
        const U* e0=e[0];
        const U* e1=e[1];
        if (!m.index2) {
            const Byte* w=weightsOf(m.index);
            Byte pal[16][4];
            const U n=1u<<m.index;
            for (U k=0;k<n;++k) for (U ch=0;ch<4;++ch)
                pal[k][ch]=Byte(((64-w[k])*e0[ch]+w[k]*e1[ch]+32)>>6);
            for (U i=0;i<16;++i) {
                const Byte* c=pal[primary[i]];
                Byte* o=out+4*i;
                o[0]=c[0]; o[1]=c[1]; o[2]=c[2]; o[3]=c[3];
                if (rotation) { const Byte t=o[3]; o[3]=o[rotation-1]; o[rotation-1]=t; }
            }
        } else {
            U colorBits=m.index, alphaBits=m.index;
            const U* colorIdx=primary;
            const U* alphaIdx=primary;
            if (selector) { colorBits=m.index2; colorIdx=secondary; }
            else { alphaBits=m.index2; alphaIdx=secondary; }
            const Byte* wc=weightsOf(colorBits);
            const Byte* wa=weightsOf(alphaBits);
            Byte rgb[16][3];
            Byte alphaPal[16];
            const U nc=1u<<colorBits, na=1u<<alphaBits;
            for (U k=0;k<nc;++k) for (U ch=0;ch<3;++ch)
                rgb[k][ch]=Byte(((64-wc[k])*e0[ch]+wc[k]*e1[ch]+32)>>6);
            for (U k=0;k<na;++k)
                alphaPal[k]=Byte(((64-wa[k])*e0[3]+wa[k]*e1[3]+32)>>6);
            for (U i=0;i<16;++i) {
                const Byte* c=rgb[colorIdx[i]];
                Byte* o=out+4*i;
                o[0]=c[0]; o[1]=c[1]; o[2]=c[2]; o[3]=alphaPal[alphaIdx[i]];
                if (rotation) { const Byte t=o[3]; o[3]=o[rotation-1]; o[rotation-1]=t; }
            }
        }
        return;
    }
    for (U i=0;i<16;++i) {
        const U sub=subsetOf(m,part,i);
        const U* e0=e[2*sub];
        const U* e1=e[2*sub+1];
        U colorIndex=primary[i], alphaIndex=primary[i], colorBits=m.index, alphaBits=m.index;
        if (m.index2) {
            if (selector) { colorIndex=secondary[i]; colorBits=m.index2; }
            else { alphaIndex=secondary[i]; alphaBits=m.index2; }
        }
        const Byte* wc=weightsOf(colorBits);
        const Byte* wa=weightsOf(alphaBits);
        Byte* o=out+4*i;
        for (U ch=0;ch<3;++ch) o[ch]=Byte(((64-wc[colorIndex])*e0[ch]+wc[colorIndex]*e1[ch]+32)>>6);
        o[3]=Byte(((64-wa[alphaIndex])*e0[3]+wa[alphaIndex]*e1[3]+32)>>6);
        if (rotation) { const Byte t=o[3]; o[3]=o[rotation-1]; o[rotation-1]=t; }
    }
}
}

namespace {
void decodeBlock(Kind kind,const Byte* s,Byte* block) {
    switch (kind) {
    case Kind::dxt1: bc1(s,block,false); break;
    case Kind::dxt5: bc1(s+8,block,true); channel(s,block,3); break;
    case Kind::bc4:
        channel(s,block,0);
        for (U i=0;i<16;++i) { block[4*i+1]=block[4*i+2]=block[4*i]; block[4*i+3]=255; }
        break;
    case Kind::bc5:
        channel(s,block,0); channel(s+8,block,1);
        for (U i=0;i<16;++i) { block[4*i+2]=0; block[4*i+3]=255; }
        break;
    default: bc7(s,block); break;
    }
}
// Texel of an uncompressed format as RGBA bytes in one word (little endian).
U texelWord(Kind kind,const Byte* p) {
    if (kind==Kind::gray) return p[0]*0x010101u|0xff000000u;
    U v;
    std::memcpy(&v,p,4);
    return kind==Kind::bgra ? (v&0xff00ff00u)|((v>>16)&0xffu)|((v&0xffu)<<16) : v;
}
// Mean of four texels, rounded like halve(), all channels at once: two of them in each sum.
U mean4(U a,U b,U c,U d) {
    constexpr U m=0x00ff00ffu, half=0x00020002u;
    const U even=(a&m)+(b&m)+(c&m)+(d&m)+half;
    const U odd=((a>>8)&m)+((b>>8)&m)+((c>>8)&m)+((d>>8)&m)+half;
    return ((even>>2)&m)|(((odd>>2)&m)<<8);
}
}

bool decode(const std::string& format,const Byte* src,U srcSize,U w,U h,Byte* rgba) {
    const Format* f=formatOf(format);
    if (!f || !src || !rgba || srcSize<mipBytes(format,w,h)) return false;
    if (!f->blockBytes) {
        for (U i=0;i<w*h;++i) {
            const U v=texelWord(f->kind,src+std::size_t(i)*f->texelBytes);
            std::memcpy(rgba+4*std::size_t(i),&v,4);
        }
        return true;
    }
    const U bw=(w+3)/4, bh=(h+3)/4;
    Byte block[64];
    for (U by=0;by<bh;++by) for (U bx=0;bx<bw;++bx) {
        decodeBlock(f->kind,src+(by*bw+bx)*f->blockBytes,block);
        for (U y=0;y<4 && by*4+y<h;++y) for (U x=0;x<4 && bx*4+x<w;++x)
            std::memcpy(rgba+4*((by*4+y)*w+bx*4+x),block+4*(y*4+x),4);
    }
    return true;
}
// R081: the format is chosen once and four channels are averaged together. The console spent a
// quarter of a second here for every 1920x1080 frame of an animation.
bool decodeDownsampled(const std::string& format,const Byte* src,U srcSize,U width,U height,
                       U outW,U outH,int r,Byte* rgba) {
    const Format* f=formatOf(format);
    const U factor=1u<<r;
    if (!f || !src || !rgba || r<1 || r>2) return false;
    if (srcSize<mipBytes(format,width,height)) return false;
    if ((width&(factor-1)) || (height&(factor-1))) return false;
    if (outW!=width/factor || outH!=height/factor) return false;
    if (!f->blockBytes) {
        // Uncompressed pixels (B8G8R8A8, R8G8B8A8, G8): box filter straight into the output,
        // with halve()'s two-stage rounding for r=2.
        const std::size_t texel=f->texelBytes, row=std::size_t(width)*texel;
        const Kind kind=f->kind;
        auto quad=[&](const Byte* p) {
            return mean4(texelWord(kind,p),texelWord(kind,p+texel),texelWord(kind,p+row),texelWord(kind,p+row+texel));
        };
        for (U y=0;y<outH;++y) {
            const Byte* p=src+std::size_t(y)*factor*row;
            Byte* o=rgba+4*std::size_t(y)*outW;
            for (U x=0;x<outW;++x,p+=factor*texel,o+=4) {
                const U v=r==1 ? quad(p) : mean4(quad(p),quad(p+2*texel),quad(p+2*row),quad(p+2*row+2*texel));
                std::memcpy(o,&v,4);
            }
        }
        return true;
    }
    if ((width&3) || (height&3)) return false;
    const U bw=width/4, bh=height/4;
    U w[16];
    for (U by=0;by<bh;++by) for (U bx=0;bx<bw;++bx) {
        decodeBlock(f->kind,src+(by*bw+bx)*f->blockBytes,reinterpret_cast<Byte*>(w));
        const U q[4]={mean4(w[0],w[1],w[4],w[5]),mean4(w[2],w[3],w[6],w[7]),
                      mean4(w[8],w[9],w[12],w[13]),mean4(w[10],w[11],w[14],w[15])};
        if (r==1) {
            std::memcpy(rgba+4*((by*2)*std::size_t(outW)+bx*2),q,8);
            std::memcpy(rgba+4*((by*2+1)*std::size_t(outW)+bx*2),q+2,8);
        } else {
            const U v=mean4(q[0],q[1],q[2],q[3]);    // two halvings, rounded like halve()
            std::memcpy(rgba+4*(by*std::size_t(outW)+bx),&v,4);
        }
    }
    return true;
}
// Each anchor texel lies in its own subset and texel 0 in subset 0 (check of the tables).
bool bc7TablesConsistent() {
    for (U p=0;p<64;++p) {
        if (partition2[p]&1 || !((partition2[p]>>anchor2[p])&1)) return false;
        if (partition3[p][0] || partition3[p][anchor3a[p]]!=1 || partition3[p][anchor3b[p]]!=2) return false;
    }
    return true;
}
namespace {
void put32(Byte* p,U v) { p[0]=Byte(v); p[1]=Byte(v>>8); p[2]=Byte(v>>16); p[3]=Byte(v>>24); }
}
U packedTextureBytes(U format,U width,U height) {
    if ((format!=1 && format!=3) || !width || !height || (width&3) || (height&3)) return 0;
    return ((width+3)/4)*((height+3)/4)*(format==1 ? 8u : 16u);
}
void writePackedTextureHeader(Byte* dst,U format,U width,U height) {
    if (!dst) return;
    dst[0]='P'; dst[1]='V'; dst[2]='B'; dst[3]='C';
    put32(dst+4,format);
    put32(dst+8,width);
    put32(dst+12,height);
}
bool packedTexture(const Byte* p,PackedTexture& out) {
    out=PackedTexture{};
    if (!p || p[0]!='P' || p[1]!='V' || p[2]!='B' || p[3]!='C') return false;
    const U format=le32(p+4), width=le32(p+8), height=le32(p+12);
    const U bytes=packedTextureBytes(format,width,height);
    if (!bytes) return false;
    out={format,width,height,bytes,p+16};
    return true;
}
void halve(std::vector<Byte>& rgba,U& w,U& h) {
    const U nw=(w+1)/2, nh=(h+1)/2;
    std::vector<Byte> out(std::size_t(nw)*nh*4);
    for (U y=0;y<nh;++y) for (U x=0;x<nw;++x) for (U c=0;c<4;++c) {
        U sum=0, n=0;
        for (U dy=0;dy<2;++dy) for (U dx=0;dx<2;++dx) {
            const U sx=2*x+dx, sy=2*y+dy;
            if (sx<w && sy<h) { sum+=rgba[(std::size_t(sy)*w+sx)*4+c]; ++n; }
        }
        out[(std::size_t(y)*nw+x)*4+c]=Byte((sum+n/2)/n);
    }
    rgba.swap(out);
    w=nw; h=nh;
}
}