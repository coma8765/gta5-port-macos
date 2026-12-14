#include "services/shader.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
constexpr uint64_t header = 0x40000100, code = 0x123456780000, output = 0x700008;
using Image = std::array<uint8_t, 400>;

void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void put(Image& image, size_t offset, auto value) {
    std::memcpy(image.data() + offset, &value, sizeof(value));
}

// Invented pixel shader metadata. Code resides in an opaque GPU mapping.
Image fixture() {
    Image image{};
    put(image, 0, 0x34333231u);
    put(image, 4, 0x18u);
    put(image, 8, 88ull);     // user data @96
    put(image, 24, 128ull);   // CX @152
    put(image, 32, 128ull);   // SH @160
    put(image, 40, 144ull);   // specials @184
    put(image, 48, 184ull);   // inputs @232
    put(image, 56, 180ull);   // outputs @236
    put(image, 64, 376u);
    put(image, 68, 800u);
    put(image, 80, 1u);
    image[86] = 1;
    image[88] = 48;
    image[90] = 1;
    image[91] = 1;
    image[92] = 3;
    put(image, 96, 144ull);   // direct @240
    put(image, 104, 140ull);  // sharp @244
    put(image, 128, 248ull);  // empty, one past image
    image[140] = 2;
    image[142] = 1;
    put(image, 160, 0x2au);
    put(image, 168, 8u);
    put(image, 172, 1u);      // entry at code + 256
    put(image, 176, 9u);
    put(image, 180, 0xcafe0000u);
    image[375] = 0x7f;
    return image;
}

struct Memory final : cpu::GuestMemory {
    Image image = fixture();
    uint64_t slot = 0x5555;
    uint64_t denied{};
    bool readable = true;
    unsigned header_writes{};
    uint64_t base = header;
    size_t extent = 376;

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
        if (!readable || address < base || address - base > extent || bytes.size() > extent - (address - base))
            return cpu::CopyResult::protected_access;
        std::copy_n(image.begin() + (address - base), bytes.size(), bytes.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (address == denied) return cpu::CopyResult::protected_access;
        if (address == base && bytes.size() == extent) {
            std::copy(bytes.begin(), bytes.end(), image.begin());
            ++header_writes;
        } else if (address == output && bytes.size() == 8) {
            std::memcpy(&slot, bytes.data(), 8);
        } else return cpu::CopyResult::unmapped;
        return cpu::CopyResult::ok;
    }
};

bool mapped(uint64_t address, size_t count) {
    return (address == header && (count == 96 || count == 376)) || (address == code && count == 800);
}

void reject(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("accepted invalid shader");
}

void binding() {
    loader::Binding b;
    b.symbol = "f3dg2CSgRKY#B#C";
    b.type = 7;
    b.value = 0x4000;
    b.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, 0x4000};
    b.decision = loader::BindingDecision::bound;
    require(shader_binding(b, 0x4000) && !shader_binding(b, 0x4001), "shader binding");
    b.deferred = true;
    require(!shader_binding(b, 0x4000), "deferred binding");
    b.deferred = false;
    b.required.module = "libSceAgcDriver.prx";
    require(!shader_binding(b, 0x4000), "wrong shader module");
}

void success() {
    Memory m;
    Shader session;
    auto expected = m.image;
    put(expected, 8, header + 96);
    put(expected, 16, code);
    put(expected, 24, header + 152);
    put(expected, 32, header + 160);
    put(expected, 40, header + 184);
    put(expected, 48, header + 232);
    put(expected, 56, header + 236);
    put(expected, 96, header + 240);
    put(expected, 104, header + 244);
    put(expected, 128, header + 376);
    put(expected, 172, 0x34567801u);
    put(expected, 180, 0xcafe0012u);
    for (unsigned i = 0; i < 2; ++i) {
        m.slot = 0;
        require(session.create(m, output, header, code, mapped) == 0, "creation failed");
        require(m.image == expected && m.slot == header && m.header_writes == 1, "relocation");
    }
    const auto* info = session.lookup(header);
    require(info && info->type == 1 && info->header == header && info->code == code, "lookup");
    Shader other;
    require(!other.lookup(header), "session leak");
    reject("unsupported_shader_header", [&] { other.create(m, output, header, code, mapped); });
    ++m.image[m.extent - 1];
    reject("shader_changed", [&] { session.create(m, output, header, code, mapped); });
}

