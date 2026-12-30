#include "checkpoint/archive.hpp"
#include "services/scoped_json_values.hpp"
#include <unistd.h>

namespace {
using namespace ps5;
using namespace services;
constexpr auto base=Heap::base;
void check(bool ok,int line=__builtin_LINE()) {
    if (!ok) throw std::logic_error("json_values_"+std::to_string(line));
}
struct Fixture : cpu::GuestMemory {
    std::array<uint8_t,65536> data{};
    Heap heap;
    ScopedJsonValues json;
    uint64_t locked{};
    Fixture(){check(heap.malloc(2048)==base);}
    cpu::CopyResult read(uint64_t at,std::span<uint8_t> dest) override {
        if (at-base>data.size() || dest.size()>data.size()-(at-base)) return cpu::CopyResult::unmapped;
        std::memcpy(dest.data(),data.data()+(at-base),dest.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at,std::span<const uint8_t> src) override {
        if (at==locked) return cpu::CopyResult::protected_access;
        if (at-base>data.size() || src.size()>data.size()-(at-base)) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+(at-base),src.data(),src.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(uint64_t at) {
        uint64_t result{};
        check(at>=base && at-base<=data.size()-8);
        std::memcpy(&result,data.data()+(at-base),8);
        return result;
    }
    uint64_t call(unsigned i,uint64_t a,uint64_t b=0,uint64_t c=0){
        return json.dispatch(json_value_nids.at(i),*this,{.rdi=a,.rsi=b,.rdx=c},heap);
    }
    uint64_t parse(uint64_t addr,std::string_view s) {
        std::memcpy(data.data()+512,s.data(),s.size());
        return call(8,addr,base+512,s.size());
    }
    bool equals(uint64_t addr,std::string_view s){
        auto p=call(13,call(11,addr));
        return p>=base && p-base<data.size()-s.size() &&
            !std::memcmp(data.data()+(p-base),s.data(),s.size()) && !data[p-base+s.size()];
    }
    template<class F> void reject(F f,std::string_view reason) {
        try { f(); }
        catch (const std::runtime_error& e) {check(e.what()==reason);return;}
        check(false);
    }
};
void object_iterators() {
    constexpr auto obj=base,key=base+8,it=base+16,end=base+24,saved=base+32,
        text=base+40,parsed=base+64;
    Fixture f;
    f.call(5,obj);
    check(!f.call(14,obj));
    f.reject([&]{f.call(15,obj,obj);},"json_target_alias");
    f.locked=it;
    const auto usage=f.heap.in_use();
    f.reject([&]{f.call(15,it,obj);},"invalid_json_write");
    check(f.heap.in_use()==usage);
    f.locked=0;
    check(f.call(16,end,obj)==end && f.call(15,it,obj)==it && !f.call(17,it,end));
    f.reject([&]{f.call(18,it);},"json_iterator_end");
    f.call(21,it);
    const auto all=f.heap.malloc(Heap::capacity-f.heap.in_use());
    check(all && f.call(15,it,obj)==it && !f.word(it));
    check(!f.call(17,it,end) && f.call(20,it)==it);
    f.call(21,it);
    f.heap.free(all);
    auto insert=[&](char ch) {
        f.data[text-base]=ch;
        f.call(9,key,text);
        const auto p=f.call(7,obj,key);
        f.call(10,key);
        return p;
    };
    const auto z=insert('z'),a=insert('a');
    check(f.call(14,obj)==2 && f.call(15,it,obj)==it && f.call(17,it,end));
    const auto pair=f.call(18,it);
    check(pair==f.word(f.word(it))+48 && pair+16==a);
    f.data[pair-base]^=1;
    f.reject([&]{f.call(19,saved,pair);},"invalid_json_child");
    f.data[pair-base]^=1;
    f.call(19,saved,pair);
    check(f.call(13,saved)!=f.call(13,pair) && f.call(7,obj,saved)==a);
    f.reject([&]{f.call(19,pair,saved);},"json_target_alias");
    check(!f.parse(pair+16,R"("live")") && f.equals(a,"live"));
    f.locked=f.word(it);
    f.reject([&]{f.call(20,it);},"invalid_json_write");
    f.locked=0;
    check(f.call(18,it)==pair);
    const auto middle=insert('m');
    check(f.call(20,it)==it && f.call(18,it)+16==middle);

    char path[]="json-state-XXXXXX";
    const int fd=mkstemp(path);
    check(fd>=0 && !close(fd) && !unlink(path));
    auto visit=[&](auto& ar){ar(f.json);};
    checkpoint::Archive{}.save(path,{},visit);
    f.json={};
    checkpoint::Archive{}.load(path,{},visit);
    check(!unlink(path));
    check(f.call(18,it)+16==middle && f.call(20,it)==it && f.call(18,it)+16==z);
    f.data[f.word(it)-base]^=1;
    f.reject([&]{f.call(18,it);},"stale_json_iterator");
    f.data[f.word(it)-base]^=1;
    check(f.call(20,it)==it && !f.call(17,it,end));
    f.reject([&]{f.call(20,it);},"json_iterator_end");
    f.locked=end;
    f.reject([&]{f.call(21,end);},"invalid_json_write");
    f.locked=0;
    f.call(21,end);
    check(!f.word(end));
    f.call(6,obj);
    f.call(5,obj);
    f.reject([&]{f.call(18,it);},"stale_json_iterator");
    f.call(6,obj);
    check(f.data[f.call(13,saved)-base]=='a');
    f.call(10,saved);
    check(!f.json.empty());
    f.call(21,it);
    check(f.json.empty() && f.heap.in_use()==2048);

    f.call(1,parsed);
    check(!f.parse(parsed,R"({"z":1,"a":2})"));
    const auto borrowed=f.word(parsed+16);
    check(f.call(14,borrowed)==2 && f.call(15,it,borrowed)==it);
    check(f.word(f.call(18,it)+32)==2);
    check(!f.parse(parsed,"false"));
    f.reject([&]{f.call(20,it);},"stale_json_iterator");
    f.call(21,it);
    f.call(2,parsed);
    check(f.json.empty() && f.heap.in_use()==2048);
}
}
int main() {
    object_iterators();
    constexpr auto str=base, key=base+64, source=base+128, target=base+160,
        obj=base+192, copy=base+208;
    Fixture f;
    std::memcpy(f.data.data()+64,"alpha",6);
    f.call(9,str,key);
    check(f.call(13,str)==f.word(f.word(str)));
    f.call(0,source,str);
    f.call(1,target);
    check(f.call(3,target,source)==target && f.equals(target,"alpha"));
    f.call(5,obj);
    const auto child=f.call(7,obj,str);
    check(f.call(7,obj,str)==child && f.call(3,child,source)==child);
    f.call(4,copy,obj);
    f.call(6,obj);
    check(f.equals(f.call(7,copy,str),"alpha"));
    f.call(6,copy);
    f.call(10,str);
    f.call(2,source);
    check(f.equals(target,"alpha"));
    check(!f.parse(target,R"({"alpha":"test\nvalue","b":true,"n":-21,"m":null})"));
    auto p=f.call(12,target,key);
    check(f.equals(p,"test\nvalue"));
    f.call(0,source,f.call(11,p));
    check(f.equals(source,"test\nvalue"));
    f.call(2,source);
    check(f.parse(target,"{")==0x80848101 && f.call(12,target,key)==p);
    f.reject([&]{f.parse(target,"[]");},"unsupported_json_nested");
    f.reject([&]{f.call(2,p);},"json_borrowed_destroy");
    f.locked=target;
    f.reject([&]{f.parse(target,R"("blocked")");},"invalid_json_write");
    f.locked=0;
    check(f.call(12,target,key)==p);
    f.data[target-base+31]^=1;
    f.reject([&]{f.call(12,target,key);},"stale_json_object");
    f.data[target-base+31]^=1;
    check(!f.parse(target,"-123") && f.word(target+16)==uint64_t(-123));
    f.call(2,target);
    check(f.heap.malloc(Heap::capacity-2048)==base+2048);
    f.call(1,target);
    check(f.parse(target,R"("oom")")==0x80848102 && !f.word(target+16));
    f.call(2,target);
}
