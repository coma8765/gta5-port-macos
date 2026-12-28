#include "runtime/agc_draw_inputs.hpp"
#include "runtime/agc_attachment_capture.hpp"
#include "runtime/agc_dynamic_capture.hpp"
#include "runtime/agc_first_draw_inputs.hpp"
#include "runtime/agc_fragment_storage.hpp"
#include "runtime/bounded.hpp"
#include "runtime/session.hpp"
#ifdef PS5_SOURCE_SMEM_COLLECTOR
#include "runtime/smem_contract.hpp"
#include "runtime/smem_overlap.hpp"
#include <chrono>
#include <semaphore>
#include <thread>
#endif
#include "gpu/primitive_views.hpp"
#include "../gpu/alpha_fixture.hpp"
#include "../gpu/batch_shaders.hpp"
#include "../gpu/streamed_viewports.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x180000;
constexpr uint64_t stack = 0x190000;
constexpr uint64_t command_bytes = 32 * page;
constexpr uint64_t input_bytes = 8 * page;
constexpr uint64_t cx_table = services::DirectMemory::base + 0x40000;
constexpr uint64_t sh_table = services::DirectMemory::base + 0x41000;
constexpr uint64_t uc_table = services::DirectMemory::base + 0x42000;
constexpr uint64_t vertex_header = 0x300000;
constexpr uint64_t vertex_code = 0x400000;
constexpr uint64_t pixel_header = 0x500000;
constexpr uint64_t pixel_code = 0x600000;
constexpr uint64_t shader_slot = 0x700000;
constexpr uint64_t fill_header = 0x800000;
constexpr uint64_t fill_code = 0x900000;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

void put_bytes(cpu::Engine& engine, uint64_t address, std::span<const uint8_t> bytes) {
    engine.write(address, bytes);
}

struct Fixture {
    std::unique_ptr<cpu::Engine> backend = cpu::unicorn();
    cpu::Engine& engine = *backend;
    services::DirectMemory direct;
    services::Shader shaders;
    DynamicAgcState state;
    gpu::SubmissionCapture capture;
    uint64_t base{};
    uint64_t input_base{};
    uint64_t descriptor{}, vertex_data{}, selectors{}, viewport{}, dimensions{};
    uint64_t sample{}, target{}, parameters{}, phase{};
    std::vector<uint32_t> pre;

    explicit Fixture(bool modulated = false, bool visible_scalars = true,
                     uint64_t phase_location = 0x6010, bool descriptor_load = false,
                     bool fragment_storage = false) {
        engine.map(dcb, page, 6);
        engine.map(stack, page, 6);
        put(engine, stack + 0x100, uint64_t{});
        put(engine, stack + 0x108, uint64_t{});
        put(engine, stack + 0x200, std::array<uint8_t, 32>{'v','e','r','t','e','x'});
        direct.allocate(engine.memory(), command_bytes, page, 12, stack + 0x100);
        std::array<uint8_t, 8> physical_bytes{};
        require(engine.memory().read(stack + 0x100, physical_bytes) == cpu::CopyResult::ok,
                "allocation output unreadable");
        direct.map_named(engine.memory(), stack + 0x108, command_bytes, 0x32, 0,
                         std::bit_cast<uint64_t>(physical_bytes), page, stack + 0x200,
                         [&](uint64_t address, auto data) { engine.map(address, data.size(), 6); });
        base = services::DirectMemory::base;
        engine.protect_data(base, command_bytes, 6);
        put(engine, stack + 0x300, uint64_t{});
        put(engine, stack + 0x308, uint64_t{});
        put(engine, stack + 0x400, std::array<uint8_t, 32>{'i','n','p','u','t'});
        direct.allocate(engine.memory(), input_bytes, page, 12, stack + 0x300);
        std::array<uint8_t, 8> input_physical{};
        require(engine.memory().read(stack + 0x300, input_physical) == cpu::CopyResult::ok,
                "input allocation output unreadable");
        direct.map_named(engine.memory(), stack + 0x308, input_bytes, 0x32, 0,
                         std::bit_cast<uint64_t>(input_physical), page, stack + 0x400,
                         [&](uint64_t address, auto data) { engine.map(address, data.size(), 6); });
        input_base = services::DirectMemory::base + command_bytes;
        put(engine, stack + 0x500, uint64_t{});
        put(engine, stack + 0x508, uint64_t{});
        put(engine, stack + 0x600, std::array<uint8_t, 32>{'o','u','t','p','u','t'});
        constexpr uint64_t output_bytes = 2 * 512 * 1024;
        direct.allocate(engine.memory(), output_bytes, page, 12, stack + 0x500);
        std::array<uint8_t, 8> output_physical{};
        require(engine.memory().read(stack + 0x500, output_physical) == cpu::CopyResult::ok,
                "output allocation output unreadable");
        direct.map_named(engine.memory(), stack + 0x508, output_bytes, 0x32, 0,
                         std::bit_cast<uint64_t>(output_physical), page, stack + 0x600,
                         [&](uint64_t address, auto data) { engine.map(address, data.size(), 6); });
        const auto output_base = input_base + input_bytes;
        engine.protect_data(output_base, output_bytes, 6);
        descriptor = base + 0x10000;
        vertex_data = input_base + 0x1000;
        selectors = input_base + 0x2000;
        viewport = input_base + 0x2100;
        dimensions = input_base + 0x2200;
        sample = output_base;
        target = output_base + 0x80000;
        parameters = input_base + 0x5000;
        phase = input_base + phase_location;
        engine.protect_data(input_base, visible_scalars ? input_bytes : page, 6);
        for (auto address : {vertex_header, vertex_code, pixel_header, pixel_code}) {
            engine.map(address, page, 6);
            engine.protect_data(address, page, 6);
        }
        if (modulated) {
            for (auto address : {fill_header, fill_code}) {
                engine.map(address, page, 6);
                engine.protect_data(address, page, 6);
            }
        }
        engine.map(shader_slot, page, 6);

        try {
            register_shader(vertex_header, vertex_code, 0xc8, 2, 376, batch_shaders::vertex,
                            800);
        } catch (const std::exception& error) { throw std::runtime_error(std::string("vertex registration failed: ") + error.what()); }
        try {
            if (modulated)
                register_shader(pixel_header, pixel_code, 8, 1, 368, batch_shaders::modulation, 400);
            else
                register_shader(pixel_header, pixel_code, 8, 1, 368, batch_shaders::alpha_composite, 400);
        if (modulated)
            register_shader(fill_header, fill_code, 0x20c, 0, 304, batch_shaders::fill, 240);
        } catch (const std::exception& error) { throw std::runtime_error(std::string("pixel registration failed: ") + error.what()); }

        const std::array<gpu::Word, 8> vdesc{
            gpu::Word(vertex_data), gpu::Word(vertex_data >> 32) | 0x00200000, 32, 0x0004dfac,
            gpu::Word(vertex_data + 16), gpu::Word((vertex_data + 16) >> 32) | 0x00200000,
            32, 0x00038fac};
        put(engine, descriptor, vdesc);
        put(engine, selectors, std::array<gpu::Word, 2>{0, 1});
        put(engine, viewport, std::array<gpu::Word, 2>{gpu::Word(std::bit_cast<uint32_t>(1920.0f)),
                                                       gpu::Word(std::bit_cast<uint32_t>(1080.0f))});
        put(engine, dimensions, std::array<gpu::Word, 2>{1920, 1080});
        if (modulated) {
            put(engine, parameters, std::array<gpu::Word, 2>{gpu::Word(std::bit_cast<uint32_t>(0.125f)),
                                                               gpu::Word(std::bit_cast<uint32_t>(1.0f))});
            put(engine, phase, std::array<gpu::Word, 1>{gpu::Word(std::bit_cast<uint32_t>(0.0f))});
        }
        std::array<uint8_t, 32 * 8> vertices{};
        for (size_t i = 0; i < vertices.size(); ++i) vertices[i] = uint8_t(i);
        put_bytes(engine, vertex_data, vertices);

        const gpu::Word primitive_lo = gpu::Word(vertex_code >> 8);
        const gpu::Word primitive_hi = gpu::Word(vertex_code >> 40);
        const gpu::Word pixel_lo = gpu::Word(pixel_code >> 8);
        const gpu::Word pixel_hi = gpu::Word(pixel_code >> 40);
        if (modulated)
            put(engine, cx_table, std::array<gpu::Word, 50>{
                0x318, gpu::Word(target >> 8), 0x390, gpu::Word(target >> 40),
                0x3b0, (319u << 14) | 179u, 0x31b, 0, 0x31c, 0x8028,
                0x31d, 0, 0x31e, 0x48, 0x3b8, 0x4dc6c000, 0x080, 0,
                0x10f, gpu::Word(std::bit_cast<uint32_t>(160.0f)),
                0x110, gpu::Word(std::bit_cast<uint32_t>(160.0f)),
                0x111, gpu::Word(std::bit_cast<uint32_t>(-90.0f)),
                0x112, gpu::Word(std::bit_cast<uint32_t>(90.0f)),
                0x113, gpu::Word(std::bit_cast<uint32_t>(1.0f)), 0x114, 0,
                0x094, 0, 0x095, (180u << 16) | 320u,
                0x08e, 15, 0x08f, 15, 0x1e0, 0x21010101,
                0x191, 1, 0x192, 1, 0x1b6, 1, 0x094, 0x80000000,
                0x080, 0});
        else
            put(engine, cx_table, std::array<gpu::Word, 8>{0x191, 1, 0x1b6, 1,
                                                           0x094, 0x80000000, 0x080, 0});
        put(engine, sh_table, std::array<gpu::Word, 8>{
            0xc8, primitive_lo, 0xc9, primitive_hi,
            8, pixel_lo, 9, pixel_hi});
        if (modulated)
            put(engine, uc_table, std::array<gpu::Word, 4>{0x242, 4, 0x24a, 0});
        else
            put(engine, uc_table, std::array<gpu::Word, 2>{0x24a, 2});

        pre = {
            0xc0001200, 0,
            0xc004105c, 1, 0, 1, 0, 0,
            0xc0039f00, gpu::Word(cx_table), gpu::Word(cx_table >> 32), 0x80000000,
            modulated ? 25u : 4u,
            0xc0036300, gpu::Word(sh_table), gpu::Word(sh_table >> 32), 0x80000000, 4,
            0xc0036400, gpu::Word(uc_table), gpu::Word(uc_table >> 32), 0x80000000,
            modulated ? 2u : 1u,
            0xc0027600, 0x08, pixel_lo, pixel_hi,
            0xc0027600, 0xc8, primitive_lo, primitive_hi,
            0xc0027600, 0x94, gpu::Word(descriptor), gpu::Word(descriptor >> 32),
            0xc0027600, 0x96, gpu::Word(selectors), gpu::Word(selectors >> 32),
            0xc0087600, 0x8c,
            gpu::Word(viewport), gpu::Word(viewport >> 32) | 0x00100000, 1, 0x0004dfac,
            gpu::Word(dimensions), gpu::Word(dimensions >> 32) | 0x00100000, 1, 0x0004dfac,
        };
        if (modulated) {
            const gpu::Word sample_lo = gpu::Word(sample >> 8);
            const gpu::Word sample_hi = gpu::Word(sample >> 40);
            const gpu::Word fill_lo = gpu::Word(fill_code >> 8);
            const gpu::Word fill_hi = gpu::Word(fill_code >> 40);
            pre.insert(pre.end(), {
                0xc0037600, 0x207, 64, 1, 1,
                0xc0027600, 0x20c, fill_lo, fill_hi,
                0xc0027600, 0x212, 0x402c0041, 0x90,
                0xc0087600, 0x240, gpu::Word(target), gpu::Word(target >> 32) | 0x00100000,
                24576, 0x0004bfac, 0xff102030, 0xff102030, 0xff102030, 0xff102030,
                0xc0031500, 24576, 1, 1, 0x61});
            pre.insert(pre.end(), {
                0xc0037600, 0x207, 64, 1, 1,
                0xc0027600, 0x20c, fill_lo, fill_hi,
                0xc0027600, 0x212, 0x402c0041, 0x90,
                0xc0087600, 0x240, gpu::Word(sample), gpu::Word(sample >> 32) | 0x00100000,
                24576, 0x0004bfac, 0xff203040, 0xff203040, 0xff203040, 0xff203040,
                0xc0031500, 24576, 1, 1, 0x61,
                0xc0087600, 0x0c, sample_lo, sample_hi | 0xc3800000,
                (179u << 14) | (319u >> 2), 0x91b00fac, 0, 0x700000, 0, 0,
                0xc0047600, 0x14, 0x92, 0xfff000, 0x05000000, 0,
                0xc0047600, 0x18, gpu::Word((phase - 0x570)), gpu::Word((phase - 0x570) >> 32) | 0x00100000, 91, 0x0004dfac,
                0xc0047600, 0x1c, gpu::Word(parameters), gpu::Word(parameters >> 32) | 0x00100000, 1, 0x0004dfac});
            if (fragment_storage) pre.insert(pre.end(), {0xc0017600, 0x0b, 20u << 1});
            if (descriptor_load) {
                const auto address = base + 0x10100;
                put(engine, address, std::array<gpu::Word, 4>{1, 2, 3, 4});
                pre.insert(pre.end(), {0xc0017600, 0x0b, 22u << 1,
                                       0xc0027600, 0x20, gpu::Word(address), gpu::Word(address >> 32)});
                // Test program: s_load_dwordx4 s[8:11], s[20:21], 0; s_endpgm.
                put(engine, pixel_code, std::array<gpu::Word, 3>{
                    (0x3du << 26) | (2u << 18) | (8u << 6) | 10u, 125u << 25, 0xbf810000u});
            }
            gpu::SubmissionCapture acquire_capture;
            acquire_capture.commands = {base, pre};
            streamed_viewports::acquire(acquire_capture);
            pre = std::move(acquire_capture.commands.words);
        }
        put(engine, dcb, std::array<uint64_t, 7>{base, base + command_bytes, base + 8 * 4,
                                                 base + 0x10000, 0, 0, 0});
        put_bytes(engine, base, {reinterpret_cast<const uint8_t*>(pre.data()), 8 * sizeof(gpu::Word)});
        state.activate_capture(engine, dcb);
        put_bytes(engine, base + 8 * sizeof(gpu::Word),
                  {reinterpret_cast<const uint8_t*>(pre.data() + 8),
                   (pre.size() - 8) * sizeof(gpu::Word)});
        put(engine, dcb + 16, base + pre.size() * sizeof(gpu::Word));
        const auto packet = [&](size_t word) { return base + word * sizeof(gpu::Word); };
            try { state.adopt(indirect::cx, packet(8), dcb, cx_table,
                              modulated ? 25u : 4u, modulated ? 25u : 4u); }
        catch (const std::exception& error) { throw std::runtime_error(std::string("cx adopt: ") + error.what()); }
        try { state.adopt(indirect::sh, packet(13), dcb, sh_table, 4, 4); }
        catch (const std::exception& error) { throw std::runtime_error(std::string("sh adopt: ") + error.what()); }
            try { state.adopt(indirect::uc, packet(18), dcb, uc_table,
                              modulated ? 2u : 1u, modulated ? 2u : 1u); }
        catch (const std::exception& error) { throw std::runtime_error(std::string("uc adopt: ") + error.what()); }
        const auto draw_cursor = base + pre.size() * sizeof(gpu::Word);
        try {
            require(state.draw(engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000}) == draw_cursor,
                    "dynamic draw emission failed");
            state.commit_draw(engine, dcb, draw_cursor, 6);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string("draw commit: ") + error.what());
        }

        capture.origin = gpu::Origin::live;
        capture.queue_id = 1;
        capture.sequence = 1;
        capture.submit_pc = base;
        std::array<uint64_t, 4> descriptor_words{};
        require(engine.memory().read(dcb, {reinterpret_cast<uint8_t*>(descriptor_words.data()), 32}) ==
                    cpu::CopyResult::ok, "descriptor readback failed");
        std::vector<gpu::Word> words((descriptor_words[2] - descriptor_words[0]) / 4);
        require(engine.memory().read(base, {reinterpret_cast<uint8_t*>(words.data()), words.size() * 4}) ==
                    cpu::CopyResult::ok, "command readback failed");
        capture.commands = {base, std::move(words)};
    }

    template<size_t N>
    void register_shader(uint64_t header, uint64_t code, gpu::Word reg, gpu::Word stage, gpu::Word header_size,
                         const gpu::Word (&program)[N], size_t code_bytes) {
        std::array<uint8_t, 376> image{};
        auto put_image = [&](size_t offset, auto value) { std::memcpy(image.data() + offset, &value, sizeof(value)); };
        put_image(0, 0x34333231u); put_image(4, 0x18u); put_image(8, uint64_t{88});
        put_image(32, uint64_t{120}); put_image(64, header_size); put_image(68, uint32_t(code_bytes));
        image[90] = uint8_t(stage); image[92] = 2;
        put_image(152, services::Shader::ProgramPair{reg, 0, reg + 1, 0});
        engine.write(header, image);
        std::vector<gpu::Word> code_image(code_bytes / 4);
        std::copy_n(program, N, code_image.begin());
        engine.write(code, std::span(reinterpret_cast<const uint8_t*>(code_image.data()), code_bytes));
        if (stage == 0) {
            shaders.create_embedded(engine.memory(), shader_slot, header, code,
                                    {header_size, code_bytes}, uint8_t(stage),
                                    [&](uint64_t address, size_t size) { return engine.gpu_readable(address, size); });
        } else {
            shaders.create(engine.memory(), shader_slot, header, code,
                           [&](uint64_t address, size_t size) { return engine.gpu_readable(address, size); });
        }
    }
};

