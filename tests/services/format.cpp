#include "services/format.hpp"

using namespace ps5;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4608> bytes{};
    bool writable{true};
    unsigned writes{};

    void put(size_t offset, std::string_view text) {
        std::copy(text.begin(), text.end(), bytes.begin() + offset);
        bytes.at(offset + text.size()) = 0;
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

void binding() {
    using services::snprintf_binding;
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "eLdDw6l0-bU#D#E";
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(snprintf_binding(b, trap) && !snprintf_binding(b, trap + 1), "snprintf trap");
    b.deferred = true;
    require(!snprintf_binding(b, trap), "deferred snprintf");
    b.deferred = false;
    b.required.module = "other.prx";
    require(!snprintf_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!snprintf_binding(b, trap), "wrong version");
    b.symbol = b.required.identifier = "SfQIZcqvvms#D#E";
    b.selected->identity = b.required;
    require(!snprintf_binding(b, trap) && !services::swprintf_binding(b, trap), "wrong NID");
    b.symbol = b.required.identifier = "nJz16JE1txM#D#E";
    b.selected->identity = b.required;
    require(services::swprintf_binding(b, trap) && !services::swprintf_binding(b, trap + 1) &&
            !snprintf_binding(b, trap), "swprintf trap");
}
}

int main() {
    binding();
    Memory memory;
    memory.bytes.fill(0xa5);
    constexpr size_t dst = 16, fmt = 96, first = 192, second = 320;
    auto check = [&](std::string_view format, std::string_view a, std::string_view b, std::string_view result) {
        memory.put(fmt, format);
        memory.put(first, a);
        memory.put(second, b);
        for (size_t size : std::array<size_t, 5>{0, 1, 4, 16, 64}) {
            std::fill_n(memory.bytes.begin() + dst, 64, 0xa5);
            auto expected = memory.bytes;
            if (size) {
                const auto copied = std::min(size - 1, result.size());
                std::copy_n(result.begin(), copied, expected.begin() + dst);
                expected[dst + copied] = 0;
            }
            memory.writes = 0;
            require(services::guest_snprintf(memory, size ? dst : 0, size, fmt, first, second, 0xff00) ==
                    result.size(), "snprintf full length");
            require(memory.bytes == expected && memory.writes == unsigned(size != 0), "snprintf bytes");
        }
    };
    check("%s/%s", "", "file", "/file");
    check("%s%s", "", "", "");
    check("path %s/%s!", "mount", "%n", "path mount/%n!");
    check("%s%s", std::string(90, 'x'), "end", std::string(90, 'x') + "end");

    auto reject = [&](std::string_view reason, uint64_t out = 16, uint64_t size = 64,
                      uint64_t a = 192, uint64_t b = 320, uint64_t rax = 0) {
        const auto before = memory.bytes;
        try {
            services::guest_snprintf(memory, out, size, fmt, a, b, rax);
        } catch (const std::runtime_error& error) {
            if (reason != error.what()) throw;
            require(before == memory.bytes, "guest data changed on rejection");
            return;
        }
        throw std::runtime_error("accepted unsupported snprintf");
    };
    for (auto pattern : {"", "%s", "%s%s%", "%s%s%s", "%n%s", "%s%%s", "%3s%s", "%s%s\n", "%s%s\xff"}) {
        memory.put(fmt, pattern);
        reject("unsupported_snprintf_format");
    }
    std::fill_n(memory.bytes.begin() + fmt, 64, 'x');
    reject("snprintf_unterminated");
    memory.put(fmt, "%s/%s");
    reject("snprintf_limit", dst, UINT64_MAX);
    reject("unsupported_snprintf_arguments", dst, 64, first, second, 1);
    reject("snprintf_read_denied", dst, 64, 0);
    reject("snprintf_read_denied", dst, 1, first, UINT64_MAX);
    reject("snprintf_unterminated", dst, 0, first, 512);
    reject("snprintf_overlap", fmt);
    reject("snprintf_overlap", first);
    reject("snprintf_overlap", second);
    reject("snprintf_write_denied", 0);
    reject("snprintf_write_denied", 4607);
    memory.writable = false;
    reject("snprintf_write_denied");
}
