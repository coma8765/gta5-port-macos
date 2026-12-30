#include "services/scoped_system.hpp"
#include "scoped_service_fixture.hpp"
#include <cstring>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("system service check at line " + std::to_string(line));
}
}

int main() {
    test::ServiceFixture::Memory memory;
    auto& bytes = memory.pages[0];
    bytes.fill(0xaa);
    ScopedPlatform platform;
    const auto& [name, disable, enable, report, load] = scoped_platform_nids;
    auto call = [&](std::string_view nid, uint64_t id = 0, uint64_t out = 0, uint64_t size = 0) {
        return platform.dispatch(nid, memory, {.rdi=id, .rsi=out, .rdx=size});
    };
    constexpr uint32_t invalid = 0x80a10003;
    const auto original = bytes;
    check(call(name, 5, 32, 65) == invalid && call(name, 6, 32, 64) == invalid);
    check(call(name, 6, 0, 65) == invalid && call(name, 6, UINT64_MAX, 65) == invalid);
    check(call(name, 6, 4032, 65) == invalid && call(name, 6, 1, UINT64_MAX) == invalid);
    check(bytes == original);
    check(!call(name, 6, 32, 300));
    check(bytes[31] == 0xaa && bytes[332] == 0xaa);
    check(std::memcmp(bytes.data()+32, "PS5", 4) == 0);
    check(std::all_of(bytes.begin()+35, bytes.begin()+332, [](auto b) { return !b; }));
    check(!call(name, 6, 4031, 65) && !bytes.back());

    check(!platform.music_disabled && !platform.abnormal_reports);
    check(!call(disable) && !call(disable) && platform.music_disabled);
    check(!call(report) && !call(report, UINT64_MAX));
    auto inspect = [](bool disabled, uint64_t reports) { check(disabled && reports == 2); };
    platform.checkpoint(inspect);
    check(!call(enable) && !call(enable) && !platform.music_disabled);
    ScopedPlatform other;
    check(!other.abnormal_reports && !other.music_disabled);

    check(call(load) == invalid && call(load, 4095) == invalid && call(load, UINT64_MAX) == invalid);
    bytes.fill('a');
    bytes[1025] = 0;
    check(call(load, 1) == invalid && call(load, 1025) == invalid && call(load, 4095) == invalid);
    auto stop = [&](uint64_t at, std::string_view reason) {
        try { call(load, at, UINT64_MAX); }
        catch (const std::runtime_error& e) { check(reason == e.what()); return; }
        check(false);
    };
    std::memcpy(bytes.data()+4091, "exit", 5);
    stop(4091, "scoped_exit");
    stop(4090, "unsupported_scoped_load_exec");
}
