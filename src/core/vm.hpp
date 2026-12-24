#pragma once
#include "core/mount.hpp"
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// Blueprint bytecode interpreter (R022). Values are pv::io::Value, addressed by property name:
// locals of a call, the persistent ubergraph frame and instance variables of an Instance.
// Defaults of instance variables come from the template object's archetype chain. Native
// functions are C++ callbacks registered by "Class.Function" (class leaf of the /Script
// import) and found along the native super chain of the object's class.
namespace pv::vm {
using pv::io::Value;
using pv::io::Instance;
using pv::io::Objects;
using pv::io::Kind;
using pv::io::Byte;
using pv::io::U;

struct Call;
using Native=std::function<void(Call&)>;
using pv::io::ValueMap;

struct Function {
    int object=-1;
    std::string name, owner;                  // function and class leaf
    const Objects::PackageTables* tables=nullptr;
    std::shared_ptr<std::vector<Byte>> data;
    pv::io::Script script{};
    struct Prop { std::string name; std::uint64_t flags=0; std::uint32_t hash=0; };
    std::vector<Prop> props;
    std::vector<std::pair<U,U>> starts;       // logical address -> byte offset
    bool ubergraph=false;
    // Decoded operands (R067, R078): names, property paths and calls are met at every execution;
    // reading the name map each time cost more than the operation itself. decoded[offset] is
    // the index + 1 in paths (property paths and names) or in sites (calls).
    struct Path { std::string name; std::uint32_t hash=0; U end=0; };
    struct Site {
        std::string name, key;                // function name; "Class.Func" of a native import
        int fn=-1;                            // function object of a final call
        U end=0;                              // offset of the first argument
        // What the call last resolved to, for a class of self and a state of the machine.
        U version=0;
        int cls=-1;
        std::string nativeCls;
        const Function* target=nullptr;
        const Native* native=nullptr;
        bool resolved=false;
    };
    mutable std::vector<int> decoded;
    mutable std::deque<Path> paths;
    mutable std::deque<Site> sites;
    // Locals of finished calls, reused by the next one: slots[k] is the value of props[k].
    struct Locals { ValueMap values; std::vector<Value*> slots; };
    mutable std::vector<std::unique_ptr<Locals>> spare;
};
class Machine;
class Marker;
struct Call {
    Machine& vm;
    Instance* self;                           // context object, may be null for static calls
    std::vector<Value*>& args;
    Value& result;
    const std::string& name;
    const std::string* key=nullptr;           // "Class.Func" of the call site, when known
};
bool truth(const Value& v);
double number(const Value& v);
std::int64_t integer(const Value& v);
std::string string(const Objects& o,const Value& v);
// A text in a language: a table key, or a formatted text (Format) put together again from its parts.
bool localized(const pv::io::Objects& o,const pv::io::Value& v,const std::string& language,std::string& out);
Value makeBool(bool b);
Value makeInt(std::int64_t i);
Value makeFloat(double f);
Value makeString(const std::string& s);
Value makeObject(Instance* i);
void assign(Value& dst,const Value& src);
Value* member(Value& v,const char* name);     // struct field, created when missing
bool library(Call& c);                       // engine function libraries (vm_library.cpp)

class Machine {
public:
    Machine(pv::io::Mount& mount);
    ~Machine();                                      // drops the text table hook of the objects
    const Objects& objects;
    // Function named name of class classObject or of its Blueprint supers.
    const Function* find(int classObject,const std::string& name);
    const Function* load(int functionObject);
    // R092: takes the code of a loaded package from the card now, not in its first call.
    bool warm(const std::string& package);
    pv::io::Mount& archive() { return mount; }
    bool warmed(const std::string& package) const { return packages.count(package)!=0; }
    // Calls a Blueprint function or event on self. Arguments are copied into parameters;
    // out parameters are copied back.
    bool call(Instance* self,const Function& f,std::vector<Value*>& args,Value* result);
    // Event or function by name on self's class; false when the class has none.
    bool event(Instance* self,const std::string& name,std::vector<Value> args={});
    // Calls every binding of a multicast delegate value.
    void broadcast(const Value& multicast,std::vector<Value*> args={});
    // Persistent wrapper for a loaded object used as a context (class defaults, assets).
    Instance* wrap(int object);
    // Persistent object for a path outside the loaded packages (/Script default objects,
    // native subsystems): class is the leaf without Default__.
    Instance* wrap(const std::string& path);
    // A new world (OpenLevel): objects of map packages and world-scoped objects start from their
    // defaults again; game instance subsystems and assets keep their values (R031).
    void resetWorld();
    int classOf(const std::string& leaf) const;      // Blueprint class object by leaf name
    // Object of a value: loaded, else its /Game path is loaded with its closure (require).
    int resolve(const Value& v);
    // Loads a package and its closure if needed; indexes the new functions and classes.
    bool require(const std::string& package);
    int super(int classObject) const;                // Blueprint super class object, -1 native
    std::string nativeClass(int classObject) const;  // first native class of a Blueprint class
    bool isA(const Instance* i,const std::string& cls) const;
    // Changes whenever packages have been indexed: results of searches by name stay valid until then.
    U packageVersion() const { return version; }
    // Instance variable of self: its value, else the default of its template (created on first use).
    Value* get(Instance* self,const std::string& name) { return variable(self,name,pv::nameHash(name)); }
    Instance* instance(const Value& v);              // runtime object of an object value (loads soft paths)
    // Random numbers of the game (FMath::Rand stand-in): xorshift, a fixed seed by default so that
    // runs of the checks are reproducible; a host reseeds it for a player (Game::reseed, R086).
    std::uint64_t seed=0x9E3779B97F4A7C15ull;
    std::uint32_t random();

