#include "services/scoped_json_values.hpp"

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
}
int main() {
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
