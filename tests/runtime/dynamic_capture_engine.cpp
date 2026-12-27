#include "runtime/agc_dynamic_capture.hpp"
#include "runtime/agc_submit.hpp"
#include "services/agc.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x180000;
constexpr uint64_t stack = 0x190000;
constexpr uint64_t command_bytes = 32 * page;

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
    std::array<uint64_t, 3> tables{};
    std::array<uint32_t, 23> words{};

    Fixture() {
        engine.map(dcb, page, 6);
        engine.map(stack, page, 6);
        put(engine, stack + 0x100, uint64_t{});
        put(engine, stack + 0x108, uint64_t{});
        put(engine, stack + 0x200, std::array<uint8_t, 32>{'d', 'y', 'n', 'a', 'm', 'i', 'c'});
        direct.allocate(engine.memory(), command_bytes, page, 12, stack + 0x100);
        const auto physical = [&] {
            std::array<uint8_t, 8> bytes{};
            require(engine.memory().read(stack + 0x100, bytes) == cpu::CopyResult::ok,
                    "direct allocation output unreadable");
            return std::bit_cast<uint64_t>(bytes);
        }();
        direct.map_named(engine.memory(), stack + 0x108, command_bytes, 0x32, 0, physical,
                         page, stack + 0x200,
                         [&](uint64_t address, auto data) { engine.map(address, data.size(), 6); });
        base = services::DirectMemory::base;
        engine.protect_data(base, command_bytes, 6);

        const auto table0 = base + 0x10000;
        tables = {table0, table0 + 600 * 8, table0 + 604 * 8};
        const std::array<uint32_t, 3> counts{600, 4, 2};
        words = {
            indirect::cx, uint32_t(tables[0]), uint32_t(tables[0] >> 32), 0x80000000, counts[0],
            indirect::cx, uint32_t(tables[0]), uint32_t(tables[0] >> 32), 0x80000000, counts[0],
            indirect::sh, uint32_t(tables[1]), uint32_t(tables[1] >> 32), 0x80000000, counts[1],
            indirect::uc, uint32_t(tables[2]), uint32_t(tables[2] >> 32), 0x80000000, counts[2],
            0xc0012d00, 2, 2};
        for (size_t i = 0; i < tables.size(); ++i) {
            std::vector<uint64_t> values(i == 0 ? 600 : i == 1 ? 4 : 2);
            for (size_t j = 0; j < values.size(); ++j) values[j] = 0x10000000ull * (i + 1) + j;
            put_bytes(engine, tables[i], {reinterpret_cast<const uint8_t*>(values.data()),
                                          values.size() * sizeof(uint64_t)});
        }
        constexpr uint64_t shader_header = 0x300000, shader_code = 0x400000, shader_slot = 0x500000;
        for (auto address : {shader_header, shader_code}) {
            engine.map(address, page, 6);
            engine.protect_data(address, page, 6);
        }
        engine.map(shader_slot, page, 6);
        engine.protect_data(shader_slot, page, 6);
        std::array<uint8_t, 376> image{};
        auto image_put = [&](size_t offset, auto value) {
            std::memcpy(image.data() + offset, &value, sizeof(value));
        };
        image_put(0, 0x34333231u);
        image_put(4, 0x18u);
        image_put(8, uint64_t{88});
        image_put(32, uint64_t{120});
        image_put(64, 368u);
        image_put(68, 400u);
        image[90] = 1;
        image[92] = 2;
        image_put(152, services::Shader::ProgramPair{8, 0, 9, 0xcafe0000u});
        put_bytes(engine, shader_header, image);
        shaders.create(engine.memory(), shader_slot, shader_header, shader_code,
                       [&](uint64_t address, size_t size) { return engine.gpu_readable(address, size); });
        put(engine, tables[1], std::array<uint32_t, 8>{
                                  1, 0, 8, uint32_t(shader_code >> 8), 9,
                                  0xcafe0000u | uint32_t(shader_code >> 40), 0, 0});
        put(engine, dcb, std::array<uint64_t, 7>{base, base + command_bytes,
                                                  base + 20, base + 0x10000,
                                                  0, 0, 0});
        put_bytes(engine, base, {reinterpret_cast<const uint8_t*>(words.data()), 5 * sizeof(uint32_t)});
        state.activate_capture(engine, dcb);
        put_bytes(engine, base + 20, {reinterpret_cast<const uint8_t*>(words.data() + 5),
                                      15 * sizeof(uint32_t)});
        state.adopt(indirect::cx, base + 20, dcb, tables[0], counts[0], 1024);
        state.adopt(indirect::sh, base + 40, dcb, tables[1], counts[1], 1024);
        state.adopt(indirect::uc, base + 60, dcb, tables[2], counts[2], 1024);
        put(engine, dcb + 16, base + 80);
        require(state.draw(engine, {.rdi = dcb, .rsi = 2, .rdx = 0x40000000}) == base + 80,
                "real dynamic draw emission failed");
        require(!state.last_draw(), "draw became authoritative before commit");
        state.commit_draw(engine, dcb, base + 80, 2);

        capture.origin = gpu::Origin::live;
        words.fill(0);
        require(engine.memory().read(base,
                                    {reinterpret_cast<uint8_t*>(words.data()), sizeof(words)}) ==
                    cpu::CopyResult::ok,
                "draw command readback failed");
        capture.commands = {base, std::vector<uint32_t>(words.begin(), words.end())};
    }
};

