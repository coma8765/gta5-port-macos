#include "ps5/cpu.hpp"
#include "checkpoint/archive.hpp"
#include <array>
#include <fstream>
#include <iterator>
#include <string_view>

using namespace ps5;

namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("checkpoint_roundtrip_failed");
}

auto prepare(bool fex) {
    auto engine = fex ? cpu::fexcore() : cpu::unicorn();
    if (fex) cpu::enable_native_instruction_guard(*engine);
    engine->map(0x1000, 4096, 5);
    engine->map(0x4000, 49152, 6);
    engine->map_tail(0x10000, 7);
    // XOR RAX,RAX; STC; INT3; ADC RAX,2; INT3
    constexpr uint8_t code[]{0x48, 0x31, 0xc0, 0xf9, 0xcc, 0x48, 0x83, 0xd0, 0x02, 0xcc};
    engine->write(0x1000, code);
    engine->create({0x1000, 0x8888, 0x4000});
    return engine;
}

std::string read_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    require(stream.good());
    return {std::istreambuf_iterator<char>(stream), {}};
}
}

int main(int argc, char** argv) try {
    const bool fex = argc == 2 && std::string_view(argv[1]) == "--checked-fex";
    require(argc == 1 || fex);
    auto cold = prepare(fex);
    cold->protect_data(0x8000, 16384, 4);
    cold->map(0x40000, 4096, 0);
    // Adjacent dynamic mappings share backend storage on restore but
    // retain separate guest boundaries, protections and GPU ownership.
    cold->map(0x50000, 16384, 6);
    cold->map(0x54000, 16384, 6);
    cold->protect_gpu_readonly(0x54000, 16384);
    cold->map(0x58000, 16384, 6);
    cold->protect_gpu_only(0x58000, 16384);
    cold->write(0x58000, std::array<uint8_t,2>{17,23});
    cold->map(0x5c000, 16384, 0); // adjacent guard, never GPU-visible
    // Split one dynamic GPU allocation, dirtying every page before release.
    constexpr uint64_t base = 0x60000, page = 16384, hole = base + page;
    using Page = std::array<uint8_t, page>;
    Page left, middle, right;
    left.fill(0x11);
    middle.fill(0x22);
    right.fill(0x33);
    cold->map(base, 3 * page, 6);
    cold->protect_data(base, 3 * page, 6);
    require(cold->gpu_writable(base, 3 * page));
    require(cold->memory().write(base, left) == cpu::CopyResult::ok);
    require(cold->memory().write(hole, middle) == cpu::CopyResult::ok);
    require(cold->memory().write(hole + page, right) == cpu::CopyResult::ok);
    cold->unmap_data(hole, page);
    auto check_fragments = [&](cpu::Engine& engine) {
        Page bytes;
        for (auto address : {base, hole + page}) {
            require(engine.gpu_readable(address, page) && engine.gpu_writable(address, page));
            require(engine.memory().read(address, bytes) == cpu::CopyResult::ok);
            require(bytes == (address == base ? left : right));
        }
    };
    auto check_split = [&](cpu::Engine& engine) {
        check_fragments(engine);
        Page bytes;
        require(!engine.gpu_readable(hole, page) && !engine.gpu_writable(hole, page));
        require(!engine.gpu_readable(base, 3 * page));
        require(engine.memory().read(hole, bytes) == cpu::CopyResult::unmapped);
        require(engine.memory().write(hole, middle) == cpu::CopyResult::unmapped);
    };
    check_split(*cold);
    constexpr uint64_t device = 0x80000;
    auto check_device = [&](cpu::Engine& engine) {
        Page bytes;
        for (auto at : {device,device+2*page}) {
            require(engine.gpu_readable(at,page) && engine.gpu_writable(at,page));
            require(engine.memory().read(at,bytes) == cpu::CopyResult::protected_access);
            require(engine.memory().write(at,middle) == cpu::CopyResult::protected_access);
            engine.read(at,bytes);
            require(bytes == (at == device ? left : right));
        }
        require(!engine.gpu_readable(device,3*page));
        require(!engine.gpu_writable(device+page,page));
        require(engine.memory().read(device+page,bytes) == cpu::CopyResult::unmapped);
    };
    if (fex) {
        cold->map_gpu_only(device,3*page);
        cold->write(device,left);
        cold->write(device+page,middle);
        cold->write(device+2*page,right);
        cold->unmap_data(device+page,page);
        check_device(*cold);
    }
    cold->create({0x1000, 0x8888, 0x4000});
    auto run = [](cpu::Engine& engine) {
        auto exit = engine.run(0, 10000, std::chrono::steady_clock::now() + std::chrono::seconds(1));
        require(exit.reason == cpu::Reason::service);
        return exit.state;
    };
    require(run(*cold).rip == 0x1005);
    cold->set_double_result(1, 17.25);
    constexpr uint8_t tail[]{7};
    cold->write(0x10006, tail);

    char dir[] = "cpu-checkpoint-XXXXXX";
    require(mkdtemp(dir));
    const auto first = std::string(dir) + "/first", second = std::string(dir) + "/second";
    auto restored = prepare(fex);
    checkpoint::Archive{}.save(first.c_str(), {}, [&](auto& ar) { cold->checkpoint_state(ar); });
    checkpoint::Archive{}.load(first.c_str(), {}, [&](auto& ar) { restored->checkpoint_state(ar); });
    checkpoint::Archive{}.save(second.c_str(), {}, [&](auto& ar) { restored->checkpoint_state(ar); });
    require(read_file(first) == read_file(second));
    // Host limits do not change the checkpoint wire image. Both modes
    // must restore ordinary archives without an ABI conversion.
    const auto trial = std::string(dir) + "/trial";
    checkpoint::Archive{true}.save(trial.c_str(), {}, [&](auto& ar) { cold->checkpoint_state(ar); });
    require(read_file(first) == read_file(trial));
    auto larger = prepare(fex);
    checkpoint::Archive{true}.load(first.c_str(), {}, [&](auto& ar) { larger->checkpoint_state(ar); });
    check_split(*larger);
    unlink(trial.c_str());

    auto rejects = [](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const std::runtime_error& e) { require(e.what() == reason); return; }
        throw std::runtime_error("checkpoint_limit_not_enforced");
    };
    if (cpu::fexcore_primary_available()) {
        auto aliased = cpu::fexcore();
        aliased->map_gpu_only(device,page);
        aliased->write(device,left);
        require(aliased->map_gpu_alias(device+page,device,page));
        rejects("unsupported_checkpoint_engine_state", [&] {
            checkpoint::Archive{}.save(trial.c_str(), {}, [&](auto& ar) { aliased->checkpoint_state(ar); });
        });
        Page bytes;
        aliased->read(device+page,bytes);
        require(bytes == left && !std::ifstream(trial));
        require(aliased->unmap_gpu_aliases(std::array{device,device+page},page));
    }
    if (fex) {
        check_device(*restored);
        restored->protect_data(device, page, 6);
        Page bytes;
        require(restored->memory().read(device,bytes) == cpu::CopyResult::ok && bytes == left);
        restored->map_gpu_only(device+page,page);
        restored->read(device+page,bytes);
        require(bytes == Page{});
        restored->unmap_data(device+page,page);
        restored->protect_gpu_only(device,page);
        check_device(*restored);
        auto plain = prepare(false);
        rejects("checkpoint_cpu_mismatch", [&] {
            checkpoint::Archive{}.load(first.c_str(), {}, [&](auto& ar) { plain->checkpoint_state(ar); });
        });
        rejects("checkpoint_requires_fresh_engine", [&] {
            checkpoint::Archive{}.load(first.c_str(), {}, [&](auto& ar) { restored->checkpoint_state(ar); });
        });
        bool published{};
        const cpu::GpuWriteRange fence{base,page};
        require(cold->defer_gpu_writes({&fence,1}, [&] { published = true; }));
        rejects("unsupported_checkpoint_engine_state", [&] {
            checkpoint::Archive{}.save(trial.c_str(), {}, [&](auto& ar) { cold->checkpoint_state(ar); });
        });
        require(!published);
        cold->finish_gpu_writes();
        require(published);
    }
    // Reuse the generated backend/version and tail fields. Stop parsing
    // before restore so the size checks need no multi-GiB host allocation.
    const auto valid = read_file(first);
    std::array<uint8_t, sizeof(unsigned) + sizeof(uint64_t) + 1> cpu_header;
    std::memcpy(cpu_header.data(), valid.data() + sizeof(checkpoint::Digest), cpu_header.size());
    for (bool extended : {false, true}) {
        const uint64_t file_cap = (extended ? 5ull : 3ull) << 30;
        const uint64_t mapping_cap = (extended ? 4ull : 2ull) << 30;
        const uint64_t count_cap = extended ? 262144 : 131072;
        auto load = [&] {
            auto target = prepare(fex);
            checkpoint::Archive{extended}.load(trial.c_str(), {}, [&](auto& ar) { target->checkpoint_state(ar); });
        };
        // Sparse oversized files must fail the stat check before allocation.
        std::ofstream(trial, std::ios::binary).close();
        require(truncate(trial.c_str(), static_cast<off_t>(file_cap + 1)) == 0);
        rejects("checkpoint_invalid", load);
        unlink(trial.c_str());
        auto limits = [&](uint64_t count, uint64_t total, std::string_view error) {
            checkpoint::Archive{}.save(trial.c_str(), {}, [&](auto& ar) {
                ar(cpu_header, count);
                if (!total) return;
                // Charge an absent 64 KiB chunk, then a second mapping.
                uint64_t start = 0x100000, end = start + 65536;
                unsigned flags = 6;
                bool gpu = false, present = false;
                ar(start, end, flags, gpu, present);
                start = end;
                end += total - 65536;
                ar(start, end, flags, gpu);
                // Omit the next presence bit. An exact fit must get this far.
            });
            rejects(error, load);
            unlink(trial.c_str());
        };
        limits(count_cap, 0, "checkpoint_invalid");
        limits(count_cap + 1, 0, "checkpoint_mapping_count");
        limits(2, mapping_cap, "checkpoint_invalid");
        limits(2, mapping_cap + 4096, "checkpoint_mapping_range");
    }
    check_split(*restored);
    restored->map(hole, page, 6);
    require(!restored->gpu_readable(hole, page) && !restored->gpu_writable(hole, page));
    Page fresh = middle;
    require(restored->memory().read(hole, fresh) == cpu::CopyResult::ok && fresh == Page{});
    restored->protect_data(hole, page, 6);
    require(restored->gpu_writable(base, 3 * page));
    require(restored->memory().write(hole, middle) == cpu::CopyResult::ok);
    check_fragments(*restored);
    require(!restored->gpu_readable(0x50000, 1) && restored->gpu_readable(0x54000, page));
    require(!restored->gpu_writable(0x54000, 1));
    require(restored->memory().write(0x54000, tail) == cpu::CopyResult::ok);
    require(restored->gpu_writable(0x58000,page) && !restored->gpu_readable(0x5c000,1));
    std::array<uint8_t,2> gpu_data{};
    require(restored->memory().read(0x58000,gpu_data) == cpu::CopyResult::protected_access);
    restored->read(0x58000,gpu_data);
    require(gpu_data[0] == 17 && gpu_data[1] == 23);
    restored->protect_data(0x54000, page, 6);
    require(restored->gpu_writable(0x54000, page));
    restored->protect_data(0x54000, 16384, 4);
    require(restored->memory().write(0x50000, tail) == cpu::CopyResult::ok);
    require(restored->memory().write(0x54000, tail) == cpu::CopyResult::protected_access);
    auto incompatible = prepare(fex);
    incompatible->write(0x1000, tail);
    bool mismatch = false;
    try {
        checkpoint::Archive{}.load(first.c_str(), {}, [&](auto& ar) { incompatible->checkpoint_state(ar); });
    } catch (const std::runtime_error& error) {
        mismatch = std::string_view(error.what()) == "checkpoint_code_mismatch";
    }
    require(mismatch);
    auto reject = [&](checkpoint::Digest identity) {
        bool visited = false, rejected = false;
        try {
            checkpoint::Archive{}.load(first.c_str(), identity, [&](auto&) { visited = true; });
        } catch (const std::runtime_error&) { rejected = true; }
        require(rejected && !visited);
    };
    reject({1}); // valid file, different guest or ABI
    auto damaged = read_file(first);
    damaged[48] ^= 1;
    std::ofstream(first, std::ios::binary).write(damaged.data(), damaged.size());
    reject({});
    std::ofstream(first, std::ios::binary).write(damaged.data(), 17);
    reject({});
    unlink(first.c_str());
    unlink(second.c_str());
    rmdir(dir);

    require(restored->double_arg(1) == 17.25);
    require(restored->gpu_readable(0x8000, 1) && !restored->gpu_writable(0x8000, 1));
    require(restored->memory().write(0x8000, tail) == cpu::CopyResult::protected_access);
    auto expected = run(*cold), actual = run(*restored);
    require(expected.rax == 3 && actual.rax == expected.rax && actual.fs == expected.fs &&
            actual.rip == expected.rip && actual.rsp == expected.rsp);
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
