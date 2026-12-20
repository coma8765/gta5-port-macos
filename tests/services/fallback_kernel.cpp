#include "services/fallback_kernel.hpp"

using namespace ps5;
using namespace std::chrono_literals;

namespace {
services::Counter::Time now{987654321s};
services::Counter::Time sample() { return now; }

struct NoMemory final : cpu::GuestMemory {
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected_kernel_read");
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected_kernel_write");
    }
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("fallback_kernel_test_failed");
}
}

int main() {
    NoMemory memory;
    const cpu::Registers regs{.rdi = UINT64_MAX, .rsi = UINT64_MAX};
    services::FallbackKernel kernel(sample);
    auto query = [&](std::string_view nid) { return kernel.dispatch(nid, memory, regs); };
    constexpr auto process = "4J2sUJmuHZQ", ticks = "fgxnMeTNUtY";
    constexpr auto frequency = "BNowx2l588E", cpu_id = "g0VTBxfJyu0";
    constexpr std::array<std::string_view, 4> imports{process, ticks, frequency, cpu_id};
    static_assert(services::fallback_kernel_nids == imports);
    check(!query(process) && !query(ticks) && !query(cpu_id));
    check(query(frequency) == services::Counter::frequency());
    now += 999ns;
    check(!query(process));
    now += 1ns;
    check(query(process) == 1 && query(ticks) == query(frequency) / 1'000'000);
    now += 1499999us;
    check(query(process) == 1'500'000 && query(ticks) == query(frequency) * 3 / 2);

    services::FallbackKernel fresh(sample);
    check(!fresh.dispatch(process, memory, regs) && !fresh.dispatch(ticks, memory, regs));
    now += 1s;
    check(fresh.dispatch(process, memory, regs) == 1'000'000 && query(process) == 2'500'000);
    check(fresh.dispatch(ticks, memory, regs) == query(frequency));
    for (auto nid : {"HoLVWNanBBc", "lLMT9vJAck0", "1jfXLRVzisc", "4J2sUJmuHZQ#A#B", ""}) {
        try {
            query(nid);
            throw std::runtime_error("unexpected_kernel_success");
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_fallback_kernel");
        }
    }
}