void refresh_capture(Fixture& f) {
    std::array<uint64_t, 4> descriptor{};
    require(f.engine.memory().read(dcb,
                                   {reinterpret_cast<uint8_t*>(descriptor.data()), sizeof(descriptor)}) ==
                cpu::CopyResult::ok,
            "capture descriptor refresh failed");
    const auto words = (descriptor[2] - descriptor[0]) / sizeof(uint32_t);
    std::vector<uint32_t> live(words);
    require(f.engine.memory().read(descriptor[0],
                                   {reinterpret_cast<uint8_t*>(live.data()), descriptor[2] - descriptor[0]}) ==
                cpu::CopyResult::ok,
            "capture prefix refresh failed");
    f.capture.commands = {descriptor[0], std::move(live)};
    f.capture.resources.clear();
}

void append_repeated_tables(Fixture& f, std::size_t repeats, uint32_t final_count) {
    uint64_t cursor = f.base + 92;
    const auto repeat_table = f.tables[2] + 2 * 8;
    const auto final_table = repeat_table + 512 * 8;
    std::vector<uint64_t> values(512);
    std::vector<uint64_t> final_values(final_count);
    for (std::size_t i = 0; i < values.size(); ++i) values[i] = 0x70000000ull + i;
    for (std::size_t i = 0; i < final_values.size(); ++i) final_values[i] = 0x71000000ull + i;
    put_bytes(f.engine, repeat_table,
              {reinterpret_cast<const uint8_t*>(values.data()), values.size() * sizeof(uint64_t)});
    put_bytes(f.engine, final_table,
              {reinterpret_cast<const uint8_t*>(final_values.data()), final_values.size() * sizeof(uint64_t)});
    const std::array<uint32_t, 5> packet{
        indirect::cx, uint32_t(repeat_table), uint32_t(repeat_table >> 32), 0x80000000, 512};
    for (std::size_t i = 0; i < repeats; ++i) {
        put_bytes(f.engine, cursor, {reinterpret_cast<const uint8_t*>(packet.data()), sizeof(packet)});
        f.state.adopt(indirect::cx, cursor, dcb, repeat_table, 512, 1024);
        cursor += sizeof(packet);
    }
    const std::array<uint32_t, 5> final_packet{
        indirect::cx, uint32_t(final_table), uint32_t(final_table >> 32), 0x80000000, final_count};
    put_bytes(f.engine, cursor,
              {reinterpret_cast<const uint8_t*>(final_packet.data()), sizeof(final_packet)});
    f.state.adopt(indirect::cx, cursor, dcb, final_table, final_count, 1024);
    cursor += sizeof(final_packet);
    put(f.engine, dcb + 16, cursor);
    const auto draw_packet = f.state.draw(f.engine, {.rdi = dcb, .rsi = 2, .rdx = 0x40000000});
    f.state.commit_draw(f.engine, dcb, draw_packet, 2);
    const auto words = (cursor + 12 - f.base) / sizeof(uint32_t);
    std::vector<uint32_t> live(words);
    require(f.engine.memory().read(f.base,
                                   {reinterpret_cast<uint8_t*>(live.data()), live.size() * sizeof(uint32_t)}) ==
                cpu::CopyResult::ok,
            "repeated table command readback failed");
    f.capture.commands = {f.base, std::move(live)};
    f.capture.resources.clear();
}