void fill_output_validation() {
    Fixture fixture;
    constexpr uint64_t bytes = 8 * 1024 * 1024;
    put(fixture.engine, stack + 0x500, uint64_t{});
    put(fixture.engine, stack + 0x508, uint64_t{});
    put(fixture.engine, stack + 0x600, std::array<uint8_t, 32>{'f','i','l','l'});
    fixture.direct.allocate(fixture.engine.memory(), bytes, page, 12, stack + 0x500);
    std::array<uint8_t, 8> physical{};
    require(fixture.engine.memory().read(stack + 0x500, physical) == cpu::CopyResult::ok,
            "fill allocation output unreadable");
    fixture.direct.map_named(fixture.engine.memory(), stack + 0x508, bytes, 0x32, 0,
                             std::bit_cast<uint64_t>(physical), page, stack + 0x600,
                             [&](uint64_t address, auto data) { fixture.engine.map(address, data.size(), 6); });
    std::array<uint8_t, 8> virtual_address{};
    require(fixture.engine.memory().read(stack + 0x508, virtual_address) == cpu::CopyResult::ok,
            "fill mapping output unreadable");
    const auto output = std::bit_cast<uint64_t>(virtual_address);
    fixture.engine.protect_data(output, bytes, 6);
    const gpu::BufferExtent extent{output, 16, gpu::Word(bytes / 16), bytes};
    validate_dynamic_fill_output(fixture.direct, fixture.engine, fixture.base,
                                 fixture.base + command_bytes, extent, 0);

    put(fixture.engine, stack + 0xa00, std::array<uint8_t, 32>{'a','d','j'});
    put(fixture.engine, stack + 0x900, uint64_t{});
    put(fixture.engine, stack + 0x908, uint64_t{});
    fixture.direct.allocate(fixture.engine.memory(), page, page, 12, stack + 0x900);
    require(fixture.engine.memory().read(stack + 0x900, physical) == cpu::CopyResult::ok,
            "adjacent allocation output unreadable");
    fixture.direct.map_named(fixture.engine.memory(), stack + 0x908, page, 0x32, 0,
                             std::bit_cast<uint64_t>(physical), page, stack + 0xa00,
                             [&](uint64_t address, auto data) { fixture.engine.map(address, data.size(), 6); });
    require(fixture.engine.memory().read(stack + 0x908, virtual_address) == cpu::CopyResult::ok,
            "adjacent mapping output unreadable");
    const auto adjacent = output + bytes - 8;
    fixture.engine.protect_data(output + bytes, page, 6);
    require(fixture.engine.gpu_readable(adjacent, 16), "adjacent GPU mapping is not readable");

    auto rejects = [&](const gpu::BufferExtent& bad, const char* reason) {
        try {
            validate_dynamic_fill_output(fixture.direct, fixture.engine, fixture.base,
                                         fixture.base + command_bytes, bad, 0);
        } catch (const gpu::Error& error) {
            require(std::string_view(error.reason) == reason, "wrong fill output reason");
            return;
        }
        throw std::runtime_error("invalid fill output accepted");
    };
    rejects({adjacent, 16, 1, 16}, "unowned_fill_output");
    rejects({output + bytes + page, 16, 1, 16}, "unowned_fill_output");

    put(fixture.engine, stack + 0xb00, std::array<uint8_t, 32>{'v','i','s'});
    put(fixture.engine, stack + 0x980, uint64_t{});
    put(fixture.engine, stack + 0x988, uint64_t{});
    fixture.direct.allocate(fixture.engine.memory(), page, page, 12, stack + 0x980);
    require(fixture.engine.memory().read(stack + 0x980, physical) == cpu::CopyResult::ok,
            "visibility allocation output unreadable");
    fixture.direct.map_named(fixture.engine.memory(), stack + 0x988, page, 0x32, 0,
                             std::bit_cast<uint64_t>(physical), page, stack + 0xb00,
                             [&](uint64_t address, auto data) { fixture.engine.map(address, data.size(), 6); });
    require(fixture.engine.memory().read(stack + 0x988, virtual_address) == cpu::CopyResult::ok,
            "visibility mapping output unreadable");
    const auto not_visible = std::bit_cast<uint64_t>(virtual_address);
    require(fixture.direct.gpu_contains(not_visible, 16), "visibility allocation not GPU-owned");
    require(!fixture.engine.gpu_readable(not_visible, 16), "unprotected mapping is GPU-readable");
    rejects({not_visible, 16, 1, 16}, "fill_output_not_visible");
    put(fixture.engine, stack + 0x700, uint64_t{});
    put(fixture.engine, stack + 0x708, uint64_t{});
    put(fixture.engine, stack + 0x800, std::array<uint8_t, 32>{'c','p','u'});
    fixture.direct.allocate(fixture.engine.memory(), page, page, 12, stack + 0x700, true);
    require(fixture.engine.memory().read(stack + 0x700, physical) == cpu::CopyResult::ok,
            "CPU-only allocation output unreadable");
    fixture.direct.map_named(fixture.engine.memory(), stack + 0x708, page, 2, 0,
                             std::bit_cast<uint64_t>(physical), page, stack + 0x800,
                             [&](uint64_t address, auto data) { fixture.engine.map(address, data.size(), 4); }, true);
    require(fixture.engine.memory().read(stack + 0x708, virtual_address) == cpu::CopyResult::ok,
            "CPU-only mapping output unreadable");
    rejects({std::bit_cast<uint64_t>(virtual_address), 16, 1, 16}, "unowned_fill_output");
    rejects({fixture.base + 0x20000, 16, 1, 16}, "fill_output_dcb_alias");
}

