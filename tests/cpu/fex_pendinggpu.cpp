#include "ps5/cpu.hpp"
#include "../../src/cpu/zero_snapshot.hpp"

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
constexpr uint64_t byte_load = load + 8;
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

void snapshot_edges(Engine& cpu, bool accelerated) {
    constexpr uint64_t start = data + 32 * page, bytes = 4 * page, split = start + bytes;
    auto& memory = cpu.memory();
    const auto expected = std::bit_cast<Word>(fresh);
    cpu.map(start, bytes, 6);
    cpu.map(split, bytes, 6);
    cpu.map(start - page, page, 5);
    cpu.map_tail(split + bytes, 64);
    cpu.write(split - 4, expected);
    check(!memory.compare_snapshot(split - 8, expected), "CPU-only mapping accepted");
    cpu.protect_data(start, bytes * 2, 6);
    // A single checked interval covers two adjacent backing allocations.
    check(!memory.compare_snapshot(split - 4, expected), "crossed shared backing");
    Word observed{};
    check(memory.read(split - 4, observed) == CopyResult::ok && observed == expected,
          "crossing snapshot fallback failed");
    check(!memory.compare_snapshot(start - page, expected) &&
          !memory.compare_snapshot(split + bytes, expected) &&
          !memory.compare_snapshot(UINT64_MAX - 3, expected) &&
          !memory.compare_snapshot(start, {}), "invalid snapshot accepted");
    cpu.write(split - expected.size(), expected);
    const auto match = memory.compare_snapshot(split - expected.size(), expected);
    auto stale = expected;
    stale.back() ^= 1;
    const auto mismatch = memory.compare_snapshot(split - expected.size(), stale);
    check(accelerated ? match == true && mismatch == false : !match && !mismatch,
          "snapshot equality or fallback mismatch");
    const auto zeros = zero_snapshot();
    check(!memory.compare_snapshot(split - 127, zeros.first(128)), "zero crossed backing");
    constexpr auto base = start + 3;
    for (size_t length : {1, 15, 16, 127, 128, 129, 4095, 4096, 4097, 8321}) {
        const auto part = zeros.first(length);
        const auto same = memory.compare_snapshot(base, part);
        check(accelerated ? same == true : !same, "zero snapshot mismatch");
        for (size_t offset : {size_t{0}, length / 2, length - 1}) {
            cpu.write(base + offset, std::array<uint8_t, 1>{0x80});
            const auto changed = memory.compare_snapshot(base, part);
            check(accelerated ? changed == false : !changed, "missed changed byte");
            cpu.write(base + offset, zeros.first(1));
        }
    }
    cpu.protect_gpu_readonly(start, bytes);
    check(!memory.compare_snapshot(start, zeros.first(page)), "zero GPU read-only accepted");
    check(!memory.compare_snapshot(split - expected.size(), expected), "GPU read-only accepted");
}