void verified_geometry() {
    Memory m;
    m.image[90] = 2;
    put(m.image, 168, 0xc8u);
    put(m.image, 176, 0xc9u);
    Shader session;
    require(!session.create(m, output, header, code, mapped), "geometry creation");
    const auto* record = session.verified(m, header);
    require(record && record->type == 2 && record == session.lookup(header), "geometry lookup");
    require(!Shader{}.verified(m, header) && !session.verified(m, header + 8), "untracked shader");
    for (auto offset : {16, 24, 32, 40, 64, 90, 91, 92, 152, 168, 184, 375}) {
        m.image[offset] ^= 1;
        require(!session.verified(m, header), "changed geometry metadata");
        m.image[offset] ^= 1;
    }
    --m.extent;
    require(!session.verified(m, header), "unreadable header tail");
    ++m.extent;
    require(session.verified(m, header) == record && m.header_writes == 1, "verification changed shader");
}

void compact_pixel() {
    Memory m;
    m.extent = 368;
    // Generated pixel header with no outputs, a program pair and an
    // empty final array pointing exactly one past the shorter image.
    m.image.fill(0);
    put(m.image, 0, 0x34333231u);
    put(m.image, 4, 0x18u);
    put(m.image, 8, 264ull);   // user data @272
    put(m.image, 24, 176ull);  // CX @200
    put(m.image, 32, 120ull);  // SH @152
    put(m.image, 40, 56ull);   // specials @96
    put(m.image, 48, 96ull);   // inputs @144
    put(m.image, 64, 368u);
    put(m.image, 68, 400u);
    put(m.image, 80, 2u);
    m.image[88] = 48;
    m.image[90] = 1;
    m.image[91] = 9;
    m.image[92] = 6;
    put(m.image, 152, 8u);
    put(m.image, 160, 9u);
    put(m.image, 272, 56ull);
    put(m.image, 304, 64ull);
    m.image[316] = 11;
    m.image[368] = 0xa5;
    auto compact = [](uint64_t address, size_t n) {
        return (address == header && (n == 96 || n == 368)) || (address == code && n == 400);
    };
    Shader session;
    auto invalid = [&](size_t offset, auto value, std::string_view reason) {
        Memory bad = m;
        put(bad.image, offset, value);
        reject(reason, [&] { session.create(bad, output, header, code, compact); });
        require(!bad.header_writes && !session.lookup(header), "compact shader partially created");
    };
    invalid(64, 376u, "unsupported_shader_header");
    invalid(68, 800u, "unsupported_shader_header");
    invalid(90, uint8_t{2}, "unsupported_shader_type");
    invalid(156, 2u, "invalid_shader_program"); // entry at +512
    invalid(304, 66ull, "invalid_shader_pointer");
    invalid(324, uint16_t{1}, "invalid_shader_pointer");

    const auto before = m.image;
    m.denied = output;
    reject("shader_output_unwritable", [&] { session.create(m, output, header, code, compact); });
    require(!session.lookup(header) && m.image == before && m.header_writes == 2, "compact rollback");
    m.denied = 0;
    auto expected = before;
    put(expected, 8, header + 272);
    put(expected, 16, code);
    put(expected, 24, header + 200);
    put(expected, 32, header + 152);
    put(expected, 40, header + 96);
    put(expected, 48, header + 144);
    put(expected, 156, uint32_t(code >> 8));
    put(expected, 164, uint32_t(code >> 40));
    put(expected, 272, header + 328);
    put(expected, 304, header + 368);
    for (int i = 0; i < 2; ++i) {
        require(!session.create(m, output, header, code, compact), "compact creation");
        require(m.slot == header && m.image == expected && m.header_writes == 3, "compact relocation");
    }
}

