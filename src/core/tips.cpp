#include "core/tips.hpp"
#include "core/audio.hpp"
#include "core/help.hpp"
#include "core/maingame.hpp"
#include <algorithm>

namespace pv::game {
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
using pv::vm::integer;
using pv::vm::makeBool;
using pv::vm::makeFloat;
using pv::vm::makeInt;
using pv::vm::makeString;
using pv::vm::truth;
namespace {
constexpr int kVisible=0, kCollapsed=1, kHitTestInvisible=3;
void put(Widget& w,const char* name,Value v) { v.name=name; w.values[name]=std::move(v); w.touch(); }
}
const Value* Tips::data() const {
    const Value* asset=screen->get(*list,"TipsData");
    const int object=asset ? vm->resolve(*asset) : -1;
    const Value* all=object>=0 ? vm->objects.property(object,"Entries") : nullptr;
    return all && all->kind==Kind::array ? all : nullptr;
}
// 0x144E36AB0 and 0x144E36850: <TextKey>_TITLE and _TEXT of TextTable, DA_LocalizeTextData_Item
// without one; an entry without a key has its own texts.
std::string Tips::words(const Value& entry,const char* suffix,const char* own) const {
    const Value* key=entry.field("TextKey");
    if (!key || key->s.empty() || key->s=="None") { const Value* v=entry.field(own); return v ? screen->text(*v) : std::string(); }
    const Value* table=entry.field("TextTable");
    Value t;
    t.kind=Kind::text;
    t.type=table && !table->s.empty() && table->s!="None" ? table->s : "DA_LocalizeTextData_Item";
    t.s=key->s+suffix;
    return screen->text(t);
}
void Tips::reset() {
    list=text=reading=nullptr;
    entries.clear();
    page=0;
}
bool Tips::show(int widgetClass,int dialog) {
    if (list || widgetClass<0) return false;
    Widget* w=screen->createWidget(widgetClass);
    if (!w) return false;
    reset();
    dialogClass=dialog;
    list=w;
    screen->addToViewport(*w,0);
    fill();
    if (vm->trace) vm->trace("tips list "+std::to_string(entries.size())+" entries, "+std::to_string(pages)+" pages");
    return true;
}
// 0x144E93230: one page of entries; the ones not found yet show UnknownText in grey.
void Tips::fill() {
    Widget* grid=screen->find(*list,"EntryGrid");
    const Value* cls=screen->get(*list,"EntryClass");
    const Value* all=data();
    if (!grid || !cls) return;
    auto count=[&](const char* name,int otherwise) {
        const Value* v=screen->get(*list,name);
        return std::max(1,v && v->kind!=Kind::unknown ? int(integer(*v)) : otherwise);
    };
    const int size=all ? int(all->items.size()) : 0, each=count("EntriesPerPage",18), entryClass=vm->resolve(*cls);
    columns=count("ColumnCount",2);
    pages=std::max(1,(size+each-1)/each);
    page=std::max(0,std::min(page,pages-1));
    screen->navCurrent=nullptr;
    screen->clearChildren(*grid);
    entries.clear();
    if (Widget* w=screen->find(*list,"PageText")) {
        put(*w,"Text",makeString(std::to_string(page+1)+" / "+std::to_string(pages)));
        put(*w,"Visibility",makeInt(pages>1 ? kVisible : kCollapsed));
    }
    for (int side:{-1,1}) if (Widget* w=screen->find(*list,side<0 ? "PreviousPageButton" : "NextPageButton")) {
        put(*w,"Visibility",makeInt(pages>1 ? kVisible : kCollapsed));
        put(*w,"bIsEnabled",makeBool(side<0 ? page>0 : page<pages-1));
    }
    const Value* unknown=screen->get(*list,"UnknownText");
    for (int i=page*each;i<size && i<(page+1)*each;++i) {
        const Value& item=all->items[std::size_t(i)];
        const Value* id=item.field("ID");
        const std::string name=id ? id->s : std::string();
        Widget* w=screen->createWidget(entryClass);
        if (!w) continue;
        const bool acquired=game->tipAcquired(name);
        // The constructor of the widget (0x144E93149) gives UnknownText five full-width question marks.
        std::string title=acquired ? std::string() : unknown ? screen->text(*unknown) : std::string();
        if (!acquired && title.empty()) for (int k=0;k<5;++k) title+="\xEF\xBC\x9F";
        if (acquired) {
            const Value* over=item.field("bOverrideListText");
            const Value* own=item.field("ListText");
            title=over && own && truth(*over) ? screen->text(*own) : words(item,"_TITLE","Title");
        }
        if (Widget* label=screen->find(*w,"EntryText")) put(*label,"Text",makeString(title));
        Value tint;
        tint.kind=Kind::structure;
        tint.type="LinearColor";
        for (const char* n:{"R","G","B","A"}) { Value c=makeFloat(acquired || *n=='A' ? 1 : 0.215861f); c.name=n; tint.items.push_back(c); }
        put(*w,"ColorAndOpacity",std::move(tint));
        if (Widget* badge=screen->find(*w,"NewBadge")) put(*badge,"Visibility",makeInt(acquired && !game->tipRead(name) ? kHitTestInvisible : kCollapsed));
        w=screen->adopt(*grid,*w,"UniformGridSlot");
        if (!w) continue;
        const int at=int(entries.size());
        Value row=makeInt(at/columns), column=makeInt(at%columns);
        row.name="Row";
        column.name="Column";
        w->slotInstance.values["Row"]=row;
        w->slotInstance.values["Column"]=column;
        entries.push_back({w,&item,acquired});
    }
    screen->touchLayout();
    Widget* first=entries.empty() ? screen->find(*list,"BackButton") : entries.front().widget;
    if (first) screen->navigateTo(first);
}
bool Tips::turn(int step) {
    if (page+step<0 || page+step>=pages) return false;
    page+=step;
    fill();
    return true;
}
// 0x144E93C80: left of the first column and right of the last one turn the page.
bool Tips::move(int dx,int dy) {
    if (!list) return false;
    if (text) return true;
    for (std::size_t i=0;dx && i<entries.size();++i) if (entries[i].widget==screen->navCurrent) {
        const int column=int(i)%columns;
        if (dx<0 ? column==0 : column==columns-1 || i+1==entries.size()) if (turn(dx)) return true;
    }
    pv::ui::navigate2D(*screen,dx,dy);
    return true;
}
// 0x144E93E20: only a found memo opens; reading it takes its "new" mark away.
void Tips::read(Entry& entry) {
    if (!entry.acquired) return;
    const Value* button=screen->get(*list,"ReadButtonText");
    text=openTutorialDialog(*vm,*screen,dialogClass,words(*entry.data,"_TITLE","Title"),words(*entry.data,"_TEXT","Body"),
        button ? screen->text(*button) : std::string(),20000);
    if (!text) return;
    pv::audio::uiSound(*vm,screen->get(*list,"OpenEntrySound"));
    reading=entry.widget;
    const Value* id=entry.data->field("ID");
    if (id) game->markTipRead(id->s);
    if (Widget* badge=screen->find(*reading,"NewBadge")) put(*badge,"Visibility",makeInt(kCollapsed));
    screen->touchLayout();
    if (vm->trace) vm->trace("tip read "+(id ? id->s : std::string()));
}
void Tips::accept() {
    if (!list) return;
    if (text) { back(); return; }
    Widget* now=screen->navCurrent;
    for (Entry& entry:entries) if (entry.widget==now) { read(entry); return; }
    if (now && now==screen->find(*list,"PreviousPageButton")) turn(-1);
    else if (now && now==screen->find(*list,"NextPageButton")) turn(1);
    else back();
}
void Tips::back() {
    if (!list) return;
    if (text) {
        screen->navCurrent=nullptr;
        screen->removeFromViewport(*text);
        text=nullptr;
        if (reading) screen->navigateTo(reading);
        reading=nullptr;
        return;
    }
    pv::audio::uiSound(*vm,screen->get(*list,"ReturnSound"));       // 0x144E93940
    screen->navCurrent=nullptr;
    screen->removeFromViewport(*list);
    reset();
    if (vm->trace) vm->trace("tips list closed");
}
}