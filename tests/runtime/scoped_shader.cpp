#include "scoped_image_store.hpp"
#include "scoped_shader_image.hpp"
#include "services/heap.hpp"
#include "services/protection.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_shader.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5;

namespace {
constexpr uint64_t page = 0x4000, slot = 0x700000, output = slot + 8, denied = slot + page;
constexpr uint64_t header_page = 0x40000000, header = header_page + page - 512;
constexpr uint64_t code = 0x123456780000, replacement = 0x234567890000;
constexpr uint64_t sentinel = 0x1122334455667788ULL;
using Image = std::array<uint8_t, 512>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void image_store_plan() {
    using runtime::live_profile::scoped_image_store_input;
    // Assemble a straight-line GFX1010 fixture from instruction fields.
    auto shift_add = [](uint32_t group, uint32_t local) {
        return group | ((128u + 3) << 9) | ((256u + local) << 18);
    };
    auto move = [](uint32_t dst, uint32_t src) {
        return (0x3fu << 25) | (dst << 17) | (1u << 9) | src;
    };
    std::array<uint32_t, 16> program{
        0xd7460000u | 4, shift_add(12, 0),
        0xf4000000u | (10u << 18) | (16u << 6) | (8u / 2), 125u << 25,
        0xd7460000u | 5, shift_add(13, 1), move(6, 14),
        0xbf8c0000u | 0xc07f, // wait for scalar loads
        move(0, 16), move(1, 17), move(2, 18), move(3, 19),
        0xf0000000u | (8u << 18) | (15u << 8) | (5u << 3), 4,
        0xbf810000u, 0xdecafbadU // inert allocation tail after S_ENDPGM
    };
    constexpr uint64_t address = 0x456789abc040ull;
    std::array<uint32_t, 12> user{};
    user[8] = uint32_t(address);
    user[9] = (16u << 16) | uint32_t(address >> 32);
    user[10] = 1;
    user[11] = (77u << 12) | 0xfac;
    const auto range = scoped_image_store_input(program, user);
    check(range && range->address == address && range->bytes == 16, "image store source range");
    for (size_t i = 0; i < 15; ++i) {
        check(!scoped_image_store_input(std::span(program).first(i), user), "truncated image shader");
        auto modified = program;
        modified[i] ^= 1u;
        check(!scoped_image_store_input(modified, user), "changed image instruction accepted");
    }
    auto expect_error = [&](std::span<const uint32_t> constants, std::string_view reason) {
        try {
            (void)scoped_image_store_input(program, constants);
        } catch (const gpu::Error& error) {
            check(reason == error.reason, "wrong image store planning error");
            return;
        }
        throw std::runtime_error("invalid image constants accepted");
    };
    expect_error(std::span(user).first(11), "missing_compute_user_data");
    user[9] ^= 1u << 16;
    expect_error(user, "unsupported_buffer_stride");
}

void rejects(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("unexpected scoped shader success");
}

template<class T>
T read(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void put(Image& bytes, size_t at, auto value) {
    check(at + sizeof(value) <= bytes.size(), "fixture field outside image");
    std::memcpy(bytes.data() + at, &value, sizeof(value));
}

// Invented pixel metadata using the field layout in AnyPS5 7251c7a8
// SceShaders.hpp. The program entry starts 256 bytes into opaque code.
Image fixture() {
    Image bytes{};
    put(bytes, 0, 0x34333231u);
    put(bytes, 4, 0x18u);
    put(bytes, 8, 88ull);       // user data at 96
    put(bytes, 24, 128ull);     // CX at 152
    put(bytes, 32, 136ull);     // SH at 168
    put(bytes, 40, 160ull);     // specials at 200
    put(bytes, 48, 200ull);     // input semantics at 248
    put(bytes, 64, 512u);
    put(bytes, 68, 0x704u);     // dword aligned, not 16-byte aligned
    put(bytes, 80, 2u);
    put(bytes, 88, uint16_t{48});
    bytes[90] = 1;
    bytes[91] = 2;
    bytes[92] = 4;
    put(bytes, 96, 160ull);     // direct offsets at 256
    put(bytes, 104, 156ull);    // first sharp array at 260
    put(bytes, 128, 136ull);    // fourth sharp array at 264
    put(bytes, 140, uint16_t{2});
    put(bytes, 142, uint16_t{2});
    put(bytes, 148, uint16_t{1});
    put(bytes, 152, 0x1b6u);
    put(bytes, 160, 0x1b3u);
    put(bytes, 168, 0xau);
    put(bytes, 176, 8u);
    put(bytes, 180, 1u);
    put(bytes, 184, 9u);
    put(bytes, 188, 0xcafe1200u);
    put(bytes, 192, 0xbu);
    put(bytes, 256, 0x00020001u);
    put(bytes, 260, 0x80040003u);
    bytes.back() = 0x5a;
    return bytes;
}

Image relocated(uint64_t base) {
    auto bytes = fixture();
    put(bytes, 8, header + 96);
    put(bytes, 16, base);
    put(bytes, 24, header + 152);
    put(bytes, 32, header + 168);
    put(bytes, 40, header + 200);
    put(bytes, 48, header + 248);
    put(bytes, 96, header + 256);
    put(bytes, 104, header + 260);
    put(bytes, 128, header + 264);
    put(bytes, 180, base == code ? 0x34567801u : 0x45678901u);
    put(bytes, 188, base == code ? 0xcafe1212u : 0xcafe1223u);
    return bytes;
}

void protected_compute_image(cpu::Engine& engine) {
    constexpr uint64_t bias = 0x10000000, offset = 2 * page, begin = bias + offset;
    constexpr uint64_t meta = begin + 40, program = begin + 2 * page - 256;
    constexpr uint64_t boundary = begin + 3 * page, outside = boundary + page;
    loader::Plan plan;
    auto& main = plan.modules.emplace_back();
    main.bias = bias;
    main.module.segments.push_back({0, offset, 3 * page, 3 * page, 6});
    main.module.segments.push_back({3 * page, offset + 3 * page, page, page, 4});
    services::ScopedMap mappings;
    services::Heap heap;
    services::ScopedShader shaders;
    auto owned = [&](uint64_t address, uint64_t length, bool is_code) {
        return runtime::live_profile::owns_shader_range(engine, mappings, heap, plan, address, length, is_code);
    };
    engine.map(begin, 5 * page, 6);
    Image bytes{};
    put(bytes, 0, 0x34333231u);
    put(bytes, 4, 0x18u);
    put(bytes, 32, 64ull); // SH registers at 96
    put(bytes, 64, 304u);
    put(bytes, 68, 512u);
    bytes[90] = 0; // compute
    bytes[92] = 2;
    put(bytes, 96, 0x20cu);
    put(bytes, 104, 0x20du);
    put(bytes, 108, 0x12340000u);
    engine.write(meta, bytes);
    engine.write(output, std::bit_cast<std::array<uint8_t, 8>>(sentinel));
    auto reject_code = [&](uint64_t address) {
        rejects("invalid_shader_mapping", [&] { shaders.create(engine.memory(), output, meta, address, owned); });
        check(!shaders.lookup(meta) && read<Image>(engine, meta) == bytes &&
              read<uint64_t>(engine, output) == sentinel, "invalid image code published");
    };

    // Code spans two image pages. CPU access alone, even on just the last
    // page, is insufficient. GPU visibility alone cannot establish ownership.
    check(owned(meta, 304, false) && !engine.gpu_readable(meta, 304) &&
          !owned(program, 512, true), "CPU-only shader image");
    reject_code(program);
    check(!services::protect_data(engine, begin, page, 0x12) &&
          !services::protect_data(engine, begin + page, page, 0x11), "image protection");
    check(owned(meta, 304, false) && engine.gpu_readable(program, 256) &&
          !engine.gpu_readable(program, 512), "partial image visibility");
    reject_code(program);
    check(!services::protect_data(engine, begin + 2 * page, 3 * page, 0x11), "code protection");
    check(engine.gpu_readable(program, 512) && !engine.gpu_writable(program, 512) &&
          engine.gpu_readable(outside, 512), "read-only GPU image");
    check(owned(boundary - 512, 512, true) && owned(boundary, 512, true) &&
          !owned(boundary, 304, false) && !owned(begin - 8, 304, false) &&
          !owned(boundary - 8, 304, false), "shader image segment limits");
    reject_code(boundary - 256); // contiguous GPU-readable segments, neither owns the full span
    reject_code(outside);
    check(!shaders.create(engine.memory(), output, meta, program, owned), "image compute creation");
    put(bytes, 16, program);
    put(bytes, 32, meta + 96);
    put(bytes, 100, uint32_t(program >> 8));
    const auto record = shaders.lookup(meta);
    check(record && record->header == meta && record->code == program && record->type == 0 &&
          read<uint64_t>(engine, output) == meta && read<Image>(engine, meta) == bytes &&
          !engine.began_execution(), "image compute relocation");
    const services::Shader::ProgramPair pair{0x20c, uint32_t(program >> 8), 0x20d, 0x12340000};
    const auto verified = shaders.verified_program(engine.memory(), pair, owned);
    check(verified && verified->record.header == meta && verified->record.code == program &&
          verified->record.type == 0 && verified->sizes.header == 304 && verified->sizes.code == 512,
          "compute shader program proof");
}
}

int main() try {
    image_store_plan();
    auto guest = cpu::unicorn();
    auto& memory = guest->memory();
    guest->map(slot, page, 6);
    guest->map(denied, page, 4);
    protected_compute_image(*guest);
    auto store = [&](uint64_t address, uint64_t value) {
        guest->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    services::ScopedMap mappings;
    auto map = [&](uint64_t address, uint64_t physical, uint64_t prot) {
        store(slot, address);
        const auto reserved = [&](uint64_t a, uint64_t n) { return a == address && n == page; };
        const auto allocated = [&](uint64_t p, uint64_t n) { return p == physical && n == page; };
        check(!mappings.map(*guest, {.rdi = slot, .rsi = page, .rdx = prot, .rcx = 0x10, .r8 = physical},
                            reserved, allocated), "shader fixture direct map");
    };
    map(header_page, 0, 2);
    map(code, page, 0x32);
    map(replacement, 2 * page, 0x32);
    constexpr auto readonly = header_page + page;
    map(readonly, 3 * page, 1);
    auto owned = [&](uint64_t address, uint64_t length, bool is_code) {
        return mappings.owns_virtual(address, length) && (!is_code || guest->gpu_readable(address, length));
    };
    services::ScopedShader shaders;
    auto create = [&](uint64_t dst, uint64_t base) {
        return shaders.create(memory, dst, header, base, owned);
    };
    store(denied, sentinel);
    auto negative = [&](const Image& bytes, std::string_view reason, uint64_t dst = output,
                        uint64_t base = code) {
        guest->write(header, bytes);
        store(output, sentinel);
        rejects(reason, [&] { create(dst, base); });
        check(!shaders.lookup(header) && read<Image>(*guest, header) == bytes &&
              read<uint64_t>(*guest, output) == sentinel && read<uint64_t>(*guest, denied) == sentinel,
              "failed creation changed shader or output");
    };
    negative(fixture(), "invalid_shader_mapping", header + 504);
    negative(fixture(), "invalid_shader_mapping", code + 256);
    negative(fixture(), "invalid_shader_mapping", output, code + page - 0x700);
    negative(fixture(), "invalid_shader_mapping", output, header_page);
    negative(fixture(), "invalid_shader_mapping", output, code + 4);
    guest->write(readonly, fixture());
    rejects("shader_header_unwritable", [&] { shaders.create(memory, output, readonly, code, owned); });
    check(!shaders.lookup(readonly) && read<Image>(*guest, readonly) == fixture() &&
          read<uint64_t>(*guest, output) == sentinel, "read-only shader published");
    auto bad = fixture();
    put(bad, 64, 520u);
    negative(bad, "invalid_shader_mapping");
    bad = fixture();
    put(bad, 68, 0x703u);
    negative(bad, "unsupported_shader_header");
    bad = fixture();
    bad[90] = 9;
    negative(bad, "unsupported_shader_type");
    bad = fixture();
    put(bad, 104, 408ull); // counted sharp array starts at the image end
    negative(bad, "invalid_shader_pointer");
    bad = fixture();
    put(bad, 128, 128ull); // fourth sharp aliases the direct offsets
    negative(bad, "overlapping_shader_sections");
    bad = fixture();
    put(bad, 48, 0ull);
    negative(bad, "invalid_shader_pointer");
    bad = fixture();
    put(bad, 184, 10u);
    negative(bad, "invalid_shader_program");
    bad = fixture();
    put(bad, 180, 8u);
    negative(bad, "invalid_shader_program");
    negative(fixture(), "shader_output_unwritable", denied);

    using Pair = services::Shader::ProgramPair;
    constexpr Pair original_pair{8, 0x34567801, 9, 0xcafe1212};
    constexpr Pair rebased_pair{8, 0x45678901, 9, 0xcafe1223};
    check(!shaders.verified_program(memory, original_pair, owned), "unregistered shader matched");
    auto verify = [&](uint64_t base) {
        const auto* record = shaders.lookup(header);
        check(record && record->header == header && record->code == base && record->type == 1 &&
              read<Image>(*guest, header) == relocated(base), "shader relocation or registration");
        const auto verified = shaders.verified_program(memory, base == code ? original_pair : rebased_pair, owned);
        check(verified && verified->record.header == header && verified->record.code == base &&
              verified->record.type == 1 && verified->sizes.header == 512 && verified->sizes.code == 0x704,
              "pixel program exact extents");
    };
    for (int i = 0; i < 2; ++i) {
        store(output, sentinel);
        check(!create(output, code) && read<uint64_t>(*guest, output) == header, "shader publish");
        verify(code);
    }
    store(output, sentinel);
    rejects("shader_output_unwritable", [&] { create(denied, replacement); });
    verify(code);
    check(read<uint64_t>(*guest, denied) == sentinel, "failed rebase overwrote output");
    check(!create(output, replacement) && read<uint64_t>(*guest, output) == header, "shader rebase");
    verify(replacement);
    check(!shaders.verified_program(memory, original_pair, owned), "old program after rebase");
    for (auto pair : {Pair{0x20c, rebased_pair[1], 0x20d, rebased_pair[3]},
                      Pair{8, rebased_pair[1], 10, rebased_pair[3]},
                      Pair{8, rebased_pair[1] - 1, 9, rebased_pair[3]},
                      Pair{8, rebased_pair[1], 9, rebased_pair[3] ^ 0x100}})
        check(!shaders.verified_program(memory, pair, owned), "incorrect program pair matched");
    for (bool deny_code : {false, true}) {
        auto truncated = [&](uint64_t address, uint64_t length, bool is_code) {
            return owned(address, length, is_code) &&
                   (is_code != deny_code || length < (is_code ? 0x704u : 512u));
        };
        check(!shaders.verified_program(memory, rebased_pair, truncated), "partial ownership accepted");
    }
    auto changed = relocated(replacement);
    changed.back() ^= 1;
    guest->write(header, changed);
    check(!shaders.verified_program(memory, rebased_pair, owned), "changed program header matched");
    store(output, sentinel);
    rejects("shader_changed", [&] { create(output, replacement); });
    check(read<Image>(*guest, header) == changed && read<uint64_t>(*guest, output) == sentinel,
          "stale shader accepted");
    guest->write(header, relocated(replacement));
    verify(replacement);
    services::ScopedShader independent;
    check(!independent.lookup(header), "shared shader registry");
    rejects("unsupported_shader_header", [&] { independent.create(memory, output, header, replacement, owned); });

    // A front stage does not require program registers or optional metadata.
    constexpr auto small = header_page + 0x1000;
    Image empty{};
    put(empty, 0, 0x34333231u);
    put(empty, 4, 0x18u);
    put(empty, 64, 96u);
    put(empty, 68, 0x704u);
    empty[90] = 4;
    empty[96] = 0xab;
    guest->write(small, empty);
    put(empty, 16, code);
    check(!shaders.create(memory, output, small, code, owned) && read<uint64_t>(*guest, output) == small &&
          read<Image>(*guest, small) == empty && !guest->began_execution(), "nullable front-stage shader");

    // An offset is signed and relative to its own field, even for nested arrays.
    constexpr auto reverse = small + 512;
    auto backwards = fixture();
    put(backwards, 8, 312ull); // user data at 320
    put(backwards, 320, int64_t{-64});
    put(backwards, 364, uint16_t{2});
    guest->write(reverse, backwards);
    check(!shaders.create(memory, output, reverse, code, owned) &&
          read<uint64_t>(*guest, reverse + 8) == reverse + 320 &&
          read<uint64_t>(*guest, reverse + 320) == reverse + 256 &&
          read<uint64_t>(*guest, output) == reverse && !guest->began_execution(),
          "backward shader metadata reference");
    constexpr auto duplicate = reverse + 512;
    guest->write(duplicate, fixture());
    check(!shaders.create(memory, output, duplicate, replacement, owned) &&
          !shaders.verified_program(memory, rebased_pair, owned) &&
          read<Image>(*guest, header) == relocated(replacement) && read<uint64_t>(*guest, output) == duplicate,
          "ambiguous shared program matched or mutated guest state");
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << error.what() << '\n';
    return 1;
}
