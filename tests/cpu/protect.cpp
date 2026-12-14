#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t page = 16 * 1024, base = 0x100000, code = 0x400000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void reject(Engine& cpu, uint64_t address, uint64_t size, unsigned flags) {
    try {
        cpu.protect_data(address, size, flags);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("accepted invalid guest protection");
}

Exit run(Engine& cpu, uint64_t pc, uint64_t destination) {
    auto id = cpu.create({.rip = pc, .rdi = destination});
    return cpu.run(id, 4, std::chrono::steady_clock::now() + 1s);
}

void transitions() {
    auto cpu = unicorn();
    cpu->map(code, page, 5);
    // mov byte ptr [rdi], 42; int3
    cpu->write(code, std::array<uint8_t, 4>{0xc6, 0x07, 0x2a, 0xcc});
    cpu->map(base, 3 * page, 6);
    auto& memory = cpu->memory();
    constexpr auto target = base + page;
    constexpr std::array<uint8_t, 1> marker{7};
    check(!cpu->gpu_readable(target, 1), "mapping alone granted GPU access");
    check(run(*cpu, code, target).reason == Reason::service, "initial store");
    cpu->protect_data(target, page, 4);
    check(cpu->gpu_readable(target, page) && cpu->gpu_readable(target + 7, 12), "GPU subrange");
    check(!cpu->gpu_readable(target - 1, 2) && !cpu->gpu_readable(target + page - 1, 2),
          "GPU permission escaped the protected interval");
    check(!cpu->gpu_readable(target, 0) && !cpu->gpu_readable(target, UINT64_MAX), "GPU range overflow");
    check(memory.write(target - 1, marker) == CopyResult::ok &&
          memory.write(target + page, marker) == CopyResult::ok, "outer fragments changed");
    check(memory.write(target - 1, std::array<uint8_t, 2>{1, 2}) == CopyResult::protected_access,
          "partially protected store succeeded");
    const auto fault = run(*cpu, code, target);
    check(fault.reason == Reason::fault && fault.detail == "write_protected" &&
          fault.fault_address == target, "guest write permission");
    std::array<uint8_t, 2> bytes{};
    check(memory.read(target - 1, bytes) == CopyResult::ok && bytes == std::array<uint8_t, 2>{7, 42},
          "store failure changed data");
    cpu->protect_data(base, 3 * page, 6);
    check(cpu->gpu_readable(base, 3 * page), "joined GPU span");
    check(memory.write(target, marker) == CopyResult::ok &&
          run(*cpu, code, target).reason == Reason::service, "guest write permission restoration");
    check(run(*cpu, target, 0).detail == "execute_protected", "data executable");
    cpu->protect_data(target, page, 4);
    check(cpu->gpu_readable(base, 3 * page), "splitting removed GPU permission");
    check(memory.write(base, marker) == CopyResult::ok &&
          memory.write(target, marker) == CopyResult::protected_access, "checked permission split");
}

void invalid_ranges() {
    auto cpu = unicorn();
    cpu->map(base, page, 6);
    for (unsigned flags : {0, 1, 2, 3, 5, 7, 8}) reject(*cpu, base, page, flags);
    reject(*cpu, base, 0, 4);
    reject(*cpu, base + 4096, page, 4);
    reject(*cpu, base, page - 4096, 4);
    reject(*cpu, UINT64_MAX - page + 1, page, 4);
    reject(*cpu, base, 2 * page, 4); // missing suffix
    cpu->map(base + page, page, 5);
    reject(*cpu, base, 2 * page, 4);
    reject(*cpu, base + page, page, 6);
    auto& memory = cpu->memory();
    constexpr std::array<uint8_t, 1> marker{1};
    check(!cpu->gpu_readable(base, 1) && !cpu->gpu_readable(base + page, 1) &&
          memory.write(base, marker) == CopyResult::ok &&
          memory.write(base + page, marker) == CopyResult::protected_access, "rejected range changed state");

    constexpr auto split = base + 3 * page;
    cpu->map(split, 4096, 6);
    cpu->map(split + 4096, page - 4096, 4);
    cpu->map_tail(split + page, 512);
    reject(*cpu, split, 2 * page, 4);
    check(!cpu->gpu_readable(split, 1) && !cpu->gpu_readable(split + page, 512) &&
          memory.write(split, marker) == CopyResult::ok, "partial page granted access");
    cpu->protect_data(split, page, 6);
    check(cpu->gpu_readable(split, page) && memory.write(split + 4096, marker) == CopyResult::ok,
          "adjacent data pages");
    reject(*cpu, split, 2 * page, 4);
    check(cpu->gpu_readable(split, page) && memory.write(split, marker) == CopyResult::ok,
          "failed update removed earlier permission");
    check(!cpu->began_execution(), "unexpected guest execution");
}
}

int main() try {
    transitions();
    invalid_ranges();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
