#include "services/strings.hpp"

using namespace ps5;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8193> bytes{};
    bool writable{true};
    unsigned writes{};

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

void binding() {
    using services::strlcpy_binding;
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "SfQIZcqvvms#D#E";
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(strlcpy_binding(b, trap) && !strlcpy_binding(b, trap + 1), "strlcpy trap");
    b.deferred = true;
    require(!strlcpy_binding(b, trap), "deferred strlcpy");
    b.deferred = false;
    b.required.module = "libkernel.prx";
    require(!strlcpy_binding(b, trap), "wrong import module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!strlcpy_binding(b, trap), "wrong provider version");
    b.symbol = b.required.identifier = "6sJWiWSRuqk#D#E";
    b.selected->identity = b.required;
    require(!strlcpy_binding(b, trap), "accepted strncpy");
}
}

int main() {
    using services::guest_strlcpy;
    binding();
    Memory memory;
    // Place the terminator in the final readable byte. Leave padding dirty.
    for (size_t length : std::array<size_t, 5>{0, 31, 32, 47, 4095}) {
        memory.bytes.fill(0xa5);
        const auto src = memory.bytes.size() - length - 1;
        std::fill_n(memory.bytes.begin() + src, length, 0xfe);
        memory.bytes.back() = 0;
        const auto before = memory.bytes;
        for (size_t capacity : std::array<size_t, 5>{0, 1, 32, 48, 4096}) {
            memory.bytes = before;
            memory.writes = 0;
            auto expected = before;
            if (capacity) {
                const auto copied = std::min(length, capacity - 1);
                std::fill_n(expected.begin() + 1, copied, 0xfe);
                expected[1 + copied] = 0;
            }
            require(guest_strlcpy(memory, capacity ? 1 : 0, src, capacity) == length,
                    "strlcpy must return full length");
            require(memory.bytes == expected && memory.writes == unsigned(capacity != 0),
                    "wrong truncation, terminator or guard");
        }
    }

    memory.bytes.fill('x');
    memory.bytes[40] = 0;
    const auto before = memory.bytes;
    auto reject = [&](uint64_t dst, uint64_t src, uint64_t capacity, std::string_view reason) {
        try {
            guest_strlcpy(memory, dst, src, capacity);
        } catch (const std::runtime_error& error) {
            if (error.what() != reason) throw;
            require(memory.bytes == before, "failed strlcpy changed guest memory");
            return;
        }
        throw std::runtime_error("unexpected strlcpy success");
    };
    reject(1, 16, UINT64_MAX, "strlcpy_limit");
    reject(1, 0, 32, "strlcpy_read_denied");
    reject(1, UINT64_MAX, 32, "strlcpy_read_denied");
    reject(1, 8190, 2, "strlcpy_read_denied");
    reject(1, 41, 0, "strlcpy_unterminated");
    reject(1, 41, 32, "strlcpy_unterminated");
    reject(16, 16, 1, "strlcpy_overlap");
    reject(40, 16, 1, "strlcpy_overlap");
    reject(1, 16, 16, "strlcpy_overlap");
    reject(0, 16, 32, "strlcpy_write_denied");
    reject(8180, 16, 32, "strlcpy_write_denied");
    memory.writable = false;
    reject(64, 16, 32, "strlcpy_write_denied");
}