void test_repeated_table_budget_is_transactional() {
    {
        Fixture f;
        append_repeated_tables(f, 61, 330);
        DynamicVertexAuthority authority{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
                "table expansion budget boundary rejected");
        require(authority.dcb == dcb && authority.bottom == f.base,
                "successful budget boundary did not publish authority");
    }
    {
        Fixture f;
        append_repeated_tables(f, 61, 331);
        const auto sentinel = gpu::Resource{0x700000, std::vector<uint8_t>{0x5a}};
        f.capture.resources = {sentinel};
        const auto before = f.capture.resources;
        DynamicVertexAuthority authority{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state, &authority),
                "repeated table expansion over budget accepted");
        require(f.capture.resources == before, "budget rejection changed caller resources");
        require(authority.dcb == 0x11 && authority.generation == 0x22 && authority.bottom == 0x33 &&
                    authority.top == 0x44 && authority.up == 0x55 && authority.down == 0x66,
                "budget rejection changed caller authority");
    }
}

void test_positive_inventory_and_coalescing() {
    Fixture f;
    constexpr uint64_t packet = stack + 512, pc = 0x60000000;
    services::Agc agc;
    put(f.engine, stack, std::array<uint8_t, 32>{0, 0, 0, 0, 1});
    agc.initialize(f.engine.memory(), stack, 13);
    put(f.engine, packet, std::array<uint64_t, 2>{f.base, f.words.size()});
    const auto ranges = read_submit_dcb(f.engine, pc, {.rdi = packet});
    auto raw = snapshot_agc_submission(f.engine, pc, 11, ranges, packet, f.direct, agc.initialized());
    require(raw.commands == f.capture.commands && raw.queue_id == 1 && raw.sequence == 11,
            "v13 submission identity or span changed");
    f.capture = std::move(raw);
    const services::Shader::ProgramPair pair{8, 0x4000, 9, 0xcafe0000};
    require(f.shaders.verified_program(f.engine.memory(), pair).has_value(),
            "registered SH program fixture invalid");
    gpu::validate_ranges({f.base, 92}, {}, {}, std::array<gpu::BufferRange, 3>{
        gpu::BufferRange{f.tables[0], (600 + 4 + 2) * 8},
        gpu::BufferRange{0x300000, 368}, gpu::BufferRange{0x400000, 400}});
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "valid dynamic capture rejected");
    validate_agc_submission(f.engine, f.capture, packet);
    require(gpu::decode_submission(gpu::encode_submission(f.capture)) == f.capture,
            "AGC metadata lost in PS5S");
    try {
        validate_agc_submission(f.engine, f.capture, f.tables[0] - 8);
        throw std::runtime_error("accepted packet alias with a captured table");
    } catch (const gpu::Error& error) {
        require(std::string_view(error.reason) == "agc_descriptor_alias" &&
                error.queue_id == 1 && error.draw_index == 10 && error.submit_pc == pc,
                "lost rejected submission identity");
    }
    require(f.capture.resources.size() == 3 &&
                f.capture.resources[0].address == f.tables[0] &&
                f.capture.resources[0].bytes.size() == (600 + 4 + 2) * 8,
            "adjacent dynamic table ranges were not coalesced");
    require(f.capture.resources[0].bytes.front() == 0 &&
                f.capture.resources[0].bytes[f.capture.resources[0].bytes.size() - 8] == 1 &&
                f.capture.resources[0].bytes[f.capture.resources[0].bytes.size() - 5] == 0x30,
            "dynamic table snapshot bytes changed");
    for (const auto [address, bytes] : std::array{
             std::pair{uint64_t{0x300000}, size_t{368}},
             std::pair{uint64_t{0x400000}, size_t{400}}}) {
        const auto it = std::ranges::find(f.capture.resources, address, &gpu::Resource::address);
        std::vector<uint8_t> expected(bytes);
        f.engine.read(address, expected);
        require(it != f.capture.resources.end() && it->bytes.size() == bytes && it->bytes == expected,
                "verified shader resource snapshot missing or changed");
    }
}