void test_fill_output_aliases_discovered_vertex_range() {
    Fixture f;
    constexpr uint64_t header = 0x800000;
    constexpr uint64_t code = 0x900000;
    f.engine.map(header, page, 6);
    f.engine.map(code, page, 6);
    f.engine.protect_data(header, page, 6);
    f.engine.protect_data(code, page, 6);
    try {
        f.register_shader(header, code, 0x20c, 0, 304, batch_shaders::fill, 240);
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("fill registration failed: ") + error.what());
    }
    auto snapshot = [&](uint64_t address, size_t size) {
        std::vector<uint8_t> bytes(size);
        require(f.engine.memory().read(address, bytes) == cpu::CopyResult::ok,
                "fill snapshot read failed");
        return gpu::Resource{address, std::move(bytes)};
    };
    f.capture.resources.push_back(snapshot(header, 304));
    f.capture.resources.push_back(snapshot(code, 240));

    const auto fill_address = f.vertex_data + 64;
    const std::vector<gpu::Word> fill{
        0xc0037600, 0x207, 64, 1, 1,
        0xc0027600, 0x20c, gpu::Word(code >> 8), gpu::Word(code >> 40),
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, gpu::Word(fill_address), gpu::Word(fill_address >> 32) | 0x100000,
        64, 0x4bfac, 1, 1, 1, 1, 0xc0031500, 64, 1, 1, 0x61};
    const auto old_words = f.capture.commands.words;
    f.capture.commands.words.insert(f.capture.commands.words.end(), fill.begin(), fill.end());
    put_bytes(f.engine, f.base + old_words.size() * sizeof(gpu::Word),
              {reinterpret_cast<const uint8_t*>(fill.data()), fill.size() * sizeof(gpu::Word)});
    const auto new_up = f.base + f.capture.commands.words.size() * sizeof(gpu::Word);
    put(f.engine, dcb + 16, new_up);
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "fill alias authority capture failed");
    const auto before = f.capture;
    try {
        (void)capture_agc_geometry_inputs(f.engine, f.direct, f.capture, authority.top, authority);
    } catch (const gpu::Error& error) {
        require(std::string_view(error.reason) == "fill_resource_alias",
                "wrong discovered vertex alias reason");
        require(f.capture == before, "discovered vertex alias mutated capture");
        return;
    }
    throw std::runtime_error("fill output alias of discovered vertex data was accepted");
}

bool same_authority(const DynamicVertexAuthority& lhs, const DynamicVertexAuthority& rhs) {
    return lhs.dcb == rhs.dcb && lhs.generation == rhs.generation && lhs.bottom == rhs.bottom &&
           lhs.top == rhs.top && lhs.up == rhs.up && lhs.down == rhs.down;
}

void test_positive() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    require(std::ranges::none_of(f.capture.resources, [&](const auto& r) { return r.address == f.descriptor; }),
            "descriptor unexpectedly present before input capture");
    const auto staged = capture_agc_draw_inputs(f.engine, f.direct, f.capture, authority.top,
                                                gpu::FramePolicy::generic, &authority);
    const auto descriptor_snapshot = std::ranges::find(staged.resources, f.descriptor, &gpu::Resource::address);
    const auto vertex_snapshot = std::ranges::find(staged.resources, f.vertex_data + 2 * 32,
                                                   &gpu::Resource::address);
    require(descriptor_snapshot != staged.resources.end() && descriptor_snapshot->bytes.size() == 32,
            "live descriptor was not staged");
    require(vertex_snapshot != staged.resources.end() && vertex_snapshot->bytes.size() == 6 * 32,
            "selected vertex bytes were not staged");
    std::array<uint8_t, 32> expected_descriptor{};
    require(f.engine.memory().read(f.descriptor, expected_descriptor) == cpu::CopyResult::ok,
            "descriptor comparison read failed");
    require(std::ranges::equal(descriptor_snapshot->bytes, expected_descriptor),
            "descriptor snapshot mismatch");
    std::array<uint8_t, 6 * 32> expected_vertex{};
    for (size_t i = 0; i < expected_vertex.size(); ++i)
        expected_vertex[i] = uint8_t(i + 2 * 32);
    require(std::ranges::equal(vertex_snapshot->bytes, expected_vertex),
            "selected vertex bytes mismatch");
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& resource : staged.resources) snapshots.push_back({resource.address, resource.bytes});
    auto frame = gpu::CommandReducer{}.reduce_frame({staged.commands.words, snapshots}, staged.commands.address,
                                                     gpu::FramePolicy::generic);
    const auto& draw = std::get<gpu::CommandEvent>(frame.events.back());
    const gpu::PrimitiveViews views(draw, snapshots, gpu::FramePolicy::generic);
    const auto vertices = views.checked_vertices();
    require(vertices.address == f.vertex_data + 2 * 32 && vertices.records == 6 && vertices.bytes.size() == 192,
            "staged generic vertex view mismatch");
}

void test_rejects_stale_or_unowned_inputs_without_mutation() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    const auto before = f.capture;
    const auto saved_authority = authority;
    auto rejects = [&](auto&& operation, const char* reason, const char* message) {
        try {
            operation();
        } catch (const gpu::Error& error) {
            if (std::string_view(error.reason) != reason)
                throw std::runtime_error(std::string(message) + ": got " + error.reason);
            require(f.capture == before, message);
            require(same_authority(authority, saved_authority), message);
            return;
        }
        throw std::runtime_error(message);
    };

    put(f.engine, dcb + 16, authority.up + 4);
    rejects([&] { (void)capture_agc_draw_inputs(f.engine, f.direct, f.capture, authority.top,
                                               gpu::FramePolicy::generic, &authority); },
            "unverified_dcb",
            "in-range DCB cursor mutation was accepted");
    put(f.engine, dcb + 16, authority.up);

    auto gap = f.capture;
    const auto gap_address = f.base + 0x100;
    require(authority.up <= gap_address && gap_address + 32 <= authority.down,
            "gap fixture address is not inside inactive DCB gap");
    gap.commands.words[33] = gpu::Word(gap_address);
    const auto gap_before = gap;
    rejects([&] { (void)capture_agc_draw_inputs(f.engine, f.direct, gap, authority.top,
                                               gpu::FramePolicy::generic, &authority); },
            "unowned_vertex_descriptors",
            "descriptor in inactive DCB gap was accepted");
    require(gap == gap_before, "gap rejection mutated candidate capture");

    const auto descriptor_bytes = [&] {
        std::array<uint8_t, 32> bytes{};
        require(f.engine.memory().read(f.descriptor, bytes) == cpu::CopyResult::ok,
                "descriptor backup failed");
        return bytes;
    }();
    const std::array<gpu::Word, 8> unowned{
        0xdead0000, 0x0020dead, 32, 0x0004dfac,
        0xdead0010, 0x0020dead, 32, 0x00038fac};
    put(f.engine, f.descriptor, unowned);
    rejects([&] { (void)capture_agc_draw_inputs(f.engine, f.direct, f.capture, authority.top,
                                               gpu::FramePolicy::generic, &authority); },
            "unowned_vertex_data",
            "unowned selected vertex data was accepted");
    put_bytes(f.engine, f.descriptor, descriptor_bytes);
}

