#pragma once
#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

namespace ps5::services {
// One registry per session. Registration does not execute a destructor.
class ConstructorServices {
    struct Destructor {
        uint64_t callback, argument, dso;
    };
    std::vector<Destructor> destructors;
    // Only mutex type 2 is supported. Handles are one-based indices.
    std::vector<uint32_t> mutexes;
public:
    // The caller checks the guest call frame and executable callback range.
    void invoke(cpu::Engine&, unsigned thread, const loader::Binding&,
                const cpu::Registers&, uint64_t trap);
};
}
