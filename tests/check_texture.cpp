// Texture decoding (R022). Without arguments: format tables and known blocks. With the
// owner's Paks folder and schema.txt: every Texture2D of the start closure is parsed and
// decoded; --png <name> writes build/png/<name>.png (local only, derived from game data).
#include "core/mount.hpp"
#include "core/font.hpp"
#include "png.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace pv::io;
using pvtest::png;
#define CHECK(x) do { if (!(x)) { std::printf("line %d %s\n",__LINE__,#x); return 1; } } while (0)

namespace {
struct Writer {
    Byte b[16]{};
    U p=0;
    void put(U v,U n) { for (U k=0;k<n;++k,++p) b[p>>3]|=Byte(((v>>k)&1)<<(p&7)); }
};
}

int main(int argc,char** argv) {
    CHECK(bc7TablesConsistent());
    // BC1: red and blue endpoints, texel 0 = c0, 1 = c1, 2 = 2/3 c0 + 1/3 c1.
    const Byte bc1[8]={0x00,0xf8,0x1f,0x00,0x24,0,0,0};
    Byte out[64];
    CHECK(decode("PF_DXT1",bc1,8,4,4,out));
    CHECK(out[0]==255 && out[2]==0 && out[4]==0 && out[6]==255 && out[8]==170 && out[10]==85 && out[11]==255);
    // BC7 mode 6: endpoint 0 = 127,0,0,127 with p-bit 1, endpoint 1 = 0 with p-bit 0, all indices 0.
    Writer w;
    w.put(1u<<6,7);
    for (U v:{127u,0u,0u,0u,0u,0u,127u,0u}) w.put(v,7);
    w.put(1,1); w.put(0,1);
    CHECK(decode("PF_BC7",w.b,16,4,4,out));
    CHECK(out[0]==255 && out[1]==1 && out[2]==1 && out[3]==255 && out[60]==255 && out[63]==255);
    std::vector<Byte> img(4*4*4,0);
    for (U i=0;i<16;++i) img[4*i]=Byte(i*16);
    U iw=4,ih=4;
    halve(img,iw,ih);
    CHECK(iw==2 && ih==2 && img[0]==40);
    // R081: decoding straight to a half or a quarter gives the bytes of decode() and halve().
    for (const char* format:{"PF_DXT1","PF_DXT5","PF_BC4","PF_BC5","PF_BC7","PF_B8G8R8A8","PF_R8G8B8A8","PF_G8"}) {
        constexpr U fw=64, fh=32;
        std::vector<Byte> src(mipBytes(format,fw,fh)), full(fw*fh*4), fast(fw*fh*4);
        U seed=0x9e3779b9u;
        for (Byte& b:src) { seed^=seed<<13; seed^=seed>>17; seed^=seed<<5; b=Byte(seed>>24); }
        if (!std::strcmp(format,"PF_BC7")) for (U k=0;k<src.size();k+=16) src[k]=Byte((src[k]&~((2u<<(k/16%8))-1u))|(1u<<(k/16%8)));
        CHECK(decode(format,src.data(),U(src.size()),fw,fh,full.data()));
        U hw=fw, hh=fh;
        for (int r=1;r<=2;++r) {
            halve(full,hw,hh);
            CHECK(decodeDownsampled(format,src.data(),U(src.size()),fw,fh,hw,hh,r,fast.data()));
            CHECK(!std::memcmp(full.data(),fast.data(),std::size_t(hw)*hh*4));
        }
    }
    std::printf("Texture tables and blocks: ok\n");
    if (argc<3) return 0;

    static Mount mount;
    mount.begin(argv[1],argv[2]);
    while (mount.step()) {}
    CHECK(mount.report().phase==Phase::mounted && mount.objects());
    const Objects& o=*mount.objects();
    std::map<std::string,U> formats;
    U textures=0, decoded=0, separate=0;
    std::map<std::string,int> wanted;
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--png")) wanted[argv[a+1]]=-1;
    for (std::size_t k=0;k<o.all.size();++k) {
        if (o.all[k].cls!="Texture2D") continue;
        ++textures;
        Texture t;
        U tw=0, th=0;
        std::vector<Byte> rgba;
        const Status s=mount.texture(int(k),4096,t,tw,th,rgba);
        ++formats[t.format.empty() ? "?" : t.format];
        if (s!=Status::ok) {
            std::vector<Byte> pkg;
            std::vector<BulkEntry> bulk;
            std::string why="package";
            const Object& ob=o.all[k];
            if (mount.packageData(ob.package,pkg)==Status::ok) {
                why=bulkMap(pkg.data(),U(pkg.size()),bulk) ? "" : "bulk map";
                if (why.empty()) parseTexture(pkg.data(),U(pkg.size()),ob.body,ob.size,ob.tail,bulk,t,&why);
            }
            std::printf("fail %s [%s] %d %s body %u size %u tail %u bulk %u\n",o.fullName(int(k)).c_str(),
                        t.format.c_str(),int(s),why.c_str(),ob.body,ob.size,ob.tail,U(bulk.size()));
            continue;
        }
        ++decoded;
        if (o.all[k].name=="title03_Button_Normal_") {
            U h=2166136261u;
            for (Byte c:rgba) h=(h^c)*16777619u;
            std::printf("title03_Button_Normal_ %ux%u FNV-1a %08x\n",tw,th,h);
            CHECK(tw==532 && th==112);
        }
        bool outside=false;
        for (auto& m:t.mips) outside|=m.at==0;
        separate+=outside;
        auto it=wanted.find(o.all[k].name);
        if (it!=wanted.end()) {
            const std::string path="build/png/"+o.all[k].name+".png";
            CHECK(png(path.c_str(),rgba.data(),tw,th));
            std::printf("wrote %s %ux%u %s mips %u\n",path.c_str(),tw,th,t.format.c_str(),U(t.mips.size()));
        }
    }
    for (auto& [f,n]:formats) std::printf("format %s: %u\n",f.c_str(),n);
    std::printf("Texture2D of the start closure: %u, decoded %u, with payload outside the package %u\n",
                textures,decoded,separate);
    CHECK(textures && decoded==textures);
    // PAK files (R022): index, a font face and a movie header.
    const Pak* pak=mount.pak();
    CHECK(pak && pak->files()==4633);
    std::vector<std::string> paths;
    pak->list(paths);
    U fonts=0, movies=0;
    for (auto& p:paths) { fonts+=p.size()>6 && !p.compare(p.size()-6,6,".ufont"); movies+=p.size()>4 && !p.compare(p.size()-4,4,".mp4"); }
    std::printf("PAK: %u files, %u fonts, %u movies\n",U(paths.size()),fonts,movies);
    CHECK(fonts==32 && movies==85);
    std::vector<Byte> font;
    {
        PakFile ff;
        CHECK(pak->find("PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSans-Demibold/MiSans-Demibold.ufont",ff));
        std::printf("font entry offset %llu size %llu stored %llu method %u block %u blocks %u first %u\n",(unsigned long long)ff.offset,
                    (unsigned long long)ff.size,(unsigned long long)ff.stored,ff.method,ff.blockSize,U(ff.blocks.size()),ff.blocks.empty() ? 0 : ff.blocks[0]);
    }
    CHECK(mount.pakFile("PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSans-Demibold/MiSans-Demibold.ufont",font)==Status::ok);
    std::printf("MiSans-Demibold.ufont %u bytes\n",U(font.size()));
    // .ufont: serialized FFontFaceData, a byte array (u32 count, the font file) and more data.
    const U ttf=U(font[0]|(font[1]<<8)|(font[2]<<16)|(font[3]<<24));
    std::printf("font file %u bytes, tag %02x%02x%02x%02x\n",ttf,font[4],font[5],font[6],font[7]);
    CHECK(ttf<=font.size()-4 && ((font[4]==0 && font[5]==1) || !std::memcmp(font.data()+4,"OTTO",4)));
    for (auto& p:paths) if (p.size()>6 && !p.compare(p.size()-6,6,".ufont")) {
        std::vector<Byte> face;
        CHECK(mount.pakFile(p,face)==Status::ok && face.size()>8);
        const U bytes=U(face[0]|(face[1]<<8)|(face[2]<<16)|(face[3]<<24));
        std::printf("font %s %u %.4s\n",p.c_str()+p.rfind('/')+1,bytes,face[4] ? (const char*)face.data()+4 : "TTF ");
    }
    // Fonts (R022): English and Japanese menu text drawn with the game's faces.
    auto face=[&](const char* path,FontFile& out) {
        std::vector<Byte> wrapped;
        if (mount.pakFile(path,wrapped)!=Status::ok || wrapped.size()<4) return false;
        const U n=U(wrapped[0]|(wrapped[1]<<8)|(wrapped[2]<<16)|(wrapped[3]<<24));
        if (n>wrapped.size()-4) return false;
        return out.open(std::vector<Byte>(wrapped.begin()+4,wrapped.begin()+4+n));
    };
    static FontFile latin,japanese;
    CHECK(face("PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSans-Demibold/MiSans-Demibold.ufont",latin));
    CHECK(face("PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/NotoSerif/NotoSerifJP-Black.ufont",japanese));
    std::vector<Byte> canvas(640*200*4,0);
    for (std::size_t i=3;i<canvas.size();i+=4) canvas[i]=255;
    TextStyle style;
    style.size=28;
    const float wide=drawText({&latin,&japanese},"New Game / Continue",style,canvas.data(),640,200,10,50);
    style.color[1]=80; style.color[2]=120;
    drawText({&japanese,&latin},u8"\u65b0\u3057\u304f\u59cb\u3081\u308b \u5730\u7344\u306e\u30d0\u30fc",style,canvas.data(),640,200,10,130);
    CHECK(png("build/png/text.png",canvas.data(),640,200));
    std::printf("Text: \"New Game / Continue\" %.1f px wide at size 28, build/png/text.png\n",wide);
    CHECK(wide>200 && wide<500);
    PakFile movie;
    CHECK(pak->find("PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Movie/Event/T_PRERENDER_TITLE.mp4",movie));
    Byte box[8];
    std::printf("T_PRERENDER_TITLE.mp4 %llu bytes, method %u\n",(unsigned long long)movie.size,movie.method);
    CHECK(pak->readRange(movie,0,box,8)==Status::ok && !std::memcmp(box+4,"ftyp",4));
    return 0;
}
