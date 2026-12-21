#include "services/scoped_web_members.hpp"
#include "services/scoped_web_ptr.hpp"

#include <cstring>
#include <set>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web_member_check_" + std::to_string(line));
}

constexpr uint64_t model = 0x100000000, out = model + 640, count = model + 768;
constexpr uint64_t sentinel = 0xabcdeffedcba4567;
using Handle = std::array<uint64_t, 3>;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 832> bytes{};
    size_t readable = bytes.size();
    uint64_t denied = 0;
    unsigned reads{}, writes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> dest) override {
        ++reads;
        const auto off = address - model;
        if (off > readable || dest.size() > readable - off) return cpu::CopyResult::unmapped;
        std::memcpy(dest.data(), bytes.data() + off, dest.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> src) override {
        ++writes;
        if (address == denied) return cpu::CopyResult::protected_access;
        const auto off = address - model;
        if (off > bytes.size() || src.size() > bytes.size() - off) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + off, src.data(), src.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t address, auto v) {
        std::memcpy(bytes.data() + (address - model), &v, sizeof(v));
    }
};

void rejects(Memory& m, std::string_view nid, cpu::Registers r, std::string_view reason) {
    const auto before = m.bytes;
    bool failed = false;
    try { (void)scoped_web_members(nid, m, r); }
    catch (const std::runtime_error& e) { failed = e.what() == reason; }
    check(failed && before == m.bytes);
}

void copy(std::string_view nid, size_t offset) {
    const auto dst = offset ? out : model + 24; // adjacent standalone objects
    const cpu::Registers regs{.rax=sentinel, .rdi=dst, .rsi=model};
    for (auto object : {uint64_t{}, count}) {
        Memory m;
        m.bytes.fill(0xcc);
        const Handle handle{object, sentinel, UINT64_MAX};
        m.put(model + offset, handle);
        m.put(count, int32_t{1});
        auto expected = m;
        expected.put(dst, handle);
        if (object) expected.put(count, int32_t{2});
        check(scoped_web_members(nid, m, regs) == (offset ? dst : sentinel));
        check(m.bytes == expected.bytes);
    }
    Memory m;
    m.put(model + offset, Handle{count, sentinel, 0});
    m.put(count, INT32_MAX);
    rejects(m, nid, regs, "native_web_invalid_count");
    m.put(count, int32_t{2});
    m.denied = dst;
    rejects(m, nid, regs, "native_web_output_denied");
    m.denied = count;
    rejects(m, nid, regs, "native_web_retain_denied");
    rejects(m, nid, {.rdi=model+offset+23, .rsi=model}, "native_web_invalid_output");
    m.put(model + offset, Handle{dst, 0, 0});
    rejects(m, nid, regs, "native_web_invalid_object");
}

template<class T>
void scalar(std::string_view nid, size_t offset) {
    Memory m;
    const cpu::Registers regs{.rdi=model};
    m.readable = offset + sizeof(T);
    check(scoped_web_members(nid, m, regs) == 0);
    m.put(model + offset, T(sentinel));
    check(scoped_web_members(nid, m, regs) == (sizeof(T)==1 ? 1 : uint64_t(T(sentinel))));
    check(!m.writes && m.reads == 2);
    --m.readable;
    rejects(m, nid, regs, sizeof(T)==1 ? "native_web_flag_unreadable" : "native_web_member_unreadable");
    rejects(m, nid, {.rdi=UINT64_MAX-offset-sizeof(T)+2}, "native_web_invalid_model");
}
}

int main() {
    static_assert(web_member_nids.size() == 47 && web_address_nids.size() == 27);
    std::set<std::string_view> ids;
    auto add = [&](auto& group) { for (auto nid : group) check(ids.insert(nid).second); };
    add(native_web_nids);
    add(web_ptr_a_nids);
    add(web_ptr_b_nids);
    add(web_member_nids);
    add(web_address_nids);

    for (auto nid : std::span(web_member_nids).first(17)) copy(nid, 0);
    copy("KWwIUfLC-7k", 0x28);
    copy("+r0zCIliT6c", 0x110);
    scalar<uint8_t>("+Ts4tkJjqS8", 64);
    scalar<uint8_t>("WCGKU7ZOFU4", 169);
    scalar<uint8_t>("1bf+c7ebx0A", 33);
    scalar<uint8_t>("0jei2te6zqo", 88);
    scalar<uint8_t>("tUT0r9LCo9g", 72);
    scalar<uint8_t>("YL67CqoAxos", 168);
    scalar<uint8_t>("j1rSbhWbnmQ", 160);
    scalar<uint8_t>("kBxwE4YfbIM", 504);
    scalar<uint8_t>("91wv2313GMQ", 576);
    scalar<uint8_t>("LaelDFxAfXE", 200);
    scalar<uint8_t>("zWkArFP1YQI", 544);
    scalar<uint8_t>("z506+nKTUW4", 232);
    scalar<uint8_t>("bKzqp+Lj3YQ", 264);
    scalar<uint8_t>("YDpM-vQ8XDI", 296);
    scalar<uint8_t>("Ih1gA1ynWjk", 480);
    scalar<uint8_t>("C1-M65KwtjU", 512);
    scalar<uint8_t>("+6Xo+7GdUGM", 48);
    scalar<uint64_t>("Uc5eSnk3dvE", 16);
    scalar<uint64_t>("Er5RROJCXYo", 16);
    scalar<uint64_t>("UsoNZ5gxEuo", 16);
    scalar<uint64_t>("PsX657reZeo", 16);
    scalar<uint64_t>("TDZC+Ww30ys", 64);
    scalar<uint32_t>("xg9A5nBRkB0", 28);
    scalar<uint32_t>("zk7Es711EV8", 136);
    scalar<uint32_t>("U6kDY4BL1L4", 260);
    scalar<uint32_t>("7QVVkqjdGc0", 212);
    scalar<uint32_t>("XCtf+23QT0k", 180);
    scalar<uint32_t>("Is+nI7Hq9jU", 92);
    constexpr std::array<size_t, 27> offsets{
        48, 96, 16, 56, 136, 136, 224, 304, 96, 128,
        16, 448, 48, 344, 136, 168, 56, 488, 88, 16,
        16, 208, 240, 16, 456, 488, 32};
    Memory m;
    m.readable = 0;
    for (size_t i = 0; i < web_address_nids.size(); ++i) {
        const auto nid = web_address_nids[i];
        check(scoped_web_members(nid, m, {.rdi=model}) == model + offsets[i]);
        rejects(m, nid, {.rdi=0}, "native_web_invalid_model");
        rejects(m, nid, {.rdi=UINT64_MAX-offsets[i]+1}, "native_web_invalid_model");
    }
    rejects(m, "unknown", {.rdi=model}, "unsupported_web_member_call");
    check(!m.reads && !m.writes);
}
