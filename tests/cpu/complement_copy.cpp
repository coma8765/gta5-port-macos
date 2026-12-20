#include "ps5/cpu.hpp"
#include "instruction_pattern.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>

#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::cpu {
extern thread_local unsigned deadline_polls, complement_batches;
extern thread_local uint32_t observed_flags;
namespace rosetta { extern thread_local unsigned corrupt_reply, last_requests, last_hits; }
}

using namespace ps5::cpu;
using Clock = std::chrono::steady_clock;

namespace {
bool translated{}, guarded{}, native_batches{};
uint64_t elapsed{};
constexpr uint64_t code = 0x100000, stack = 0x200000, data = 0x300000, direct = data + 0x3000;
constexpr uint64_t sp = stack + 0x800;
constexpr uint8_t counter = uint8_t(-32), pointer = uint8_t(-28), flag = uint8_t(-7);
constexpr unsigned length = 7000;

template<bool update>
auto program() {
    Pattern<132> p;
    p.emit({0x48,0x63,0x44,0x24,counter,0x48,0x3d});  // movsxd rax,[rsp+index]; cmp rax,length
    p.word(length);
    p.emit({0x0f,0x83}); p.branch(update ? 121 : 67);  // jae done
    auto lea_direct = [&] {
        p.emit({0x48,0x8d,0x05});                     // lea rax,[rip+direct]
        p.word(int32_t(direct - (code + p.cursor + 4)));
    };
    if constexpr (update) {
        p.emit({0x48,0x63,0x4c,0x24,counter});
        lea_direct();
        p.emit({0x0f,0xb6,0x04,0x08,0x48,0x8b,0x4c,0x24,pointer,
                0x48,0x63,0x54,0x24,counter,0x0f,0xb6,0x0c,0x11,
                0x83,0xf1,0xff,0x0f,0xb6,0xc9,0x39,0xc8}); // Compare input and inverted output.
        p.emit({0x0f,0x84}); p.branch(100);
        p.emit({0x48,0x63,0x4c,0x24,counter});
        lea_direct();
        p.emit({0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2,
                0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,counter,
                0x88,0x14,0x08,0xc6,0x44,0x24,flag,1});
        if (p.cursor != 100) throw std::runtime_error("fixture branch");
        p.emit({0xe9}); p.branch(105);
    } else {
        p.emit({0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,counter,
                0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2,0x48,0x63,0x4c,0x24,counter});
        lea_direct();
        p.emit({0x88,0x14,0x08});
    }
    p.emit({0x8b,0x44,0x24,counter,0x83,0xc0,1,0x89,0x44,0x24,counter,0xe9});
    p.branch(0);
    if (p.cursor != (update ? 121 : 67)) throw std::runtime_error("fixture width");
    p.emit({0x9c,0x5f,0xcc}); // pushfq; pop rdi; int3
    return p.code;
}

enum class PatternMode { stable, varying, alternate, edit_source, edit_old };

struct Observation {
    Reason reason;
    uint64_t pc, rsp, rax, rcx, rdx, flags;
    unsigned polls;
    std::array<uint8_t, 32> locals;
    std::vector<uint8_t> backing;
    bool operator==(const Observation&) const = default;
};

template<bool update>
Observation run(bool batched, uint64_t quantum, uint64_t checkpoint,
                                  uint64_t indirect = data, bool all_equal = false,
                                  bool full = false, uint64_t service_stop = 0, unsigned repeats = 1,
                                  PatternMode pattern = PatternMode::stable) {
    auto cpu = unicorn();
    if (batched && native_batches) enable_arm64_batches(*cpu);
    else if (batched && translated) enable_rosetta(*cpu);
    else if (batched) enable_loop_batching(*cpu);
    if (batched && guarded) enable_native_instruction_guard(*cpu);
    cpu->map(code, 0x1000, 1);
    cpu->map(data, 0x5000, 6);
    cpu->map(stack, 0x1000, 6);
    cpu->write(code, program<update>());
    std::vector<uint8_t> initial(0x5000);
    for (unsigned i = 0; i < length; ++i) {
        initial[i] = static_cast<uint8_t>(i*13);
        initial[direct-data+i] = (all_equal || i%5) ? ~initial[i] : initial[i];
    }
    Exit end;
    for (unsigned repeat = 0; repeat < repeats; ++repeat) {
        cpu->write(sp - 32, std::array<uint8_t, 32>{});
        if (pattern == PatternMode::varying || pattern == PatternMode::alternate) {
            // Touch both windows. Alternating versions must be reusable.
            for (auto at : {17, 5017})
                initial[(update ? direct - data : 0) + at] =
                    uint8_t(pattern == PatternMode::alternate ? repeat % 2 : repeat);
        }
        cpu->write(data, initial);
        cpu->write(sp - 28, std::bit_cast<std::array<uint8_t, 8>>(indirect));
        const auto id = cpu->create({.rip = code, .rsp = sp, .rdx = 0xf00df00fdeadULL});
        if (service_stop) cpu->set_service_stop(id, service_stop);
        deadline_polls = complement_batches = 0;
        const auto deadline = Clock::now() + std::chrono::seconds(1);
        const auto start = Clock::now();
        bool first = true;
        do {
            end = cpu->run(id, quantum, deadline, checkpoint);
            if (first && end.reason == Reason::budget &&
                (pattern == PatternMode::edit_source || pattern == PatternMode::edit_old)) {
                // The first request includes this byte, but the first budget
                // cannot consume it. Flip exactly one operand before resuming.
                auto at = (pattern == PatternMode::edit_old ? data : update ? direct : data) + 1501;
                cpu->write(at, std::array<uint8_t, 1>{uint8_t(initial[at - data] ^ 1)});
            }
            first = false;
        } while (full && end.reason == Reason::budget);
        elapsed += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        if (full && end.reason != Reason::service) throw std::runtime_error("benchmark trap");
    }
    Observation snapshot{end.reason, end.state.rip, end.state.rsp, end.state.rax, end.state.rcx,
                         end.state.rdx, observed_flags, deadline_polls, {},
                         std::vector<uint8_t>(initial.size())};
    cpu->read(sp - 32, snapshot.locals);
    cpu->read(data, snapshot.backing);
    return snapshot;

}

template<bool update>
void controls() {
    auto compare = [](uint64_t budget, uint64_t stop = 0, uint64_t indirect = data, bool all_equal = false) {
        if (run<update>(true, budget, stop, indirect, all_equal) !=
            run<update>(false, budget, stop, indirect, all_equal))
            throw std::runtime_error("complement loop state mismatch");
    };
    for (const unsigned budget : {1,14,15,16,17,18,27,28,29,30,31,42,1023,1024,1025,2048,4096,16384}) {
        compare(budget);
        compare(budget, 0, data, true);
    }
    compare(4096, code + 45);
    if (run<update>(true, 4096, 0, data, false, false, code + 45) !=
        run<update>(false, 4096, 0, data, false, false, code + 45))
        throw std::runtime_error("byte loop crossed a service stop");
    for (unsigned q = 990; q < 1070; ++q) {
        compare(q);
        compare(q, 0, data, true);
    }
    compare(4096, 0, direct + 5); // overlapping read/write ranges
    compare(4096, 0, sp - 64);   // aliases frame
    compare(4096, 0, data + 0x4ff0); // partially unmapped operand
    const auto scalar = run<update>(false, 16384, 0, data, false, true);
    if (complement_batches) throw std::runtime_error("scalar control batched");
    const auto batch = run<update>(true, 16384, 0, data, false, true);
    if (!complement_batches || scalar != batch || batch.reason != Reason::service)
        throw std::runtime_error("completed byte loop differs");
    if (!translated && !native_batches) return;
    for (auto pattern : {PatternMode::stable, PatternMode::varying, PatternMode::alternate,
                         PatternMode::edit_source, PatternMode::edit_old}) {
        if (!update && pattern == PatternMode::edit_old) continue;
        const unsigned repeats = pattern == PatternMode::edit_source || pattern == PatternMode::edit_old ? 1 : 5;
        auto reference = run<update>(false, 16384, 0, data, false, true, 0, repeats, pattern);
        auto actual = run<update>(true, 16384, 0, data, false, true, 0, repeats, pattern);
        const unsigned expected = pattern == PatternMode::stable ? 2 :
            pattern == PatternMode::alternate ? 4 : pattern == PatternMode::varying ? 10 : 3;
        if (actual != reference || rosetta::last_requests != expected || !rosetta::last_hits)
            throw std::runtime_error("reply reuse mismatch");
    }
}
}