void copied_pixel() {
    for (unsigned length : {360, 368, 376, 384, 392}) {
        Memory m;
        m.extent = length;
        const unsigned bytes = length == 392 ? 65536 : 16;
        put(m.image, 64, length);
        put(m.image, 68, bytes);
        put(m.image, 128, uint64_t(length - 128)); // empty array at end
        put(m.image, 172, 0u);
        m.image[length] = 0x5a;
        auto regions = [&](uint64_t address, size_t n) {
            return (address == header && (n == 96 || n == length)) || (address == code && n == bytes);
        };
        Shader session;
        const Shader::Sizes copied{length, bytes};
        const auto original = m.image;
        reject("unsupported_shader_header", [&] { session.create(m, output, header, code, regions); });
        for (auto wrong : {Shader::Sizes{length, bytes + 16}, Shader::Sizes{length + 8, bytes},
                           Shader::Sizes{length, (1ull << 32) + bytes}})
            reject("unsupported_shader_header", [&] { session.create(m, output, header, code, regions, wrong); });
        m.image[90] = 2;
        reject("unsupported_shader_type", [&] { session.create(m, output, header, code, regions, copied); });
        m.image[90] = 1;
        m.denied = output;
        reject("shader_output_unwritable", [&] { session.create(m, output, header, code, regions, copied); });
        require(m.image == original && !session.lookup(header) && m.header_writes == 2, "copied pixel rollback");
        m.denied = 0;
        require(!session.create(m, output, header, code, regions, copied), "copied pixel creation");
        require(m.slot == header && m.image[length] == 0x5a && m.header_writes == 3, "copied pixel bounds");
        require(session.verified(m, header), "valid pixel header extent");
        ++m.image[length - 1];
        require(!session.verified(m, header), "changed pixel metadata");
        reject("shader_changed", [&] { session.create(m, output, header, code, regions, copied); });
    }
    for (auto bad : {Shader::Sizes{352, 16}, Shader::Sizes{364, 16}, Shader::Sizes{400, 16},
                     Shader::Sizes{376, 0}, Shader::Sizes{376, 17}, Shader::Sizes{376, 65552}}) {
        Memory m;
        put(m.image, 64, uint32_t(bad.header));
        put(m.image, 68, uint32_t(bad.code));
        Shader session;
        reject("unsupported_shader_header", [&] { session.create(m, output, header, code, mapped, bad); });
        require(!m.header_writes && !session.lookup(header), "unbounded pixel accepted");
    }
}

void embedded() {
    // Disjoint image sections can share a page, or either can cross a 64 KiB boundary.
    struct Layout {
        uint8_t type;
        uint32_t length, bytes, reg;
        uint64_t metadata, program;
    };
    for (auto [type, length, bytes, reg, h, c] : {
             Layout{0, 304, 160, 0x20c, header, header + 0x200},
             Layout{0, 328, 1232, 0x20c, 0x4000ff80, 0x40010100},
             Layout{2, 352, 640, 0xc8, header, 0x4000ff00},
             Layout{1, 344, 320, 8, 0x40000140, 0x40000000}}) {
        Memory m;
        m.base = h;
        m.extent = length;
        put(m.image, 64, length);
        put(m.image, 68, bytes);
        put(m.image, 90, type);
        put(m.image, 128, uint64_t(length - 128));
        put(m.image, 168, reg);
        put(m.image, 172, 0u);
        put(m.image, 176, reg + 1);
        m.image[length] = 0x5a;
        const Shader::Sizes sizes{length, bytes};
        auto regions = [&](uint64_t address, size_t n) {
            return (address == h && (n == 96 || n == length)) || (address == c && n == bytes);
        };
        Shader session;
        auto create = [&] { return session.create_embedded(m, output, h, c, sizes, type, regions); };
        auto corrupt = [&](size_t offset, auto value, std::string_view reason) {
            const auto original = m.image;
            put(m.image, offset, value);
            const auto changed = m.image;
            reject(reason, create);
            require(m.image == changed && !m.header_writes && m.slot == 0x5555 && !session.lookup(h),
                    "rejected embedded shader modified memory");
            m.image = original;
        };
        corrupt(64, length + 8, "unsupported_shader_header");
        corrupt(68, bytes + 16, "unsupported_shader_header");
        corrupt(90, uint8_t(type ^ 1), "unsupported_shader_type");
        corrupt(176, reg + 2, "invalid_shader_program");
        reject("unsupported_shader_header", [&] {
            session.create_embedded(m, output, h, c, sizes, uint8_t(type ^ 1), regions);
        });
        reject("invalid_shader_mapping", [&] {
            session.create_embedded(m, output, h, c, sizes, type,
                                    [&](uint64_t a, size_t n) { return a != c && regions(a, n); });
        });
        // The program would start inside the header, even with a permissive mapping.
        reject("invalid_shader_mapping", [&] {
            session.create_embedded(m, output, h, (h + 255) & ~uint64_t{255}, sizes, type,
                                    [](uint64_t, size_t) { return true; });
        });
        require(!m.header_writes && m.slot == 0x5555 && !session.lookup(h), "invalid embedded mapping published");
        const auto original = m.image;
        m.denied = output;
        reject("shader_output_unwritable", create);
        require(m.image == original && !session.lookup(h) && m.header_writes == 2, "embedded rollback");
        m.denied = 0;
        require(!create() && m.slot == h && m.image[length] == 0x5a && m.header_writes == 3, "embedded creation");
        const auto verified = session.verified_program(m, {reg, uint32_t(c >> 8), reg + 1, 0xcafe0000u});
        require(verified && verified->record.header == h && verified->record.code == c &&
                verified->record.type == type && verified->sizes.header == length && verified->sizes.code == bytes,
                "embedded relocation or extent");
    }
    for (auto bad : {Shader::Sizes{312, 160}, Shader::Sizes{304, 144}, Shader::Sizes{304, 161},
                     Shader::Sizes{304, 1248}, Shader::Sizes{304, (1ull << 32) + 160}}) {
        Memory m;
        Shader session;
        m.image[90] = 0;
        put(m.image, 64, uint32_t(bad.header));
        put(m.image, 68, uint32_t(bad.code));
        reject("unsupported_shader_header", [&] {
            session.create_embedded(m, output, header, code, bad, 0, [](uint64_t, size_t) { return true; });
        });
        require(!m.header_writes && m.slot == 0x5555 && !session.lookup(header), "invalid embedded extent published");
    }
}