void test_rejections_are_transactional() {
    Fixture f;
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "positive capture setup failed");
    const auto before = f.capture.resources;

    auto reject = [&](auto mutate, const char* message) {
        auto candidate = f.capture;
        mutate(candidate.commands.words);
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, candidate, f.state), message);
        require(candidate.resources == before, "rejected capture mutated resources");
    };
    reject([](auto& words) { words[0] ^= 1; }, "wrong indirect header accepted");
    reject([](auto& words) { words[4]++; }, "wrong indirect count accepted");
    reject([](auto& words) { words[1] = 0xdead0000; words[2] = 0; },
           "unowned table range accepted");
    reject([](auto& words) { words[1] = uint32_t(0x52000000); words[2] = uint32_t(0x52000000 >> 32); },
           "command/table overlap accepted");

    auto wrong_cursor = f.capture;
    wrong_cursor.commands.address += 4;
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, wrong_cursor, f.state),
            "wrong capture cursor accepted");
    require(wrong_cursor.resources == before, "wrong cursor changed resources");

    auto wrong_bytes = f.capture;
    wrong_bytes.commands.words[14] ^= 1;
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, wrong_bytes, f.state),
            "changed submitted bytes accepted");
    require(wrong_bytes.resources == before, "changed bytes changed resources");

    f.state.reset(dcb);
    auto reset_capture = f.capture;
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, reset_capture, f.state),
            "reset generation accepted stale capture");
    require(reset_capture.resources == before, "reset failure changed resources");
}

void test_postbaseline_mutations() {
    constexpr size_t sh_header_word = 10, sh_table_lo_word = 11, sh_table_hi_word = 12,
                     sh_count_word = 14;
    auto command_mutation = [&](size_t word, uint32_t value, const char* message) {
        Fixture f;
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
                "postbaseline setup failed");
        const auto before = f.capture.resources;
        auto candidate = f.capture;
        candidate.commands.words[word] = value;
        put(f.engine, f.base + word * sizeof(uint32_t), value);
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, candidate, f.state), message);
        require(candidate.resources == before, "postbaseline command rejection mutated resources");
    };
    command_mutation(sh_header_word, indirect::uc, "postbaseline header accepted");
    command_mutation(sh_count_word, 3, "postbaseline count accepted");
    command_mutation(sh_table_lo_word, uint32_t(services::DirectMemory::base + 0x700000),
                     "postbaseline unowned table accepted");
    command_mutation(sh_table_lo_word, uint32_t(services::DirectMemory::base + 8),
                     "postbaseline command-alias table accepted");

    auto descriptor_mutation = [&](uint64_t address, uint64_t value, const char* message) {
        Fixture f;
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
                "descriptor mutation setup failed");
        const auto before = f.capture.resources;
        auto candidate = f.capture;
        put(f.engine, address, value);
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, candidate, f.state), message);
        require(candidate.resources == before, "descriptor rejection mutated resources");
    };
    descriptor_mutation(dcb + 16, services::DirectMemory::base + 88,
                        "postbaseline cursor mutation accepted");
    descriptor_mutation(dcb + 24, services::DirectMemory::base + 0x10008,
                        "postbaseline down mutation accepted");

    auto table_mutation = [&](std::array<uint32_t, 8> table, const char* message) {
        Fixture f;
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
                "table mutation setup failed");
        const auto before = f.capture.resources;
        put(f.engine, f.tables[1], table);
        auto candidate = f.capture;
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, candidate, f.state), message);
        require(candidate.resources == before, "table rejection mutated resources");
    };
    table_mutation({8, 0x4000, 0, 0, 0, 0, 0, 0}, "SH LO-only table accepted");
    table_mutation({9, 0xcafe0000, 0, 0, 0, 0, 0, 0}, "SH HI-only table accepted");

    {
        Fixture f;
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
                "missing-shader setup failed");
        const auto before = f.capture.resources;
        services::Shader missing;
        auto candidate = f.capture;
        require(!capture_dynamic_submission(f.engine, f.direct, missing, candidate, f.state),
                "missing registered shader accepted");
        require(candidate.resources == before, "missing shader rejection mutated resources");
    }
    {
        Fixture f;
        require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
                "changed-shader setup failed");
        const auto before = f.capture.resources;
        put(f.engine, 0x300000, uint8_t{0x5a});
        auto candidate = f.capture;
        require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, candidate, f.state),
                "changed registered shader accepted");
        require(candidate.resources == before, "changed shader rejection mutated resources");
    }
}

