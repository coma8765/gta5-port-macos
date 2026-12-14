#include "services/label.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    bool writable{true};
    unsigned writes{};

    uint64_t put(std::string_view format) {
        bytes.fill(0xa5);
        writes = 0;
        auto start = bytes.size() - format.size() - 1;
        std::copy(format.begin(), format.end(), bytes.begin() + start);
        bytes.back() = 0;
        return start;
    }

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        ++writes;
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || in.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void bindings() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "xEszJVGpybs#D#E";
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(sprintf_s_binding(b, trap) && !sprintf_s_binding(b, trap + 1), "label trap");
    b.deferred = true;
    require(!sprintf_s_binding(b, trap), "deferred label");
    b.deferred = false;
    b.required.module = "other.prx";
    require(!sprintf_s_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!sprintf_s_binding(b, trap), "wrong version");
    b.symbol = b.required.identifier = "eLdDw6l0-bU#D#E";
    b.selected->identity = b.required;
    require(!sprintf_s_binding(b, trap), "accepted snprintf");
}
}

int main() {
    bindings();
    Memory memory;
    auto check = [&](std::string_view format, uint64_t rcx, uint64_t r8, std::string_view result) {
        auto address = memory.put(format);
        auto expected = memory.bytes;
        std::copy(result.begin(), result.end(), expected.begin() + 8);
        expected[8 + result.size()] = 0;
        require(guest_sprintf_s(memory, 8, 32, address, rcx, r8, 0xff00) == result.size() &&
                memory.writes == 1 && memory.bytes == expected, "wrong label, return or guard");
    };
    check("fixture%d_%zuKB", 0, 4096, "fixture0_4096KB");
    check("p%d:%zu B", UINT64_MAX, UINT64_MAX, "p-1:18446744073709551615 B");
    check("test%d-%zuKB", 0x80000000, 0x100000000ull, "test-2147483648-4294967296KB");
    check("abcdefghijklmnopq%d_%zuKB", 123456, 12345, "abcdefghijklmnopq123456_12345KB");

    auto reject = [&](std::string_view reason, uint64_t address, uint64_t dst = 8, uint64_t capacity = 32,
                      uint64_t arg = 0, uint64_t rax = 0) {
        const auto before = memory.bytes;
        try {
            guest_sprintf_s(memory, dst, capacity, address, arg, 4096, rax);
        } catch (const std::runtime_error& error) {
            if (reason != error.what()) throw;
            require(memory.bytes == before, "failed label changed bytes");
            return;
        }
        throw std::runtime_error("unexpected label success");
    };
    for (auto invalid : {"", "%d_%zuKB", "x%u_%zuKB", "x%d%zuKB", "x%d_%uKB", "x%d_%zuK",
                         "x%d_%zuKB!", "x%d%%zuKB", "x%d_%zu%n", "x\n%d_%zuKB", "%sx%d_%zuKB",
                         "abcdefghijklmnopqr%d_%zuKB"})
        reject("unsupported_label_format", memory.put(invalid));
    auto format = memory.put("abcdefghijklmnopq%d_%zuKB");
    reject("label_overflow", format, 8, 32, 12345678);
    reject("unsupported_label_arguments", format, 8, 31);
    reject("unsupported_label_arguments", format, 8, 32, 0, 1);
    reject("label_overlap", format, format - 2);
    reject("label_read_denied", 0);
    reject("label_read_denied", UINT64_MAX);
    reject("label_write_denied", format, 0);
    require(!memory.writes, "invalid input attempted output");
    memory.writable = false;
    reject("label_write_denied", format);
    format = memory.put("fixture%d_%zuKB");
    memory.bytes.back() = 'x';
    reject("label_read_denied", format);
}
