#include "services/scoped_direct.hpp"
#include "services/scoped_system_extra.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_system_extra_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    using namespace services;
    using R = cpu::Registers;
    Memory m;
    auto set = [&](size_t p, auto v) { std::memcpy(&m.data.at(p), &v, sizeof(v)); };
    auto load = [&](size_t p) { uint64_t v; std::memcpy(&v, &m.data.at(p), 8); return v; };
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, absent = 0x80020003, exhausted = 0x80020023;
    ScopedSystemExtra sys;
    ScopedDirect direct;
    const auto [remove, submit, write, wait, alloc, symbol, start, map2, stop] = system_extra_nids;
    int reads = 0, maps = 0;
    auto dispatch = [&](auto id, R r) {
        if (sys.module_call(id))
            return sys.module_request(id, m, r, [&](std::string_view) {
                return id == start ? 0x80020002u : absent;
            }).value();
        return sys.dispatch(id, m, r, [&](uint32_t fd, uint64_t addr, uint64_t n, uint64_t offset) {
            check(fd == 9 && addr == 1024 && n == 64 && offset == 77);
            ++reads;
            return uint64_t(27);
        }, [&](R a) { return direct.allocate_range(m, a); }, [&](R a) {
            check(a.rdi == 88 && a.rsi == 16384 && a.rdx == 3 && a.rcx == 0x10 &&
                  a.r8 == 65536 && a.r9 == 32768);
            ++maps;
            return 123u;
        });
    };
    constexpr auto page = ScopedDirect::page, cap = ScopedDirect::capacity;
    auto range = [&](uint64_t lo, uint64_t hi, uint64_t size, uint64_t align, uint64_t out=32) {
        R r{};
        r.rdi=lo; r.rsi=hi; r.rdx=size; r.rcx=align; r.r8=17; r.r9=out;
        return dispatch(alloc,r);
    };
    set(32,UINT64_MAX);
    check(range(0,0,page,0)==invalid && range(page,page,page,0)==invalid);
    check(range(1,UINT64_MAX,page,0)==invalid && range(UINT64_MAX,0,page,0)==invalid);
    check(range(1,page,page,0)==exhausted && range(0,page,page,1)==invalid);
    check(range(0,page,page+1,0)==invalid && range(0,page,page,0,0)==invalid);
    check(range(page,2*page,page,0,8185)==fault && range(0,page,page,0,UINT64_MAX)==fault);
    check(!direct.contains(page,page) && !direct.contains(0,page) && load(32)==UINT64_MAX);
    check(!range(1,4*page,page,3*page) && load(32)==3*page);
    check(!range(3*page,0,page,0) && load(32)==4*page);
    check(range(3*page,5*page,page,0)==exhausted && load(32)==4*page);
    check(!range(cap-page,INT64_MAX,page,0) && load(32)==cap-page);
    check(range(cap-page,0,page,0)==exhausted && range(cap,cap+page,page,0)==exhausted);
    uint32_t type{};
    check(direct.query_type(cap-page,page,type) && type==17);
    R r{};
    r.rsp=UINT64_MAX;
    check(dispatch(map2,r)==fault);
    r.rsp=128; r.rdi=88; r.rsi=page; r.rdx=7; r.rcx=3; r.r8=0x10; r.r9=65536;
    set(136,page*3);
    check(dispatch(map2,r)==invalid && !maps);
    set(136,page*2);
    check(dispatch(map2,r)==123 && maps==1);
    r.r8=0x1000000;
    check(dispatch(map2,r)==invalid && maps==1);
    r={};
    check(dispatch(symbol,r)==fault && dispatch(stop,r)==invalid && dispatch(start,r)==fault);
    r.rdi=11; r.rsi=32; r.rdx=72; r.r9=76;
    check(dispatch(symbol,r)==absent && dispatch(start,r)==0x80020002 && dispatch(stop,r)==absent);
    set(76, uint32_t{777});
    check(dispatch(stop,r)==absent && load(76)==777);
    r.rdi=UINT64_MAX;
    check(dispatch(start,r)==fault && load(76)==0);
    r.r9=UINT64_MAX;
    check(dispatch(start,r)==fault);
    // The loader must only see a bounded, complete guest name. Lookups
    // never clear the output when validation or the selected lookup fails.
    set(80, UINT64_MAX);
    unsigned requests = 0;
    auto lookup = [&](R args) {
        return sys.module_request(symbol, m, args, [&](std::string_view name) {
            check(name == "optionalHook");
            ++requests;
            return absent;
        });
    };
    std::memcpy(m.data.data() + 2400, "optionalHook", 13);
    check(lookup({.rdi=1, .rsi=2400, .rdx=80}) == absent && requests == 1 && load(80) == UINT64_MAX);
    check(lookup({.rdi=1, .rsi=2400, .rdx=8188}) == fault);
    std::memset(m.data.data() + 2400, 'x', 1024);
    check(lookup({.rdi=1, .rsi=2400, .rdx=80}) == fault);
    check(lookup({.rdi=1, .rsi=UINT64_MAX, .rdx=80}) == fault && requests == 1);
    check(dispatch(start, {.rdi=2400, .rcx=1}) == invalid);
    check(dispatch(stop, {.rdi=1, .r8=1}) == invalid);
    check(dispatch(start, {.rdi=2400, .rsi=4}) == fault);
    r={};
    r.rdi=200; r.rsi=2; r.rdx=1; r.rcx=100;
    set(200,std::array<uint64_t,5>{77,64,1024,400,9});
    // Only twelve writable bytes remain, excluding the ABI tail padding.
    set(240,std::array<uint64_t,5>{77,64,1024,8180,9});
    set(412, uint32_t{0xdeadbeef});
    auto before=m.data;
    check(dispatch(submit,r)==fault && reads==0 && m.data==before);
    r.rsi=1; r.rdx=4;
    check(dispatch(submit,r)==invalid && m.data==before);
    r.rdx=1;
    check(!dispatch(submit,r) && reads==1 && load(100)==1 && load(400)==27 &&
          load(408)==0xdeadbeef00000003ULL);
    check(!dispatch(write,r) && reads==1 && load(100)==2 && load(400)==0xffffffff8002001eULL);
    r={}; r.rdi=1; r.rsi=UINT64_MAX;
    check(dispatch(remove,r)==fault);
    r.rsi=700;
    check(!dispatch(wait,r) && load(700)==3);
    check(!dispatch(wait,r) && load(700)==0x10003);
    check(!dispatch(remove,r) && !load(700));
    check(!dispatch(wait,r) && load(700)==absent);
    const auto [init, finish, back, run, change] = fiber_extra_nids;
    auto fiber = [&](auto id) { return scoped_fiber(id,m,r); };
    r={};
    check(fiber(init)==0x80590001 && fiber(back)==0x80590005);
    r.rdi=2049; r.rsi=512; r.rdx=0x123456789; r.rcx=0xa7;
    std::strcpy(reinterpret_cast<char*>(m.data.data()+512),"worker");
    check(fiber(init)==0x80590002);
    r.rdi=2048; r.r9=512;
    check(fiber(init)==0x80590004);
    r.r8=4096; r.r9=496;
    check(fiber(init)==0x80590003);
    r.r9=512;
    check(!fiber(init) && load(2056)==1 && load(2064)==r.rdx && load(2072)==r.rcx &&
          load(2080)==4096 && load(2088)==512 && m.data[2104]=='w');
    check(fiber(change)==0x80590005);
    bool stopped=false;
    try { (void)fiber(run); }
    catch (const std::runtime_error& e) { stopped=std::string_view(e.what())=="unsupported_fiber_resume"; }
    check(stopped);
    set(2056,uint64_t{2});
    check(fiber(finish)==0x80590006 && fiber(init)==0x80590006);
    set(2056,uint64_t{1});
    check(!fiber(finish) && !load(2048) && fiber(finish)==0x80590004);
}
