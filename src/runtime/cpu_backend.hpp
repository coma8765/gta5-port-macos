#pragma once
#include "ps5/cpu.hpp"

namespace ps5::runtime {
enum class Backend { unicorn, batches, native_blocks, rosetta, fex, fex_aot };

inline std::unique_ptr<cpu::Engine> make_engine(Backend backend) {
    if (backend == Backend::fex || backend == Backend::fex_aot)
        return cpu::fexcore(backend == Backend::fex_aot);
    auto engine = cpu::unicorn();
    if (backend == Backend::rosetta) cpu::enable_rosetta(*engine);
    if (backend == Backend::batches || backend == Backend::native_blocks)
        cpu::enable_arm64_batches(*engine);
    if (backend == Backend::native_blocks) cpu::enable_native_blocks(*engine);
    return engine;
}
}
