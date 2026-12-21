#include "services/ampr_gather.hpp"
#include <cstring>

using namespace ps5;
namespace {
void check(bool value, int line = __builtin_LINE()) {
    if (!value) throw std::logic_error("ampr gather check at " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 192> storage{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a >= storage.size() || out.size() > storage.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), storage.data() + a, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (a == denied) return cpu::CopyResult::protected_access;
        if (a >= storage.size() || in.size() > storage.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(storage.data() + a, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    template<class T> T get(uint64_t a) {
        T obj;
        check(read(a, services::ampr_detail::bytes(obj)) == cpu::CopyResult::ok);
        return obj;
    }
};
}

int main() {
    using namespace services;
    using ampr_detail::Buffer;
    Memory m;
    m.storage.fill(0xab);
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e;
    constexpr uint64_t object = 8, base = 64, max_size = 1ull << 32, end = 1ull << 40;
    const auto& [gather, both, scatter, reset, mg, mb, ms, mr] = ampr_gather_nids;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return ampr_gather(nid, m, {.rdi=object, .rsi=UINT64_MAX, .rdx=UINT64_MAX, .rcx=a, .r8=b, .r9=c});
    };
    auto measure = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return ampr_gather(nid, m, {.rdi=a, .rsi=b, .rdx=c});
    };
    const auto original = m.storage;
    check(measure(mr) == 8 && measure(mg, max_size, end-1) == 12);
    check(measure(mg, 0) == invalid && measure(mg, 1, end) == invalid);
    check(measure(ms, 0xefffffffffffull, 1, end) == 40 && measure(ms, 0xefffffffffffull, 2) == invalid);
    check(measure(mb, 0, max_size, end-1) == 40 && measure(mb, 0, max_size+1) == invalid);
    check(measure(reset) == invalid && measure(reset, UINT64_MAX) == fault && m.storage == original);

    auto init = [&](Buffer b) {
        check(m.write(object, ampr_detail::bytes(b)) == cpu::CopyResult::ok);
    };
    init({1,3,0,0,100,base});
    check(call("mZSbNJVJpV8", max_size, end-1) == 0);
    check(m.get<std::array<uint32_t,3>>(base) == std::array<uint32_t,3>{0xff1d,UINT32_MAX,UINT32_MAX});
    check(call("BVmR1H8l+XI", 0x123456789ull, max_size, end-1) == 0);
    check(m.get<std::array<uint64_t,5>>(base+12) == std::array<uint64_t,5>{
        (40ull<<32)|15,0,0x123456789ull,max_size,end-1});
    check(call("Jg-AgkdJHkk", 0, 42, UINT64_MAX) == 0);
    check(m.get<std::array<uint64_t,5>>(base+52) == std::array<uint64_t,5>{(40ull<<32)|14,0,0,42,0});
    check(call("YPxkUDhgoNI") == 0 && m.get<uint64_t>(base+92) == ((8ull<<32)|16));
    const auto result = m.get<Buffer>(object);
    check(result.recording == 6 && result.offset == 100 && result.count == 4 && m.storage[base+100]==0xab);
    auto before = m.storage;
    check(call(gather,1) == invalid && call(scatter,1,1) == invalid && call(both,1,1) == invalid);
    check(before == m.storage);

    init({1,1,0,0,40,base});
    before = m.storage;
    check(call(gather,1,end) == invalid && call(both,1,1,end) == invalid && call(scatter,1,0) == invalid);
    m.denied = object;
    check(call(both, 9, 8) == fault && call(reset) == fault && m.storage == before);
    m.denied = 0;
    init({1,1,4,0,15,base});
    before = m.storage;
    check(call(gather,1) == 0x80020010 && m.storage == before);
    init({1,1,4,0,40,UINT64_MAX});
    check(call(reset) == fault);
    init({1,1,0,0,40,object});
    before = m.storage;
    check(call(reset) == fault && before == m.storage);
}
