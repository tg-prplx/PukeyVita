#include "core/font.hpp"
#include "core/pak.hpp"
#include "core/memstat.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <functional>

namespace pv::io {
namespace {
U be16(const Byte* p) { return (U(p[0])<<8)|p[1]; }
std::int16_t s16(const Byte* p) { return std::int16_t(be16(p)); }
U be32(const Byte* p) { return (U(p[0])<<24)|(U(p[1])<<16)|(U(p[2])<<8)|p[3]; }
}

bool FontFile::table(const char* tag,U& at,U& size) const {
    const U n=totalSize();
    if (n<12) return false;
    Byte h[12];
    if (!fetch(0,12,h)) return false;
    const U tables=be16(h+4);
    if (12+16ull*tables>n) return false;
    for (U k=0;k<tables;++k) {
        Byte r[16];
        if (!fetch(12+16*k,16,r)) return false;
        if (std::memcmp(r,tag,4)) continue;
        at=be32(r+8); size=be32(r+12);
        return at<=n && size<=n-at;
    }
    return false;
}
bool FontFile::fetch(U off,U n,Byte* dst) const {
    if (reader) {
        if (off>lazySize || n>lazySize-off) return false;
        return reader->read(lazyBase+off,dst,n);
    }
    if (off>bytes.size() || n>bytes.size()-off) return false;
    if (n) std::memcpy(dst,bytes.data()+off,n);
    return true;
}
U FontFile::u16(U off) const {
    if (reader) { Byte b[2]={0,0}; return fetch(off,2,b) ? be16(b) : 0; }
    return off+2<=bytes.size() ? be16(bytes.data()+off) : 0;
}
U FontFile::u32(U off) const {
    if (reader) { Byte b[4]={}; return fetch(off,4,b) ? be32(b) : 0; }
    return off+4<=bytes.size() ? be32(bytes.data()+off) : 0;
}
int FontFile::s16At(U off) const { return std::int16_t(u16(off)); }
bool FontFile::failOpen() {
    bytes.clear();
    reader.reset();
    lazyBase=lazySize=0;
    cmapCache.clear();
    return false;
}
bool FontFile::open(std::vector<Byte> data) {
    bytes=std::move(data);
    reader.reset();
    lazyBase=lazySize=0;
    cmapCache.clear();
    return parseOpen();
}
bool FontFile::openLazy(std::unique_ptr<PakFileReader> lazy,U base,U size) {
    reader=std::move(lazy);
    lazyBase=base; lazySize=size;
    bytes.clear();
    cmapCache.clear();
    if (lazySize<12 || u32(0)!=0x00010000) { reader.reset(); lazySize=0; return false; }
    return parseOpen();
}
bool FontFile::parseOpen() {
    U head=0,headSize=0,hhea=0,hheaSize=0,maxp=0,maxpSize=0,cmapAt=0,cmapSize=0,size=0;
    const U n=totalSize();
    const bool trueType=n>=12 && u32(0)==0x00010000;
    const bool cff=n>=12 && u32(0)==0x4F54544F;   // OTTO
    if (n<12 || (!trueType && !cff) || !table("head",head,headSize) || headSize<54 ||
        !table("hhea",hhea,hheaSize) || hheaSize<36 || !table("maxp",maxp,maxpSize) || maxpSize<6 ||
        !table("cmap",cmapAt,cmapSize) || !table("hmtx",hmtx,size) ||
        (trueType && (!table("glyf",glyf,size) || !table("loca",loca,size)))) return failOpen();
    unitsPerEm=int(u16(head+18));
    longLoca=s16At(head+50)!=0;
    ascent=s16At(hhea+4); descent=s16At(hhea+6); lineGap=s16At(hhea+8);
    metrics=u16(hhea+34);
    glyphs=u16(maxp+4);
    // Unicode subtable: format 12 (full repertoire) preferred, else format 4 (BMP).
    const U count=u16(cmapAt+2);
    for (U k=0;k<count && 4+8*k+8<=cmapSize;++k) {
        Byte r[8];
        if (!fetch(cmapAt+4+8*k,8,r)) continue;
        const U platform=be16(r), encoding=be16(r+2), at=cmapAt+be32(r+4);
        if (at+4>n) continue;
        const U format=u16(at);
        const bool unicode=platform==0 || (platform==3 && (encoding==1 || encoding==10));
        if (!unicode || (format!=4 && format!=12)) continue;
        if (format==12 || !cmapFormat) { cmap=at; cmapFormat=format; }
    }
    if (!cmapFormat || !unitsPerEm || !glyphs) return failOpen();
    if (cff && !cffOpen()) return failOpen();
    if (!bytes.empty())
        pv::memstat::trackVector(bytes.data(),pv::memstat::Cat::fonts,bytes.capacity(),1,cff ? "otf" : "ttf");
    return true;
}
U FontFile::glyph(U c) const {
    auto cached=cmapCache.find(c);
    if (cached!=cmapCache.end()) return cached->second;
    U result=0;
    const U n=totalSize();
    if (cmapFormat==12) {
        const U groups=u32(cmap+12);
        U lo=0,hi=groups;
        while (lo<hi) {
            const U mid=(lo+hi)/2;
            const U off=cmap+16+12*mid;
            if (off+12ull>n) { result=0; break; }
            Byte g[12];
            if (!fetch(off,12,g)) { result=0; break; }
            const U start=be32(g), end=be32(g+4);
            if (c<start) hi=mid;
            else if (c>end) lo=mid+1;
            else { result=be32(g+8)+(c-start); break; }
        }
    } else if (cmapFormat==4 && c<=0xffff) {
        const U segs=u16(cmap+6)/2;
        const U ends=cmap+14, starts=ends+2*segs+2, deltas=starts+2*segs, offsets=deltas+2*segs;
        if (offsets+2ull*segs<=n) {
            for (U s=0;s<segs;++s) {
                if (c>u16(ends+2*s)) continue;
                const U start=u16(starts+2*s);
                if (c<start) { result=0; break; }
                const U delta=u16(deltas+2*s), range=u16(offsets+2*s);
                if (!range) { result=(c+delta)&0xffff; break; }
                const U at=offsets+2*s+range+2*(c-start);
                if (at+2>n) { result=0; break; }
                const U g=u16(at);
                result=g ? (g+delta)&0xffff : 0;
                break;
            }
        }
    }
    if (cmapCache.size()<16384) cmapCache.emplace(c,result);
    return result;
}
float FontFile::advance(U g,float scale) const {
    if (!metrics) return 0;
    const U m=g<metrics ? g : metrics-1;
    if (hmtx+4ull*(m+1)>totalSize()) return 0;
    return float(u16(hmtx+4*m))*scale;
}
bool FontFile::outline(U g,std::vector<Point>& pts,std::vector<U>& ends,int depth) const {
    if (g>=glyphs || depth>8) return false;
    U start,end;
    if (longLoca) { start=u32(loca+4*g); end=u32(loca+4*g+4); }
    else { start=2*u16(loca+2*g); end=2*u16(loca+2*g+2); }
    if (start==end) return true;                       // empty glyph (space)
    const U at=glyf+start;
    if (end<start || at+10>totalSize() || glyf+end>totalSize()) return false;
    const U glen=end-start;
    std::vector<Byte> glyphBytes(glen);
    if (!fetch(at,glen,glyphBytes.data())) return false;
    const Byte* d=glyphBytes.data();
    const U limit=glen;
    const int contours=s16(d);
    if (contours>=0) {
        U p=10;
        std::vector<U> last(static_cast<std::size_t>(contours));
        for (int k=0;k<contours;++k,p+=2) { if (p+2>limit) return false; last[U(k)]=be16(d+p); }
        const U n=contours ? last.back()+1 : 0;
        if (p+2>limit) return false;
        p+=2+be16(d+p);                                 // instructions
        std::vector<Byte> flags;
        while (flags.size()<n) {
            if (p>=limit) return false;
            const Byte f=d[p++];
            flags.push_back(f);
            if (f&8) {
                if (p>=limit) return false;
                for (U r=d[p++];r-- && flags.size()<n;) flags.push_back(f);
            }
        }
        const std::size_t base=pts.size();
        int v=0;
        for (U k=0;k<n;++k) {
            const Byte f=flags[k];
            if (f&2) { if (p>=limit) return false; v+=(f&16) ? d[p] : -int(d[p]); ++p; }
            else if (!(f&16)) { if (p+2>limit) return false; v+=s16(d+p); p+=2; }
            pts.push_back({float(v),0,(f&1)!=0});
        }
        v=0;
        for (U k=0;k<n;++k) {
            const Byte f=flags[k];
            if (f&4) { if (p>=limit) return false; v+=(f&32) ? d[p] : -int(d[p]); ++p; }
            else if (!(f&32)) { if (p+2>limit) return false; v+=s16(d+p); p+=2; }
            pts[base+k].y=float(v);
        }
        for (U e:last) ends.push_back(U(base)+e);
        return true;
    }
    // Composite glyph: components with offsets and optional scale.
    U p=10;
    for (;;) {
        if (p+4>limit) return false;
        const U flags=be16(d+p), child=be16(d+p+2);
        p+=4;
        float dx,dy;
        if (flags&1) { if (p+4>limit) return false; dx=s16(d+p); dy=s16(d+p+2); p+=4; }
        else { if (p+2>limit) return false; dx=std::int8_t(d[p]); dy=std::int8_t(d[p+1]); p+=2; }
        float a=1,b=0,c=0,e=1;
        auto f2dot14=[&](U at2) { return float(s16(d+at2))/16384.0f; };
        if (flags&8) { if (p+2>limit) return false; a=e=f2dot14(p); p+=2; }
        else if (flags&0x40) { if (p+4>limit) return false; a=f2dot14(p); e=f2dot14(p+2); p+=4; }
        else if (flags&0x80) { if (p+8>limit) return false; a=f2dot14(p); b=f2dot14(p+2); c=f2dot14(p+4); e=f2dot14(p+6); p+=8; }
        const std::size_t base=pts.size();
        if (!outline(child,pts,ends,depth+1)) return false;
        for (std::size_t k=base;k<pts.size();++k) {
            const float x=pts[k].x, y=pts[k].y;
            pts[k].x=a*x+c*y+((flags&2) ? dx : 0);
            pts[k].y=b*x+e*y+((flags&2) ? dy : 0);
        }
        if (!(flags&0x20)) break;
    }
    return true;
}


namespace {
// CFF DICT / Type 2 charstring helpers.
bool cffReadIndex(const Byte* d,std::size_t n,U at,U& count,U& offSize,U& offsets,U& dataBase,U& end) {
    if (at+2>n) return false;
    count=be16(d+at);
    if (!count) { offSize=0; offsets=dataBase=end=at+2; return true; }
    if (at+3>n) return false;
    offSize=d[at+2];
    if (offSize<1 || offSize>4) return false;
    offsets=at+3;
    if (std::size_t(offsets)+std::size_t(offSize)*(std::size_t(count)+1)>n) return false;
    auto rd=[&](U i) {
        U v=0;
        const Byte* q=d+offsets+std::size_t(i)*offSize;
        for (U k=0;k<offSize;++k) v=(v<<8)|q[k];
        return v;
    };
    const U first=rd(0), last=rd(count);
    if (first<1 || last<first) return false;
    dataBase=offsets+offSize*(count+1U)-1;
    if (std::size_t(dataBase)+last>n) return false;
    end=dataBase+last;
    return true;
}
// Index/offset of an item in a CFF INDEX; 0-based.
bool cffIndexItem(const Byte* d,std::size_t n,U at,U index,U& start,U& size) {
    U count=0,offSize=0,offsets=0,base=0,end=0;
    if (!cffReadIndex(d,n,at,count,offSize,offsets,base,end) || index>=count) return false;
    auto rd=[&](U i) {
        U v=0;
        const Byte* q=d+offsets+std::size_t(i)*offSize;
        for (U k=0;k<offSize;++k) v=(v<<8)|q[k];
        return v;
    };
    const U a=rd(index), b=rd(index+1);
    if (a<1 || b<a) return false;
    start=base+a; size=b-a;
    return std::size_t(start)+size<=n;
}
// CFF DICT number (also used for real numbers in Top/Private DICTs).
bool cffNumber(const Byte* d,std::size_t end,U& p,double& out) {
    if (p>=end) return false;
    const Byte b=d[p];
    if (b>=32 && b<=246) { out=double(int(b)-139); ++p; return true; }
    if (b>=247 && b<=250) {
        if (p+1>=end) return false;
        out=double((int(b)-247)*256+int(d[p+1])+108); p+=2; return true;
    }
    if (b>=251 && b<=254) {
        if (p+1>=end) return false;
        out=double(-(int(b)-251)*256-int(d[p+1])-108); p+=2; return true;
    }
    if (b==28) {
        if (p+2>=end) return false;
        out=double(s16(d+p+1)); p+=3; return true;
    }
    if (b==29) {
        if (p+4>=end) return false;
        out=double(std::int32_t(be32(d+p+1))); p+=5; return true;
    }
    if (b==30) {
        ++p; std::string t;
        for (;;) {
            if (p>=end) return false;
            const Byte q=d[p++];
            for (int k=0;k<2;++k) {
                const int nib=k ? (q&15) : (q>>4);
                if (nib==15) { double v=std::strtod(t.c_str(),nullptr); out=v; return true; }
                if (nib==10) t+='.';
                else if (nib==11) t+='E';
                else if (nib==12) t+="E-";
                else if (nib==14) t+='-';
                else if (nib>=0 && nib<=9) t+=char('0'+nib);
            }
        }
    }
    if (b==255) {
        if (p+4>=end) return false;
        out=double(std::int32_t(be32(d+p+1)))/65536.0; p+=5; return true;
    }
    return false;
}
}
bool FontFile::cffIndex(U at,U& count,U& offSize,U& offsets,U& data) const {
    U base=0,end=0;
    if (!cffReadIndex(bytes.data(),bytes.size(),at,count,offSize,offsets,base,end)) return false;
    data=base;
    return true;
}
bool FontFile::cffItem(U at,U index,U& start,U& size) const {
    return cffIndexItem(bytes.data(),bytes.size(),at,index,start,size);
}
bool FontFile::cffOpen() {
    U at=0,size=0;
    if (!table("CFF ",at,size) || size<4 || bytes[at]!=1) return false;
    cffAt=at;
    const Byte* d=bytes.data();
    const std::size_t n=bytes.size();
    const U limit=at+size;
    U hdr=d[at+2];
    if (hdr<4 || at+hdr>limit) { cffAt=0; return false; }
    U p=at+hdr;
    U count=0,offSize=0,offsets=0,base=0,end=0;
    // Name INDEX, Top DICT INDEX, String INDEX, Global Subr INDEX.
    if (!cffReadIndex(d,n,p,count,offSize,offsets,base,end)) { cffAt=0; return false; }
    p=end;
    U topStart=0,topSize=0;
    if (!cffIndexItem(d,n,p,0,topStart,topSize)) { cffAt=0; return false; }
    if (!cffReadIndex(d,n,p,count,offSize,offsets,base,end)) { cffAt=0; return false; }
    p=end;
    if (!cffReadIndex(d,n,p,count,offSize,offsets,base,end)) { cffAt=0; return false; }
    p=end;
    cffGlobal=p;
    if (!cffReadIndex(d,n,cffGlobal,cffGlobalCount,offSize,offsets,base,end)) { cffAt=0; return false; }
    // Top DICT: CharStrings (17), Private (18), FontMatrix (12 7).
    U privateStart=0,privateSize=0;
    cffScale=float(unitsPerEm)*0.001f;
    {
        std::vector<double> st;
        U q=topStart; const U e=topStart+topSize;
        while (q<e) {
            const Byte b=d[q];
            if (b<=21) {
                U op=b; ++q;
                if (op==12) { if (q>=e) break; op=1200u|d[q++]; }
                if (op==17 && !st.empty()) cffCharStrings=at+U(st.back());
                else if (op==18 && st.size()>=2) {
                    privateSize=U(st[st.size()-2]); privateStart=at+U(st[st.size()-1]);
                } else if (op==(1200u|7) && st.size()>=6) {
                    const double a=st[st.size()-6], dd=st[st.size()-3];
                    cffScale=float((a+dd)*0.5*unitsPerEm);
                } else if (op==(1200u|30)) {   // CID-keyed: FDArray/FDSelect (not in the game's fonts)
                    cffAt=0; return false;
                }
                st.clear();
            } else {
                double v=0;
                if (!cffNumber(d,e,q,v)) break;
                st.push_back(v);
            }
        }
    }
    if (!cffCharStrings || cffCharStrings>=n) { cffAt=0; return false; }
    if (privateStart && privateSize) {
        if (std::size_t(privateStart)+privateSize>n) { cffAt=0; return false; }
        std::vector<double> st;
        U q=privateStart; const U e=privateStart+privateSize;
        while (q<e) {
            const Byte b=d[q];
            if (b<=21) {
                U op=b; ++q;
                if (op==12) { if (q>=e) break; op=1200u|d[q++]; }
                if (op==19 && !st.empty()) cffLocal=privateStart+U(st.back());
                st.clear();
            } else {
                double v=0;
                if (!cffNumber(d,e,q,v)) break;
                st.push_back(v);
            }
        }
        if (cffLocal) {
            if (!cffReadIndex(d,n,cffLocal,cffLocalCount,offSize,offsets,base,end)) { cffAt=0; return false; }
        }
    }
    return true;
}
bool FontFile::cffOutline(U glyph,std::vector<Point>& pts,std::vector<U>& ends) const {
    U cs=0,csSize=0;
    if (!cffItem(cffCharStrings,glyph,cs,csSize)) return false;
    const Byte* d=bytes.data();
    const std::size_t n=bytes.size();
    if (std::size_t(cs)+csSize>n) return false;
    struct CffState {
        double x=0,y=0;
        std::vector<double> stack;
        bool width=false,done=false;
        int hints=0;
        U contour=0xffffffffu;
    } st;
    auto sx=[&](double x) { return float(x*cffScale); };
    auto closeContour=[&]() {
        if (st.contour!=0xffffffffu && pts.size()>std::size_t(st.contour)+1)
            ends.push_back(U(pts.size()-1));
        st.contour=0xffffffffu;
    };
    auto moveTo=[&](double x,double y) {
        closeContour();
        st.x=x; st.y=y;
        pts.push_back({sx(x),sx(y),true});
        st.contour=U(pts.size()-1);
    };
    auto lineTo=[&](double x,double y) {
        if (st.contour==0xffffffffu) moveTo(st.x,st.y);
        st.x=x; st.y=y;
        pts.push_back({sx(x),sx(y),true});
    };
    auto curveTo=[&](double x1,double y1,double x2,double y2,double x3,double y3) {
        if (st.contour==0xffffffffu) moveTo(st.x,st.y);
        // Cubic segments become short line segments for the quadratic rasterizer.
        const double x0=st.x, y0=st.y;
        const int steps=12;
        for (int i=1;i<=steps;++i) {
            const double t=double(i)/double(steps), u=1.0-t;
            const double x=u*u*u*x0+3*u*u*t*x1+3*u*t*t*x2+t*t*t*x3;
            const double y=u*u*u*y0+3*u*u*t*y1+3*u*t*t*y2+t*t*t*y3;
            pts.push_back({sx(x),sx(y),true});
        }
        st.x=x3; st.y=y3;
    };
    auto relCurve=[&](double dx1,double dy1,double dx2,double dy2,double dx3,double dy3) {
        const double x1=st.x+dx1, y1=st.y+dy1;
        const double x2=x1+dx2, y2=y1+dy2;
        curveTo(x1,y1,x2,y2,x2+dx3,y2+dy3);
    };
    auto subrBias=[](U count)->int { return count<1240 ? 107 : count<33900 ? 1131 : 32768; };
    auto clearStack=[&]() { st.stack.clear(); };
    std::function<void(U,U,int)> exec;
    exec=[&](U start,U size,int depth) {
        if (depth>16) return;
        const U e=start+(size>n-start ? U(n-start) : size);
        U p=start;
        auto num=[&](Byte b,U& next,double& out)->bool {
            if (b>=32 && b<=246) { out=double(int(b)-139); next=p+1; return true; }
            if (b>=247 && b<=250) {
                if (p+2>e) return false;
                out=double((int(b)-247)*256+int(d[p+1])+108); next=p+2; return true;
            }
            if (b>=251 && b<=254) {
                if (p+2>e) return false;
                out=double(-(int(b)-251)*256-int(d[p+1])-108); next=p+2; return true;
            }
            if (b==28) {
                if (p+3>e) return false;
                out=double(s16(d+p+1)); next=p+3; return true;
            }
            if (b==255) {
                if (p+5>e) return false;
                out=double(std::int32_t(be32(d+p+1)))/65536.0; next=p+5; return true;
            }
            return false;
        };
        auto doStems=[&]() {
            const int k=int(st.stack.size());
            int drop=0;
            if (!st.width) { if (k&1) drop=1; st.width=true; }
            st.hints+=(k-drop)/2;
            clearStack();
        };
        auto infoHints=[&](bool mask) {
            const int k=int(st.stack.size());
            int drop=0;
            if (!st.width) { if (k&1) drop=1; st.width=true; }
            st.hints+=(k-drop)/2;
            clearStack();
            if (mask) {
                const U bytesMask=U((st.hints+7)/8);
                p=std::min(e,p+bytesMask);
            }
        };
        while (p<e && !st.done) {
            const Byte b=d[p];
            double v=0; U next=p;
            if (b>=32 || b==28 || b==255) {
                if (!num(b,next,v)) break;
                p=next;
                if (st.stack.size()<48) st.stack.push_back(v);
                continue;
            }
            ++p;
            if (b==12) {
                if (p>=e) break;
                const Byte esc=d[p++];
                const int k=int(st.stack.size());
                if (esc==0) { clearStack(); }                                  // dotsection
                else if (esc==34 && k>=7) {                                    // hflex
                    const double a0=st.stack[k-7],a1=st.stack[k-6],a2=st.stack[k-5],a3=st.stack[k-4],
                                 a4=st.stack[k-3],a5=st.stack[k-2],a6=st.stack[k-1];
                    relCurve(a0,0,a1,a2,a3,0);
                    relCurve(a4,0,a5,-a2,a6,0);
                    clearStack();
                } else if (esc==35 && k>=13) {                                 // flex
                    const int base=k-13;
                    relCurve(st.stack[base],st.stack[base+1],st.stack[base+2],st.stack[base+3],
                             st.stack[base+4],st.stack[base+5]);
                    relCurve(st.stack[base+6],st.stack[base+7],st.stack[base+8],st.stack[base+9],
                             st.stack[base+10],st.stack[base+11]);
                    clearStack();
                } else if (esc==36 && k>=9) {                                  // hflex1
                    const double a0=st.stack[k-9],a1=st.stack[k-8],a2=st.stack[k-7],a3=st.stack[k-6],
                                 a4=st.stack[k-5],a5=st.stack[k-4],a6=st.stack[k-3],a7=st.stack[k-2],
                                 a8=st.stack[k-1];
                    relCurve(a0,a1,a2,a3,a4,0);
                    relCurve(a5,0,a6,a7,a8,-(a1+a3+a7));
                    clearStack();
                } else if (esc==37 && k>=11) {                                 // flex1
                    const double a0=st.stack[k-11],a1=st.stack[k-10],a2=st.stack[k-9],a3=st.stack[k-8],
                                 a4=st.stack[k-7],a5=st.stack[k-6],a6=st.stack[k-5],a7=st.stack[k-4],
                                 a8=st.stack[k-3],a9=st.stack[k-2],a10=st.stack[k-1];
                    const double dxs=a0+a2+a4+a6+a8, dys=a1+a3+a5+a7+a9;
                    double dx6,dy6;
                    if (std::fabs(dxs)>std::fabs(dys)) { dx6=a10; dy6=-dys; }
                    else { dx6=-dxs; dy6=a10; }
                    relCurve(a0,a1,a2,a3,a4,a5);
                    relCurve(a6,a7,a8,a9,dx6,dy6);
                    clearStack();
                }
                continue;
            }
            switch (b) {
            case 4:                                                        // vmoveto
                if (!st.stack.empty()) {
                    if (!st.width) { if (st.stack.size()>1) st.stack.erase(st.stack.begin()); st.width=true; }
                    moveTo(st.x,st.y+st.stack.back());
                }
                clearStack(); break;
            case 21:                                                       // rmoveto
                if (st.stack.size()>=2) {
                    if (!st.width) { if (st.stack.size()>2) st.stack.erase(st.stack.begin()); st.width=true; }
                    const int k=int(st.stack.size());
                    moveTo(st.x+st.stack[k-2],st.y+st.stack[k-1]);
                }
                clearStack(); break;
            case 22:                                                       // hmoveto
                if (!st.stack.empty()) {
                    if (!st.width) { if (st.stack.size()>1) st.stack.erase(st.stack.begin()); st.width=true; }
                    moveTo(st.x+st.stack.back(),st.y);
                }
                clearStack(); break;
            case 1: case 3: case 18: case 23:                              // stems
                doStems(); break;
            case 19: case 20:                                              // hintmask / cntrmask
                infoHints(true); break;
            case 5: {                                                      // rlineto
                const int k=int(st.stack.size());
                for (int i=0;i+1<k;i+=2) lineTo(st.x+st.stack[i],st.y+st.stack[i+1]);
                clearStack(); break;
            }
            case 6: {                                                      // hlineto
                const int k=int(st.stack.size());
                for (int i=0;i<k;++i) { if (i%2==0) lineTo(st.x+st.stack[i],st.y); else lineTo(st.x,st.y+st.stack[i]); }
                clearStack(); break;
            }
            case 7: {                                                      // vlineto
                const int k=int(st.stack.size());
                for (int i=0;i<k;++i) { if (i%2==0) lineTo(st.x,st.y+st.stack[i]); else lineTo(st.x+st.stack[i],st.y); }
                clearStack(); break;
            }
            case 8: {                                                      // rrcurveto
                const int k=int(st.stack.size());
                for (int i=0;i+5<k;i+=6)
                    relCurve(st.stack[i],st.stack[i+1],st.stack[i+2],st.stack[i+3],st.stack[i+4],st.stack[i+5]);
                clearStack(); break;
            }
            case 24: {                                                     // rcurveline
                const int k=int(st.stack.size());
                int i=0;
                for (;i+7<k;i+=6)
                    relCurve(st.stack[i],st.stack[i+1],st.stack[i+2],st.stack[i+3],st.stack[i+4],st.stack[i+5]);
                if (i+1<k) lineTo(st.x+st.stack[i],st.y+st.stack[i+1]);
                clearStack(); break;
            }
            case 25: {                                                     // rlinecurve
                const int k=int(st.stack.size());
                int i=0;
                for (;i+7<k;i+=2) lineTo(st.x+st.stack[i],st.y+st.stack[i+1]);
                if (i+5<k)
                    relCurve(st.stack[i],st.stack[i+1],st.stack[i+2],st.stack[i+3],st.stack[i+4],st.stack[i+5]);
                clearStack(); break;
            }
            case 26: {                                                     // vvcurveto
                const int k=int(st.stack.size());
                int i=0; double dx1=0;
                if (k%4==1) { dx1=st.stack[0]; i=1; }
                for (;i+3<k;i+=4) {
                    const double dya=st.stack[i], dxb=st.stack[i+1], dyb=st.stack[i+2], dyc=st.stack[i+3];
                    relCurve(dx1,dya,dxb,dyb,0,dyc);
                    dx1=0;
                }
                clearStack(); break;
            }
            case 27: {                                                     // hhcurveto
                const int k=int(st.stack.size());
                int i=0; double dy1=0;
                if (k%4==1) { dy1=st.stack[0]; i=1; }
                for (;i+3<k;i+=4) {
                    const double dxa=st.stack[i], dxb=st.stack[i+1], dyb=st.stack[i+2], dxc=st.stack[i+3];
                    relCurve(dxa,dy1,dxb,dyb,dxc,0);
                    dy1=0;
                }
                clearStack(); break;
            }
            case 30: case 31: {                                            // vhcurveto / hvcurveto
                const int k=int(st.stack.size());
                const int groups=k/4;
                const bool hasExtra=(k%4)==1;
                double extra=hasExtra ? st.stack[k-1] : 0;
                bool horiz=(b==31);
                for (int g=0; g<groups; ++g) {
                    const int i=g*4;
                    const double a0=st.stack[i],a1=st.stack[i+1],a2=st.stack[i+2],a3=st.stack[i+3];
                    const bool last=(g==groups-1);
                    if (horiz) {
                        const double x1=st.x+a0, y1=st.y;
                        const double x2=x1+a1, y2=y1+a2;
                        curveTo(x1,y1,x2,y2,x2+(last ? extra : 0),y2+a3);
                    } else {
                        const double x1=st.x, y1=st.y+a0;
                        const double x2=x1+a1, y2=y1+a2;
                        curveTo(x1,y1,x2,y2,x2+a3,y2+(last ? extra : 0));
                    }
                    horiz=!horiz;
                }
                clearStack(); break;
            }
            case 10: case 29: {                                            // callsubr / callgsubr
                if (st.stack.empty()) break;
                const int raw=int(st.stack.back());
                st.stack.pop_back();
                const U atSub=(b==10) ? cffLocal : cffGlobal;
                const U count=(b==10) ? cffLocalCount : cffGlobalCount;
                const int idx=raw+subrBias(count);
                U subStart=0,subSize=0;
                if (idx>=0 && cffItem(atSub,U(idx),subStart,subSize)) exec(subStart,subSize,depth+1);
                break;
            }
            case 11: return;                                               // return
            case 14: {                                                     // endchar
                if (!st.width && st.stack.size()==1) st.stack.clear();
                closeContour();
                st.done=true;
                break;
            }
            default: break;
            }
        }
    };
    exec(cs,csSize,0);
    closeContour();
    return true;
}

namespace {
// Signed-area accumulation (as in font-rs): each segment adds the area it covers to the cells
// it crosses; a running sum along the buffer gives the coverage.
struct Raster {
    int w,h;
    std::vector<float> acc;
    void line(float x0,float y0,float x1,float y1) {
        if (y0==y1) return;
        float dir=1;
        if (y0>y1) { std::swap(x0,x1); std::swap(y0,y1); dir=-1; }
        const float dxdy=(x1-x0)/(y1-y0);
        float x=x0;
        if (y0<0) { x-=y0*dxdy; y0=0; }
        const int yEnd=std::min(h,int(std::ceil(y1)));
        for (int y=int(y0);y<yEnd;++y) {
            const std::size_t row=std::size_t(y)*w;
            const float dy=std::min(float(y+1),y1)-std::max(float(y),y0);
            const float xnext=x+dxdy*dy;
            const float d=dy*dir;
            const float a0=std::min(x,xnext), a1=std::max(x,xnext);
            const float fl=std::floor(a0);
            const int i0=int(fl), i1=int(std::ceil(a1));
            auto add=[&](int i,float v) { if (i>=0 && i<w) acc[row+std::size_t(i)]+=v; else if (i<0) acc[row]+=v; };
            if (i1<=i0+1) {
                const float xm=0.5f*(x+xnext)-fl;
                add(i0,d-d*xm);
                add(i0+1,d*xm);
            } else {
                const float s=1.0f/(a1-a0);
                const float f0=a0-fl;
                const float b0=0.5f*s*(1-f0)*(1-f0);
                const float f1=a1-std::ceil(a1)+1;
                const float bm=0.5f*s*f1*f1;
                add(i0,d*b0);
                if (i1==i0+2) add(i0+1,d*(1-b0-bm));
                else {
                    const float b1=s*(1.5f-f0);
                    add(i0+1,d*(b1-b0));
                    for (int i=i0+2;i<i1-1;++i) add(i,d*s);
                    const float b2=b1+float(i1-i0-3)*s;
                    add(i1-1,d*(1-b2-bm));
                }
                add(i1,d*bm);
            }
            x=xnext;
        }
    }
    void quad(float x0,float y0,float cx,float cy,float x1,float y1) {
        const float dd=std::fabs(x0-2*cx+x1)+std::fabs(y0-2*cy+y1);
        const int steps=std::max(1,std::min(32,int(std::sqrt(dd*4)+1)));
        float px=x0,py=y0;
        for (int k=1;k<=steps;++k) {
            const float t=float(k)/float(steps), u=1-t;
            const float qx=u*u*x0+2*u*t*cx+t*t*x1, qy=u*u*y0+2*u*t*cy+t*t*y1;
            line(px,py,qx,qy);
            px=qx; py=qy;
        }
    }
};
}

bool FontFile::render(U g,float scale,GlyphBitmap& out,float wide) const {
    pv::watchdog::Scope rasterScope("font/raster");
    out=GlyphBitmap{};
    out.advance=advance(g,scale)*wide;
    std::vector<Point> pts;
    std::vector<U> ends;
    if (!ready()) return false;
    if (cffAt) { if (!cffOutline(g,pts,ends)) return false; }
    else if (!outline(g,pts,ends,0)) return false;
    if (pts.empty()) return true;
    float minX=1e9f,minY=1e9f,maxX=-1e9f,maxY=-1e9f;
    for (auto& p:pts) {
        p.x*=scale*wide; p.y*=-scale;                  // y down
        minX=std::min(minX,p.x); maxX=std::max(maxX,p.x);
        minY=std::min(minY,p.y); maxY=std::max(maxY,p.y);
    }
    out.left=int(std::floor(minX)); out.top=-int(std::floor(minY));
    out.width=int(std::ceil(maxX))-out.left+1;
    out.height=int(std::ceil(maxY))-int(std::floor(minY))+1;
    if (out.width<=0 || out.height<=0 || out.width>2048 || out.height>2048) return false;
    Raster r{out.width,out.height,std::vector<float>(std::size_t(out.width)*out.height+1,0.0f)};
    const float ox=float(out.left), oy=std::floor(minY);
    U first=0;
    for (U e:ends) {
        if (e<first || e>=pts.size()) return false;
        const U n=e-first+1;
        auto at=[&](U k) { const Point& p=pts[first+(k%n)]; return Point{p.x-ox,p.y-oy,p.on}; };
        // Start on an on-curve point, or the midpoint of two off-curve points.
        U s=0;
        while (s<n && !at(s).on) ++s;
        Point start= s<n ? at(s) : Point{(at(0).x+at(1).x)/2,(at(0).y+at(1).y)/2,true};
        Point cur=start;
        bool control=false;
        Point ctrl{};
        for (U k=1;k<=n;++k) {
            const Point p=at(s+k);
            if (p.on) {
                if (control) r.quad(cur.x,cur.y,ctrl.x,ctrl.y,p.x,p.y);
                else r.line(cur.x,cur.y,p.x,p.y);
                cur=p; control=false;
            } else if (control) {
                const Point mid{(ctrl.x+p.x)/2,(ctrl.y+p.y)/2,true};
                r.quad(cur.x,cur.y,ctrl.x,ctrl.y,mid.x,mid.y);
                cur=mid; ctrl=p;
            } else { ctrl=p; control=true; }
        }
        if (control) r.quad(cur.x,cur.y,ctrl.x,ctrl.y,start.x,start.y);
        else if (cur.x!=start.x || cur.y!=start.y) r.line(cur.x,cur.y,start.x,start.y);
        first=e+1;
    }
    out.alpha.resize(std::size_t(out.width)*out.height);
    pv::memstat::trackVector(out.alpha.data(),pv::memstat::Cat::glyphs,out.alpha.capacity(),1,"bitmap");
    float sum=0;
    for (std::size_t i=0;i<out.alpha.size();++i) {
        sum+=r.acc[i];
        out.alpha[i]=Byte(std::min(1.0f,std::fabs(sum))*255.0f+0.5f);
    }
    return true;
}

void codepoints(const std::string& s,std::vector<U>& out) {
    out.clear();
    for (std::size_t i=0;i<s.size();) {
        const Byte c=Byte(s[i]);
        U cp=0xfffd, n=1;
        if (c<0x80) cp=c;
        else if ((c>>5)==6 && i+1<s.size()) { cp=((c&31u)<<6)|(Byte(s[i+1])&63u); n=2; }
        else if ((c>>4)==14 && i+2<s.size()) { cp=((c&15u)<<12)|((Byte(s[i+1])&63u)<<6)|(Byte(s[i+2])&63u); n=3; }
        else if ((c>>3)==30 && i+3<s.size()) { cp=((c&7u)<<18)|((Byte(s[i+1])&63u)<<12)|((Byte(s[i+2])&63u)<<6)|(Byte(s[i+3])&63u); n=4; }
        out.push_back(cp);
        i+=n;
    }
}
namespace {
const FontFile* faceFor(const std::vector<const FontFile*>& faces,U cp,U& g) {
    for (auto* f:faces) if (f && f->ready() && (g=f->glyph(cp))!=0) return f;
    g=0;
    return faces.empty() ? nullptr : faces[0];
}
float pixelsOf(float size) { return size*96.0f/72.0f; }
}
float measureText(const std::vector<const FontFile*>& faces,const std::string& text,float size,float letterSpacing) {
    std::vector<U> cps;
    codepoints(text,cps);
    const float spacing=letterSpacing*0.001f*pixelsOf(size);
    float x=0;
    for (std::size_t i=0;i<cps.size();++i) {
        U g=0;
        const FontFile* f=faceFor(faces,cps[i],g);
        if (f) x+=f->advance(g,f->scale(pixelsOf(size)));
        if (spacing!=0 && i+1<cps.size()) x+=spacing;
    }
    return x;
}
float drawText(const std::vector<const FontFile*>& faces,const std::string& text,const TextStyle& style,
               Byte* rgba,int width,int height,float x,float y) {
    std::vector<U> cps;
    codepoints(text,cps);
    const float start=x;
    GlyphBitmap bm;
    for (U cp:cps) {
        U g=0;
        const FontFile* f=faceFor(faces,cp,g);
        if (!f) continue;
        // Subpixel x positions are rounded: glyphs are drawn whole pixels apart.
        if (!f->render(g,f->scale(pixelsOf(style.size)),bm)) continue;
        const int ox=int(std::lround(x))+bm.left, oy=int(std::lround(y))-bm.top;
        for (int row=0;row<bm.height;++row) {
            const int py=oy+row;
            if (py<0 || py>=height) continue;
            for (int col=0;col<bm.width;++col) {
                const int px=ox+col;
                if (px<0 || px>=width) continue;
                const U a=U(bm.alpha[std::size_t(row)*bm.width+col])*style.color[3]/255;
                if (!a) continue;
                Byte* o=rgba+(std::size_t(py)*width+px)*4;
                for (int c=0;c<3;++c) o[c]=Byte((style.color[c]*a+o[c]*(255-a))/255);
                o[3]=Byte(a+o[3]*(255-a)/255);
            }
        }
        x+=bm.advance;
    }
    return x-start;
}
}
