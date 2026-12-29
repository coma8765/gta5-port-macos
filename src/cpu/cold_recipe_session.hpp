#pragma once

#include "cold_cache.hpp"

namespace ps5::cpu {
class FexMemory;
namespace cold {
class Compiler;
namespace cache {

// The CPU owner calls prepare once at the first reached immutable PC and
// finish at teardown. No borrowed guest allocation survives either call.
class Session {
    Key key{};
    bool started{};
    void select(Compiler&, FexMemory&, uint64_t);
    void publish(std::unique_ptr<Compiler>&, FexMemory&);
public:
    Result input, output;
    uint64_t preparation_ns{}, hinted{};
    bool inspected() const { return started; }
    void prepare(Compiler&, FexMemory&, uint64_t pc) noexcept;
    void finish(std::unique_ptr<Compiler>&, FexMemory&) noexcept;
};

}
}
}
