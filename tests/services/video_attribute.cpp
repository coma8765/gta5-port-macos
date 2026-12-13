#include "services/video_attribute.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 96> bytes{};
    uint64_t writable{96};
    unsigned writes{};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected attribute read");
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> input) override {
        ++writes;
        if (address > bytes.size() || input.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        if (address + input.size() > writable) return cpu::CopyResult::protected_access;
        std::copy(input.begin(), input.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "PjS5uASwcV8#A#B";
    b.type = 7;
    b.value = trap;
    b.required = {"libSceVideoOut.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(video_attribute_binding(b, trap), "setter rejected");
    require(!video_attribute_binding(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!video_attribute_binding(b, trap), "deferred setter");
    b.deferred = false;
    b.required.module = b.selected->identity.module = "libSceAgc.prx";
    require(!video_attribute_binding(b, trap), "wrong module");
    b.required.module = b.selected->identity.module = "libSceVideoOut.prx";
    b.symbol = b.required.identifier = b.selected->identity.identifier = "rKBUtgRrtbk#A#B";
    require(!video_attribute_binding(b, trap), "accepted registration");
}

struct Args {
    uint64_t output{8}, format{0x8000000022000000ULL};
    uint32_t tiling{}, width{3840}, height{2160};
    uint64_t option{};
    uint32_t dcc{};
    uint64_t clear{};

    void apply(Memory& memory) const {
        video_attribute(memory, output, format, tiling, width, height, option, dcc, clear);
    }
};
}

int main() {
    binding();
    Memory memory;
    for (auto sentinel : std::array<uint8_t, 2>{0xa5, 0x5a}) {
        memory.bytes.fill(sentinel);
        auto expected = memory.bytes;
        std::fill_n(expected.begin() + 8, 80, 0);
        expected[8 + 13] = 0x0f;
        expected[8 + 16] = 0x70;
        expected[8 + 17] = 0x08;
        expected[8 + 35] = 0x22;
        expected[8 + 39] = 0x80;
        Args{}.apply(memory);
        require(memory.bytes == expected, "attribute layout or guard bytes");
    }
    require(memory.writes == 2, "expected one checked write per setter");

    memory.bytes.fill(0xcc);
    const auto before = memory.bytes;
    auto reject = [&](Args args, std::string_view reason) {
        try {
            args.apply(memory);
        } catch (const std::runtime_error& e) {
            require(reason == e.what() && memory.bytes == before, "wrong error or partial write");
            return;
        }
        throw std::runtime_error("invalid attribute accepted");
    };
    for (Args bad : {Args{.format = 0x8000000000000000ULL}, Args{.tiling = 1},
                     Args{.width = 1920}, Args{.height = 1080}, Args{.option = 1ULL << 32},
                     Args{.dcc = 1}, Args{.clear = 1ULL << 63}})
        reject(bad, "unsupported_video_attribute");
    require(memory.writes == 2, "invalid configuration reached guest memory");
    for (auto address : std::array<uint64_t, 4>{0, 9, 24, UINT64_MAX - 7})
        reject({.output = address}, "video_attribute_unwritable");
    memory.writable = 87;
    reject({}, "video_attribute_unwritable");
}
