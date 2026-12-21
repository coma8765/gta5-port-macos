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

auto prepare() {
    auto engine = cpu::unicorn();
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

int main() try {
    auto cold = prepare();
    cold->protect_data(0x8000, 16384, 4);
    cold->map(0x40000, 4096, 0);
    // Adjacent dynamic mappings share backend storage on restore but
    // retain separate guest boundaries, protections and GPU ownership.
    cold->map(0x50000, 16384, 6);
    cold->map(0x54000, 16384, 6);
    cold->protect_data(0x54000, 16384, 6);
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
    auto restored = prepare();
    checkpoint::Archive{}.save(first.c_str(), {}, [&](auto& ar) { cold->checkpoint_state(ar); });
    checkpoint::Archive{}.load(first.c_str(), {}, [&](auto& ar) { restored->checkpoint_state(ar); });
    checkpoint::Archive{}.save(second.c_str(), {}, [&](auto& ar) { restored->checkpoint_state(ar); });
    require(read_file(first) == read_file(second));
    check_split(*restored);
    restored->map(hole, page, 6);
    require(!restored->gpu_readable(hole, page) && !restored->gpu_writable(hole, page));
    Page fresh = middle;
    require(restored->memory().read(hole, fresh) == cpu::CopyResult::ok && fresh == Page{});
    restored->protect_data(hole, page, 6);
    require(restored->gpu_writable(base, 3 * page));
    require(restored->memory().write(hole, middle) == cpu::CopyResult::ok);
    check_fragments(*restored);
    require(!restored->gpu_readable(0x50000, 1) && restored->gpu_writable(0x54000, 1));
    restored->protect_data(0x54000, 16384, 4);
    require(restored->memory().write(0x50000, tail) == cpu::CopyResult::ok);
    require(restored->memory().write(0x54000, tail) == cpu::CopyResult::protected_access);
    auto incompatible = prepare();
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
