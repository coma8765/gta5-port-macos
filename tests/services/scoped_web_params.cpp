#include "services/scoped_web_params.hpp"
#include <cstring>
#include <set>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web parameter at " + std::to_string(line));
}
constexpr uint64_t base = 0x110000000ull, self = base+8, body = base+32;
constexpr uint64_t ptr = 0xabcde12345678900ull;
using Pair = std::array<uint64_t,2>;
using Triple = std::array<uint64_t,3>;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 224> data{};
    bool protect{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a-base > data.size() || out.size() > data.size()-(a-base)) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data()+(a-base), out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (protect) return cpu::CopyResult::protected_access;
        if (a-base > data.size() || in.size() > data.size()-(a-base)) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+(a-base), in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t a, auto v) {
        std::memcpy(data.data()+(a-base), &v, sizeof(v));
    }
};
}

int main() {
    using namespace services;
    Memory mem;
    auto call = [&](std::string_view nid, uint64_t a=self, uint64_t b=ptr, uint64_t c=ptr+1) {
        return scoped_web_params(nid, mem, {.rdi=a, .rsi=b, .rdx=c, .rcx=ptr+2});
    };
    std::set<std::string_view> seen;
    auto prepare = [&](std::string_view nid) {
        check(nid.size()==11 && seen.insert(nid).second);
        mem.data.fill(0xa5);
        mem.put(self, Pair{ptr,body});
    };
    for (size_t i=0; i<web_transaction_nids.size(); ++i) {
        auto nid=web_transaction_nids[i];
        prepare(nid);
        if (i<16) {
            auto expected=mem;
            expected.put(self, Pair{});
            check(call(nid)==0 && mem.data==expected.data);
        } else if (i<31) {
            mem.put(body+0x98, Pair{ptr,0});
            auto expected=mem;
            check(call(nid,self,0)==0x80553503 && call(nid,self,ptr,0)==0x80553503);
            check(mem.data==expected.data);
            expected.put(body+0x98, Triple{ptr,ptr+1,ptr+2});
            check(call(nid)==0 && mem.data==expected.data);
            check(call(nid,self,1,2)==0x80553507 && mem.data==expected.data);
        } else if (i<42) {
            mem.put(self, Pair{0,body});
            mem.put(body+0x78, ptr);
            const auto expected=mem;
            check(call(nid)==ptr && mem.data==expected.data);
        } else {
            auto expected=mem;
            expected.put(body+0x78, ptr);
            check(call(nid)==0 && mem.data==expected.data);
            expected.put(body+0x78, uint64_t{});
            check(call(nid,self,0)==0 && mem.data==expected.data);
        }
        if(i>=16) {
            mem.put(self, Pair{ptr,0});
            const auto prior=mem.data;
            check(call(nid)==((i>=31 && i<42) ? 0u : 0x80553508u) && mem.data==prior);
        }
    }
    for (size_t i=0; i<web_parameter_nids.size(); ++i) {
        auto nid=web_parameter_nids[i];
        prepare(nid);
        auto expected=mem;
        expected.put(self, Pair{i<23 ? 0 : ptr,0});
        check(call(nid)==0 && mem.data==expected.data);
        if(i>=23) check(call(nid)==0x80553510 && mem.data==expected.data);
    }
    check(seen.size()==94);
    auto reject = [&](std::string_view nid, uint64_t object=self) {
        const auto prior=mem.data;
        try { (void)call(nid,object); }
        catch(const std::runtime_error& e) {
            check(std::string_view(e.what())=="invalid_web_parameter_memory" && mem.data==prior);
            return;
        }
        check(false);
    };
    reject("MVExpBYTEow",0);
    reject("MVExpBYTEow",UINT64_MAX-7);
    mem.put(self,Pair{ptr,UINT64_MAX-3});
    reject("hHrerDFHKj0");
    reject("PWBfEpSHJHo");
    mem.put(self,Pair{ptr,body+24});
    mem.put(body+24+0x98,Pair{});
    reject("UK3vHMLAEU4");
    mem.put(self,Pair{ptr,body});
    mem.put(body+0x98,Pair{});
    mem.protect=true;
    reject("UK3vHMLAEU4");
    reject("PWBfEpSHJHo");
    reject("Bbc2pDcwP0g");
    reject(web_parameter_nids.back());
}