std::vector<Exit> exercise(Engine& cpu, bool profile) {
    cpu.map(load, page, 5);
    cpu.map(data, 4 * page, 6);
    cpu.protect_data(data, 4 * page, 6);
    cpu.write(load, std::array<uint8_t, 4>{0x48,0x8b,7,0xcc});  // mov rax,[rdi]
    cpu.write(byte_load, std::array<uint8_t, 4>{0x0f,0xb6,7,0xcc}); // movzx eax,byte [rdi]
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

    // Reject ticket aliases before coalescing. A rejected submission must
    // leave no pending callback or virtual value on a previously warm page.
    check(run(load, label, 0).rax == 99, "ticket warmup");
    auto unexpected = [&] { ++joins; };
    for (auto other : {GpuWriteRange{label - 1, 2}, GpuWriteRange{label + 7, 1},
                       GpuWriteRange{label + 8, 8, 3}}) {
        check(!cpu.defer_gpu_writes(std::array{other, frame.back()}, unexpected),
              "accepted ambiguous ticket");
    }
    check(!cpu.defer_gpu_writes(std::array{GpuWriteRange{label + 1, 8, 2}}, unexpected),
          "accepted misaligned ticket");
    check(run(load, label, 0).rax == 99, "rejected ticket became visible");
    drain(before + 1);

    // Partial guest accesses, host copies and an unpolled guest store must
    // wait for real publication, even after warming the original mapping.
    enum class Access { partial, host_read, host_write, unpolled_store };
    for (auto kind : {Access::partial, Access::host_read, Access::host_write, Access::unpolled_store}) {
        run(store, label, 1);
        check(run(load, label, 0).rax == 1, "ticket rearm warmup");
        const auto prior = joins;
        check(cpu.defer_gpu_writes(frame, [&] {
            ++joins;
            check(get(label) == 1, "ticket modified before publication");
            put(label, 2);
            put(target, fresh);
        }) && joins == prior, "ticket rearm");
        Word bytes = std::bit_cast<Word>(old);
        switch (kind) {
        case Access::partial:
            check(run(byte_load, label, 0).rax == 2, "partial ticket read");
            break;
        case Access::host_read:
            check(run(load, label, 0).rax == 2 && joins == prior, "ticket poll retired early");
            check(cpu.memory().read(label, bytes) == CopyResult::ok &&
                  std::bit_cast<uint64_t>(bytes) == 2, "host ticket read");
            break;
        case Access::host_write:
            check(cpu.memory().write(label, bytes) == CopyResult::ok, "host ticket write");
            break;
        case Access::unpolled_store:
            run(store, label, old);
            break;
        }
        check(joins == prior + 1, "ticket access skipped retirement");
        drain(prior + 1);
        const auto expected = kind == Access::partial || kind == Access::host_read ? 2 : old;
        check(get(label) == expected, "ticket access lost publication order");
    }

    // Downgrade a warmed writable mapping while a publication is pending.
    // The callback must still have write permission, but the next guest
    // store must fault until the owner restores the mapping.
    run(store, target, old);
    check(run(load, target, 0).rax == old, "protection warmup");
    const auto prior = joins;
    check(cpu.defer_gpu_writes(std::array{GpuWriteRange{target, 8}}, [&] {
        ++joins;
        check(cpu.memory().write(target, std::bit_cast<Word>(fresh)) == CopyResult::ok,
              "protection preceded publication");
    }) && joins == prior, "arm protection fence");
    check(!cpu.memory().compare_snapshot(target, std::bit_cast<Word>(old)) &&
          !cpu.memory().compare_snapshot(label, Word{}) &&
          !cpu.memory().compare_snapshot(label, zero_snapshot().first(8)) && joins == prior,
          "snapshot bypassed or retired GPU fence");
    cpu.protect_data(data, 4 * page, 4);
    check(joins == prior + 1 && !cpu.gpu_writable(target, 8), "protection skipped retirement");
    drain(prior + 1);
    check(!cpu.memory().compare_snapshot(target, std::bit_cast<Word>(fresh)), "protected snapshot");
    check(run(load, target, 0).rax == fresh, "stale protected read");
    const auto writer = cpu.create({.rip=store, .rax=old, .rdi=target});
    const auto fault = cpu.run(writer, 128, std::chrono::steady_clock::now() + 3s);
    check(fault.reason == Reason::fault && fault.detail == "write_protected" &&
          fault.fault_address == target && get(target) == fresh, "stale writable translation");
    exits.push_back(fault);
    cpu.protect_data(data, 4 * page, 6);
    run(store, target, old);
    check(run(load, target, 0).rax == old, "writable translation not restored");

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
            check(!cpu.memory().compare_snapshot(target, Word{}) && attempts == 1,
                  "snapshot bypassed sticky GPU failure");
        }
    }
    return exits;
}
}

int main() try {
    auto reference = unicorn(), trial = fexcore();
    snapshot_edges(*reference, false);
    snapshot_edges(*trial, true);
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
