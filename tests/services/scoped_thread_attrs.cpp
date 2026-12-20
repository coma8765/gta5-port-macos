#include "services/scoped_thread_attrs.hpp"

#include <cstring>

using namespace ps5;
using services::ScopedThreadAttrs;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("thread attrs check at line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> data{};
    bool writable = true;
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a > data.size() || out.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + a, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> bytes) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (a > data.size() || bytes.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy(bytes.begin(), bytes.end(), data.begin() + a);
        return cpu::CopyResult::ok;
    }
    uint64_t word(size_t at) const {
        uint64_t value;
        std::memcpy(&value, data.data() + at, 8);
        return value;
    }
};
}

int main() {
    Memory m;
    ScopedThreadAttrs attrs, other;
    ScopedThreadAttrs::Attributes out;
    auto kernel = [&](std::string_view nid, uint64_t arg = 0, uint64_t slot = 8) {
        return attrs.dispatch_kernel(nid, m, {.rdi = slot, .rsi = arg});
    };
    auto posix = [&](std::string_view nid, uint64_t arg = 0, uint64_t slot = 8) {
        return attrs.dispatch(nid, m, {.rdi = slot, .rsi = arg});
    };
    check(posix("wtkt-teR1so", 0, 0) == 22);
    check(posix("wtkt-teR1so", 0, 249) == 14);
    check(kernel("nsYoNRywwNg", 0, UINT64_MAX) == 0x8002000e);
    m.writable = false;
    check(kernel("nsYoNRywwNg") == 0x8002000e && !m.word(8));
    m.writable = true;
    check(kernel("nsYoNRywwNg") == 0);
    const auto token = m.word(8);
    check(token && posix("wtkt-teR1so") == 16 && posix("wtkt-teR1so", 0, 12) == 16);
    check(attrs.for_create(m, 8, out) == 0 && out.stack_size == 1048576 && out.inherit == 4 &&
          out.priority == 700 && out.policy == 1 && !out.detach && !out.solo &&
          out.affinity == UINT64_MAX && !out.affinity_explicit);
    check(other.for_create(m, 8, out) == 22);
    std::memcpy(m.data.data() + 16, &token, 8);
    check(kernel("62KCwEMmzcM", 0, 16) == 0x80020016);
    check(posix("2Q0z6rnBrTE", 16383) == 22);
    check(kernel("UTXzJbWhhTE", 16384) == 0);
    check(posix("2Q0z6rnBrTE", 1ull << 34) == 0);
    check(kernel("-fA+7ZlGDQs", 248) == 0 && m.word(248) == (1ull << 34));
    check(kernel("3qxgM4ezETA", 0x8000000000000001ull) == 0);
    check(kernel("8+s5BzZjxSg", 248) == 0 && m.word(248) == 0x8000000000000001ull);
    check(kernel("8+s5BzZjxSg", 249) == 0x8002000e);
    check(kernel("eXbUSpEaTsA", 1) == 0x8002002d && posix("7ZlAakEf0Qg", 0) == 0);
    check(kernel("4+h9EzwKF4I", 2) == 0x8002002d && posix("JarMIy8kKEY", 2) == 0);
    check(posix("euKRgm0Vn2M", 252) == 0 && kernel("DzES9hQF4f4", 252) == 0x8002002d);
    check(kernel("4+h9EzwKF4I", 3) == 0);
    check(posix("euKRgm0Vn2M", 0) == 45 && kernel("DzES9hQF4f4", 253) == 0x8002000e);
    for (int32_t priority : {255, 768, 256, 767}) {
        std::memcpy(m.data.data() + 252, &priority, 4);
        check(posix("euKRgm0Vn2M", 252) == (priority < 256 || priority > 767 ? 45u : 0u));
    }
    check(kernel("FXPWHNk8Of0", 0) == 0x80020016);
    check(kernel("FXPWHNk8Of0", 248) == 0 && m.word(248) == (767ull << 32 | 767));
    check(posix("E+tyo3lp5Lw", 2) == 22 && kernel("-Wreprtu0Qs", 1) == 0);
    check(posix("2+pVfgiEd7A", 1) == 45 && posix("2+pVfgiEd7A", 16) == 0);
    check(posix("ApMLfJ527Ag", 253) == 22 && kernel("9RnL-m0+diQ", 253) == 0x8002000e);
    check(attrs.for_create(m, 8, out) == 0 && out.stack_size == (1ull << 34) &&
          out.affinity_explicit && out.affinity == 0x8000000000000001ull && out.priority == 767 &&
          out.detach == 1 && out.inherit == 0 && out.policy == 3 && out.solo == 16);
    const auto saved = out;
    m.writable = false;
    check(posix("zHchY8ft5pk") == 14 && m.word(8) == token);
    check(attrs.for_create(m, 8, out) == 0 && out == saved);
    m.writable = true;
    check(posix("zHchY8ft5pk") == 0 && !m.word(8));
    check(posix("zHchY8ft5pk") == 22 && attrs.for_create(m, 249, out) == 14 && out == saved);
    check(attrs.for_create(m, 0, out) == 0 && out == ScopedThreadAttrs::Attributes{});
    check(attrs.for_create(m, 8, out) == 0 && out == ScopedThreadAttrs::Attributes{});
    check(posix("wtkt-teR1so") == 0 && m.word(8) != token);
    std::memcpy(m.data.data() + 8, &token, 8);
    check(attrs.for_create(m, 8, out) == 22 && posix("zHchY8ft5pk") == 22);
    std::memset(m.data.data() + 8, 0, 8);
    check(attrs.for_create(m, 8, out) == 22);
    try {
        kernel("nsYoNRywwNg", 0, 0);
        throw std::logic_error("null kernel init accepted");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "null_kernel_thread_attr");
    }
    try { kernel("wtkt-teR1so"); }
    catch (const std::runtime_error&) { return 0; }
    throw std::logic_error("cross-library call accepted");
}
