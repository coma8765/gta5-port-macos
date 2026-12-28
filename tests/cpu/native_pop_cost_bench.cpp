// Synthetic POP cost comparison. Keep dispatch setup, checksums and
// schedule generation outside both timed paths.
#if !defined(NDEBUG) || defined(PS5_ARM_MEMORY_STATS) || defined(PS5_ARM_MEMORY_SAMPLE) || \
    defined(PS5_ARM_OFFSET_STATS) || defined(PS5_ARM_DISPATCH_STATS) || defined(PS5_ARM_WINDOW_REPLAY)
#error "Use Release without diagnostics"
#endif
#include "arm_native.cpp"
#include <chrono>
#include <random>
#include <vector>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;
namespace {
constexpr unsigned extent = 424, width = 48, attempts = 500000;
constexpr unsigned pairs = 24, warmups = 4;
constexpr uint64_t base = 0x200000;
using Clock = std::chrono::steady_clock;

void require(bool ok) {
    if (!ok) throw std::runtime_error("POP cost fixture mismatch");
}

// A restored word names the end of its frame. The loaded frame payload
// selects the next saved slot. The input selects one of two banks of eight
// slots without a conditional branch. All 16 words are within the SP proof.
template<bool Contained>
[[gnu::noinline]] uint64_t batch(Machine& m, uint64_t anchor, uint8_t* proof,
                                const uint8_t* bank, size_t n, uint64_t value) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) {
        const unsigned offset = 8 * (bank[i] + (value & 7));
        uint64_t bp;
        if (!m.read(m.operand<false>(anchor + offset, proof, offset, 8, true), 8, bp))
            return 0;
        const uint64_t addr = bp - width;
        uint8_t* frame = nullptr;
        if constexpr (Contained) {
            // Use the actual restored word. A miss, including unsigned
            // underflow, still needs the original checked lookup.
            const uint64_t displacement = addr - anchor;
            if (m.data_offsets && displacement <= extent - width)
                frame = proof + displacement;
        }
        if (!frame) {
            // Match the outlined call observed on hot graph return edges.
            [[clang::noinline]] frame = m.stack_ram<true, true>(addr, width);
            if (!frame) return 0;
        }
        if (!m.read(m.operand<false>(addr, frame, 0, 8, true), 8, value))
            return 0;
        sum += value;
    }
    return sum;
}

double median(std::array<double, pairs> samples) {
    std::sort(samples.begin(),samples.end());
    return (samples[pairs/2-1] + samples[pairs/2]) / 2;
}
}

int main() try {
    FexMemory memory;
    WindowCache windows;
    uint8_t* bytes = memory.map(base, 4096, 6);
    require(bytes != nullptr);
    uint64_t regs[16]{};
    uint8_t xmm[256]{}, high[256]{}, cancel{};
    Machine m{memory, windows, regs, xmm, high, 0x1f80, 0, 0, 0, 0, 2, cancel, false};
    auto* proof = m.stack_ram<true, false>(base, extent);
    require(proof == bytes && m.stack_ram<true, true>(base + 128, width) == bytes + 128);

    // The first bank fits completely, including an exact high endpoint.
    // The second misses containment but hits the very same warmed BP grant.
    std::mt19937_64 rng(0x1751c3);
    std::array<uint64_t,16> payload{};
    for (unsigned k=0; k<16; ++k) {
        const unsigned shift = k < 8 ? 128 + 32*k + 24*(k==7) : 512 + 32*(k-8);
        const auto bp = base + shift + width;
        require((shift + width <= extent) == (k < 8));
        require(m.stack[1].get(base+shift, width) == bytes+shift);
        payload[k] = (rng() & ~uint64_t{7}) | ((k + (k < 8 ? 3 : 5)) & 7);
        std::memcpy(bytes+8*k, &bp, 8);
        std::memcpy(bytes+shift, &payload[k], 8);
    }

    std::vector<uint8_t> bank(attempts);
    for (unsigned percent : {0u, 1u, 100u}) {
        std::array<double, pairs> a{}, b{}, savings{};
        unsigned wins = 0;
        for (unsigned round = 0; round < warmups+pairs; ++round) {
            const unsigned mismatches = attempts*percent/100;
            std::fill(bank.begin(), bank.end(), 0);
            std::fill_n(bank.begin(), mismatches, 8);
            if (percent == 1) std::shuffle(bank.begin(), bank.end(), rng);
            const uint64_t seed = rng();
            uint64_t expected = 0, lane = seed;
            for (unsigned select : bank) {
                lane = payload[select + (lane & 7)];
                expected += lane;
            }
            require(expected != 0);
            if (round == 0) {
                m.data_offsets = false;
                require(batch<true>(m, base, proof, bank.data(), attempts, seed) == expected);
            }
            m.data_offsets = true;
            // Pair each stream with itself. Each four-pair block uses
            // AB, BA, BA, AB to counterbalance order and linear drift.
            const bool reverse = round%4 == 1 || round%4 == 2;
            double elapsed[2]{};
            for (unsigned j=0; j<2; ++j) {
                const unsigned mode = j ^ unsigned(reverse);
                const auto run = mode ? batch<true> : batch<false>;
                const auto begin = Clock::now();
                const auto checksum = run(m, base, proof, bank.data(), attempts, seed);
                const auto end = Clock::now();
                require(checksum == expected);
                elapsed[mode] = std::chrono::duration<double,std::nano>(end-begin).count()/attempts;
            }
            if (round < warmups) continue;
            const unsigned index = round-warmups;
            a[index]=elapsed[0]; b[index]=elapsed[1];
            savings[index]=a[index]-b[index];
            wins += savings[index] > 0;
            std::printf("PAIR mismatch_pct=%u index=%u order=%s n=%u checksum=%llu cached_ns=%.6f contained_ns=%.6f saved_ns=%.6f\n",
                        percent,index,reverse ? "BA" : "AB",attempts,
                        static_cast<unsigned long long>(expected),a[index],b[index],savings[index]);
        }
        std::printf("SUMMARY mismatch_pct=%u pairs=%u cached_ns=%.6f contained_ns=%.6f paired_saved_ns=%.6f wins=%u\n",
                    percent,pairs,median(a),median(b),median(savings),wins);
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
