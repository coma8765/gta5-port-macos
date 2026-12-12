#include "runtime/session.hpp"

#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ps5::runtime;

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Bytes read(const ps5::content::Tree& tree, const std::string& name) {
    auto file = tree.stat(name);
    check(file && !file->directory && file->size <= 65536, "invalid fixture file " + name);
    return tree.read(name, 0, file->size);
}

Observation compare(const std::filesystem::path& root, Fixture fixture) {
    const bool b = fixture == Fixture::B;
    const std::string name = b ? "B" : "A";
    auto files = ps5::content::open_tree(root);
    auto app = ps5::content::open_tree(root / name);
    auto raw = run_raw(fixture, read(*files, name + ".bin"),
                       b ? read(*files, "service.bin") : Bytes{});
    auto loaded = run_loaded(fixture, *app,
                             b ? read(*app, "libfixture.so") : Bytes{});
    check(raw == loaded, name + " raw and loaded observations differ");
    check(loaded.service == (b ? "test.error" : "test.sum"), name + " service mismatch");
    check(loaded.stack_pointer == 0x7ffeffd0 && loaded.fs == (b ? 0x60000000 : 0),
          name + " invalid stack or TLS");
    check(loaded.resume_pc == (b ? 0x8012ba : 0x400009) && loaded.eax == (b ? 13 : 42),
          name + " unexpected service exit");
    check(loaded.service_tick == 2, name + " unexpected dispatch count before service");
    if (b) {
        check(loaded.caller_result == -22 && loaded.ticks > loaded.service_tick,
              "B did not return -22 to its caller");
    } else {
        check(!loaded.caller_result && loaded.ticks == loaded.service_tick,
              "A continued after service");
    }
    std::cout << name << " " << loaded.service << " eax=" << loaded.eax
              << " ticks=" << loaded.ticks;
    if (loaded.caller_result) std::cout << " caller=" << *loaded.caller_result;
    std::cout << '\n';
    return loaded;
}

void reject_export(const std::filesystem::path& root, const Bytes& wrong, std::string_view expected) {
    auto app = ps5::content::open_tree(root / "B");
    try {
        run_loaded(Fixture::B, *app, wrong);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) == expected) return;
        throw;
    }
    throw std::runtime_error("accepted invalid library as a provider of fixture_error");
}
}

int main(int argc, char** argv) try {
    check(argc == 2 || argc == 3, "expected synthetic fixture root");
    const std::filesystem::path root = argv[1];
    if (argc == 3) {
        auto provider = ps5::content::open_tree(argv[2]);
        reject_export(root, read(*provider, "object.so"), "incompatible_callable");
        return 0;
    }
    auto first = compare(root, Fixture::A);
    compare(root, Fixture::B);
    check(compare(root, Fixture::A) == first, "session state leaked from B");
    auto files = ps5::content::open_tree(root);
    reject_export(root, read(*files, "wrong.so"), "missing fixture_error export");
    check(compare(root, Fixture::A) == first, "failed load contaminated next session");
    return 0;
} catch (const std::runtime_error& error) {
    std::cerr << "session: " << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
} catch (const std::exception& error) {
    std::cerr << "session: " << error.what() << '\n';
    return 1;
}