void test_geometry_survives_unknown_fragment_profile() {
    Fixture f;
    // Preserve the known registered prefetch, but make the next instruction
    // an unknown generated word in the same paused Engine snapshot.
    put(f.engine, pixel_code + sizeof(gpu::Word), gpu::Word{0xdeadbeef});
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    for (const auto address : {f.selectors, f.viewport, f.dimensions})
        require(std::ranges::none_of(f.capture.resources,
                                     [&](const auto& resource) { return resource.address == address; }),
                "primitive input unexpectedly present before geometry capture");
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture, authority.top, authority);
    require(!geometry.primitive_failure, "positive geometry reported arithmetic failure");
    const auto descriptor = std::ranges::find(geometry.capture.resources, f.descriptor, &gpu::Resource::address);
    const auto vertices = std::ranges::find(geometry.capture.resources, f.vertex_data + 2 * 32,
                                             &gpu::Resource::address);
    require(descriptor != geometry.capture.resources.end() && descriptor->bytes.size() == 32,
            "geometry capture omitted live descriptor");
    require(vertices != geometry.capture.resources.end() && vertices->bytes.size() == 6 * 32,
            "geometry capture omitted selected vertices");
    const auto selector = std::ranges::find(geometry.capture.resources, f.selectors, &gpu::Resource::address);
    const auto viewport = std::ranges::find(geometry.capture.resources, f.viewport, &gpu::Resource::address);
    const auto dimensions = std::ranges::find(geometry.capture.resources, f.dimensions, &gpu::Resource::address);
    require(selector != geometry.capture.resources.end() && selector->bytes.size() == 8,
            "geometry capture omitted selectors");
    require(viewport != geometry.capture.resources.end() && viewport->bytes.size() == 8,
            "geometry capture omitted viewport");
    require(dimensions != geometry.capture.resources.end() && dimensions->bytes.size() == 8,
            "geometry capture omitted dimensions");
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& resource : geometry.capture.resources) snapshots.push_back({resource.address, resource.bytes});
    const auto frame = gpu::CommandReducer{}.reduce_frame(
        {geometry.capture.commands.words, snapshots}, geometry.capture.commands.address, gpu::FramePolicy::generic);
    const auto draw = std::ranges::find_if(frame.events, [](const auto& event) {
        const auto* command = std::get_if<gpu::CommandEvent>(&event);
        return command && command->kind == gpu::CommandKind::draw;
    });
    require(draw != frame.events.end(), "geometry frame lost draw event");
    const gpu::PrimitiveViews views(std::get<gpu::CommandEvent>(*draw), snapshots, gpu::FramePolicy::generic);
    const auto checked = views.checked_vertices();
    require(checked.address == f.vertex_data + 2 * 32 && checked.bytes.size() == 6 * 32,
            "geometry checked vertices mismatch");
    const auto view_size = views.viewport();
    require(view_size[0] == 1920.0f && view_size[1] == 1080.0f,
            "geometry viewport mismatch");
    const auto dimensions_value = views.dimensions();
    require(dimensions_value == std::array<int32_t, 2>{1920, 1080},
            "geometry dimensions mismatch");

    const auto scalar_before = geometry.capture;
    auto scalar_candidate = geometry.capture;
    bool rejected = false;
    try {
        (void)capture_agc_draw_inputs(f.engine, f.direct, scalar_candidate, authority.top,
                                      gpu::FramePolicy::generic, &authority);
    } catch (const gpu::Error& error) {
        rejected = true;
        if (std::string_view(error.reason) != "unsupported_fragment_profile")
            throw std::runtime_error(std::string("unknown fragment profile produced: ") + error.reason);
    }
    require(rejected, "unknown fragment profile was accepted as scalar enrichment");
    require(scalar_candidate == scalar_before, "scalar failure mutated geometry capture");

    const auto before = geometry.capture;
    auto bad_capture = geometry.capture;
    auto bad_authority = authority;
    bad_authority.down = bad_authority.up;
    bool authority_rejected = false;
    try {
        (void)capture_agc_geometry_inputs(f.engine, f.direct, bad_capture, authority.top, bad_authority);
    } catch (const gpu::Error& error) {
        authority_rejected = true;
        require(std::string_view(error.reason) == "unverified_dcb",
                "geometry authority failure produced the wrong reason");
    }
    require(authority_rejected, "invalid geometry authority was accepted");
    require(bad_capture == before, "geometry authority failure mutated candidate capture");
}

void test_geometry_retains_arithmetic_failure() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    put(f.engine, f.dimensions, std::array<gpu::Word, 2>{0, 0});
    const auto result = capture_agc_geometry_inputs(f.engine, f.direct, f.capture, authority.top, authority);
    require(result.primitive_failure.has_value(), "zero dimensions did not report arithmetic failure");
    require(std::string_view(result.primitive_failure->reason) == "invalid_primitive_dimensions",
            "wrong retained arithmetic failure reason");
    require(result.primitive_failure->draw_offset != 0 && result.primitive_failure->address == f.dimensions,
            "retained arithmetic failure context mismatch");
    const auto dimensions = std::ranges::find(result.capture.resources, f.dimensions,
                                               &gpu::Resource::address);
    require(dimensions != result.capture.resources.end() && dimensions->bytes == std::vector<uint8_t>(8),
            "retained dimensions bytes missing");
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& resource : result.capture.resources)
        snapshots.push_back({resource.address, resource.bytes});
    const auto frame = gpu::CommandReducer{}.reduce_frame(
        {result.capture.commands.words, snapshots}, result.capture.commands.address,
        gpu::FramePolicy::generic);
    const auto draw = std::ranges::find_if(frame.events, [](const auto& event) {
        const auto* command = std::get_if<gpu::CommandEvent>(&event);
        return command && command->kind == gpu::CommandKind::draw;
    });
    require(draw != frame.events.end(), "retained geometry frame lost draw event");
    const gpu::PrimitiveViews views(std::get<gpu::CommandEvent>(*draw), snapshots,
                                    gpu::FramePolicy::generic);
    bool view_rejected = false;
    try {
        (void)views.dimensions();
    } catch (const gpu::Error& error) {
        view_rejected = true;
        require(std::string_view(error.reason) == "invalid_primitive_dimensions",
                "retained dimensions view produced wrong reason");
    }
    require(view_rejected, "retained dimensions view accepted zero values");
    bool strict_rejected = false;
    try {
        (void)capture_agc_draw_inputs(f.engine, f.direct, f.capture, authority.top,
                                      gpu::FramePolicy::generic, &authority);
    } catch (const gpu::Error& error) {
        strict_rejected = true;
        require(std::string_view(error.reason) == "invalid_primitive_dimensions",
                "strict dimensions produced wrong reason");
    }
    require(strict_rejected, "strict dimensions accepted zero values");
}

void test_primitive_input_rejections_are_transactional() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    const auto register_low = [&](const gpu::SubmissionCapture& capture, gpu::Word reg) {
        for (size_t i = 0; i + 2 < capture.commands.words.size(); ++i)
            if (capture.commands.words[i] == 0xc0027600 && capture.commands.words[i + 1] == reg)
                return i + 2;
        throw std::runtime_error("register packet missing");
    };
    const auto expect = [&](gpu::SubmissionCapture candidate, const char* reason, const char* message) {
        const auto before = candidate;
        bool rejected = false;
        try {
            const auto result = capture_agc_geometry_inputs(f.engine, f.direct, candidate, authority.top, authority);
            if (result.primitive_failure) {
                if (std::string_view(reason) != "invalid_primitive_viewport" &&
                    std::string_view(reason) != "invalid_primitive_dimensions")
                    throw std::runtime_error(std::string(message) + ": unexpected retained status");
                if (std::string_view(result.primitive_failure->reason) != reason)
                    throw std::runtime_error(std::string(message) + ": got " + result.primitive_failure->reason);
                rejected = true;
            }
        } catch (const gpu::Error& error) {
            rejected = true;
            if (std::string_view(error.reason) != reason)
                throw std::runtime_error(std::string(message) + ": got " + error.reason);
        }
        require(rejected, message);
        require(candidate == before, "primitive input rejection mutated candidate capture");
    };

    const auto selector_low = register_low(f.capture, 0x96);
    auto unowned = f.capture;
    unowned.commands.words[selector_low] = 0xdead0000;
    unowned.commands.words[selector_low + 1] = 0x0000dead;
    expect(unowned, "unowned_draw_input", "unowned primitive input was accepted");

    auto dcb_alias = f.capture;
    dcb_alias.commands.words[selector_low] = gpu::Word(f.base + 0x100);
    dcb_alias.commands.words[selector_low + 1] = gpu::Word(f.base >> 32);
    expect(dcb_alias, "draw_input_dcb_alias", "DCB-alias primitive input was accepted");

    const auto original_selectors = [&] {
        std::array<gpu::Word, 2> value{};
        require(f.engine.memory().read(f.selectors,
                                       {reinterpret_cast<uint8_t*>(value.data()), sizeof(value)}) == cpu::CopyResult::ok,
                "selector backup failed");
        return value;
    }();
    put(f.engine, f.selectors, std::array<gpu::Word, 2>{0, 2});
    expect(f.capture, "unsupported_primitive_selectors", "invalid selectors were accepted");
    put(f.engine, f.selectors, original_selectors);

    const auto original_viewport = [&] {
        std::array<gpu::Word, 2> value{};
        require(f.engine.memory().read(f.viewport,
                                       {reinterpret_cast<uint8_t*>(value.data()), sizeof(value)}) == cpu::CopyResult::ok,
                "viewport backup failed");
        return value;
    }();
    put(f.engine, f.viewport, std::array<gpu::Word, 2>{0, original_viewport[1]});
    expect(f.capture, "invalid_primitive_viewport", "invalid viewport was accepted");
    put(f.engine, f.viewport, original_viewport);

    const auto original_dimensions = [&] {
        std::array<gpu::Word, 2> value{};
        require(f.engine.memory().read(f.dimensions,
                                       {reinterpret_cast<uint8_t*>(value.data()), sizeof(value)}) == cpu::CopyResult::ok,
                "dimensions backup failed");
        return value;
    }();
    put(f.engine, f.dimensions, std::array<gpu::Word, 2>{0, original_dimensions[1]});
    expect(f.capture, "invalid_primitive_dimensions", "invalid dimensions were accepted");
    put(f.engine, f.dimensions, original_dimensions);

    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture, authority.top, authority);
    require(!geometry.primitive_failure, "valid geometry reported arithmetic failure");
    const auto geometry_before = geometry.capture;
    const auto stale_viewport = original_viewport[0] + 1;
    put(f.engine, f.viewport, std::array<gpu::Word, 2>{stale_viewport, original_viewport[1]});
    expect(geometry.capture, "stale_draw_input", "stale primitive input snapshot was accepted");
    put(f.engine, f.viewport, original_viewport);
    require(geometry.capture == geometry_before, "stale primitive input test mutated geometry capture");
}

