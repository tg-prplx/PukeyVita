#pragma once
#include "core/iostore.hpp"

namespace pv::io {
struct Module { char name[64]{}, phase[48]{}; };
struct Startup {
    char map[192]{}, leaf[96]{}, viewport[128]{};
    Module modules[8]{};
    U count=0;
};
constexpr U configScratch=224*1024;
Status readStartup(const Source& pak,Decoder& codec,Byte* work,U capacity,Startup& result,U& entries);
bool readIni(const char* config,U length,Startup& result);
bool readProject(const char* json,U length,Startup& result);
}
