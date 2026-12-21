#include "services/scoped_libc_extra.hpp"
#include <algorithm>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("libc extra at line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 32> data{};
    unsigned accesses{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        ++accesses;
        if (a >= data.size() || out.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + a, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        ++accesses;
        if (a >= data.size() || in.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin() + a);
        return cpu::CopyResult::ok;
    }
};
}
int main() {
    Memory m;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b, uint64_t c = 0) {
        return services::scoped_libc_extra(nid, m, {.rdi=a, .rsi=b, .rdx=c});
    };
    auto stop = [&](std::string_view nid, std::string_view reason, uint64_t a = 0,
                    uint64_t b = 0, uint64_t c = 0) {
        const auto before = m.data;
        try {
            call(nid, a, b, c);
        } catch (const std::runtime_error& e) {
            check(m.data == before && reason == e.what());
            return;
        }
        throw std::logic_error("unexpected libc continuation");
    };
    stop("L1SBTkC+Cvw", "guest_libc_abort");
    stop("wZi5ly2guNw", "guest_libc_immediate_exit");
    stop("uMei1W9uyNo", "guest_libc_exit");
    stop("qdGFBoLVNKI", "guest_libc_quick_exit");
    stop("XKRegsFpEpk", "guest_libc_return_from_main");
    stop("qYhnoevd9bI", "guest_libc_terminate");
    stop("DuW5ZqZv-70", "unsupported_libc_exception_raise");
    stop("f1zwJ3jAI2k", "unsupported_libc_unwind_resume");
    stop("eT2UsmTewbU", "unsupported_libc_bad_alloc");
    stop("xcc6DTcL8QA", "unsupported_libc_bad_typeid");
    stop("MELi-cKqWq0", "unsupported_libc_bad_function_call");
    stop("tQIo+GIPklo", "unsupported_libc_length_error");
    stop("ozMAr28BwSY", "unsupported_libc_out_of_range");
    stop("unknown", "unsupported_scoped_libc_extra");
    stop("2gbcltk3swE", "libc_div_zero", 7, 1ull << 32);
    check(call("2gbcltk3swE", 0x1fffffff9ull, 0x200000003ull) == 0xfffffffffffffffeull);
    check(call("2gbcltk3swE", 8, -3) == 0x2fffffffeull);
    check(call("2gbcltk3swE", 0x80000000, -1) == 0x80000000);
    check(call("fL3O02ypZFE", 5, 0, 0) == 5);
    stop("fL3O02ypZFE", "libc_wmemcpy_overflow", 16, 4, 1ull << 63);
    stop("fL3O02ypZFE", "memcpy_limit", 16, 4, 524289);
    stop("fL3O02ypZFE", "memcpy_overlap", 16, 14, 2);
    check(!m.accesses);
    m.data.fill(0xcd);
    m.data[4] = 0;
    m.data[5] = 0;
    m.data[6] = 0xf0;
    m.data[7] = 0x82;
    auto expected = m.data;
    std::copy_n(expected.begin()+4, 4, expected.begin()+16);
    check(call("fL3O02ypZFE", 16, 4, 2) == 16 && m.data == expected);
    stop("fL3O02ypZFE", "memcpy_read_denied", 16, 31, 1);
    stop("fL3O02ypZFE", "memcpy_write_denied", 31, 4, 1);
}
