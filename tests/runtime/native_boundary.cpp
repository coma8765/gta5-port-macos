#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"

#include <array>
#include <fstream>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime;

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    const auto plan = loader::plan("eboot.bin", [&](auto) { return bytes; });
    auto prefix = verify_native_prefix(plan, bytes);
    for (unsigned budget : {0, 16}) {
        auto engine = cpu::unicorn();
        const auto& main = plan.modules.front();
        for (const auto& s : main.module.segments) {
            auto address = main.bias + s.vaddr;
            engine->map(address & ~4095ull, 4096, s.flags);
            engine->write(address, std::span(bytes).subspan(s.offset, s.filesz));
        }
        PreparedStartup startup;
        relocate(*engine, plan, startup);
        engine->map(0x70000000, 4096, 5);
        engine->write(0x70000000, std::array<uint8_t, 2>{0xcc, 0xcc});
        engine->map(0x7ffee000, 8192, 6);
        auto fs = native_tls(*engine, plan, 0x60000000);
        startup.entry = native_entry(*engine, plan, bytes, std::array{main.name},
                                     0x7fff0000, fs, 0x70000000, 0x70000001);
        Result result;
        run_prepared(*engine, startup, result, {budget},
                     std::chrono::steady_clock::now() + std::chrono::seconds(1));
        std::array<uint8_t, 4> marker{};
        engine->read(0x806200, marker);
        if (marker != std::array<uint8_t, 4>{}) return 1;
        if (!budget) {
            if (result.executed || result.dispatches || result.reason != "dispatch_limit") return 1;
        } else if (!result.executed || result.reason != "unresolved_call" ||
                   result.target != "probe" || result.exit.trap_pc != 0x71000000 ||
                   result.exit.state.rip != 0x71000001 || result.return_pc != prefix.resume_pc ||
                   prefix.resume_pc != 0x802019 || result.module != main.name) return 1;
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
