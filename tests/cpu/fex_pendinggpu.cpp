#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t load = 0x180000, store = load + 16, stream = load + 32;
constexpr uint64_t data = 0x100004000, page = 4096, edge = data + 2 * page;
constexpr uint64_t target = edge + 128, label = data + 64;
constexpr uint64_t old = 0x1122334455667788ULL, fresh = 0x8877665544332211ULL;
using Word = std::array<uint8_t, 8>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

std::vector<Exit> exercise(Engine& cpu, bool profile) {
    cpu.map(load, page, 5);
    cpu.map(data, 4 * page, 6);
    cpu.protect_data(data, 4 * page, 6);
    cpu.write(load, std::array<uint8_t, 4>{0x48,0x8b,7,0xcc});  // mov rax,[rdi]
    cpu.write(store, std::array<uint8_t, 4>{0x48,0x89,7,0xcc}); // mov [rdi],rax
    std::vector<uint8_t> block;
    for (unsigned i = 0; i < 32; ++i)
        block.insert(block.end(), {0x48,0x8b,7, 0x83,0xc2,1}); // mov rax,[rdi]; add edx,1
    block.push_back(0xcc);
    cpu.write(stream, block);

    unsigned seq = 0, joins = 0;
    std::vector<Exit> exits;
    auto put = [&](uint64_t address, uint64_t value) {
        cpu.write(address, std::bit_cast<Word>(value));
    };
    auto get = [&](uint64_t address) {
        Word bytes{};
        cpu.read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto run = [&](uint64_t pc, uint64_t address, uint64_t value, const char* name = nullptr) {
        const auto thread = cpu.create({.rip=pc, .rax=value, .rdi=address});
        if (profile && name) {
            std::fprintf(stderr, "PENDING_CASE %u %s\n", seq, name);
            cpu.profile_frame(seq++);
        }
        auto e = cpu.run(thread, 128, std::chrono::steady_clock::now() + 3s);
        if (profile && name) cpu.profile_frame(seq++);
        check(e.reason == Reason::service && e.trap_pc == pc + (pc == stream ? 192 : 3),
              "unexpected pending GPU exit");
        exits.push_back(e);
        return e.state;
    };
    auto drain = [&](unsigned expected) {
        cpu.finish_gpu_writes();
        cpu.finish_gpu_writes();
        check(joins == expected, "wrong publication count");
    };

    // Warm both load/store translations before arming a new dependency.
    // Check the final byte of a qword, then the first byte on the next page.
    for (bool split : {false, true}) {
        const uint64_t at = split ? edge - 4 : target;
        const unsigned offset = split ? 4 : 7;
        const std::array fence{GpuWriteRange{at + offset, 1}};
        for (bool write : {false, true}) {
            run(store, at, old);
            check(run(load, at, 0).rax == old, "warm read");
            const auto before = joins;
            check(cpu.defer_gpu_writes(fence, [&] {
                ++joins;
                check(get(at) == old, "guest store preceded publication");
                cpu.write(at + offset, std::array<uint8_t, 1>{0xab});
            }), "arm overlap");
            check(joins == before && !cpu.defer_gpu_writes(fence, [] {}), "replaced or eager publication");
            auto bytes = std::bit_cast<Word>(old);
            bytes[offset] = 0xab;
            const auto expected = write ? fresh : std::bit_cast<uint64_t>(bytes);
            auto r = run(write ? store : load, at, fresh, split ? (write ? "split_store" : "split_load")
                                                                : (write ? "warm_store" : "warm_load"));
            check(joins == before + 1 && r.rax == expected && get(at) == expected,
                  "missed GPU hazard or stale guest value");
            drain(before + 1);
        }
    }

    // A single page tag is conservative. The precise hook must not drain
    // adjacent bytes, while the adjacent page should run entirely in FEX.
    put(edge - 8, old);
    put(target - 8, fresh);
    put(target, old);
    run(stream, edge - 8, 0);
    run(load, target, 0);
    const auto before = joins;
    const std::array frame{GpuWriteRange{target, 8}, GpuWriteRange{label, 8, 2}};
    put(label, 1);
    run(load, label, 0);
    check(cpu.defer_gpu_writes(frame, [&] {
        ++joins;
        check(get(label) == 1, "virtual ticket leaked into callback");
        put(label, 2);
        put(target, fresh);
    }), "arm frame");
    auto independent = run(stream, edge - 8, 0, "independent");
    check(independent.rax == old && independent.rdx == 32 && joins == before, "independent stream stalled");
    check(run(load, target - 8, 0, "adjacent").rax == fresh && joins == before, "same-page gap stalled");
    check(run(load, label, 0, "poll").rax == 2 && joins == before, "ticket poll waited");
    run(store, label, 99, "ack");
    check(run(load, label, 0).rax == 99 && joins == before, "ticket acknowledgement waited");
    check(run(load, target, 0, "dependent").rax == fresh && joins == before + 1, "missing frame publication");
    drain(before + 1);
    check(get(label) == 99, "late publication overwrote acknowledgement");

    // A failed callback is sticky even after its ranges have been cleared.
    unsigned attempts = 0;
    check(cpu.defer_gpu_writes(std::array{GpuWriteRange{target, 8}}, [&] {
        ++attempts;
        throw std::runtime_error("pending_renderer_failed");
    }), "arm failure");
    const auto thread = cpu.create({.rip=load, .rdi=target});
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        try {
            if (attempt == 2) cpu.finish_gpu_writes();
            else cpu.run(thread, 128, std::chrono::steady_clock::now() + 3s);
            throw std::runtime_error("lost GPU failure");
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "pending_renderer_failed" && attempts == 1,
                  "GPU failure changed or retried");
        }
    }
    return exits;
}
}

int main() try {
    auto reference = unicorn(), trial = fexcore();
    const auto a = exercise(*reference, false);
    const auto b = exercise(*trial, true);
    check(a.size() == b.size(), "exit count mismatch");
    for (size_t i = 0; i < a.size(); ++i)
        check(state(a[i]) == state(b[i]), "pending GPU guest state mismatch");
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
