#pragma once
#include "core/iostore.hpp"
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// TrueType fonts (glyf outlines) of the game's .ufont files and an anti-aliased rasterizer
// (R022). Coverage is accumulated per pixel from the signed area of each outline segment.
namespace pv::io {
struct GlyphBitmap {
    int width=0, height=0, left=0, top=0;     // top: rows above the baseline
    float advance=0;                           // pixels
    std::vector<Byte> alpha;
};
struct PakFileReader;
class FontFile {
public:
    // R058: process-unique identity for glyph caches. Pointers are reused after a Screen frees
    // its faces (newlib on Vita), which made the global caches return another face's glyphs.
    const std::uint64_t id = nextId();
    static std::uint64_t nextId() { static std::uint64_t n = 0; return ++n; }
    // data: the font file (a TTF, not the .ufont wrapper).
    bool open(std::vector<Byte> data);
    // Lazy reader over a compressed PAK font: tables and glyphs are fetched block by block.
    bool openLazy(std::unique_ptr<PakFileReader> reader,U base,U size);
    bool ready() const { return !bytes.empty() || reader != nullptr; }
    U glyph(U codepoint) const;
    // Pixels per font unit for an em of the given pixel size.
    float scale(float pixels) const { return unitsPerEm ? pixels/float(unitsPerEm) : 0; }
    float advance(U glyph,float scale) const;
    bool render(U glyph,float scale,GlyphBitmap& out,float wide=1) const;   // wide: width of the letters against their height
    int ascent=0, descent=0, lineGap=0, unitsPerEm=0;
private:
    std::vector<Byte> bytes;
    std::unique_ptr<PakFileReader> reader;
    U lazyBase=0, lazySize=0;
    U totalSize() const { return reader ? lazySize : U(bytes.size()); }
    bool fetch(U off,U n,Byte* dst) const;
    U u32(U off) const;
    U u16(U off) const;
    int s16At(U off) const;
    bool failOpen();
    bool parseOpen();
    mutable std::unordered_map<U,U> cmapCache;
    U cmap=0, cmapFormat=0, glyf=0, loca=0, hmtx=0, glyphs=0, metrics=0;
    bool longLoca=false;
    struct Point { float x, y; bool on; };
    bool outline(U glyph,std::vector<Point>& points,std::vector<U>& ends,int depth) const;
    bool table(const char* tag,U& at,U& size) const;
    // OpenType CFF (OTTO) outlines: Type 2 charstrings over CFF INDEX tables.
    U cffAt=0, cffCharStrings=0, cffGlobal=0, cffLocal=0;
    U cffGlobalCount=0, cffLocalCount=0;
    float cffScale=1;                             // FontMatrix em units (glyph -> font units)
    bool cffOpen();
    bool cffIndex(U at,U& count,U& offSize,U& offsets,U& data) const;
    bool cffItem(U at,U index,U& start,U& size) const;
    bool cffOutline(U glyph,std::vector<Point>& points,std::vector<U>& ends) const;
};
// UTF-8 to code points; invalid bytes become U+FFFD.
void codepoints(const std::string& text,std::vector<U>& out);
// Font of a Font_Main-style composite font for one code point: the faces are tried in order.
struct TextStyle {
    float size=24;                             // UE font size (points at 96 DPI)
    Byte color[4]={255,255,255,255};
};
// Draw UTF-8 text into an RGBA8 canvas with alpha blending, the baseline at y. Faces are tried
// in order for each code point. Returns the advance in pixels.
float drawText(const std::vector<const FontFile*>& faces,const std::string& text,const TextStyle& style,
               Byte* rgba,int width,int height,float x,float y);
// letterSpacing: FSlateFontInfo::LetterSpacing in 1/1000 em units (added between glyphs).
float measureText(const std::vector<const FontFile*>& faces,const std::string& text,float size,float letterSpacing=0);
}
