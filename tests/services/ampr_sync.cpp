#include "services/ampr_sync.hpp"
#include <algorithm>

using namespace ps5;
namespace {
constexpr uint64_t object = 1ull << 34, base = object + 64;
constexpr uint64_t address = 0x1234567890, value = 0x8765432123456789;
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("ampr sync line " + std::to_string(line));
}
struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 144> data{};
    uint64_t deny{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a-object > data.size() || out.size() > data.size()-(a-object)) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin()+(a-object), out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (a == deny) return cpu::CopyResult::protected_access;
        if (a-object > data.size() || in.size() > data.size()-(a-object)) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin()+(a-object));
        return cpu::CopyResult::ok;
    }
};
}
int main() {
    using namespace services::ampr_detail;
    Memory m;
    auto call = [&](std::string_view n, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t e = 0) {
        return services::ampr_sync(n,m,{.rdi=object,.rsi=b,.rdx=c,.rcx=d,.r8=e});
    };
    check(call("jIlc4p5dSD0")==40 && call("6jLL5BIZ88U")==40);
    check(call("C+IEj+BsAFM")==32 && call("4muPEJ-x5N8")==24);
    Buffer b{1,1,8,2,48,base};
    auto prepare = [&] {
        m.data.fill(0xad);
        check(m.write(object,bytes(b))==cpu::CopyResult::ok);
    };
    auto record = [&](std::string_view n, uint64_t arg, uint64_t data, std::initializer_list<uint64_t> packet) {
        prepare();
        auto expected=m;
        auto next=b;
        next.recording |= 4;
        ++next.count;
        next.offset += packet.size()*8;
        check(expected.write(object,bytes(next))==cpu::CopyResult::ok);
        uint64_t at=base+8;
        for (auto word:packet) {
            check(expected.write(at,bytes(word))==cpu::CopyResult::ok);
            at+=8;
        }
        check(!call(n,arg,data,0x103,0x101) && m.data==expected.data);
    };
    record("sJXyWHjP-F8",address,value,{0x2000000002,address,value,0});
    record("3wn42MWTzTs",0x17f,value,{0x1800000003,0x10000007f,0x23456789});
    record("FI2JD0jAHCs",address,value,{0x1800000007,address,0});
    record("gSF5OsXdfIg",address,0x17f,{0x1800000008,address,127});
    record("ZLWtNUP6R5E",address,126,{0x1800000009,address,0x7f0000007e});
    b.recording=3;
    record("V7GQTEeUfhw",address,value,{0x2800000004,address,value,UINT64_MAX,0x300000000});
    record("V7GQTEeUfhw",0,value,{0x2800000004,0,value,UINT64_MAX,0x300000000});
    record("FrCNL9TQ8ms",0x17f,value,{0x2800000005,0,0x23456789,UINT64_MAX,0x1030000007f});
    auto reject = [&](uint32_t reason, std::string_view n, uint64_t arg, uint64_t data=0, uint64_t d=0, uint64_t e=0) {
        const auto before=m.data;
        check(call(n,arg,data,d,e)==reason && before==m.data);
    };
    reject(0x80020001,"sJXyWHjP-F8",address);
    b.recording=0;
    prepare();
    constexpr auto invalid=0x80020016;
    reject(invalid,"sJXyWHjP-F8",0);
    reject(invalid,"V7GQTEeUfhw",address+1);
    reject(invalid,"V7GQTEeUfhw",address,0,4);
    reject(invalid,"FrCNL9TQ8ms",1,0,3,2);
    reject(invalid,"FrCNL9TQ8ms",128);
    reject(invalid,"3wn42MWTzTs",128);
    reject(invalid,"gSF5OsXdfIg",address,128);
    reject(invalid,"ZLWtNUP6R5E",address,127);
    reject(invalid,"ZLWtNUP6R5E",address,128);
    m.deny=object;
    reject(0x8002000e,"V7GQTEeUfhw",address);
    m.deny=0;
    b.size=47;
    prepare();
    reject(0x80020010,"FrCNL9TQ8ms",0);
    b.base=object;
    prepare();
    reject(0x8002000e,"sJXyWHjP-F8",address);
    b.base=UINT64_MAX;
    prepare();
    reject(0x8002000e,"FI2JD0jAHCs",address);
}