void test_failed_producer_capture_is_transactional() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    const auto before = f.capture;
    const DynamicVertexAuthority sentinel{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    authority = sentinel;
    auto late_failure = f.capture;
    const auto late_before = late_failure;
    std::array<uint8_t, 4> shader_header{};
    require(f.engine.memory().read(pixel_header, shader_header) == cpu::CopyResult::ok,
            "pixel header backup failed");
    put(f.engine, pixel_header, uint32_t{0});
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, late_failure, f.state, &authority),
            "late producer failure was accepted");
    put_bytes(f.engine, pixel_header, shader_header);
    require(late_failure == late_before, "late producer failure mutated capture");
    require(same_authority(authority, sentinel),
            "late producer failure published authority");

    f.state.reset();
    auto reset_capture = before;
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, reset_capture, f.state, &authority),
            "reset state produced fresh capture authority");
    require(reset_capture == before, "reset failure mutated capture");
    require(same_authority(authority, sentinel),
            "reset failure changed authority");
}

void test_first_draw_scalar_failure_preserves_geometry_capture() {
    Fixture f;
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "dynamic authority capture failed");
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                                      authority.top, authority);
    require(!geometry.primitive_failure, "valid geometry reported arithmetic failure");
    const auto before = geometry.capture;
    const auto result = capture_agc_first_draw_inputs(
        f.engine, f.direct, geometry.capture, authority.top, f.state, authority);
    require(result.failure.has_value(), "unprovable scalar inputs were accepted");
    require(result.capture == before, "scalar failure changed the geometry capture");
}

void test_first_draw_scalar_positive() {
    std::unique_ptr<Fixture> holder;
    try {
        holder = std::make_unique<Fixture>(true);
    } catch (const gpu::Error& error) {
        throw std::runtime_error(std::string("modulated fixture: ") + error.reason);
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("modulated fixture: ") + error.what());
    }
    auto& f = *holder;
    DynamicVertexAuthority authority{};
    try {
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
                "modulated dynamic authority capture failed");
    } catch (const gpu::Error& error) {
        throw std::runtime_error(std::string("modulated authority: ") + error.reason);
    }
    GeometryCaptureResult geometry;
    try {
        geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                               authority.top, authority);
    } catch (const gpu::Error& error) {
        throw std::runtime_error(std::string("modulated geometry: ") + error.reason);
    }
    require(!geometry.primitive_failure, "modulated geometry reported arithmetic failure");
    const auto result = capture_agc_first_draw_inputs(
        f.engine, f.direct, geometry.capture, authority.top, f.state, authority, true);
    require(!result.failure, result.failure ? result.failure->reason : "unexpected scalar failure");
    require(!result.prefix_failure, result.prefix_failure ? result.prefix_failure->reason : "unexpected prefix failure");
    constexpr auto phase_offset = 0x570u;
    const auto phase_base = f.phase - phase_offset;
    const auto plan = gpu::first_draw_inputs(result.capture);
    require(plan.surface_history_valid && plan.all_dependencies_captured && plan.dimensions_valid,
            "surface provenance or scalar completeness was not retained");
    std::array<uint8_t, 8> live_parameters{};
    std::array<uint8_t, 91 * 16> live_phase{};
    require(f.engine.memory().read(f.parameters, live_parameters) == cpu::CopyResult::ok &&
                f.engine.memory().read(phase_base, live_phase) == cpu::CopyResult::ok,
            "scalar live readback failed");
    const auto parameter_snapshot = std::ranges::find(result.capture.resources, f.parameters,
                                                       &gpu::Resource::address);
    const auto phase_snapshot = std::ranges::find(result.capture.resources, phase_base,
                                                   &gpu::Resource::address);
    require(parameter_snapshot != result.capture.resources.end() && phase_snapshot != result.capture.resources.end() &&
                std::ranges::equal(parameter_snapshot->bytes, live_parameters) &&
                std::ranges::equal(phase_snapshot->bytes, live_phase),
            "scalar snapshot bytes did not match live memory");
    const std::array<gpu::Snapshot, 1> storage{{{phase_base, phase_snapshot->bytes}}};
    constexpr auto last_word = live_phase.size() - sizeof(gpu::Word);
    require(gpu::resource_range(phase_base + last_word, sizeof(gpu::Word), storage).size()
                == sizeof(gpu::Word),
            "last descriptor dword was not available for dynamic indexing");
    bool crossed_end = false;
    try {
        (void)gpu::resource_range(phase_base + last_word, 2 * sizeof(gpu::Word), storage);
    } catch (const gpu::Error& error) {
        crossed_end = std::string_view(error.reason) == "missing_range";
    }
    require(crossed_end, "dynamic range crossed the descriptor end");

    put(f.engine, phase_base, std::array<gpu::Word, 1>{0x01020304u});
    const auto stale = capture_agc_first_draw_inputs(
        f.engine, f.direct, result.capture, authority.top, f.state, authority, true);
    require(stale.prefix_failure &&
                std::string_view(stale.prefix_failure->reason) == "stale_fragment_phase_prefix",
            "stale bytes before the scalar load were accepted");

}

void test_legacy_enrichment_survives_phase_prefix_alias() {
    // The parameter allocation is inside the compiled prefix. The legacy
    // phase load and parameter snapshot themselves are disjoint.
    Fixture f(true, true, 0x5010);
    DrawInputRecording recording;
    const auto status = capture_dynamic_draw_resources(
        f.engine, f.direct, f.shaders, f.capture, f.state, &recording);
    require(status.attempted && status.verified && !status.authority_reason &&
                !status.geometry_reason && status.fragment_phase_prefix_reason &&
                std::string_view(status.fragment_phase_prefix_reason) == "unverified_fragment_phase_prefix",
            "prefix failure was not reported independently of capture authority");
    require(recording.enriched.has_value() && !recording.reason,
            recording.reason ? recording.reason : "legacy fallback did not enrich the capture");
#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
    require(status.frame_descriptor_reason && !status.frame_descriptor_ranges &&
                std::string_view(status.frame_descriptor_reason) == "missing_fragment_user_count",
            "collector failure was not isolated from legacy enrichment");
#endif
    const auto plan = gpu::first_draw_inputs(*recording.enriched);
    require(plan.all_dependencies_captured && plan.surface_history_valid,
            "legacy enrichment lost proven draw inputs");
    const auto phase_snapshot = std::ranges::find(recording.enriched->resources, f.phase,
                                                   &gpu::Resource::address);
    require(phase_snapshot != recording.enriched->resources.end() &&
                phase_snapshot->bytes.size() == sizeof(gpu::Word),
            "legacy capture reported a full phase prefix");
}

#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
void test_enabled_collector_captures_paused_descriptor() {
    Fixture f(true, true, 0x6010, true);
    DrawInputRecording recording;
    const auto status = capture_dynamic_draw_resources(
        f.engine, f.direct, f.shaders, f.capture, f.state, &recording);
    require(status.attempted && status.verified && !status.frame_descriptor_reason &&
                status.frame_descriptor_ranges == 1,
            status.frame_descriptor_reason ? status.frame_descriptor_reason
                                           : "enabled collector did not stage one requested range");
    const auto address = f.base + 0x10100;
    const auto staged = std::ranges::find(f.capture.resources, address, &gpu::Resource::address);
    std::array<uint8_t, 16> live{};
    require(f.engine.memory().read(address, live) == cpu::CopyResult::ok &&
                staged != f.capture.resources.end() && std::ranges::equal(staged->bytes, live),
            "descriptor snapshot did not match paused Engine memory");
}
#endif

void append_draw(Fixture& f, std::span<const gpu::Word> writes = {}) {
    const auto cursor = f.capture.commands.address + f.capture.commands.words.size() * sizeof(gpu::Word);
    if (!writes.empty()) {
        put_bytes(f.engine, cursor, {reinterpret_cast<const uint8_t*>(writes.data()), writes.size_bytes()});
        put(f.engine, dcb + 16, cursor + writes.size_bytes());
        f.capture.commands.words.insert(f.capture.commands.words.end(), writes.begin(), writes.end());
    }
    const auto draw = f.state.draw(f.engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000});
    f.state.commit_draw(f.engine, dcb, draw, 6);
    f.capture.commands.words.insert(f.capture.commands.words.end(), {0xc0012d00, 6, 2});
}

void test_retained_tiled_sample() {
    Fixture f(true);
    DynamicVertexAuthority authority;
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "missing submission authority");
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : f.capture.resources) memory.push_back({r.address, r.bytes});
    auto frame = gpu::CommandReducer{}.reduce_frame({f.capture.commands.words, memory},
                                                    f.capture.commands.address, gpu::FramePolicy::generic);
    auto capture = [&] {
        return capture_tiled_attachment_loads(f.engine, f.direct, f.capture, frame, authority);
    };
    require(capture().empty(), "filled images must not be loaded from prior memory");
    // Keep the target clear but remove the compute producer of the sampled image.
    std::erase_if(frame.events, [&](const auto& event) {
        const auto* packet = std::get_if<gpu::CommandEvent>(&event);
        return packet && packet->kind == gpu::CommandKind::dispatch &&
               gpu::FillDispatch(*packet, gpu::FillBudget::ordered_frame).destination().address == f.sample;
    });
    const auto surface = gpu::rgba_tiles(f.sample, 320, 180);
    std::vector<uint8_t> data(surface.size, 0x5a);
    data.back() = 0xab;
    put_bytes(f.engine, f.sample, data);
    const auto loads = capture();
    require(loads.size() == 1 && loads.front().surface == surface && loads.front().bytes == data,
            "missing retained sample or tiled padding");
    f.capture.resources.push_back({f.sample + 16, {1, 2, 3, 4}});
    try {
        (void)capture();
        throw std::runtime_error("retained sample aliased another resource");
    } catch (const gpu::Error& error) {
        require(std::string_view(error.reason) == "initial_attachment_alias", "wrong alias diagnostic");
    }
}

