#include "services/ngs2.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("NGS2 check failed");
}

struct Memory : cpu::GuestMemory {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(80);
    uint64_t protected_address{};
    bool writable{true};
    unsigned writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > UINT64_MAX - out.size()) return cpu::CopyResult::overflow;
        if (address + out.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> source) override {
        ++writes;
        if (!writable || address == protected_address) return cpu::CopyResult::protected_access;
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
    check(!services::ngs2_create_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "koBbCMvOKWw#B#A";
    check(services::ngs2_create_binding(b, trap));
    check(!services::ngs2_query_binding(b, trap));
    b.required.module = "libSceAudioOut.prx";
    check(!services::ngs2_create_binding(b, trap));
}

void create_checks() {
    using services::Ngs2;
    constexpr uint64_t context = 8, output = 80, work = 101, info = 104;
    Memory mem;
    mem.bytes.assign(work + Ngs2::system_buffer_size + 1, 0xa5);
    auto put = [&](size_t address, uint64_t value) {
        std::memcpy(mem.bytes.data() + address, &value, 8);
    };
    auto word = [&](size_t address) {
        uint64_t value;
        std::memcpy(&value, mem.bytes.data() + address, 8);
        return value;
    };
    check(Ngs2::query(mem, 0, context) == 0);
    put(context + 56, 0x12345678);
    put(context, work);
    const auto original = mem.bytes;
    Ngs2 system;
    auto reject = [&](uint64_t options, uint64_t input, uint64_t out, std::string_view reason) {
        const auto before = mem.bytes;
        try {
            system.create(mem, options, input, out);
        } catch (const std::runtime_error& e) {
            check(e.what() == reason && before == mem.bytes);
            return;
        }
        throw std::runtime_error("missing create diagnostic");
    };
    reject(8, context, output, "unsupported_ngs2_options");
    reject(0, UINT64_MAX, output, "ngs2_context_unreadable");
    reject(0, context, 0, "ngs2_output_unwritable");
    reject(0, context, context + 60, "ngs2_buffer_overlap");
    reject(0, context, work - 1, "ngs2_buffer_overlap");
    put(context + 16, 1);
    reject(0, context, output, "unsupported_ngs2_context");
    put(context + 16, 0);
    put(context + 8, Ngs2::system_buffer_size - 1);
    reject(0, context, output, "invalid_ngs2_workspace");
    put(context + 8, Ngs2::system_buffer_size);
    put(context, UINT64_MAX - 7);
    reject(0, context, output, "invalid_ngs2_workspace");
    put(context, work + 2);
    reject(0, context, output, "ngs2_workspace_unreadable");
    put(context, work);
    mem.protected_address = work;
    reject(0, context, output, "ngs2_workspace_unwritable");
    mem.protected_address = output;
    reject(0, context, output, "ngs2_output_unwritable");
    check(!system.lookup(1) && mem.bytes == original);

    mem.protected_address = 0;
    check(system.create(mem, 0, context, output) == 0);
    check(word(output) == 1 && mem.bytes[output - 1] == 0xa5 && mem.bytes[output + 8] == 0xa5);
    const auto* owned = system.lookup(1);
    check(owned && owned->workspace == work && owned->size == 65682 && owned->user_data == 0x12345678);
    check(!system.lookup(2) && word(info + 16) == 1 && word(info + 24) == work);
    check(word(info + 128) == (uint64_t{256} << 32 | 48000));
    check(mem.bytes[info - 1] == 0xa5 && mem.bytes[info + 136 + 65536] == 0xa5);
    check(std::all_of(mem.bytes.begin() + info + 136, mem.bytes.begin() + info + 136 + 65536,
                      [](auto byte) { return byte == 0; }));
    reject(0, context, output, "ngs2_already_created");
    Ngs2 fresh;
    check(!fresh.lookup(1));
    mem.bytes = original;
    check(fresh.create(mem, 0, context, output) == 0 && fresh.lookup(1));
}
}

int main() {
    binding_checks();
    create_checks();
    Memory memory;
    std::ranges::fill(memory.bytes, 0xa5);
    auto expected = memory.bytes;
    std::fill_n(expected.begin() + 8, 56, 0);
    expected[16] = 0x92;
    expected[18] = 1;
    for (unsigned i = 1; i <= 2; ++i) {
        check(services::Ngs2::query(memory, 0, 8) == 0);
        check(memory.writes == i && memory.bytes == expected);
    }
    auto rejects = [&](uint64_t option, uint64_t output, std::string_view reason) {
        std::ranges::fill(memory.bytes, 0x5a);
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
