#include "core/stream.hpp"
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

using pv::BlockReader;
constexpr unsigned block = BlockReader::block;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)
int main(int argc, char**) {
    const bool bench = argc>1;
    const unsigned pages = 256;
    std::vector<unsigned char> pool(8*block), out(block);
    // Create a synthetic file in CTest's build directory. Never touch game data.
    std::unique_ptr<std::FILE,decltype(&std::fclose)> f(std::fopen("stream-fixture.bin","wb+x"),std::fclose);
    CHECK(f);
    for (unsigned i=0;i<pages;++i) {
        for (unsigned j=0;j<block;++j) out[j]=static_cast<unsigned char>(i+j);
        CHECK(std::fwrite(out.data(),1,block,f.get())==block);
    }
    CHECK(std::fwrite("end",1,3,f.get())==3);
    CHECK(!BlockReader(nullptr,pool.data(),pool.size()).ready());
    CHECK(!BlockReader(f.get(),pool.data(),block-1).ready());
    BlockReader r(f.get(),pool.data(),2*block);
    CHECK(r.ready() && r.read(block-1,out.data(),3));
    CHECK(out[0]==255 && out[1]==1 && out[2]==2 && r.misses()==2);
    CHECK(r.read(0,out.data(),1) && r.hits()==1);
    CHECK(r.read(2*block,out.data(),1) && r.read(0,out.data(),1) && r.hits()==2);
    CHECK(r.read(pages*block,out.data(),3) && out[2]=='d');
    CHECK(!r.read(pages*block,out.data(),4));
    CHECK(!r.read(1,out.data(),static_cast<std::size_t>(-1)));
    CHECK(!r.read(0,nullptr,1) && r.read(pages*block+3,nullptr,0));
    // Consume a large record in small slices, including unaligned boundaries.
    for (unsigned length : {677954u,13329725u}) {
        unsigned offset = block-7;
        unsigned char slice[8191];
        while (length) {
            const unsigned take = length < sizeof(slice) ? length : static_cast<unsigned>(sizeof(slice));
            CHECK(r.read(offset,slice,take));
            for (unsigned i=0;i<take;++i)
                CHECK(slice[i] == static_cast<unsigned char>((offset+i)/block+(offset+i)%block));
            length -= take;
            offset += take;
        }
    }
    if (bench) for (unsigned n : {2u,4u,8u}) {
        for (int pattern=0;pattern<3;++pattern) {
            BlockReader reader(f.get(),pool.data(),n*block);
            unsigned seed=42;
            const auto start = std::chrono::steady_clock::now();
            for (unsigned i=0;i<4096;++i) {
                seed = 1664525u*seed+1013904223u;
                unsigned id = pattern == 0 ? i%pages : (seed>>16)%(pattern==1 ? pages : 6);
                CHECK(reader.read(id*block,out.data(),block));
                CHECK(out[0]==id && out[block-1]==static_cast<unsigned char>(id-1));
            }
            const auto elapsed = std::chrono::steady_clock::now()-start;
            std::printf("pages %u pattern %d hits %u loads %u ms %.2f\n", n,pattern,
                reader.hits(),reader.misses(),std::chrono::duration<double,std::milli>(elapsed).count());
        }
    }
    f.reset();
    CHECK(std::remove("stream-fixture.bin")==0);
}