void failures() {
    Shader session;
    auto invalid = [&](Memory m, std::string_view why) {
        const auto before = m.image;
        reject(why, [&] { session.create(m, output, header, code, mapped); });
        require(!session.lookup(header) && before == m.image && m.slot == 0x5555, "partial creation");
    };
    auto corrupt = [&](size_t offset, auto value, std::string_view reason) {
        Memory m;
        put(m.image, offset, value);
        invalid(m, reason);
    };
    for (size_t offset : {0, 4, 16, 64, 68}) corrupt(offset, 1u, "unsupported_shader_header");
    corrupt(8, UINT64_MAX, "invalid_shader_pointer");
    corrupt(32, 0ull, "invalid_shader_pointer");
    corrupt(48, 112ull, "overlapping_shader_sections");
    corrupt(80, UINT32_MAX, "invalid_shader_pointer");
    corrupt(104, 272ull, "invalid_shader_pointer");
    corrupt(90, uint8_t{4}, "unsupported_shader_type");
    corrupt(92, uint8_t{2}, "invalid_shader_program");
    corrupt(168, 1u, "invalid_shader_program");
    corrupt(172, 4u, "invalid_shader_program");
    corrupt(176, 10u, "invalid_shader_program");
    Memory m;
    m.readable = false;
    invalid(m, "shader_header_unreadable");
    m.readable = true;
    m.denied = header;
    invalid(m, "shader_header_unwritable");
    m.denied = output;
    invalid(m, "shader_output_unwritable");
    m.denied = 0;
    auto bad = [&](uint64_t out, uint64_t h, uint64_t c) {
        reject("invalid_shader_mapping", [&] {
            session.create(m, out, h, c, [](uint64_t, size_t) { return true; });
        });
    };
    bad(header, header, code);
    bad(code, header, code);
    bad(0, header, code);
    bad(output, UINT64_MAX - 7, code);
    bad(output, header, header + 0x400);
    bad(output, header, code + 1);
    bad(output, header, code + 0xff00);
    m.base = 0x4000ff80;
    bad(output, m.base, code);
    m.base = header;
    reject("invalid_shader_mapping", [&] {
        session.create(m, output, header, code, [](uint64_t a, size_t) { return a == header; });
    });
    require(m.header_writes == 0 && !session.lookup(header), "invalid mapping reached publication");
}
}

int main() {
    binding();
    success();
    verified_geometry();
    compact_pixel();
    copied_pixel();
    embedded();
    failures();
}
