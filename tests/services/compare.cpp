#include "services/compare.hpp"
#include "services/scoped_sort.hpp"

#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8193> bytes{};
    unsigned reads{};
    uint64_t denied{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        require(address && out.size() == 1, "wrapped or speculative read");
        ++reads;
        if (address == denied) return cpu::CopyResult::protected_access;
        if (address == UINT64_MAX) out[0] = 0x80;
        else if (address >= bytes.size()) return cpu::CopyResult::unmapped;
        else out[0] = bytes[address];
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("strcmp wrote guest memory");
    }
};

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "Ovb2dSJOAuE#D#E";
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(strcmp_binding(b, trap) && !strcmp_binding(b, trap + 1), "strcmp trap");
    b.deferred = true;
    require(!strcmp_binding(b, trap), "deferred strcmp");
    b.deferred = false;
    b.required.module = "libkernel.prx";
    require(!strcmp_binding(b, trap), "wrong import module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!strcmp_binding(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.symbol = b.required.identifier = b.selected->identity.identifier = "SfQIZcqvvms#D#E";
    require(!strcmp_binding(b, trap), "wrong libc function");
}
}

int main() {
    binding();
    struct Sort final : cpu::GuestMemory {
        std::array<uint32_t, 5> values{UINT32_MAX, 3, 0, 3, 0x80000000};
        bool deny{true};
        // Generated SysV comparison using xmm2, xmm3 and edx.
        std::array<uint8_t,scalar_compare_size> code{
            0xc5,0xfa,0x10,0x17, 0xc5,0xea,0x5c,0x16, 0xc5,0xe0,0x57,0xdb,
            0x31,0xd2, 0xb8,255,255,255,255, 0xc5,0xf8,0x2e,0xd3,
            0x0f,0x97,0xc2, 0x0f,0x43,0xc2, 0xc3};
        cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
            if (address != 8 || out.size() != sizeof(values)) return cpu::CopyResult::unmapped;
            std::copy_n(reinterpret_cast<uint8_t*>(values.data()), out.size(), out.data());
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
            if (deny || address != 8 || in.size() != sizeof(values)) return cpu::CopyResult::protected_access;
            std::copy(in.begin(), in.end(), reinterpret_cast<uint8_t*>(values.data()));
            return cpu::CopyResult::ok;
        }
    } sort;
    for (auto count : {0, 4, 5, 4097}) {
        try { sort_u32(sort, 8, count); }
        catch (const std::runtime_error&) { require(sort.values == Sort{}.values, "failed sort mutated input"); continue; }
        throw std::runtime_error("invalid sort allowed");
    }
    cpu::Registers args{};
    args.rax = 0x1122334455667788;
    size_t available = sort.code.size();
    auto run = [&](bool allow = true) {
        return scoped_sort(sort,args,[&](auto at, auto out) {
            if (!allow || at != 128 || out.size() > available) return false;
            std::copy_n(sort.code.begin(),out.size(),out.begin());
            return true;
        });
    };
    require(run() == args.rax, "empty sort");
    args.rsi = 1;
    require(run() == args.rax, "singleton sort");
    args.rsi = 5; args.rdi = 8; args.rdx = 4; args.rcx = 128;
    auto sort_reject = [&](std::string_view why, bool allow = true) {
        const auto before = sort.values;
        try { run(allow); }
        catch (const std::runtime_error& e) {
            require(e.what() == why && before == sort.values, "sort rejection");
            return;
        }
        throw std::runtime_error("unexpected sort");
    };
    sort_reject("unsupported_sort_comparator",false);
    sort_reject("unsupported_sort_float");
    args.rdx = 8;
    sort_reject("invalid_sort_extent");
    args.rdx = 4;
    args.rdi = 16;
    sort_reject("sort_read_denied");
    args.rdi = 8;
    sort.values = {1,0,0,0,0};
    sort_reject("unsupported_sort_float");
    sort.values = {0x00800001,0,0,0,0x00800000};
    sort_reject("unsupported_sort_float");
    sort.values = {0x40000000,0x80000000,0xbf800000,0,0x3f800000};
    sort_reject("sort_write_denied");
    sort.deny = false;
    for (auto& byte : sort.code) {
        byte ^= 128;
        sort_reject("unsupported_sort_comparator");
        byte ^= 128;
    }
    args.rsi = UINT64_MAX;
    sort_reject("invalid_sort_extent");
    args.rsi = 5;
    require(run() == args.rax &&
            sort.values == std::array<uint32_t,5>{0xbf800000,0x80000000,0,0x3f800000,0x40000000},
            "finite signed float order");
    sort.code = {0x8b,0x07,0x2b,0x06,0xc3};
    available = 4;
    sort_reject("unsupported_sort_comparator");
    available = 5;
    sort.values = {0,1,UINT32_MAX,1,UINT32_MAX-1};
    for (size_t i=0; i<available; ++i) {
        sort.code[i] ^= 1;
        sort_reject("unsupported_sort_comparator");
        sort.code[i] ^= 1;
    }
    require(run() == args.rax &&
            sort.values == std::array<uint32_t,5>{UINT32_MAX-1,UINT32_MAX,0,1,1},
            "difference order across zero");
    sort.values = {0,0x80000000u,0,0,0};
    sort_reject("ambiguous_sort_difference");
    sort.values = {0,0x70000000u,0xe0000000u,0,0};
    sort_reject("ambiguous_sort_difference");
    sort.values = {0x80000000u,0x7fffffffu,0x7fffffffu,0x80000001u,0x80000000u};
    require(run() == args.rax && std::ranges::is_sorted(sort.values), "difference across sign bit");
    sort.values = Sort{}.values;
    sort.deny = false;
    sort_u32(sort, 8, 5);
    require(sort.values == std::array<uint32_t, 5>{0, 3, 3, 0x80000000, UINT32_MAX}, "unsigned sort");
    sort.values = {0x10003, 0xa0000002, 0x40001, 0x50000, 4};
    sort_u32(sort, 8, 5, true);
    require(sort.values == std::array<uint32_t, 5>{0x50000, 0x40001, 0xa0000002, 0x10003, 4},
            "sort by unsigned low half preserves payload");
    struct Records final : cpu::GuestMemory {
        uint8_t last{};
        cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
            require(out.size() == 6, "comparison width");
            if (address != 1 && address != 7) return cpu::CopyResult::unmapped;
            out.back() = address == 1 ? last : 0;
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
            throw std::runtime_error("unexpected comparison write");
        }
    } records;
    require(!guest_memcmp(records, 1, 7, 6), "equal records");
    records.last = 255;
    require(guest_memcmp(records, 1, 7, 6) == 255 && guest_memcmp(records, 7, 1, 6) == uint32_t(-255),
            "unsigned comparison beyond a zero");
    for (auto length : {5, 6, 7}) {
        try { guest_memcmp(records, 1, 9, length); }
        catch (const std::runtime_error& e) {
            require(std::string_view(e.what()) == (length == 6 ? "memcmp_read_denied" : "unsupported_memcmp_length"),
                    "comparison error");
            continue;
        }
        throw std::runtime_error("unchecked comparison");
    }
    Memory m;
    auto reject = [&](uint64_t a, uint64_t b, std::string_view reason = "strcmp_read_denied") {
        try {
            guest_strcmp(m, a, b);
        } catch (const std::runtime_error& e) {
            if (reason == e.what()) return;
            throw;
        }
        throw std::runtime_error("invalid comparison accepted");
    };

    reject(0, 1);
    reject(1, 0);
    require(!m.reads, "read through null input");
    require(guest_strcmp(m, 1, 8192) == 0, "empty string at boundary");
    m.bytes[8192] = 0xff;
    require(guest_strcmp(m, 1, 8192) == 0xffffff01u, "shorter left string");
    require(guest_strcmp(m, 8192, 1) == 255, "shorter right string");
    m.bytes[1] = 0x7f;
    require(guest_strcmp(m, 1, 8192) == 0xffffff80u, "unsigned ordering");
    require(guest_strcmp(m, UINT64_MAX, 1) == 1, "premature range check");
    m.bytes[1] = 0x80;
    reject(UINT64_MAX, 1);
    reject(1, UINT64_MAX);
    reject(8193, 8193);
    m.denied = 2;
    reject(1, 1);
    m.denied = 0;

    constexpr uint64_t second = 4097;
    m.bytes.fill(0x80);
    m.bytes[4096] = m.bytes[8192] = 0;
    require(guest_strcmp(m, 1, second) == 0, "last legal terminator");
    m.bytes[8192] = 0x80;
    m.bytes[4096] = 0x81;
    require(guest_strcmp(m, 1, second) == 1, "last legal difference");
    m.bytes[4096] = 0x80;
    m.reads = 0;
    reject(1, second, "strcmp_limit");
    require(m.reads == 8192, "wrong scan bound");
}
