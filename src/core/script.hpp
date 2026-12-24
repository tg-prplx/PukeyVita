#pragma once
#include "core/zen.hpp"
#include "core/startup.hpp"
#include <utility>
#include <vector>

namespace pv::io {
struct Script {
    const Byte* code=nullptr;
    U bytes=0,logical=0,flags=0,params=0;
};
struct Names {
    const Byte* fields=nullptr;
    const Byte* text=nullptr;
    U count=0,length=0;
    bool open(const Byte* block,U n);
    bool match(U name,const char* s) const;
    // marks: offsets of every markStep-th name (R078); without them the name is found by adding
    // up the lengths of all names before it.
    static constexpr U markStep=32;
    bool copy(U name,char* out,U capacity,const std::vector<U>* marks=nullptr) const;
    void mark(std::vector<U>& marks) const;
};
bool function(const Names& names,const Byte* data,U length,Script& out);
// Names of global script objects (the ScriptObjects chunk of global.ucas).
struct Symbols {
    const Classes& classes;
    Names names{};
    const Byte* records=nullptr;
    std::vector<U> marks{};
    bool init(const Byte* data,U length);
    bool describe(std::uint64_t key,char* dest,U cap,U depth=0) const;
};
enum class Stop { invalid,unsupported,missingNative,returned,limit };
struct Trace {
    U world=0,exports=0,functions=0,entry=0,callee=0,jump=0,steps=0,opcode=0;
    char native[192]{},requiredClass[128]{};
    Stop stop=Stop::invalid;
};
// Run a single event in isolation. No system calls, object constructors or guessed return values.
bool traceEvent(const Classes& classes,const Byte* globals,U globalBytes,const Byte* data,U n,
                const Startup& startup,Trace& trace);
bool translate(const Script& script,U address,U& position);
// Static walk over every expression. The sink receives call and object-reference
// opcodes with their operand bytes. Nothing is executed. failedAt is the disk
// offset of the top-level statement that could not be decoded.
using CallSink=void(*)(void* context,Byte op,const Byte* operand,U available);
bool walk(const Script& script,CallSink sink,void* context,U& failedAt);
// (logical address, byte offset) of every expression, in order, and the end (R022 VM).
bool addresses(const Script& script,std::vector<std::pair<U,U>>& starts);
// Byte offset after the expression at p.
bool skipExpression(const Script& script,U& p);
// Top-level properties of a cooked UFunction (parameters, return value, locals), in order.
struct FunctionProperty { U name=0, number=0, type=0; std::uint64_t flags=0; };
bool functionProperties(const Names& names,const Byte* data,U length,std::vector<FunctionProperty>& out);
Status boot(const Store& main,const Source& archive,Decoder& codec,const Classes& classes,
            const Byte* globals,U globalBytes,const Startup& startup,Byte* page,Trace& trace);
}
