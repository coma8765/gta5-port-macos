#include "scoped_image_store.hpp"
#include "checkpoint/archive.hpp"
#include "scoped_texel.hpp"
#include "scoped_extra_inputs.hpp"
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


using ps5::runtime::live_profile::encode_scoped_texel;
using ps5::runtime::live_profile::encode_volume;

void texel_tests() {
    using Words = std::array<uint32_t, 8>;
    using Bytes = std::array<uint8_t, 8>;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("texel_test_failed");
    };
    const Words base{0x123400, (56u << 20) | 1, 0, 0xd1b00f2e, 0, 0x700000, 0, 0};
    auto d = base;
    auto t = encode_scoped_texel(d, {0x3f800000, 0x3f000000, 0, 0x40000000});
    check(t.address == 0x10012340000ull && t.size == 4 && t.data == Bytes{0,128,255,255});
    d[3] = 0x90000fac;
    t = encode_scoped_texel(d, {0xff800000,0x7fc00000,0x7f800000,0x3e800000});
    check(t.data == Bytes{0,0,255,64});
    d[1] = 20u << 20;
    d[3] = 0xd1b00204;
    t = encode_scoped_texel(d, {0x01234567,1,2,3});
    check(t.size == 4 && t.data == Bytes{0x67,0x45,0x23,0x01});
    d[1] = 60u << 20;
    d[3] = 0xa1b00fac;
    t = encode_scoped_texel(d, {0,1,255,256});
    check(t.size == 4 && t.data == Bytes{0,1,255,255});
    d[1] = 71u << 20;
    t = encode_scoped_texel(d, {0x3f801fff,0x80000000,0x33800000,0x7f7fffff});
    check(t.size == 8 && t.data == Bytes{0,0x3c,0,0x80,1,0,0xff,0x7b});
    t = encode_scoped_texel(d, {0x7f800001,0xff800000,0x33000000,0xbf800000});
    check(t.data == Bytes{1,0x7c,0,0xfc,0,0,0,0xbc});
    auto rejects = [&](std::span<const uint32_t> words) {
        try { (void)encode_scoped_texel(words, {}); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    rejects(std::span(base).first(7));
    for (unsigned i = 0; i < 8; ++i) {
        constexpr Words changes{1,1u << 30,1u << 14,1u << 12,1,1u << 4,1u << 21,1};
        d = base;
        d[i] |= changes[i];
        rejects(d);
    }
    for (auto bits : {0x10000000u,0x00100000u,0x02000000u,1u}) {
        d = base;
        d[3] ^= bits;
        rejects(d);
    }
    d = base;
    d[1] = 60u << 20;
    rejects(d);
    d[1] = 55u << 20;
    rejects(d);
    d[1] = 56u << 20;
    d[0] = 0;
    rejects(d);

    d = {0x123400, 5u << 20, 0, 0xd1800204, 0, 0x700000, 0, 0};
    t = encode_scoped_texel(d, {512,1,2,3});
    check(t.size == 1 && t.data == Bytes{255} && t.address == 0x12340000);
    for (auto mask : {1u,0x00100000u,0x40000000u}) {
        auto bad = d;
        bad[3] ^= mask;
        rejects(bad);
    }
    ++d[0];
    rejects(d);

    std::array<uint32_t,16> user{0x123400,60u << 20,0,0xa1b00fac,0,0x700000,0,0,
                                0x40000,0x10000,4,0x5004,0x60000,0x100000,3,0x4dfac};
    std::array<uint32_t,12> cb{4,4,4,0xdeadcafe,0,0,0,0,1,1,1,0};
    std::vector<uint8_t> dense{1,2,3,4};
    const auto one = encode_volume(user, cb, dense);
    check(one.rows.size() == 1 && one.rows[0].address == one.address &&
          one.rows[0].data == dense && one.footprint == 65536);
    user[1] |= 3u << 30;
    user[2] = 3 | (15 << 14);
    user[3] = 0xa0000fac;
    user[4] = 15;
    user[10] = 16384;
    cb = {64,4,1024,0,0,0,0,0,16,16,16,0};
    dense.resize(16384);
    for (std::size_t i = 0; i < dense.size(); ++i) dense[i] = uint8_t(i ^ (i >> 6));
    const auto vol = encode_volume(user, cb, dense);
    check(vol.rows.size() == 256 && vol.row_pitch == 256 &&
          vol.slice_pitch == 4096 && vol.footprint == 65536);
    for (std::size_t i = 0; i < vol.rows.size(); ++i) {
        check(vol.rows[i].address == 0x12340000 + i * 256 && vol.rows[i].data.size() == 64);
        for (std::size_t j = 0; j < 64; ++j) check(vol.rows[i].data[j] == dense[i * 64 + j]);
    }
    auto refused = [&](const auto& u, const auto& c, std::span<const uint8_t> bytes) {
        try { (void)encode_volume(u,c,bytes); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    refused(user, cb, std::span(dense).first(16383));
    for (auto idx : {0,1,2,4,5,6,8,9,10}) {
        auto bad = cb;
        bad[idx] ^= 1;
        refused(user, bad, dense);
    }
    for (auto idx : {1,2,3,4,5,6,7,9,11,13,14,15}) {
        auto bad = user;
        bad[idx] ^= idx == 1 ? 1u << 30 : idx == 9 || idx == 13 ? 1u << 16 : 1u;
        refused(bad, cb, dense);
    }
    user[8] = 0x12340000;
    refused(user, cb, dense);
}

void extra_input_plans() {
    using namespace ps5::runtime::live_profile;
    using W = uint32_t;
    using K = ScopedExtraKernel;
    // Generate GFX1010 instructions by field. The synthetic V# below is
    // deliberately outside the 32-bit address space and varies by stage.
    const auto coord = [](W s, W shift, W v) {
        return s | ((128 + shift) << 9) | ((256 + v) << 18);
    };
    const auto scalar = [](W n, W dst, W base) {
        return (0x3du << 26) | ((8 + n) << 18) | (dst << 6) | (base / 2);
    };
    const auto mov = [](W dst, W src) { return (63u << 25) | (dst << 17) | (1u << 9) | src; };
    constexpr W shl = 0xd746u << 16, null = 125u << 25, vcc = 106, wait = 0xbf8cc07fu;
    constexpr W end = 0xbf810000u, store = 0xf0000000u | (8u << 18);
    const std::array<W, 9> buffer{
        shl, coord(8, 6, 0), scalar(0, vcc, 4), null, wait, mov(1, vcc),
        0xe0000000u | (4u << 18) | (1u << 13), (128u << 24) | (1u << 8), end};
    const std::array<W, 12> image{
        shl, coord(12, 3, 0), scalar(0, vcc, 8), null, wait, mov(3, vcc),
        shl | 1, coord(13, 3, 1), mov(2, 14), store | (1u << 8) | (5u << 3), 3u << 8, end};
    const auto pair = [](W op, W dst, W a, W b) { return op | (dst << 16) | (b << 8) | a; };
    const auto add = [](W dst, W a, W b) { return (37u << 25) | (dst << 17) | (b << 9) | a; };
    const auto mul = [](W a, W b) { return a | ((256 + b) << 9) | (128u << 18); };
    const auto indexed = [](W i) { return (128u << 24) | (2u << 16) | (i << 8) | i; };
    constexpr W mask = 0x87800000u, load = 0xe0000000u | (1u << 13);
    const std::array<W, 52> volume{
        0xbfa00000u | 3, shl | 1, coord(17, 3, 1), shl | 3, coord(16, 3, 0),
        scalar(2, 20, 12), null | 32, wait, pair(0xbf000000u, 10, 18, 22),
        0x7d880000u | (1 << 9) | 21, 0x7d880000u | (3 << 9) | 249, 0x06869000u | 20,
        pair(0x85800000u, 20, 126, 128), pair(mask, vcc, vcc, 20), pair(mask, vcc, 16, vcc),
        pair(0xbe800000u, vcc, vcc, 36), 0xbf880000u | 34, scalar(1, vcc, 12), null, wait,
        0xd5690000u, mul(vcc, 1), 0xd5690000u | 2, mul(vcc + 1, 3),
        scalar(0, vcc, 12), null | 8, wait, pair(0x93000000u, vcc, vcc, 18),
        scalar(2, 20, 12), null | 16, wait, add(4, 20, 3),
        0xd76d0000u, vcc | (258u << 9) | (256u << 18), add(5, 21, 1),
        add(6, 249, 22), 0x86860600u | 18, add(1, 129, 0), add(2, 130, 0), add(3, 131, 0),
        load, indexed(0), load, indexed(1), load, indexed(2), load, indexed(3),
        0xbf8c3f70u, store | (15u << 8) | (2u << 3), 4, end};
    auto verify = [](auto kernel, K kind, size_t first, W count, size_t offset, size_t width) {
        std::array<W, 16> user{};
        const uint64_t address = 0x123480001000ull + first * 1024;
        user[first] = W(address);
        user[first + 1] = (16u << 16) | W(address >> 32);
        user[first + 2] = count;
        user[first + 3] = (77u << 12) | 0xfac;
        const auto range = scoped_extra_input(kernel, user);
        check(decode_scoped_extra(kernel) == kind && range &&
              range->address == address + offset && range->bytes == width, "extra compute input");
        for (size_t i = 0; i < kernel.size(); ++i) {
            check(!scoped_extra_input(std::span(kernel).first(i), user), "truncated compute kernel");
            kernel[i] ^= 1;
            check(!scoped_extra_input(kernel, user), "mutated compute kernel");
            kernel[i] ^= 1;
        }
        auto expect = [&](size_t length, std::string_view why) {
            try { (void)scoped_extra_input(kernel, std::span(user).first(length)); }
            catch (const gpu::Error& e) {
                check(why == e.reason, "wrong extra compute failure");
                return;
            }
            throw std::runtime_error("invalid extra compute input accepted");
        };
        expect(first + 3, "missing_compute_user_data");
        user[first + 2] = count - 1;
        expect(user.size(), "buffer_bounds");
    };
    verify(buffer, K::buffer_x, 4, 1, 0, 4);
    verify(image, K::image_x, 8, 1, 0, 4);
    verify(volume, K::volume, 12, 3, 32, 16);
    const std::array<W, 4> input{0x1000, 0x10001, 96, 0x5004};
    const std::array<W, 3> stride{12, 4, 24}, extent{3, 2, 4};
    const auto data = scoped_volume_bytes(input, stride, extent);
    check(data.address == 0x100001000ull && data.bytes == 96, "volume bytes");
    for (auto invalid : {std::array<W, 3>{3, 2, 5}, {3, 2, 0}, {4, 2, 1}, {3, 2, UINT32_MAX}}) {
        bool rejected = false;
        try { (void)scoped_volume_bytes(input, stride, invalid); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected, "invalid volume accepted");
    }
    auto cleared = volume;
    for (auto index : {21, 23}) cleared[index] &= ~(511u << 18);
    verify(cleared, K::volume, 12, 3, 32, 16);
    cleared[21] |= 1u << 18;
    check(decode_scoped_extra(cleared) == K::unknown, "unexpected multiply SRC2");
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

void registry_limits(cpu::Engine& engine) {
    auto& memory = engine.memory();
    constexpr uint64_t start = 0x20000000, length = 4u << 20;
    constexpr uint64_t program = 0x30000000, span = 16u << 20;
    engine.map(start, length, 6);
    engine.map(program, span, 6);
    auto owned = [=](uint64_t addr, uint64_t bytes, bool) {
        return (addr >= start && addr + bytes <= start + length) ||
               (addr >= program && addr + bytes <= program + span);
    };
    for (bool extended : {false,true}) {
        services::ScopedShader registry(extended);
        for (unsigned i=0; i<4097; ++i) {
            const auto at = start + i*sizeof(Image);
            engine.write(at, fixture());
            auto create = [&] { registry.create(memory, output, at, program + i*2048, owned); };
            if (i == 4096 && !extended) rejects("shader_registration_limit", create);
            else create();
        }
        check(bool(registry.lookup(start + 4096*sizeof(Image))) == extended, "shader registration limit");
        if (!extended) continue;

        char path[] = "scoped-shader-XXXXXX";
        const int fd = mkstemp(path);
        check(fd >= 0, "checkpoint path");
        close(fd);
        check(unlink(path)==0, "reserve checkpoint path");
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        checkpoint::Archive{}.save(path, {}, [&](auto& ar) { ar(registry); });
        services::ScopedShader restored(true), ordinary;
        rejects("checkpoint_shader_limit", [&] {
            checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(ordinary); });
        });
        checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(restored); });
        constexpr services::Shader::ProgramPair pair{8, (program >> 8)+1, 9, 0xcafe1200};
        check(restored.verified_program(memory,pair,owned).has_value(), "restored program index");
        const auto spare = start + length - sizeof(Image);
        engine.write(spare, fixture());
        auto create = [&](uint64_t addr, uint64_t base) {
            return restored.create(memory, addr, spare, base, owned);
        };
        const auto free_code = program + span - page;
        rejects("invalid_shader_mapping", [&] { create(program+0x700, free_code); });
        rejects("invalid_shader_mapping", [&] { create(start+512, free_code); });
        rejects("invalid_shader_mapping", [&] { create(output, start+256); });
        // Intervals can start before another code range and partially overlap it.
        // Endpoints of the old allocation remain protected after a failed rebase.
        check(!create(output,program+256), "shared overlapping shader code");
        rejects("shader_output_unwritable", [&] { create(denied, free_code); });
        rejects("invalid_shader_mapping", [&] { create(program+0x7f8, free_code); });
        check(!create(output, free_code), "shader rebase failed");
        check(!create(program+0x7f8, free_code), "stale rebased endpoint");
        check(!create(output, program) && !restored.verified_program(memory,pair,owned),
              "ambiguous restored program index");
        check(!create(output, free_code) && restored.verified_program(memory,pair,owned),
              "shared code lost after rebase");
    }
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
    texel_tests();
    extra_input_plans();
    image_store_plan();
    auto guest = cpu::unicorn();
    auto& memory = guest->memory();
    guest->map(slot, page, 6);
    guest->map(denied, page, 4);
    registry_limits(*guest);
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
