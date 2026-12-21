#include "services/scoped_web_extras.hpp"
#include <cstring>
#include <set>

using namespace ps5;
using namespace ps5::services;
namespace {
constexpr uint64_t base = 0x123450000, other = base + 192, opaque = 0xfedcba9876543210;
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web_extra_check_" + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> bytes{};
    bool locked{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> dst) override {
        const auto pos = addr - base;
        if (pos > bytes.size() || dst.size() > bytes.size() - pos) return cpu::CopyResult::unmapped;
        std::memcpy(dst.data(), bytes.data() + pos, dst.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> src) override {
        if (locked) return cpu::CopyResult::protected_access;
        const auto pos = addr - base;
        if (pos > bytes.size() || src.size() > bytes.size() - pos) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + pos, src.data(), src.size());
        return cpu::CopyResult::ok;
    }
    void set(size_t at, uint64_t value) { std::memcpy(bytes.data() + at, &value, 8); }
    uint64_t call(std::string_view nid, uint64_t a=base, uint64_t b=other) {
        return scoped_web_extras(nid, *this, {.rax=opaque, .rdi=a, .rsi=b});
    }
    void reject(std::string_view nid, std::string_view why, uint64_t a=base, uint64_t b=other) {
        const auto before = bytes;
        bool rejected = false;
        try { (void)call(nid, a, b); }
        catch (const std::runtime_error& e) { rejected = why == e.what(); }
        check(rejected && bytes == before);
    }
};
}
int main() {
    static_assert(web_extra_nids.size()==53);
    std::set<std::string_view> ids;
    for (size_t i=0; i<web_extra_nids.size(); ++i) {
        const auto nid = web_extra_nids[i];
        check(ids.insert(nid).second);
        Memory m;
        m.bytes.fill(0xcc);
        m.set(8, opaque);
        const auto before = m.bytes;
        if (i < 7) {
            auto expected = m;
            expected.set(8, opaque+24);
            check(m.call(nid)==base && m.bytes==expected.bytes);
            m.locked = true;
            m.reject(nid, "native_web_output_denied");
            m.set(8, UINT64_MAX-23);
            m.reject(nid, "native_web_iterator_overflow");
        } else if (i < 14) {
            check(m.call(nid)==1 && m.bytes==before);
            m.set(200, opaque);
            check(m.call(nid)==0);
            m.reject(nid, "native_web_invalid_model", base, 0);
        } else if (i < 21) {
            check(m.call(nid)==opaque && m.bytes==before);
            m.reject(nid, "native_web_member_unreadable", base+241);
        } else if (i < 23) {
            auto expected = before;
            std::fill_n(expected.begin(), 16, 0);
            check(m.call(nid)==opaque && m.bytes==expected);
            m.locked = true;
            m.reject(nid, "native_web_output_denied");
        } else if (i < 40) {
            check(m.call(nid)==0x80553508 && m.bytes==before);
        }
    }
    Memory m;
    m.bytes.fill(0x7f);
    check(m.call("g2dEqFnhFuw", base, 0)==0x80553503);
    m.set(192, 0);
    check(m.call("g2dEqFnhFuw")==0x80553502);
    m.set(192, opaque);
    const auto offline = m.bytes;
    check(m.call("g2dEqFnhFuw")==0x80552907 && m.call("0f5+eBcgB14")==0x80553508);
    check(m.call("VekcO4txY-Q")==0x80553508 && m.bytes==offline);
    m.reject("VekcO4txY-Q", "native_web_member_unreadable", base+248);
    auto copy = [](std::string_view nid, size_t offset) {
        Memory mem;
        for (size_t i=0; i<mem.bytes.size(); ++i) mem.bytes[i] = uint8_t(i);
        auto expected = mem.bytes;
        std::copy_n(expected.begin()+offset, 20, expected.begin()+192);
        check(mem.call(nid,other,base)==other && mem.bytes==expected);
        mem.reject(nid,"native_web_invalid_output",base+offset+19,base);
        mem.reject(nid,"native_web_invalid_model",UINT64_MAX-18,base);
        mem.reject(nid,"native_web_member_unreadable",base,base+237-offset);
        mem.locked = true;
        mem.reject(nid,"native_web_output_denied",other,base);
    };
    copy("N2xzUyENlCU",16);
    copy("SUOUmSmPy5E",105);
    copy("7Qq+PAPNTUM",24);
    copy("el-GlhDBtNc",24);
    m.set(0x90,opaque);
    m.set(16,opaque+1);
    m.set(8,opaque+2);
    check(m.call("+631th1Z4DU")==opaque && m.call("sW6h+-un80k")==opaque+1);
    check(m.call("PGbdeeOVRRU")==opaque+1 && m.call("g9FmpQw2M-U")==opaque+2);
    check(m.call("ZwjmbSr4Cxc")==base+112);
    auto expected = m;
    std::fill_n(expected.bytes.begin(), 4, 0);
    expected.set(8,0);
    expected.set(16,0);
    expected.set(24,other);
    check(m.call("9y9YsMBbUq0")==opaque && m.bytes==expected.bytes);
    m.reject("9y9YsMBbUq0","native_web_invalid_model",UINT64_MAX-30);
    m.reject("unknown","unsupported_web_extra_call");
}
