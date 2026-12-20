#include "services/scoped_ampr.hpp"

#include <algorithm>
#include <cstring>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("ampr check at line " + std::to_string(line));
}

constexpr uint64_t object = 0x200000000ull, commands = object + 64, stack = object + 160;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> data{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        const auto i = addr - object;
        if (i > data.size() || out.size() > data.size() - i) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + i, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (addr == denied) return cpu::CopyResult::protected_access;
        const auto i = addr - object;
        if (i > data.size() || in.size() > data.size() - i) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin() + i);
        return cpu::CopyResult::ok;
    }
    template<class T> T get(uint64_t addr) {
        T value;
        std::memcpy(&value, data.data() + (addr - object), sizeof(value));
        return value;
    }
    void put(uint64_t addr, auto value) {
        std::memcpy(data.data() + (addr - object), &value, sizeof(value));
    }
};
}

int main() {
    Memory m;
    m.data.fill(0xab);
    const auto& [ctor, dtor, apr_ctor, apr_dtor, set, clear, reset, base, offset, count,
                 size, type, read, measure, event, measure_event] = services::scoped_ampr_nids;
    auto call = [&](std::string_view nid, uint64_t a = object, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return services::scoped_ampr(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    auto append = [&](uint64_t sp = stack, uint64_t length = 0x100000000ull) {
        return services::scoped_ampr(read, m, {.rsp = sp, .rdi = object, .rcx = 0x80000017,
                                              .r8 = 0x123456789abc, .r9 = length});
    };
    constexpr uint32_t err = 0x80020000;
    check(call(ctor, 0) == err + 22 && call(ctor, UINT64_MAX) == err + 14);
    check(call(ctor) == 0 && m.get<std::array<uint64_t, 3>>(object) == std::array<uint64_t, 3>{});
    const auto initial = m.data;
    check(call(apr_ctor, object, 0, object + 40) == err + 22);
    m.denied = object + 40;
    check(call(apr_ctor, object, object + 32, object + 40) == err + 14 && m.data == initial);
    m.denied = 0;
    check(call(apr_ctor, object, object + 32, object + 40) == 0);
    check(!m.get<uint64_t>(object + 32) && !m.get<uint64_t>(object + 40) && call(type) == 1);
    check(call(measure, 7, 0, 1, UINT32_MAX) == 20);
    check(call(measure, 7, 0, 1ull << 32, (1ull << 40) - 1) == 24);
    check(call(measure, 7, 0, 0) == err + 22);
    check(call(measure, 7, 0, (1ull << 32) + 1) == err + 22);
    check(call(measure, 7, 0, 1, 1ull << 40) == err + 22);
    check(call(measure, 7, 0xefffffffffffull, 1) == 20);
    check(call(measure, 7, 0xefffffffffffull, 2) == err + 22);
    m.put(stack + 8, uint64_t{0xabcd1234});
    check(append() == err + 1);
    check(call(set, object, commands, 44) == 0 && call(base) == commands && call(size) == 44);
    const auto before = m.data;
    check(append(UINT64_MAX) == err + 14 && append(stack, 0) == err + 22);
    for (auto addr : {commands, object}) {
        m.denied = addr;
        check(append() == err + 14 && m.data == before);
    }
    m.denied = 0;
    check(append() == 0 && call(offset) == 20 && call(count) == 1);
    check(m.get<std::array<uint32_t, 5>>(commands) ==
          std::array<uint32_t, 5>{0x11234428, UINT32_MAX, 23, 0x56789abc, 0xabcc1234});
    check(m.get<uint32_t>(commands + 20) == 0xabababab && m.get<uint32_t>(object) == 0x10001);
    m.put(stack + 8, uint64_t{0xff00000001});
    check(append(stack, 17) == 0 && call(offset) == 44 && call(count) == 2);
    check(m.get<std::array<uint32_t, 6>>(commands + 20) ==
          std::array<uint32_t, 6>{0x1528, 16, 23, 0x56789abc, 0x1234, 0xff});
    const auto full = m.data;
    check(append() == err + 16 && m.data == full);
    check(!call(reset) && !call(offset) && !call(count) && call(base) == commands && call(size) == 44);
    m.put(object + 8, uint32_t{0x7fffffff});
    check(append() == err + 22 && call(count) == 0x7fffffff);
    check(call(clear) == commands && !call(base) && !call(size) && !call(count) && call(type) == 1);
    check(!call(clear, 0) && !call(base, UINT64_MAX));
    constexpr uint64_t queue = 0x1234567800000004ull, payload = 0xff00998877665544ull;
    check(event == "o67gODLFpls" && measure_event == "Zi3dBUjgyXI");
    check(call(measure_event, 0) == 40 && call(event, 0, queue) == err + 22);
    check(call(event, object, queue) == err + 1);
    check(!call(set, object, commands, 60));
    m.put(stack + 8, uint64_t{0});
    check(!append(stack, 1));
    m.put(object + 2, uint16_t{3});
    const auto in_map = m.data;
    check(call(event, object, 0) == err + 22 && call(event, object, queue) == err + 1);
    check(m.data == in_map);
    m.put(object + 2, uint16_t{1});
    const auto prior = m.data;
    for (auto addr : {commands + 20, object}) {
        m.denied = addr;
        check(call(event, object, queue, 42, payload) == err + 14 && m.data == prior);
    }
    m.denied = 0;
    check(!call(event, object, queue, 0x1234567880000001ull, payload));
    check(m.get<std::array<uint64_t, 5>>(commands + 20) ==
          std::array<uint64_t, 5>{0x2800000006ull, queue, 0xffffffff80000001ull, payload, 0});
    check(call(offset) == 60 && call(count) == 2 && m.get<uint16_t>(object + 2) == 5);
    check(m.get<uint32_t>(commands + 60) == 0xabababab);
    const auto complete = m.data;
    check(call(event, object, queue) == err + 16 && m.data == complete);
    check(!call(reset) && m.get<uint16_t>(object + 2) == 1);
    check(!call(set, object, commands, 39) && call(event, object, queue) == err + 16);
    check(!call(set, object, UINT64_MAX - 38, 40) && call(event, object, queue) == err + 14);
    check(!call(set, object, object + 16, 40));
    const auto alias = m.data;
    check(call(event, object, queue) == err + 14 && m.data == alias);
    check(!call(apr_dtor) && !call(dtor));
}
