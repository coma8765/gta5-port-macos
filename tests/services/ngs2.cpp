#include "services/ngs2.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("NGS2 query check failed");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 80> bytes{};
    bool writable{true};
    unsigned writes{};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected read");
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> source) override {
        ++writes;
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - source.size()) return cpu::CopyResult::overflow;
        if (address + source.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(source.begin(), source.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void binding_checks() {
    using namespace loader;
    constexpr uint64_t trap = 0x72000000;
    Binding b{};
    b.symbol = "pgFAiLR5qT4#B#A";
    b.type = 7;
    b.value = trap;
    b.decision = BindingDecision::bound;
    b.required = {"libSceNgs2.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
    b.selected = Provider{b.required, ProviderSource::runtime, trap};
    check(services::ngs2_query_binding(b, trap));
    check(!services::ngs2_query_binding(b, trap + 1));
    b.selected->identity.version = "257/2";
    check(!services::ngs2_query_binding(b, trap));
    b.selected->identity = b.required;
    b.required.module = "libSceAudioOut.prx";
    check(!services::ngs2_query_binding(b, trap));
}
}

int main() {
    binding_checks();
    Memory memory;
    memory.bytes.fill(0xa5);
    auto expected = memory.bytes;
    std::fill_n(expected.begin() + 8, 56, 0);
    expected[16] = 0x92;
    expected[18] = 1;
    for (unsigned i = 1; i <= 2; ++i) {
        check(services::Ngs2::query(memory, 0, 8) == 0);
        check(memory.writes == i && memory.bytes == expected);
    }
    auto rejects = [&](uint64_t option, uint64_t output, std::string_view reason) {
        memory.bytes.fill(0x5a);
        const auto before = memory.bytes;
        try {
            services::Ngs2::query(memory, option, output);
        } catch (const std::runtime_error& error) {
            check(error.what() == reason && memory.bytes == before);
            return;
        }
        throw std::runtime_error("missing NGS2 diagnostic");
    };
    rejects(1, 8, "unsupported_ngs2_options");
    rejects(0, 0, "ngs2_output_unwritable");
    check(memory.writes == 2);
    rejects(0, 25, "ngs2_output_unwritable");
    rejects(0, UINT64_MAX - 1, "ngs2_output_unwritable");
    memory.writable = false;
    rejects(0, 8, "ngs2_output_unwritable");
}
