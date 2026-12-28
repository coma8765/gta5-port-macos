// Compare the same generated graph with and without the indexed grants.
#include "arm_native.cpp"

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, page = 4096;
constexpr uint64_t input = data+page, output = data+2*page;
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed proof mismatch");
}
struct State {
    uint64_t pc{}, retired{}, regs[16]{};
    uint32_t flags{2};
    std::vector<uint8_t> bytes;
    bool operator==(const State&) const = default;
};
struct Case {
    unsigned loop{}, index{}, budget{256};
    uint64_t sp{data}, src{input}, dst{output};
    bool body{}, protect{}, fence{}, cancel{};
};

struct Fixture {
    FexMemory mem;
    Dispatcher dispatcher;
    Fixture() {
        auto* text = mem.map(code, page, 5);
        for (auto span : spans)
            std::memcpy(text + (span.pc-code), span.bytes.data(), span.bytes.size());
    }

    State run(Case cfg) {
        State result;
        result.bytes.resize((cfg.loop == 5 ? 40 : 3)*page);
        auto* backing = mem.map(data, result.bytes.size(), 6);
        auto* stack = backing + (cfg.sp-data);
        std::memcpy(stack, &cfg.index, 4);
        std::memcpy(stack+8, &cfg.src, 8);
        std::memcpy(stack+16, &cfg.dst, 8);
        for (unsigned j = 0; j < page; ++j) backing[page+j] = uint8_t(j+3);
        if (cfg.loop == 5) backing[page+65536] = 111;
        if (cfg.protect) mem.protect(output, page, 4);
        if (cfg.fence) mem.fence_gpu_pages(std::array<GpuWriteRange,1>{{{output+5, 1}}});
        check(dispatcher.admit(mem));
        result.pc = code + 128*cfg.loop + (cfg.body ? 12 : 0);
        result.regs[4] = cfg.sp;
        uint32_t mxcsr = 0x1f80;
        uint16_t dirty{};
        uint8_t cancel = cfg.cancel;
#ifdef PS5_ARM_MEMORY_STATS
        dispatcher.memory_stats = {};
#endif
        result.retired = dispatcher.execute(dispatcher.lookup(result.pc), mem, result.regs,
            nullptr, nullptr, mxcsr, dirty, result.flags, result.pc, cfg.budget, 0, 0, cancel, false, true);
        std::memcpy(result.bytes.data(), backing, result.bytes.size());
        if (cfg.fence) mem.release_gpu_pages();
        mem.unmap_data(data, result.bytes.size(), []{});
        return result;
    }
};
}

int main() {
    setenv("PS5_EXPERIMENT_ARM_RUNTIME", "1", 1);
    unsetenv("PS5_EXPERIMENT_ARM_DATA_OFFSETS");
    unsetenv("PS5_EXPERIMENT_ARM_DIRECT_MEMORY");
    Fixture control;
    setenv("PS5_EXPERIMENT_ARM_DIRECT_MEMORY", "1", 1);
    Fixture fast;
    auto compare = [&](Case cfg, int direct = -1) {
        auto expected = control.run(cfg);
        auto actual = fast.run(cfg);
        check(actual == expected);
#ifdef PS5_ARM_MEMORY_STATS
        auto& counts = fast.dispatcher.memory_stats.loop;
        check(!control.dispatcher.memory_stats.loop.accesses);
        if (direct >= 0) check(counts.accesses == unsigned(direct));
        if (direct > 0) check(counts.validations == (cfg.loop == 5 ? 4 : 2) && counts.denials == 0);
#endif
        return actual;
    };
    for (unsigned k = 0; k < 3; ++k) {
        unsigned start = k == 1 ? 15 : 0;
        auto result = compare({.loop=k,.index=start}, k == 2 ? 16 : 32);
        check(result.pc == code + k*128 + 96);
        for (unsigned i = 0; i < 16; i += k == 2 ? 2 : 1) {
            const auto offset = i * (k == 2 ? 4 : 1);
            check(result.bytes[2*page+offset] == offset+3);
        }
        for (unsigned budget = 0; budget <= 200; ++budget)
            compare({.loop=k,.index=start,.budget=budget});
    }
    compare({.index=16}, 0);
    compare({.index=UINT32_MAX}, 0);
    compare({.src=UINT64_MAX-3}, 0);
    compare({.sp=data+128,.body=true}, 32);
    compare({.index=16,.body=true}, 0);
    compare({.dst=data}, 0);          // Index aliased by output.
    compare({.dst=data+16}, 0);
    compare({.dst=data+8}, 0);        // Pointer spill aliased by output.
    compare({.dst=input+1}, 32);      // Current store feeds next load.
    compare({.dst=output-8}, 32);     // Crosses a page in one allocation.
    for (bool fence : {false, true}) {
        auto r = compare({.dst=output-8,.protect=!fence,.fence=fence}, 0);
        check(r.bytes[2*page-1] == 10 && r.bytes[2*page] == 0 && r.bytes[0] == 8);
    }
    compare({.cancel=true}, 0);
    compare({.loop=3}, 0);
    compare({.loop=4}, 0);
    auto chunks = compare({.loop=5,.budget=1000000,.dst=data+19*page}, 2*65537);
    check(chunks.bytes[19*page+65536] == 111);
    compare({.loop=6}, 32);           // RIP-relative array base.
    compare({}, 32);                  // No retained grant after remap.
}
