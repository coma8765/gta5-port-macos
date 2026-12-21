#include "services/scoped_optional.hpp"
#include "checkpoint/archive.hpp"

#include <cstdio>
#include <unistd.h>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("optional check at line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4096> data{};
    bool protect{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= data.size() || out.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin()+address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (protect) return cpu::CopyResult::protected_access;
        if (address >= data.size() || in.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin()+address);
        return cpu::CopyResult::ok;
    }
    void put(size_t offset, uint64_t value) {
        std::memcpy(data.data()+offset, &value, sizeof(value));
    }
};
void roundtrip(services::ScopedOptional& state) {
    char path[] = "/tmp/optional-state-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    check(!unlink(path));
    struct Cleanup { const char* path; ~Cleanup(){ std::remove(path); } } cleanup{path};
    auto visit = [&](auto& ar){ ar(state); };
    checkpoint::Archive{}.save(path, {}, visit);
    state = {};
    checkpoint::Archive{}.load(path, {}, visit);
}
}
int main() {
    Memory m;
    services::ScopedOptional state;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0,
                    uint64_t d=0, uint64_t e=0) {
        return state.dispatch(nid,m,{.rdi=a,.rsi=b,.rdx=c,.rcx=d,.r8=e});
    };
    auto word = [&](size_t at) {
        uint32_t x{};
        std::memcpy(&x, m.data.data()+at, sizeof(x));
        return x;
    };
    constexpr uint32_t invalid=0x804e0902, full=0x804e0907;
    for (auto nid:services::scoped_voice_extra_nids) check(call(nid)==0x804e0901);
    check(!call("U8IfNl6-Css", 64, 0x40000, 0x20000000));
    check(call("lvNClhNHzxI",4094,1)==invalid);
    check(call("lvNClhNHzxI",8,UINT32_MAX)==full && word(8)==UINT32_MAX);
    check(!call("lvNClhNHzxI",8,1) && !word(8));
    check(call("lvNClhNHzxI",8,1)==full && word(8)==UINT32_MAX);
    check(!call("eZu2RP0Ma3w",0,0,12,4) && word(12)==0x3f800000);
    m.put(16,0x3e800000);
    check(!call("F7wS7FbfumQ",0,0,16,4));
    m.put(16,0x7fc00001);
    check(!call("F7wS7FbfumQ",0,2,16,4));
    check(!call("eZu2RP0Ma3w",0,2,20,4) && !word(20));
    check(!call("F7wS7FbfumQ",0,1,16,1));
    check(call("F7wS7FbfumQ",0,1,16,4)==invalid);
    check(call("iqQQW2cBmWU",4095)==invalid);
    for (unsigned i=0;i<7;++i) check(!call("iqQQW2cBmWU",24) && word(24)==i);
    check(call("iqQQW2cBmWU",24)==full && word(24)==UINT32_MAX);
    check(call("kLU6hhXsa2A",28,0,7)==invalid);
    m.protect=true;
    check(call("kLU6hhXsa2A",28,0,3)==invalid);
    m.protect=false;
    check(!call("kLU6hhXsa2A",28,0,3) && !word(28));
    check(call("M2ZF-ClLhgY",40)==0x80ed0005);
    check(!call("I88KChlynSs") && call("M2ZF-ClLhgY",40)==0x80ed0003);
    m.put(40,16);
    check(call("M2ZF-ClLhgY",4090)==0x80ed0003 && !call("M2ZF-ClLhgY",40));
    for (auto nid:services::scoped_signaling_extra_nids) check(call(nid)==0x80553301);
    m.put(72,1024);
    check(!call("ysmw6J-P8Ak",64));
    roundtrip(state);
    check(call("M2ZF-ClLhgY",40)==0x80ed0005);
    check(!call("eZu2RP0Ma3w",0,0,12,4) && word(12)==0x3e800000);
    m.put(16,UINT64_MAX);
    check(!call("eZu2RP0Ma3w",0,1,16,1) && word(16)==0xffffff01);
    check(!call("eZu2RP0Ma3w",0,5,16,1) && word(16)==0xffffff00);
    const auto before=m.data;
    check(call("r4XacqHvkn4",1,2,3,4095,40)==0x80553303);
    check(call("r4XacqHvkn4",1,2,3,64,40)==0x80553308);
    check(call("cQkBH-pXhF0",1)==0x80553308 && call("Z9Q9LzQDXf0",1)==0x80553308);
    check(call("yJw2m6UWDYU",1)==0x80553303 && call("n1fn2KFeLDA",1)==0x80553303);
    check(call("yJw2m6UWDYU",1,2,3,40)==0x80553308 && call("n1fn2KFeLDA",1,2,40)==0x80553308);
    check(!call("SpxLratrO1Q",0,40,16) && before==m.data);
    check(!call("PWokFqab5q4",0,40,16) && word(40)==16 && !word(16) && word(20)==UINT32_MAX);
    check(!call("H4zqFaDhHW4",3) && call("PWokFqab5q4",0,40,16)==invalid);
    check(!call("kLU6hhXsa2A",28,0,4) && !word(28));
    check(!call("j9Xt85krooc",0) && call("SpxLratrO1Q",0,40,16)==invalid);
    check(!call("kE0kdvcHTiY",0) && call("kE0kdvcHTiY",0)==invalid);
    check(!call("ATRGkmbolVM") && !call("U8IfNl6-Css",64,0x40000,0x10000000));
    for (unsigned i=0;i<15;++i) check(!call("iqQQW2cBmWU",24) && word(24)==i);
    check(call("iqQQW2cBmWU",24)==full);
    state.reset(0x1b);
    state.reset(0xac);
    state.reset(0x112);
    check(call("iqQQW2cBmWU",24)==0x804e0901 && call("M2ZF-ClLhgY",40)==0x80ed0005);
    check(!call("I88KChlynSs") && !call("M2ZF-ClLhgY",40));
    check(call("cQkBH-pXhF0",1)==0x80553301);
}