    std::string language="en";                       // current culture of the game
    std::map<std::string,Native> natives;
    std::function<bool(Call&)> fallback;            // natives by name pattern (math, arrays)
    // Instance variable not set yet: the host may bind it (widgets by name).
    std::function<bool(Instance*,const std::string&,Value&)> bind;
    std::function<void(const std::string&)> trace;
    std::map<std::string,int> missing;               // native or opcode -> count
    // Latent actions (Delay): resumed by tick.
    struct Latent { double at=0; Instance* target=nullptr; std::string function; std::int64_t linkage=0; std::int64_t uuid=0; };
    std::vector<Latent> latent;
    double now=0;
    void tick(double dt);
    bool paused=false;                       // the game menu is open: the world, its timers and delays stand still
    std::vector<std::function<void(double)>> tickers;   // runtime systems ticked by tick()
    // Timers of the world timer manager (K2_SetTimerDelegate): handle -> bound function.
    struct Timer { std::int64_t handle=0; Instance* target=nullptr; std::string function; double at=0, rate=0; bool loop=false, paused=false; int orphan=0; };
    std::vector<Timer> timers;
    std::int64_t nextTimer=1;
    U steps=0, calls=0;
    int depth=0;
    void mark(Marker& m);                    // collect.cpp
private:
    pv::io::Mount& mount;
    std::map<std::string,std::shared_ptr<std::vector<Byte>>> packages;
    std::map<int,std::unique_ptr<Function>> functions;
    std::map<std::pair<int,std::string>,int> functionIndex;
    // Results of find, super and nativeClass until new packages are indexed.
    pv::HashCache<const Function*> findCache;
    mutable pv::HashCache<int> superCache;
    mutable std::unordered_map<int,std::string> nativeClasses;
    U version=1;
    // Temporaries of expressions: a stack shared by the nested frames, values are reused.
    std::vector<std::unique_ptr<Value>> temps;
    std::size_t tempTop=0;
    std::map<std::string,int> classIndex;
    std::size_t indexed=0;
    void index();
    std::string findNativeClass(int classObject) const;
    std::map<int,std::unique_ptr<Instance>> wrapped;
    std::map<std::string,std::unique_ptr<Instance>> named;
    struct Frame;
    void run(Frame& fr);
    Value* expr(Frame& fr);
    Value* callBy(Frame& fr,Byte op);
    Value* temp(Frame& fr);
    std::string fname(Frame& fr);
    const Function::Path& nameAt(Frame& fr);          // fname, decoded once
    int objectRef(Frame& fr,const std::string** path=nullptr);
    const Function::Path& propertyPath(Frame& fr);
    Function::Site& site(Frame& fr,Byte op);
    Value* variable(Instance* self,const std::string& name,std::uint32_t hash);
    bool jump(Frame& fr,U address);
    const Native* findNative(const Instance* self,const std::string& key,const std::string& name);
    bool native(Instance* self,Function::Site& site,std::vector<Value*>& args,Value& result);
};
}