void test_unrelated_reset_and_uncommitted_draw() {
    Fixture f;
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "capture setup failed");
    const auto before = f.capture;
    f.state.reset(0xdeadbeef);
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "unrelated DCB reset discarded live capture authority");
    require(f.capture == before, "unrelated reset changed capture bytes/resources");

    const auto second_packet = f.state.draw(f.engine, {.rdi = dcb, .rsi = 2, .rdx = 0x40000000});
    require(second_packet == 0x5200005c, "second draw emission cursor");
    refresh_capture(f);
    require(!capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "uncommitted second draw was accepted");
    f.state.commit_draw(f.engine, dcb, second_packet, 2);
    require(capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state),
            "committed second draw was rejected");
}

void test_direct_shader_pair_packets() {
    auto direct_case = [&](auto packet, bool valid, const char* message) {
        Fixture f;
        const auto appended = append_agc_packet(f.engine, dcb, packet);
        require(appended == 0x5200005c,
                "direct shader packet append cursor");
        const auto draw_packet = f.state.draw(f.engine, {.rdi = dcb, .rsi = 2, .rdx = 0x40000000});
        require(draw_packet == appended + packet.size() * sizeof(uint32_t),
                "direct shader draw emission cursor");
        f.state.commit_draw(f.engine, dcb, draw_packet, 2);
        refresh_capture(f);
        const auto before = f.capture.resources;
        const auto accepted = capture_dynamic_submission(f.engine, f.direct, f.shaders, f.capture, f.state);
        require(accepted == valid, message);
        if (!valid) require(f.capture.resources == before, "direct shader rejection changed resources");
        else {
            require(f.capture.resources.size() == 3, "direct shader pair changed resource count");
            for (const auto [address, bytes] : std::array{
                     std::pair{f.tables[0], size_t{(600 + 4 + 2) * 8}},
                     std::pair{uint64_t{0x300000}, size_t{368}},
                     std::pair{uint64_t{0x400000}, size_t{400}}}) {
                const auto it = std::ranges::find(f.capture.resources, address, &gpu::Resource::address);
                std::vector<uint8_t> expected(bytes);
                f.engine.read(address, expected);
                require(it != f.capture.resources.end() && it->bytes == expected,
                        "direct shader pair changed resource bytes");
            }
        }
    };
    direct_case(std::array<uint32_t, 3>{0xc0017600, 8, 0x4000}, false, "direct SH LO-only packet accepted");
    direct_case(std::array<uint32_t, 3>{0xc0017600, 9, 0xcafe0000}, false, "direct SH HI-only packet accepted");
    direct_case(std::array<uint32_t, 4>{0xc0027600, 8, 0x4000, 0xcafe0000}, true,
                "complete direct SH pair rejected");
}
}

int main() {
    test_positive_inventory_and_coalescing();
    test_repeated_table_budget_is_transactional();
    test_rejections_are_transactional();
    test_postbaseline_mutations();
    test_unrelated_reset_and_uncommitted_draw();
    test_direct_shader_pair_packets();
}
