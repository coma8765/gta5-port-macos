// Exercise the real native dispatcher before fallback can conceal a failed
// guard, a duplicated prefix or an incorrect stack write.
#include "arm_native.hpp"
#include "native_grouped_image.hpp"
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;
namespace {
constexpr uint64_t data = 0x200000, stack = data+1024, last = code+11;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main() try {
    FexMemory memory;
    std::memcpy(memory.map(code,4096,5), program, sizeof(program));
    auto* host = memory.map(data,4096,6);
    std::memcpy(host,&last,8);
    auto word = [&](uint64_t address) {
        uint64_t value;
        std::memcpy(&value,host+(address-data),8);
        return value;
    };

    arm_native::Dispatcher dispatch;
    uint64_t r[16]{}, pc = code;
    uint8_t lo[256]{}, hi[256]{}, cancel = 0;
    uint32_t flags = 2, mxcsr = 0x1f80;
    uint16_t dirty = 0;
    auto run = [&](unsigned budget = 16) {
        auto block = dispatch.lookup(pc);
        check(block != nullptr, "missing entry");
        return dispatch.execute(block,memory,r,lo,hi,mxcsr,dirty,flags,pc,budget,0,0,cancel);
    };
    r[7] = data;
    r[4] = stack;
    // A declined indirect CALL must not publish a return slot or jump.
    for (auto bad : {uint64_t{0}, data, uint64_t{1} << 47}) {
        r[0] = bad;
        check(!run() && pc == code && r[4] == stack && !word(stack-8), "invalid target");
    }
    r[0] = code+8;
    r[4] = data+4;
    check(!run() && pc == code && r[4] == data+4 && word(data) == last, "bad stack");

    r[4] = stack;
    check(run() == 6 && pc == last && r[4] == stack && r[0] == code+9, "indirect chain");
    check(word(stack-8) == uint64_t(-128) && r[1] == uint64_t(-128), "signed push");

    // Fault on the final memory operand, then resume only that instruction.
    pc = code+2;
    r[7] = data+4093;
    check(run() == 2 && pc == code+5 && r[4] == stack, "fault after retired prefix");
    r[7] = data;
    check(run(1) == 1 && pc == last, "resume final jump");
    r[4] = stack-8;
    pc = code+4;
    check(run(2) == 2 && pc == last && r[4] == stack, "resume pop");

    pc = code;
    r[0] = code+8;
    check(run(1) == 1 && pc == code+8 && r[4] == stack-8 &&
          word(stack-8) == code+2, "call boundary");
    check(run(2) == 2 && pc == code+2 && r[4] == stack, "return boundary");
    check(!dispatch.rejected && dispatch.charges == 14 && !dirty && mxcsr == 0x1f80,
          "cumulative retirement");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
