#pragma once
#include "core/iostore.hpp"
#include <functional>
#include <string>
#include <vector>

// Cooked UTexture2D data (R022): platform data after the properties of a Texture2D export,
// and CPU decoding of its pixel formats to RGBA8 (bytes R, G, B, A).
namespace pv::io {
// FBulkDataMapEntry of a zen package header: payload offset and size, EBulkDataFlags.
struct BulkEntry {
    std::uint64_t offset=0, duplicate=0, size=0;
    U flags=0;
    bool inlined() const { return !(flags&(0x100|0x800|0x4000)); }
    // IoStore chunk type of a payload stored outside the package: 2 bulk, 3 optional, 4 mapped.
    Byte chunkType() const { return flags&0x800 ? 3 : flags&0x4000 ? 4 : 2; }
};
bool bulkMap(const Byte* package,U n,std::vector<BulkEntry>& out);
struct TextureMip {
    U width=0, height=0, depth=1;
    U bulk=~0u;             // index in the package's bulk map
    U at=0;                 // inline payload: offset in the package file
};
struct Texture {
    std::string format;     // PF_BC7, PF_DXT5, PF_B8G8R8A8, ...
    U width=0, height=0, slices=1, firstMip=0;
    bool cube=false, virtualTexture=false;
    std::vector<TextureMip> mips;
};
// body: export body offset in the package file, size its length, tail the offset of the
// native data in the body (Object::body, size, tail).
bool parseTexture(const Byte* package,U n,U body,U size,U tail,const std::vector<BulkEntry>& bulk,
                  Texture& out,std::string* why=nullptr,bool array=false,
                  const std::function<U(U from,U to)>* need=nullptr);   // decodes package bytes on demand (R080)
// Bytes of a mip of width x height in a format; 0 if the format is not supported.
U mipBytes(const std::string& format,U width,U height);
bool decodable(const std::string& format);
bool decode(const std::string& format,const Byte* src,U srcSize,U width,U height,Byte* rgba);
// R065: decode a block-compressed mip directly at 1/2 (r=1) or 1/4 (r=2) size by
// averaging the 2x2 / 4x4 texels of each block into the output pixel (no full-size RGBA
// buffer and no separate halve passes). Requires width/height divisible by 4 and by 2^r.
bool decodeDownsampled(const std::string& format,const Byte* src,U srcSize,U width,U height,
                       U outW,U outH,int r,Byte* rgba);
bool bc7TablesConsistent();
// Box filter to half size (odd sizes round up), in place.
void halve(std::vector<Byte>& rgba,U& width,U& height);
// Packed BC mips for the Vita GXM backend (R040): instead of decoding DXT1/DXT5 to RGBA,
// Mount::texture stores a 16-byte header followed by the compressed blocks. Only the Vita
// path creates these buffers; the PC backend always sees RGBA8.
struct PackedTexture {
    U format=0;             // 1 = UBC1 (DXT1), 3 = UBC3 (DXT5)
    U width=0, height=0;
    U bytes=0;
    const Byte* data=nullptr;
};
U packedTextureBytes(U format,U width,U height);
void writePackedTextureHeader(Byte* dst,U format,U width,U height);
bool packedTexture(const Byte* pixels,PackedTexture& out);
}