void test_resumed_linear_capture() {
    Fixture f(true);
    const auto address = f.input_base + 0x3000;
    append_draw(f, std::array<gpu::Word, 10>{0xc0087600, 0x0c, gpu::Word(address >> 8),
        0xc3800000, 15, 0xd0000fac, 0, 0x700000, 0, 0});
    DynamicFrameCache cache;
    for (uint8_t value : {17, 23}) {
        std::array<uint8_t, 256> pixels;
        pixels.fill(value);
        put_bytes(f.engine, address, pixels);
        auto capture = f.capture;
        DrawInputRecording recording;
        const auto status = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders, capture,
            f.state, &recording, true, {}, nullptr, true, &cache);
        require(status.verified && status.paused_frame && !recording.backing_error &&
                recording.sampled_backings.size() == 1, "missing linear backing");
        const auto& resource = recording.sampled_backings.front().resource;
        require(resource.address == address && std::ranges::equal(resource.bytes, pixels),
                "stale sampled bytes after guest update");
    }
}

void test_fragment_storage_reuse() {
    Fixture f(true, true, 0x6010, false, true);
    append_draw(f);
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "missing fragment storage authority");
    std::optional<gpu::FrameCommands> frame;
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                                      authority.top, authority, true, &frame);
    require(frame.has_value(), "missing geometry reduction");
    const auto run = [&](const auto& capture, bool reuse) {
        return capture_fragment_storage_prefixes(f.engine, f.direct, capture, f.state, authority,
                                                 reuse ? &frame : nullptr);
    };
    const auto reference = run(geometry.capture, false);
    require(reference && reference->resources.size() == geometry.capture.resources.size() + 2 &&
            reference == run(geometry.capture, true), "fragment storage snapshots differ");
    require(!run(*reference, true) && !run(*reference, false), "duplicate storage capture");

    // Exercise both lookup policies directly, even with the Unicorn fixture.
    // Re-reduce each changed packet stream and borrow only its own resources.
    const auto check = [](const gpu::SubmissionCapture& capture,
                          std::initializer_list<gpu::Address> expected,
                          std::string_view error = {}, std::size_t at = 0,
                          bool geometry_error = false) {
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
        std::optional reduced{gpu::draw_detail::reduce_draw_frame(capture)};
        for (auto [reuse, filter] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
            const auto verify = [&](auto operation) {
                try {
                    operation();
                    require(error.empty(), "accepted invalid repeated draw");
                } catch (const gpu::Error& e) {
                    require(!error.empty() && error == e.reason && at == e.offset,
                            "wrong repeated draw diagnostic");
                }
            };
            verify([&] {
                const auto plan = fragment_storage_capture_detail::missing_storage_prefixes(
                    capture, *reduced, memory, reuse, filter);
                require(plan.ranges.size() == expected.size(), "wrong storage prefix count");
                std::size_t i = 0;
                for (auto address : expected) {
                    const auto& r = plan.ranges[i];
                    require(!r.captured && r.address == address && r.size == (i % 2 ? 91 * 16 : 8),
                            "stale per-draw storage prefix");
                    ++i;
                }
            });
            if (geometry_error || error.empty()) verify([&] {
                std::vector<gpu::draw_detail::FillWrite> writes;
                const auto plan = gpu::draw_detail::plan_geometry_capture(
                    capture, writes, reuse, &reduced, filter);
                require(plan.draws.size() >= 2, "missing repeated geometry");
            });
        }
    };
    const auto phase = f.phase - 0x570;
    check(geometry.capture, {f.parameters, phase});
    check(*reference, {});
    auto changed = geometry.capture;
    auto& words = changed.commands.words;
    const auto next_phase = f.input_base + 0x9000, next_parameters = f.input_base + 0xa000;
    words.insert(words.end(), {0xc0017600, 0x18, gpu::Word(next_phase),
                               0xc0017600, 0x1c, gpu::Word(next_parameters), 0xc0012d00, 6, 2});
    check(changed, {f.parameters, phase, next_parameters, next_phase});
    const auto last = words.size() - 3;
    const auto write_last = [&](gpu::Word reg, gpu::Word value) {
        auto copy = changed;
        copy.commands.words.insert(copy.commands.words.end() - 3, {0xc0017600, reg, value});
        return copy;
    };
    check(write_last(0x0b, 19u << 1), {}, "fragment_pair_user_count", last + 3);
    check(write_last(0x1a, 90), {}, "buffer_bounds", 2);
    check(write_last(0x1f, 0), {}, "unsupported_buffer_control", 3);
    check(write_last(8, gpu::Word(pixel_code >> 8) + 1), {}, "missing_fragment_header", last + 3, true);
    // HI flags select a different registration even when the entry address agrees.
    check(write_last(9, 0x100), {}, "missing_fragment_header", last + 3, true);

    const auto resource = [](auto& capture, gpu::Address address) -> auto& {
        auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
        require(it != capture.resources.end(), "missing fixture shader resource");
        return *it;
    };
    auto stale = changed;
    resource(stale, pixel_code).bytes[0] ^= 0xff;
    check(stale, {});
    // Fill the 16-entry cache and require the normal lookup beyond it. The
    // fixture header has two self-relative sections and one SH register pair.
    const auto add_header = [&](unsigned index, gpu::Word high) {
        auto header = resource(changed, pixel_header);
        header.address += 1024 * index;
        const auto user = header.address + 96, sh = header.address + 152;
        std::memcpy(header.bytes.data() + 8, &user, sizeof(user));
        std::memcpy(header.bytes.data() + 32, &sh, sizeof(sh));
        std::memcpy(header.bytes.data() + 164, &high, sizeof(high));
        changed.resources.push_back(std::move(header));
    };
    for (unsigned i = 1; i <= 16; ++i) {
        add_header(i, i << 8);
        words.insert(words.end(), {0xc0017600, 9, i << 8, 0xc0012d00, 6, 2});
    }
    check(changed, {f.parameters, phase, next_parameters, next_phase});
    add_header(17, 16u << 8);
    check(changed, {}, "ambiguous_fragment_header", words.size() - 3, true);

    auto invalid = geometry.capture;
    invalid.fragment.words.push_back(1);
    for (bool reuse : {false, true}) {
        try {
            (void)run(invalid, reuse);
            throw std::runtime_error("reused stale fragment submission validation");
        } catch (const gpu::Error&) {
        }
    }
}

void test_paused_frame_reuse() {
    Fixture f(true);
    for (unsigned i = 0; i < 7; ++i) append_draw(f);
    auto checked = f.capture;
    auto reused = f.capture;
    DrawInputRecording checked_recording, reused_recording;
    const auto run = [&](auto& capture, auto& recording, bool optimize) {
        return capture_dynamic_draw_resources(f.engine, f.direct, f.shaders, capture,
            f.state, &recording, false, {}, nullptr, optimize);
    };
    const auto a = run(checked, checked_recording, false);
    const auto b = run(reused, reused_recording, true);
    require(a.verified && b.verified && b.paused_frame, "optimized capture failed to establish authority");
    require(checked == reused && checked_recording.enriched && !checked_recording.reason &&
            !reused_recording.reason && checked_recording.enriched == reused_recording.enriched,
            "optimized capture changed submission or enrichment");
    auto resumed = f.capture;
    DrawInputRecording resumed_recording;
    const auto resumed_status = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders, resumed,
        f.state, &resumed_recording, true, {}, nullptr, true);
    require(resumed_status.verified && resumed_status.paused_frame && resumed == reused &&
            resumed_recording.enriched == reused_recording.enriched && !resumed_recording.backing_error &&
            resumed_recording.initial_attachments.empty() && resumed_recording.sampled_backings.empty(),
            "resumed capture changed filled images or draw inputs");
    Result result;
    publish_dynamic_frame_metadata(result, reused, true, nullptr, nullptr, &*b.paused_frame);
    require(result.dynamic_frame && result.dynamic_frame->draws == 8,
            "optimized metadata missed repeated draw events");

    // A reused shader profile still validates the current draw input control.
    append_draw(f, std::array<gpu::Word, 5>{0xc0039f00, gpu::Word(cx_table + 0x200),
                gpu::Word((cx_table + 0x200) >> 32), 0x80000000, 1});
    const auto draw_word = f.capture.commands.words.size() - 3;
    const auto tail_packet = f.base + (draw_word - 5) * sizeof(gpu::Word);
    // Register the added list as part of the paused dynamic state.
    f.state.adopt(indirect::cx, tail_packet, dcb, cx_table + 0x200, 1, 1);
    f.state.commit_draw(f.engine, dcb, f.base + draw_word * sizeof(gpu::Word), 6);
    put(f.engine, cx_table + 0x200, std::array<gpu::Word, 2>{0x191, 0});
    checked = reused = f.capture;
    checked_recording = reused_recording = {};
    const auto invalid_a = run(checked, checked_recording, false);
    const auto invalid_b = run(reused, reused_recording, true);
    // Inspect the scalar proof before the optional fragment-pair fallback.
    auto expect_rejection = [](const auto& capture, const gpu::FrameCommands* frame) {
        try {
            (void)gpu::draw_detail::collect(capture, [](const gpu::CommandEvent&) {},
                                            gpu::FramePolicy::generic, frame);
        } catch (const gpu::Error& error) {
            require(std::string_view(error.reason) == "unsupported_input_control",
                    "unexpected scalar rejection");
            return;
        }
        throw std::runtime_error("invalid input control accepted");
    };
    require(invalid_b.paused_frame.has_value(), "missing reused frame");
    expect_rejection(checked, nullptr);
    expect_rejection(reused, &*invalid_b.paused_frame);
#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
    // This fixture has no fragment-pair user-data register for the fallback.
    constexpr auto expected = "missing_register";
#else
    constexpr auto expected = "unsupported_input_control";
#endif
    require(invalid_a.verified && invalid_b.verified && checked == reused &&
            !checked_recording.enriched && !reused_recording.enriched &&
            checked_recording.reason && reused_recording.reason &&
            std::string_view(checked_recording.reason) == expected &&
            std::string_view(reused_recording.reason) == checked_recording.reason,
            "optimized shader proof accepted different draw input control");
}

