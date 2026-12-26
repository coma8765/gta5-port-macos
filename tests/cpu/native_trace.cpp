#include "arm_native.hpp"
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;

int main(int argc, char**) {
    FexMemory memory;
    constexpr uint8_t image[] = {0x90, 0x90, 0xcc};
    std::memcpy(memory.map(0x100000, 4096, 5), image, sizeof(image));
    arm_native::Dispatcher dispatcher;
    dispatcher.trace_links = true;
    uint64_t r[16]{};
    uint8_t lo[256]{}, hi[256]{}, cancel{};
    uint32_t mxcsr = 0x1f80, flags = 2;
    uint16_t dirty{};
    auto run = [&](uint64_t pc, uint64_t budget, uint64_t expected) {
        const auto start = pc;
        auto n = dispatcher.execute(dispatcher.lookup(pc), memory, r, lo, hi, mxcsr,
                                    dirty, flags, pc, budget, 0, 0, cancel);
        if (n != expected || pc != start + expected || dirty || mxcsr != 0x1f80 || flags != 2)
            throw std::runtime_error("recording changed execution");
    };
    for (unsigned seq = 1; seq <= 4; ++seq) {
        cancel = 1;
        run(0x100000, 2, 0);
        cancel = 0;
        run(0x100000, 0, 0);
        run(0x100000, 2, 2);
        run(0x100000, 1, 1);
        for (unsigned i = 0; i < seq; ++i) run(0x100002, 1, 0);
        if (argc == 2 && seq == PS5_ARM_TRACE_FRAME)
            for (unsigned i = 0; i < 4'000'000; ++i) run(0x100002, 1, 0);
        dispatcher.report_fallbacks(seq);
    }
}
