#include "gpu/commands.hpp"

#include <stdexcept>
#include <string>

using namespace ps5::gpu;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("ordered draw check failed at " + std::to_string(line));
}

using Words = std::vector<Word>;
constexpr Address commands = 0x100000;
auto decode(CommandReducer& queue, const Words& words) {
    return queue.reduce_ordered({words, {}}, commands, DrawSupport::mixed);
}

void reject(CommandReducer& queue, const Words& words, size_t offset) {
    const auto before = queue.register_state();
    try {
        decode(queue, words);
    } catch (const Error& e) {
        check(e.offset == offset && e.operation == words[offset] && queue.register_state() == before);
        return;
    }
    throw std::runtime_error("invalid draw accepted");
}
}

int main() {
    CommandReducer queue;
    const Words mixed{
        0xc0016900, 0x318, 0x1234,
        0xc0017900, 0x24a, 7,
        0xc0012d00, 5, 2,
        0xc0017a00, 0x20000243, 0x400,
        0xc0001300, 12,
        0xc0002f00, 3,
        0xc0012600, 0xffe8, 0xffff,
        0xc0022000, 0x31100, 0x2000, 1,
        0xc0033501, 6, 6, 6, 0x20,
        0xc0016900, 0x318, 0x5678,
        0xc0012d01, 4, 2,
        0xc0022000, 0x1100, 0, 0,
        0xc0031500, 1, 1, 1, 0x41,
        0xc0033500, 3, 0, 3, 0};
    auto events = decode(queue, mixed);
    check(events.size() == 5);
    auto event = [&](size_t i) -> const CommandEvent& { return std::get<CommandEvent>(events.at(i)); };
    check(event(0).offset == 6 && event(0).first_vertex() == 7 && event(0).operands().automatic &&
          event(0).operands().instances == 1 && !event(0).get(0xc243));
    const auto& indexed = event(1).operands();
    check(event(1).is_reduced_draw() && event(1).offset == 23 && indexed.width == 2 &&
          indexed.first == 6 && indexed.capacity == 12 && indexed.bytes == 12 &&
          indexed.address == indexed.base + 12 && indexed.instances == 3 && indexed.initiator == 0x20 &&
          indexed.predicated && indexed.predicate == 0x100002000 && !indexed.automatic);
    check(event(1).require(0xa318) == 0x1234 && event(2).require(0xa318) == 0x5678 &&
          event(2).operands().predicate == indexed.predicate && event(2).operands().automatic &&
          !event(2).operands().bytes && event(2).operands().instances == 3);
    check(event(3).kind == CommandKind::dispatch && event(4).operands().address == indexed.base &&
          !event(4).operands().predicated && event(4).require(0xc243) == 0x400);

    reject(queue, {0xc0002f00, 5, 0xc0033500, 6, 7, 6, 0}, 2);
    reject(queue, {0xc0033500, 1, UINT32_MAX, 1, 0}, 0);
    reject(queue, {0xc0033500, 3, 0, 3}, 0);
    reject(queue, {0xc0042700, 3, 0xfffffffc, 0xffff, 3, 0}, 0);
    reject(queue, {0xc0042700, 3, 1, 0, 3, 0}, 0);
    reject(queue, {0xc0012d01, 3, 2}, 0);
    reject(queue, {0xc0022000, 0x31100, 1, 0}, 0);
    reject(queue, {0xc0002f00, UINT32_MAX, 0xc0012d00, 2, 2}, 2);
    reject(queue, {0xc0004600, 0x410, 0xc0001300, 4}, 2);
    reject(queue, {0xc0017900, 0x24a, UINT32_MAX, 0xc0012d00, 1, 2}, 3);

    // The failed writes above must not change instance count or vertex base.
    const Word pairs[]{0x243, 0x401};
    const Snapshot table{0x2000, {reinterpret_cast<const uint8_t*>(pairs), sizeof pairs}};
    const Words direct{0xc0036400, 0x2000, 0, 0x80000000, 1, 0xc0042700, 6, 0x8000, 0, 4, 0};
    events = queue.reduce_ordered({direct, {&table, 1}}, commands, DrawSupport::mixed);
    check(event(0).operands().width == 4 && event(0).operands().bytes == 16 &&
          event(0).operands().instances == 3 && event(0).first_vertex() == 7);
    events = decode(queue, {0xc0017a00, 0x20000243, 0x442, 0xc0033500, 2, 1, 2, 0});
    check(event(0).require(0xc243) == 0x442 && event(0).operands().width == 1 &&
          event(0).operands().address == 0xffff0000ffe9ull);
    reject(queue, {0xc0017a00, 0x20000243, 0x403}, 0);
    reject(queue, {0xc0002f00, 1, 0xc0012d00, generic_vertex_budget, 2, 0xc0012d00, 1, 2}, 5);
    queue.reset();
    reject(queue, {0xc0033500, 3, 0, 3, 0}, 0);
    try {
        queue.reduce_ordered({direct, {&table, 1}}, commands);
    } catch (const Error& e) {
        check(e.offset == 5);
        return 0;
    }
    throw std::runtime_error("automatic-only consumer accepted indexed work");
}