void test_frame_cache_uses_fresh_authority_and_resources() {
    Fixture f(true);
    DynamicFrameCache cache;
    auto run = [&](gpu::SubmissionCapture& capture, bool reuse) {
        DrawInputRecording recording;
        const auto status = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
            capture, f.state, &recording, false, {}, nullptr, true, reuse ? &cache : nullptr);
        require(status.verified && status.paused_frame && recording.enriched,
                recording.reason ? recording.reason : "fixture capture failed");
        return *status.paused_frame;
    };
    auto last_draw = [](const gpu::FrameCommands& frame) -> const gpu::CommandEvent& {
        return std::get<gpu::CommandEvent>(frame.events.back());
    };

    auto initial = f.capture;
    const auto first = run(initial, true);
    put(f.engine, f.vertex_data, uint32_t{0xdeadbeef});
    auto fresh = f.capture;
    ++fresh.sequence;
    auto expected = fresh;
    const auto warm = run(fresh, true);
    run(expected, false);
    require(last_draw(warm).state == last_draw(first).state && fresh == expected &&
            fresh.resources != initial.resources, "cache hit did not capture current vertex bytes");

    // Same command bytes, different indirect register contents.
    put(f.engine, uc_table + 12, gpu::Word{1});
    auto changed_table = f.capture;
    const auto new_table = run(changed_table, true);
    require(last_draw(new_table).state != last_draw(first).state &&
            last_draw(new_table).first_vertex() == 1, "cache reused changed register table");

    // The two common inputs can alternate without replacing each other.
    put(f.engine, uc_table + 12, gpu::Word{0});
    auto restored = f.capture;
    require(last_draw(run(restored, true)).state == last_draw(first).state,
            "cache evicted the other input early");

    append_draw(f, std::array<gpu::Word, 3>{0xc0017600, 0x24, 42});
    auto changed_command = f.capture;
    const auto new_command = run(changed_command, true);
    require(new_command.events.size() == first.events.size() + 1 &&
            last_draw(new_command).get(0x2c24) == 42, "cache reused changed command words");

    // Vertex descriptors are live even with identical reduction inputs.
    std::array<uint8_t, 32> descriptor_bytes{};
    require(f.engine.memory().read(f.descriptor, descriptor_bytes) == cpu::CopyResult::ok,
            "fixture vertex descriptor unreadable");
    put(f.engine, f.descriptor, std::array<gpu::Word, 8>{
        gpu::Word(f.sample), gpu::Word(f.sample >> 32) | 0x00200000, 32, 0x0004dfac,
        gpu::Word(f.sample + 16), gpu::Word((f.sample + 16) >> 32) | 0x00200000, 32, 0x00038fac});
    auto aliased = f.capture;
    DrawInputRecording alias_recording;
    const auto alias = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
        aliased, f.state, &alias_recording, false, {}, nullptr, true, &cache);
    require(!alias.verified && !alias_recording.enriched && alias.authority_reason &&
            std::string_view(alias.authority_reason) == "fill_resource_alias",
            "cache bypassed current fill and vertex alias checks");
    put_bytes(f.engine, f.descriptor, descriptor_bytes);

    // An identical key must not bypass current input validation.
    put(f.engine, f.selectors, std::array<gpu::Word, 2>{0, 0});
    auto invalid = f.capture;
    DrawInputRecording rejected;
    const auto status = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
        invalid, f.state, &rejected, false, {}, nullptr, true, &cache);
    require(!status.verified && !rejected.enriched && status.authority_reason &&
            std::string_view(status.authority_reason) == "unsupported_primitive_selectors",
            "cache bypassed current draw input validation");
}

#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
void test_cached_collector_uses_current_draw_words() {
    Fixture f(true, true, 0x6010, true);
    const auto second = f.base + 0x10200;
    put(f.engine, second, std::array<gpu::Word, 4>{5, 6, 7, 8});
    append_draw(f, std::array<gpu::Word, 4>{0xc0027600, 0x20, gpu::Word(second), gpu::Word(second >> 32)});
    auto checked = f.capture;
    auto reused = f.capture;
    DrawInputRecording checked_recording, reused_recording;
    const auto a = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders, checked,
        f.state, &checked_recording);
    const auto b = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders, reused,
        f.state, &reused_recording, false, {}, nullptr, true);
    require(a.verified && b.verified && a.frame_descriptor_ranges == 2 && b.frame_descriptor_ranges == 2 &&
            checked == reused, "collector reuse changed per-draw descriptor capture");
}
#endif

#ifdef PS5_SOURCE_SMEM_COLLECTOR
void test_draw_planner_revalidates_submission() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    static std::binary_semaphore entered{0}, resume{0};
    auto delayed = [](const smem::DirectInput& input) {
        entered.release();
        if (!resume.try_acquire_for(2s)) throw gpu::Error{"worker_timeout", 0};
        return smem::plan_direct(input);
    };
    enum class Case { hit, rebound, shader, denied, alias, late, pending_shader };
    for (auto test : {Case::hit, Case::rebound, Case::shader, Case::denied, Case::alias, Case::late,
                      Case::pending_shader}) {
        Fixture f(true, true, 0x6010, true);
        const auto a = f.base + 0x10100, b = f.input_base + 4 * page;
        auto& words = f.capture.commands.words;
        const std::array<gpu::Word, 4> binding{0xc0027600, 0x20, gpu::Word(a), gpu::Word(a >> 32)};
        const auto packet = std::ranges::search(words, binding);
        require(!packet.empty(), "missing descriptor pointer");
        auto bind = [&](uint64_t address) {
            const auto low = packet.begin() + 2;
            *low = gpu::Word(address);
            low[1] = gpu::Word(address >> 32);
            put(f.engine, f.base + (low - words.begin()) * sizeof(gpu::Word), address);
        };
        if (test == Case::denied) bind(b);
        if (test == Case::alias) bind(f.target);

        // The previous frame writes the new descriptor. Only the owner may
        // retire it, even if a speculative read for that address is ready.
        const bool shader_change = test == Case::shader || test == Case::pending_shader;
        const auto current = test == Case::rebound ? b : shader_change ? a + 16 : a;
        auto change_shader = [&] { put(f.engine, pixel_code + 4, (125u << 25) | 16u); };
        const std::array<gpu::Word, 4> fresh{9, 8, 7, 6};
        unsigned published{};
        const auto owner = std::this_thread::get_id();
        std::vector<cpu::GpuWriteRange> writes{{current, sizeof(fresh)}};
        if (test == Case::pending_shader) writes.push_back({pixel_code + 4, 4});
        require(f.engine.defer_gpu_writes(writes, [&] {
            require(std::this_thread::get_id() == owner, "worker published guest bytes");
            ++published;
            if (test == Case::pending_shader) change_shader();
            put(f.engine, current, fresh);
        }), "could not defer descriptor write");
        const bool gate = test == Case::rebound || test == Case::late;
        smem::DrawPlanner planner(gate ? +delayed : smem::plan_direct);
        planner.commit(f.engine, f.shaders, f.state);
        if (gate) require(entered.try_acquire_for(2s), "planner did not start");
        if (test == Case::rebound) {
            bind(b); // The worker still owns A's register values.
            resume.release();
        }
        if (test == Case::shader) change_shader();
        if (test == Case::pending_shader) {
            require(planner.stats().dropped == 1 && !published, "speculative shader read crossed a fence");
        } else if (test != Case::late) {
            const auto deadline = Clock::now() + 2s;
            while (!planner.ready() && Clock::now() < deadline) std::this_thread::yield();
            require(planner.ready(), "planner did not finish");
        }
        planner.submit();
        if (test == Case::late) resume.release();
        require(!published, "planning retired previous frame");
        f.engine.finish_gpu_writes();
        if (test == Case::denied) f.engine.protect_gpu_only(b, page);
        DynamicVertexAuthority authority{};
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
                "missing planner authority");
        const auto prefix = f.capture.resources.size();
        auto collect = [&](smem::DrawPlanner* candidate) {
            return smem::collect(f.engine, f.direct, f.capture, f.state, authority, prefix, candidate);
        };
        if (test == Case::denied || test == Case::alias) {
            const auto original = f.capture;
            for (auto* candidate : std::array<smem::DrawPlanner*, 2>{nullptr, &planner}) {
                try {
                    (void)collect(candidate);
                    throw std::runtime_error("planner bypassed scalar read checks");
                } catch (const gpu::Error& e) {
                    const bool denied = test == Case::denied;
                    require(std::string_view(e.reason) == (denied ? "smem_range_unreadable" : "smem_protected_overlap") &&
                            e.address == (denied ? b : f.target) && e.bytes == sizeof(fresh) && f.capture == original,
                            "planner changed error or published partial capture");
                }
            }
        } else {
            const auto checked = collect(nullptr);
            const auto actual = collect(&planner);
            require(checked.range_count == 1 && actual.range_count == 1 && checked.capture == actual.capture &&
                    actual.capture.resources.size() == prefix + 1 && actual.capture.resources.back().address == current &&
                    std::ranges::equal(actual.capture.resources.back().bytes, std::bit_cast<std::array<uint8_t, 16>>(fresh)),
                    "planner changed current descriptor bytes or duplicated reads");
        }
        f.engine.finish_gpu_writes();
        require(published == 1, "descriptor write did not retire exactly once");
        require(planner.stats().consumed == (test == Case::hit), "unexpected planned read consumption");
        if (test == Case::rebound || test == Case::shader)
            require(planner.stats().rejected == 1, "stale plan was not rejected");
        if (test == Case::late) require(planner.stats().late == 1, "late plan was not discarded");
    }
}

void test_source_collector_revalidates_each_submission() {
    Fixture f(true, true, 0x6010, true);
    DynamicFrameCache cache;
    const auto address = f.base + 0x10100;
    for (gpu::Word first : {1u, 9u}) {
        const std::array<gpu::Word, 4> words{first, 2, 3, 4};
        put(f.engine, address, words);
        auto reference = f.capture;
        auto reused = f.capture;
        DrawInputRecording a, b;
        const auto checked = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
            reference, f.state, &a);
        const auto cached = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
            reused, f.state, &b, false, {}, nullptr, true, &cache);
        require(checked.verified && cached.verified && cached.paused_frame &&
                !checked.frame_descriptor_reason && !cached.frame_descriptor_reason &&
                checked.frame_descriptor_ranges == 1 && cached.frame_descriptor_ranges == 1 &&
                reference == reused && a.enriched == b.enriched,
                "collector changed the submission during frame reuse");
        const auto staged = std::ranges::find(reused.resources, address, &gpu::Resource::address);
        const auto expected = std::bit_cast<std::array<uint8_t, sizeof(words)>>(words);
        require(staged != reused.resources.end() && std::ranges::equal(staged->bytes, expected),
                "collector retained stale descriptor bytes");
    }
}

