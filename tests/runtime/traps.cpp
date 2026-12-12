#include "runtime/bounded.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace ps5;
using namespace ps5::loader;

static Provider service(std::string name, uint64_t pc) {
    return {{{}, 0, {}, SymbolKind::function, name}, ProviderSource::runtime, pc};
}

static void boundary(const runtime::Result& result, uint64_t pc, const char* reason) {
    if (!result.executed || result.stage != "boundary" || result.reason != reason ||
        result.target != "work" || result.exit.trap_pc != pc || result.exit.state.rip != pc + 1)
        throw std::runtime_error("unexpected trap in " + result.module + ": " + result.reason);
}

int main(int argc, char** argv) {
    if (argc != 2) throw std::runtime_error("expected fixture directory");
    auto run = [&](const char* name, std::vector<Provider> providers) {
        std::ifstream file(std::filesystem::path(argv[1]) / name, std::ios::binary);
        if (!file) throw std::runtime_error("missing trap fixture");
        std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
        return runtime::run_generated(name, [&](std::string_view) { return bytes; },
                                      {std::move(providers), {}});
    };

    auto mixed = run("mixed", {service("work", 0x70000000)});
    if (mixed.reason == "unicorn_host_cache_unavailable") return 77;
    boundary(mixed, 0x70000000, "service_boundary");

    constexpr uint64_t first = 0x71000000;
    auto work = service("work", first), other = service("other", first);
    auto conflict = run("pair", {work, other});
    if (conflict.executed || conflict.dispatches || conflict.reason != "ambiguous_trap")
        throw std::runtime_error("different identities shared a trap");

    // Hold relocation order fixed and swap which import is deferred.
    boundary(run("pair", {work}), first, "service_boundary");
    boundary(run("pair", {other}), first + 1, "unresolved_call");
    boundary(run("occupied", {}), first + 4 * 4096, "unresolved_call");
}
