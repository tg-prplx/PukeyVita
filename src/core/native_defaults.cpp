// Defaults of the native classes and structs (R083). A cooked object omits every property that
// equals the value its native constructor stores, so "absent" means that value and not zero:
// BCS_ChobiCondition_GameLevel without Value asks for level 1. The numbers come from
// tools/defaults.py; kinds and struct names from the schema.
#include "core/objects.hpp"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace pv::io {
namespace {
struct Row { const char* owner; const char* field; double value; };
constexpr Row rows[]={
#include "core/native_defaults.inc"
};
// Structs with a native layout that the schema of the owner's EXE does not list.
Kind mathKind(const std::string& type) { return type=="LinearColor" ? Kind::float32 : type=="IntPoint" ? Kind::int32 : Kind::float64; }
}
void Objects::loadDefaults() {
    defaults.clear();
    for (const Row& row:rows) {
        const bool isClass=classes.count(row.owner)!=0;
        if (!isClass && !structs.count(row.owner)) continue;
        std::vector<Value>* level=&defaults[row.owner];
        const std::vector<const Property*>* layout=&flat(isClass,row.owner);
        std::string mathType;
        std::string_view rest(row.field);
        for (;;) {
            const std::size_t dot=rest.find('.');
            const std::string part(rest.substr(0,dot));
            auto it=std::find_if(level->begin(),level->end(),[&](const Value& v) { return v.name==part; });
            if (it==level->end()) {
                Value v;
                v.name=part;
                if (layout) {
                    for (const Property* p:*layout) if (p->name==part) { v.kind=type(p->type).kind; v.type=type(p->type).ref; break; }
                } else v.kind=mathKind(mathType);
                if (v.kind==Kind::unknown) break;
                level->push_back(std::move(v));
                it=level->end()-1;
            }
            if (dot==std::string_view::npos) {
                if (it->kind==Kind::float32 || it->kind==Kind::float64) it->f=row.value;
                else it->i=std::int64_t(row.value);
                break;
            }
            if (it->kind!=Kind::structure) break;
            layout=findStruct(it->type) && !findStruct(it->type)->props.empty() ? &flat(false,it->type) : nullptr;
            mathType=it->type;
            level=&it->items;
            rest.remove_prefix(dot+1);
        }
    }
}
const Value* Objects::nativeDefault(const std::string& cls,std::string_view path) const {
    const std::string* cur=&cls;
    const std::string_view head=path.substr(0,path.find('.'));
    for (int depth=0;depth<64 && !cur->empty() && *cur!="-";++depth) {
        if (auto it=defaults.find(*cur);it!=defaults.end()) {
            for (const Value& v:it->second) {
                if (v.name!=head) continue;
                const Value* found=&v;
                for (std::size_t at=path.find('.');found && at!=std::string_view::npos;) {
                    const std::size_t next=path.find('.',at+1);
                    found=found->field(std::string(path.substr(at+1,next==std::string_view::npos ? next : next-at-1)).c_str());
                    at=next;
                }
                if (found) return found;
            }
        }
        const TypeLayout* l=findClass(*cur);
        if (!l) break;
        cur=&l->super;
    }
    return nullptr;
}
void Objects::complete(Value& v,const Value& standard) const {
    if (v.kind!=Kind::structure) return;
    for (const Value& d:standard.items) {
        auto it=std::find_if(v.items.begin(),v.items.end(),[&](const Value& f) { return f.name==d.name; });
        if (it==v.items.end()) v.items.push_back(d);
        else complete(*it,d);
    }
}
void Objects::completeStruct(const std::string& name,std::vector<Value>& items) const {
    auto it=defaults.find(name);
    if (it==defaults.end()) return;
    Value v, standard;
    v.kind=Kind::structure;
    v.items=std::move(items);
    standard.items=it->second;
    complete(v,standard);
    items=std::move(v.items);
}
}