void test_source_collector_dependent_buffer() {
    Fixture f(true, true, 0x6010, true);
    // Load the descriptor into s[32:35], wait, then read two DWORDs through it.
    put(f.engine, pixel_code, std::array<gpu::Word, 6>{
        (0x3du << 26) | (2u << 18) | (32u << 6) | 10u, 125u << 25, 0xbf8cc07fu,
        (0x3du << 26) | (9u << 18) | (42u << 6) | 16u, 125u << 25, 0xbf810000u});
    const auto root = f.base + 0x10100;
    const auto data = f.input_base + 0x3800;
    const std::array<uint8_t, 8> payload{3, 1, 4, 1, 5, 9, 2, 6};
    put(f.engine, data, payload);
    DynamicFrameCache cache;
    for (auto address : {data, f.target}) {
        const std::array<gpu::Word, 4> descriptor{
            gpu::Word(address), gpu::Word(address >> 32) | 0x00100000, 1, 0x0004dfac};
        put(f.engine, root, descriptor);
        auto capture = f.capture;
        DrawInputRecording recording;
        const auto status = capture_dynamic_draw_resources(f.engine, f.direct, f.shaders,
            capture, f.state, &recording, false, {}, nullptr, true, &cache);
        require(status.verified && status.paused_frame, "missing dependent draw authority");
        const auto table = std::ranges::find(capture.resources, root, &gpu::Resource::address);
        const auto buffer = std::ranges::find(capture.resources, data, &gpu::Resource::address);
        if (address == data) {
            require(!status.frame_descriptor_reason && status.frame_descriptor_ranges == 2,
                    status.frame_descriptor_reason ? status.frame_descriptor_reason : "missing dependent read");
            require(table != capture.resources.end() && buffer != capture.resources.end() &&
                    std::ranges::equal(table->bytes, std::bit_cast<std::array<uint8_t, 16>>(descriptor)) &&
                    std::ranges::equal(buffer->bytes, payload), "incorrect dependent read bytes");
        } else {
            require(status.frame_descriptor_reason &&
                    std::string_view(status.frame_descriptor_reason) == "smem_protected_overlap",
                    status.frame_descriptor_reason ? status.frame_descriptor_reason : "accepted buffer alias");
            require(!status.frame_descriptor_ranges && table == capture.resources.end() &&
                    buffer == capture.resources.end(), "failed dependent read published partial resources");
        }
    }
}

void test_source_collector_rejects_stale_authority() {
    Fixture f(true, true, 0x6010, true);
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "missing collector authority");
    const auto original = f.capture;
    const auto collect = [&](const DynamicVertexAuthority& auth) {
        return smem::collect(f.engine, f.direct, f.capture, f.state, auth, original.resources.size());
    };
    require(collect(authority).range_count == 1, "invalid collector control");
    const auto reject = [&](const DynamicVertexAuthority& auth, std::string_view reason) {
        try {
            (void)collect(auth);
        } catch (const gpu::Error& error) {
            require(error.reason == reason && f.capture == original, "unexpected collector rejection");
            return;
        }
        throw std::runtime_error("collector accepted stale authority");
    };
    auto stale = authority;
    ++stale.generation;
    reject(stale, "unverified_dcb");
    put(f.engine, dcb + 24, authority.down + 4);
    reject(authority, "unverified_dcb");
    put(f.engine, dcb + 24, authority.down);
    for (auto address : {cx_table, pixel_code}) {
        std::array<uint8_t, 4> live{};
        require(f.engine.memory().read(address, live) == cpu::CopyResult::ok,
                "missing provenance bytes");
        put(f.engine, address, std::bit_cast<gpu::Word>(live) ^ 1u);
        reject(authority, "smem_stale_provenance");
        put(f.engine, address, live);
        require(collect(authority).range_count == 1, "restored provenance failed");
    }
    put(f.engine, authority.up - sizeof(gpu::Word), f.capture.commands.words.back() ^ 1u);
    reject(authority, "stale_command_capture");
}
#endif

void test_first_draw_scalar_zero_dimensions_and_transactional_guards() {
    Fixture f(true);
    put(f.engine, f.dimensions, std::array<gpu::Word, 2>{0, 1080});
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "zero-dimension authority capture failed");
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                                      authority.top, authority);
    require(geometry.primitive_failure &&
                std::string_view(geometry.primitive_failure->reason) == "invalid_primitive_dimensions",
            "zero dimensions were not retained as typed geometry failure");
    const auto result = capture_agc_first_draw_inputs(
        f.engine, f.direct, geometry.capture, authority.top, f.state, authority);
    require(!result.failure, "zero dimensions blocked scalar capture");
    const auto plan = gpu::first_draw_inputs(result.capture);
    require(plan.surface_history_valid && plan.all_dependencies_captured && !plan.dimensions_valid &&
                std::ranges::all_of(plan.dependencies, [](const auto& dependency) {
                    using enum gpu::FirstDrawDependencyKind;
                    if (dependency.kind != fragment_parameters && dependency.kind != fragment_phase &&
                        dependency.kind != fragment_color && dependency.kind != fragment_filter_step)
                        return true; // target/sampled/geometry remain intentionally un-staged
                    return dependency.captured;
                }), "zero-dimension scalar plan was incomplete");

    auto stale = result.capture;
    put(f.engine, f.parameters, std::array<gpu::Word, 2>{0xdeadbeefu, 0xcafebabeu});
    const auto stale_result = capture_agc_first_draw_inputs(
        f.engine, f.direct, stale, authority.top, f.state, authority);
    require(stale_result.failure &&
                std::string_view(stale_result.failure->reason) == "stale_draw_input" &&
                stale_result.capture == stale, "stale scalar snapshot was not transactional");

    put(f.engine, f.parameters, std::array<gpu::Word, 2>{gpu::Word(std::bit_cast<uint32_t>(0.125f)),
                                                          gpu::Word(std::bit_cast<uint32_t>(1.0f))});
    f.state.reset();
    const auto reset_result = capture_agc_first_draw_inputs(
        f.engine, f.direct, stale, authority.top, f.state, authority);
    require(reset_result.failure &&
                std::string_view(reset_result.failure->reason) == "unverified_dcb" &&
                reset_result.capture == stale, "reset invalidation was not transactional");
}

void test_first_draw_scalar_existing_ownership_guard() {
    Fixture f(true, false);
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "ownership authority capture failed");
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                                      authority.top, authority);
    const auto before = geometry.capture;
    std::array<uint8_t, 8> parameter_bytes{};
    require(f.engine.memory().read(f.parameters, parameter_bytes) == cpu::CopyResult::ok &&
                !f.engine.gpu_readable(f.parameters, parameter_bytes.size()),
            "scalar page remained GPU-visible");
    auto candidate = before;
    candidate.resources.push_back({f.parameters,
                                   std::vector<uint8_t>(parameter_bytes.begin(), parameter_bytes.end())});
    const auto result = capture_agc_first_draw_inputs(
        f.engine, f.direct, candidate, authority.top, f.state, authority);
    require(result.failure && std::string_view(result.failure->reason) == "unowned_draw_input" &&
                result.failure->address == f.parameters && result.failure->bytes == 8 &&
                result.capture == candidate, "unowned existing scalar was accepted or mutated");
}

void test_first_draw_scalar_resource_budget_guard() {
    Fixture f(true);
    DynamicVertexAuthority authority{};
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
            "budget authority capture failed");
    const auto geometry = capture_agc_geometry_inputs(f.engine, f.direct, f.capture,
                                                      authority.top, authority);
    auto candidate = geometry.capture;
    const auto filler_base = services::DirectMemory::base + 0x1f0000;
    for (std::size_t i = candidate.resources.size(); i < gpu::max_submission_resources; ++i)
        candidate.resources.push_back({filler_base + i * 16, std::vector<uint8_t>{0}});
    const auto result = capture_agc_first_draw_inputs(
        f.engine, f.direct, candidate, authority.top, f.state, authority);
    require(result.failure && std::string_view(result.failure->reason) == "first_draw_scalar_budget" &&
                result.capture == candidate, "scalar resource cap was not transactional");
}

}

int main() {
    try {
        test_positive();
        test_rejects_stale_or_unowned_inputs_without_mutation();
        test_geometry_survives_unknown_fragment_profile();
        test_geometry_retains_arithmetic_failure();
        test_primitive_input_rejections_are_transactional();
        fill_output_validation();
        test_fill_output_aliases_discovered_vertex_range();
        test_failed_producer_capture_is_transactional();
        test_first_draw_scalar_failure_preserves_geometry_capture();
        test_first_draw_scalar_positive();
        test_legacy_enrichment_survives_phase_prefix_alias();
#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
        test_enabled_collector_captures_paused_descriptor();
        test_cached_collector_uses_current_draw_words();
#endif
#ifdef PS5_SOURCE_SMEM_COLLECTOR
        test_draw_planner_revalidates_submission();
        test_source_collector_revalidates_each_submission();
        test_source_collector_rejects_stale_authority();
        test_source_collector_dependent_buffer();
#endif
        test_retained_tiled_sample();
        test_resumed_linear_capture();
        test_fragment_storage_reuse();
        test_paused_frame_reuse();
        test_frame_cache_uses_fresh_authority_and_resources();
        test_first_draw_scalar_zero_dimensions_and_transactional_guards();
        test_first_draw_scalar_existing_ownership_guard();
        test_first_draw_scalar_resource_budget_guard();
    } catch (const gpu::Error& error) {
        std::fprintf(stderr, "dynamic vertex gpu error: %s offset=%zu address=0x%llx bytes=%zu stage=%s\n",
                     error.reason, error.offset, static_cast<unsigned long long>(error.address),
                     error.bytes, error.stage ? error.stage : "");
        return 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "dynamic vertex fixture: %s\n", error.what());
        return 1;
    }
}
