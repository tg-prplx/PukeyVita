#pragma once
#include "core/namehash.hpp"
#include "core/script.hpp"
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

// Loading of cooked objects (R019, port of tools/props.py). Property layouts come from the
// owner's reflection schema (build/schema.txt, written by tools/reflect.py) and from the
// Blueprint class exports of the packages themselves. Every export becomes an Object; the
// values of its properties are kept (R020).
namespace pv::io {
enum class Kind : Byte {
    unknown, int8, byte, boolean, int16, uint16, int32, uint32, float32, int64, uint64, float64,
    object, name, lazy, str, text, softObject, softClass, array, set, map, optional, structure,
    enumeration, delegate, inlineMulticast, sparseMulticast, fieldPath
};
struct Type {
    Kind kind=Kind::unknown;
    std::string ref;        // struct, enum or referenced class
    int a=-1, b=-1;         // inner types (container element, map value, enum storage)
};
struct Property {
    std::string name;
    U dim=1;
    int type=-1;
};
struct TypeLayout {
    std::string super;
    std::vector<Property> props;
    U size=0;
    std::string superPackage;      // Blueprint super in a package not registered yet
    std::uint64_t superHash=0;
};
// A loaded property value. Containers and structs keep their elements in items: struct
// fields carry their names, map entries are pairs (items[0] key, items[1] value).
struct Value {
    std::string name;           // property or struct field; empty for elements
    Kind kind=Kind::unknown;
    std::string type;           // struct or enum name; string table of a text
    std::int64_t i=0;           // integers, bools, enum values, element counts of bulk data
    double f=0;                 // floats and doubles
    std::string s;              // strings, names, texts, soft paths, unresolved reference paths
    int object=-1;              // referenced object in Objects::all, -1 if null or not loaded
    struct Instance* instance=nullptr;   // runtime object (Blueprint VM), else null
    std::vector<Value> items;
    const Value* field(const char* n) const;
    // Back to a default value; keeps small buffers, so a reused value does not allocate again.
    void reset();
};
// Named values of a runtime object: a std::map (order of iteration, stable addresses of the
// values and iterators) with a hash index next to it once it has more than a few entries.
// Blueprint code, layout and drawing look values up by name thousands of times a frame (R078).
class ValueMap {
    using Map=std::map<std::string,Value,std::less<>>;
public:
    using iterator=Map::iterator;
    using const_iterator=Map::const_iterator;
    ValueMap()=default;
    ValueMap(const ValueMap& o) : map(o.map) { ++inserts; if (map.size()>kLinear) rebuild(); }
    ValueMap& operator=(const ValueMap& o) {
        if (this!=&o) { map=o.map; index.clear(); ++inserts; if (map.size()>kLinear) rebuild(); }
        return *this;
    }
    iterator begin() { return map.begin(); }
    iterator end() { return map.end(); }
    const_iterator begin() const { return map.begin(); }
    const_iterator end() const { return map.end(); }
    std::size_t size() const { return map.size(); }
    bool empty() const { return map.empty(); }
    void clear() { map.clear(); index.clear(); ++inserts; }
    iterator find(std::string_view name) { return index.empty() ? map.find(name) : probe(name,nameHash(name)); }
    const_iterator find(std::string_view name) const { return const_cast<ValueMap*>(this)->find(name); }
    iterator find(std::string_view name,std::uint32_t hash) { return index.empty() ? map.find(name) : probe(name,hash); }
    const_iterator find(std::string_view name,std::uint32_t hash) const { return const_cast<ValueMap*>(this)->find(name,hash); }
    std::size_t count(std::string_view name) const { return find(name)!=end(); }
    Value& operator[](std::string_view name) { return at(name,nameHash(name)); }
    Value& at(std::string_view name,std::uint32_t hash) {
        auto it=find(name,hash);
        return it!=map.end() ? it->second : added(map.emplace(std::string(name),Value{}).first,hash)->second;
    }
    std::pair<iterator,bool> emplace(std::string_view name,Value v) {
        const std::uint32_t hash=nameHash(name);
        auto it=find(name,hash);
        if (it!=map.end()) return {it,false};
        return {added(map.emplace(std::string(name),std::move(v)).first,hash),true};
    }
    iterator erase(iterator it);
    std::size_t erase(std::string_view name) {
        auto it=find(name);
        if (it==map.end()) return 0;
        erase(it);
        return 1;
    }
    std::uint32_t inserts=0;        // grows with every added entry: "has anything new appeared"
private:
    static constexpr std::size_t kLinear=6;
    struct Slot { std::uint32_t hash=0; iterator it{}; };       // hash 0: empty
    Map map;
    std::vector<Slot> index;        // power of two, at most half full; empty for small maps
    static std::uint32_t valid(std::uint32_t h) { return h ? h : 1; }
    static std::size_t home(std::uint32_t h) { return h^(h>>15); }
    iterator probe(std::string_view name,std::uint32_t hash) {
        hash=valid(hash);
        const std::size_t mask=index.size()-1;
        for (std::size_t i=home(hash)&mask;index[i].hash;i=(i+1)&mask)
            if (index[i].hash==hash && index[i].it->first==name) return index[i].it;
        return map.end();
    }
    iterator added(iterator it,std::uint32_t hash);
    void place(iterator it,std::uint32_t hash);
    void rebuild();
};
// Every export of a registered package. Native data after the properties is kept as
// values named "@..." (actor label, level actors, persistent level).
struct Object {
    std::string package, name, cls;
    int outer=-1, archetype=-1, classObject=-1;
    std::string archetypePath;  // template outside the loaded packages (/Script default objects)
    U flags=0;
    bool read=false, exact=false;
    std::vector<Value> props;
    // Export body in the package file and the native data after the properties (R022).
    U body=0, size=0, tail=0;
};
struct ObjectCounts {
    U packages=0, classes=0, classErrors=0, objects=0, exact=0, unknown=0;
};
// Diagnostic sink: one call per Blueprint class (cls empty) and per object.
using ObjectSink=void(*)(void* context,const char* leaf,const char* object,const char* cls,
                         bool exact,const char* why);

// Package bytes decoded on demand (R078): makes [from,to) of the package readable and returns
// the end of the readable bytes that follow from without a gap, 0 when they cannot be read.
using NeedBytes=std::function<U(U from,U to)>;

class Objects {
public:
    bool loadSchema(const char* text,std::size_t n);
    bool ready() const { return !classes.empty(); }
    // Pass 1: register the Blueprint classes of every package. Pass 2: read the objects.
    bool addClasses(const char* leaf,const Byte* data,U n,const Symbols& symbols);
    // With need only the header of data has to be there already: the pixels and other bulk data
    // behind the properties of the exports are then never decoded.
    bool readObjects(const char* leaf,const Byte* data,U n,const Symbols& symbols,const NeedBytes* need=nullptr);
    ObjectCounts counts{};
    ObjectSink sink=nullptr;
    void* context=nullptr;
    const std::vector<const Property*>& flat(bool isClass,const std::string& name);
    // Value of a path through struct fields ("LayoutData.Offsets.Right") in the archetype chain:
    // struct fields absent in an object come from the next archetype. hash: NameHash of the path.
    const Value* propertyPath(int object,const char* path,const NameHash& hash) const;
    const TypeLayout* findClass(const std::string& n) const;
    const TypeLayout* findStruct(const std::string& n) const;
    const Type& type(int i) const { return types[std::size_t(i)]; }
    int addType(const Type& t) { types.push_back(t); return int(types.size()-1); }
    bool isA(const std::string& cls,const char* ancestor) const;
    std::vector<Object> all;
    // Object by package path (/Game/...) and name; outer -2 matches any outer.
    int find(const std::string& package,const std::string& name,int outer=-2) const;
    // Property of an object, else of its archetype chain (templates and class defaults).
    const Value* property(int object,const char* name) const { return name ? property(object,name,NameHash(name)) : nullptr; }
    const Value* property(int object,const char* name,const NameHash& hash) const;   // hash of the name
    // Value the native constructor of cls (or of its supers) stores in a field; struct members by
    // path ("Nega.InTime"). Null: zero, or a field that is not a number (R083, native_defaults.cpp).
    const Value* nativeDefault(const std::string& cls,std::string_view path) const;
    // A field of a structure stored as zero as a whole (it has no fields then), else null.
    static const Value* zeroField(const Value& v);
    // Adds the members of a struct value that are absent but not zero by default.
    void complete(Value& v,const Value& standard) const;
    void completeStruct(const std::string& name,std::vector<Value>& items) const;
    std::string fullName(int object) const;
    std::string format(const Value& v,U depth=3) const;
    // Text value -> string in a language of the LocalizeTextData tables ("ja", "en", ...).
    // Culture-invariant and base texts return their own string.
    bool localize(const Value& text,const std::string& language,std::string& out) const;
    struct TextTable {
        std::vector<std::string> languages;
        std::unordered_map<std::string,const Value*> keys;
    };
    const TextTable* table(const std::string& name) const;
    // Loads a text table asset named only by text values (not imported, so not in the closure);
    // set by the Blueprint VM, tried once per name (R033).
    std::function<void(const std::string& name)> requireTable;
    const std::string& path(const Symbols& symbols,std::uint64_t key);
    // Public exports of every package seen in pass 1: package name -> export hash -> name.
    std::unordered_map<std::string,std::unordered_map<std::uint64_t,int>> publicExports;
    std::unordered_map<std::string,int> packageBase;
    // Per package: name map and imports (object, else /Script path or package path).
    struct ImportRef { int object=-1; std::string path; };
    struct PackageTables {
        std::vector<std::string> names;
        std::vector<ImportRef> imports;
        int base=0;
        U exports=0;
    };
    std::unordered_map<std::string,PackageTables> tables;
    // Native enums of the schema (E/V lines): enum -> enumerator (without "Enum::") -> value.
    std::unordered_map<std::string,std::map<std::string,std::int64_t>> enums;
    // Value of an enumerator name ("EBCS_SkillType::ActiveSkill" or "ActiveSkill"); false if unknown.
    bool enumValue(const std::string& e,const std::string& name,std::int64_t& out) const;
private:
    std::unordered_map<std::string,TypeLayout> classes, structs;
    std::vector<Type> types;
    std::unordered_map<std::string,std::vector<const Property*>> flatClasses, flatStructs;
    std::unordered_map<std::uint64_t,std::string> paths;
    std::vector<std::string> pending;
    // Results of the lookups above for the packages loaded so far (cleared when one is added).
    mutable HashCache<const Value*> propertyCache, pathCache;
    mutable HashCache<char> classCache;             // isA: class and ancestor
    void forget() { propertyCache.clear(); pathCache.clear(); classCache.clear(); textTables.clear(); }
    mutable std::unordered_map<std::string,TextTable> textTables;
    mutable std::vector<std::string> triedTables;
    std::unordered_map<std::string,std::vector<Value>> defaults;    // of native classes and structs
    void loadDefaults();
    int parseType(const std::vector<std::string>& tokens,std::size_t& i);
    void link();
};
bool packageSummary(const Byte* data,U n,std::string& self,std::vector<std::string>& imports);
// R067: 1 when the package header defines a Blueprint GeneratedClass, 0 when it has none
// (pass 1 then needs only the header bytes, not the whole package), -1 when the header
// cannot be parsed.
int packageClassState(const Byte* data,U n,const Symbols& symbols);
// A runtime object of the Blueprint VM (R022): values over a template object (its archetype
// chain gives the defaults), its class, and the persistent ubergraph frame.
struct Instance {
    int object=-1;              // template or class default object
    int classObject=-1;         // Blueprint class object, -1 for native classes
    std::string cls;
    ValueMap values, frame;
    std::uint32_t timelineScan=0;    // values.inserts+1 at the last search for timelines
    std::uint32_t drawScan=0;        // the same for Paper2D components (maingame_draw.cpp)
    std::uint16_t drawFlags=0;       // what drawActors knows about the actor, 0: nothing yet
    Instance* outer=nullptr;
    std::uint64_t* revision=nullptr; // UMG paint revision (cached widget textures)
    bool measureDirty=false, arrangeDirty=false; // UMG partial layout invalidation
    bool destroyed=false;       // destroyed actor: references to it are no longer valid
    std::uint32_t mark=0;       // round of Game::collect that reached it last
    void touch(bool layout=true) {
        if (layout) {
            for (Instance* p=this; p; p=p->outer) {
                p->measureDirty=true;
                p->arrangeDirty=true;
            }
        }
        if (revision) ++*revision;
    }
    virtual ~Instance()=default;
};
}