template<bool update>
void benchmark(PatternMode pattern) {
    for (unsigned mode = 0; mode < 4; ++mode) {
        translated = mode == 2;
        native_batches = mode == 3;
        elapsed = 0;
        run<update>(mode != 0, 16384, 0, data, false, true, 0, 100, pattern);
        std::printf("update=%d varying=%d mode=%s ns_per_loop=%llu\n", update, pattern == PatternMode::varying,
                    mode == 0 ? "scalar" : translated ? "rosetta" : native_batches ? "arm64" : "batched", elapsed / 100);
    }
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        for (auto pattern : {PatternMode::stable, PatternMode::varying}) {
            benchmark<false>(pattern);
            benchmark<true>(pattern);
        }
        return 0;
    }
    const std::string_view option = argc == 2 ? argv[1] : "";
    native_batches = option == "--arm64" || option == "--arm64-guard";
    guarded = option == "--rosetta-guard" || option == "--arm64-guard";
    translated = option == "--rosetta" || option == "--rosetta-guard";
    if (native_batches || translated) {
        auto cpu = unicorn();
        const auto select = native_batches ? enable_arm64_batches : enable_rosetta;
        const auto other = native_batches ? enable_rosetta : enable_arm64_batches;
        select(*cpu);
        select(*cpu);
        try {
            other(*cpu);
            throw std::runtime_error("conflicting CPU backends accepted");
        } catch (const std::logic_error& error) {
            if (std::string_view(error.what()) != "conflicting_batch_backends") throw;
        }
    }
    if (translated) {
        auto initial = run<true>(false, 0, 0);
        for (unsigned corruption : {1, 2}) {
            rosetta::corrupt_reply = corruption;
            auto rejected = run<true>(true, 4096, 0);
            if (rejected.reason != Reason::fault || rejected.pc != code ||
                rejected.locals != initial.locals || rejected.backing != initial.backing)
                throw std::runtime_error("corrupt reply committed");
        }
        rosetta::corrupt_reply = 0;
    }
    controls<false>();
    controls<true>();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
