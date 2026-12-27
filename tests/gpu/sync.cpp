#include "gpu/completion_label.hpp"
#include "gpu/sync.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_compute.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_flip.hpp"
#include "runtime/agc_patch.hpp"
#include "../runtime/agc_scratch.hpp"

#include <iostream>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("AGC sync mismatch");
}

void reject(auto run, std::string_view reason, std::size_t offset) {
    try {
        run();
    } catch (const Error& e) {
        if (e.offset != offset || e.reason != reason) throw;
        return;
    }
    throw std::runtime_error("invalid AGC synchronization accepted");
}

// Use the runtime helpers to build the two sequences in experiments/live/sync.hpp.
// Only the guest's copy and cursor advance are performed by the fixture.
std::vector<Word> build(Address commands, bool surface) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr Address desc = 0x40000, sp = desc + 0x108, page = 16384;
    const Address base = commands & ~(page - 1);
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](Address address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(desc, std::array<Address, 7>{base, base + page, commands});
    auto dispatch = [&] {
        return agc_compute_dispatch(*engine, {.rdi = desc, .rsi = 3, .rdx = 1, .rcx = 1});
    };
    check(dispatch() == commands);
    for (Word event : {16, 46, 44}) {
        if (surface && event == 44) break;
        agc_event_write(*engine, {.rdi = desc, .rsi = event});
    }
    const Address scratch = commands + (surface ? 9 : 11) * 4;
    const auto words = test_agc_scratch_variant(surface);
    put(scratch, words);
    put(desc + 16, scratch + sizeof(words));
    const Address label = (scratch + 11) & ~Address{7};
    for (const auto& [op, offset] : {std::pair{PatchOp::write, 10}, {PatchOp::wait, 23}, {PatchOp::release, 15}})
        agc_patch(*engine, {.rdi = scratch + 4 * offset, .rsi = label}, op, scratch, surface);
    put(sp + 8, 0x190u);
    agc_acquire(*engine, {.rsp = sp, .rdi = desc, .rsi = 1, .rcx = 0x9000, .r8 = label, .r9 = 32},
                label, surface);
    agc_acquire(*engine, {.rsp = sp, .rdi = desc, .rdx = 0x7fc0, .rcx = surface ? 0x320u : 0xc3a1u,
                          .r8 = 0x100, .r9 = UINT64_MAX}, 0, surface);
    const Address end = dispatch() + 20;
    std::vector<Word> result((end - commands) / 4);
    engine->read(commands, {reinterpret_cast<uint8_t*>(result.data()), result.size() * 4});
    return result;
}

void test_sequence(Address commands, bool surface) {
    auto words = build(commands, surface);
    CommandReducer reducer;
    reject([&]{ reducer.reduce({words, {}}); }, "unsupported_operation", 5);
    const auto events = reducer.reduce_ordered({words, {}}, commands);
    const std::size_t first = surface ? 3 : 4;
    const std::size_t nop = surface ? 9 : 11;
    const Address label = (commands + nop * 4 + 11) & ~Address{7};
    check(events.size() == first + 9);
    check(std::get<CommandEvent>(events.front()).offset == 0);
    check(std::get<CommandEvent>(events.back()).offset == nop + 53);
    auto sync = [&](std::size_t i) { return std::get<SyncEvent>(events[i]); };
    check(sync(1).kind == SyncOp::event_write && sync(1).value == 0x410);
    check(sync(2).kind == SyncOp::event_write && sync(2).value == 46);
    if (!surface) check(sync(3).kind == SyncOp::event_write && sync(3).value == 44);
    const SyncOp kinds[]{SyncOp::nop, SyncOp::write_data, SyncOp::release_mem,
        SyncOp::wait_begin, SyncOp::wait_reg_mem, SyncOp::wait_end,
        SyncOp::acquire_range, SyncOp::acquire_global};
    const std::size_t offsets[]{0, 10, 15, 23, 27, 34, 37, 45};
    for (unsigned i = 0; i < std::size(kinds); ++i) {
        const auto event = sync(first + i);
        check(event.kind == kinds[i] && event.offset == nop + offsets[i]);
    }
    check(sync(first).address == label && sync(first).bytes == 32);
    check(sync(first + 2).action == (surface ? 0x52d : 0x514));
    check(sync(first + 6).address == (label & ~Address{255}));
    check(sync(first + 6).bytes == ((label % 256) > 224 ? 512 : 256));
    check(sync(first + 7).mask == (surface ? 0x320 : 0xc3a1));

    // Events must remain valid after the command buffer is overwritten.
    std::ranges::fill(words, 0);
    SyncState state;
    reject([&]{ state.apply(sync(1), false); }, "sync_incomplete", 5);
    check(!state.active() && !state.value());
    for (std::size_t i = 1; i <= first + 1; ++i) state.apply(sync(i), true);
    check(state.active() && state.label() == label && state.value() == 0);
    reject([&]{ state.apply(sync(first + 2), false); }, "sync_incomplete", nop + 15);
    check(state.value() == 0);
    state.apply(sync(first + 2), true);
    check(state.value() == 1);
    state.apply(sync(first + 3), true);
    auto wait = sync(first + 4);
    wait.value = 0;
    reject([&]{ state.apply(wait, true); }, "sync_wait_failed", nop + 27);
    state.apply(sync(first + 4), true);
    state.apply(sync(first + 5), true);
    reject([&]{ state.apply(sync(first + 7), true); }, "sync_order", nop + 45);
    for (auto i : {6, 7}) {
        const auto acquire = sync(first + i);
        reject([&]{ state.apply(acquire, false); }, "sync_incomplete", acquire.offset);
        state.apply(acquire, true);
    }
    state.finish();
    check(!state.active() && state.label() == label && state.value() == 1);
}

// Use the same queue writers as dt_init. The scratch packet sequence starts
// after the prefix and therefore needs its original guest address.
std::vector<Word> build_frame(Address commands, Word index, bool surface) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr Address desc = 0x40000, page = 16384;
    const Address base = commands & ~(page - 1);
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    const std::array<Address, 7> dcb{base, base + page, commands};
    engine->write(desc, std::bit_cast<std::array<uint8_t, sizeof(dcb)>>(dcb));
    check(agc_reset_queue(*engine, {.rdi = desc, .rsi = 0x3ff, .rdx = 9}) == commands);
    check(agc_set_flip(*engine, {.rdi = desc, .rsi = 1, .rdx = index, .rcx = 1}) == commands + 8);
    const auto body = build(commands + 32, surface);
    const auto end = commands + 32 + body.size() * 4;
    engine->write(commands + 32, {reinterpret_cast<const uint8_t*>(body.data()), body.size()*4});
    engine->write(desc + 16, std::bit_cast<std::array<uint8_t, 8>>(end));
    check(append_agc_packet(*engine, desc, std::array{0xc0012d00u, 6u, 2u}) == end);
    std::vector<Word> result((end + 12 - commands) / 4);
    engine->read(commands, {reinterpret_cast<uint8_t*>(result.data()), result.size()*4});
    return result;
}

void test_frame(Address commands, bool surface) {
    const Word index = surface ? 1 : 0;
    auto words = build_frame(commands, index, surface);
    CommandReducer queue;
    reject([&]{ queue.reduce({words, {}}); }, "unsupported_operation", 0);
    reject([&]{ queue.reduce_ordered({words, {}}, commands); }, "unsupported_operation", 0);
    Word setup[]{0xc0017600, 8, 42};
    queue.reduce({setup, {}});
    const auto frame = queue.reduce_frame({words, {}}, commands);
    const auto last = words.size() - 3;
    std::ranges::fill(words, 0);
    check(frame.reset_state == 9 && frame.flip.offset == 2 && frame.flip.handle == 1);
    check(frame.flip.buffer == index && frame.flip.mode == 1 && !frame.flip.argument);
    const auto& first = std::get<CommandEvent>(frame.events.front());
    check(first.offset == 8 && first.kind == CommandKind::dispatch && !first.get(0x2c08));
    const auto& draw = std::get<CommandEvent>(frame.events.back());
    check(draw.offset == last && draw.kind == CommandKind::draw && draw.count == 6);
    const auto& nop = std::get<SyncEvent>(frame.events.at(surface ? 3 : 4));
    check(nop.offset == (surface ? 17 : 19));
    check(nop.address == ((commands + nop.offset * 4 + 11) & ~Address{7}));
    Word next[]{0xc0012d00, 3, 2};
    check(!queue.reduce({next, {}}).front().get(0x2c08));
}

void test_frame_rejections() {
    constexpr Address commands = 0x123400010000;
    CommandReducer queue;
    Word setup[]{0xc0017600, 8, 42};
    queue.reduce({setup, {}});
    const std::vector<Word> valid{
        0xc0001200, 15, 0xc004105c, 1, 0, 1, 0, 0,
        0xc0017600, 9, 7, 0xc0012d00, 6, 2
    };
    auto words = valid;
    auto run = [&]{ queue.reduce_frame({words, {}}, commands); };
    for (std::size_t i = 0; i < 8; ++i) {
        words[i] = i == 1 ? 16 : i == 4 ? 2 : words[i] ^ 1;
        reject(run, i < 2 ? "unsupported_frame_reset" : "unsupported_frame_flip", i < 2 ? 0 : 2);
        words[i] = valid[i];
    }
    words.resize(8);
    reject(run, "missing_frame_body", 8);
    words.resize(7);
    reject(run, "truncated_packet", 2);
    words.resize(2);
    reject(run, "unsupported_frame_flip", 2);
    words.clear();
    reject(run, "unsupported_frame_reset", 0);
    words = valid;
    words.insert(words.end(), valid.begin(), valid.begin() + 2);
    reject(run, "unsupported_operation", valid.size());
    words = valid;
    words.insert(words.end(), valid.begin() + 2, valid.begin() + 8);
    reject(run, "unsupported_operation", valid.size());

    // A register table overlapping only the prefix still aliases the DCB.
    words = valid;
    words.insert(words.end(), {0xc0036300, Word(commands), Word(commands >> 32), 0x80000000, 1});
    std::array<uint8_t, 8> table{};
    Snapshot snapshots[]{{commands, table}};
    reject([&]{ queue.reduce_frame({words, snapshots}, commands); }, "sync_table_alias", valid.size());
    Word draw[]{0xc0012d00, 3, 2};
    auto previous = queue.reduce({draw, {}}).front();
    check(previous.require(0x2c08) == 42 && !previous.get(0x2c09));
    CommandReducer restricted([](Word reg){ return reg != 0x2c09; });
    reject([&]{ restricted.reduce_frame({valid, {}}, commands); }, "unsupported_register", 8);
    const auto frame = queue.reduce_frame({valid, {}}, commands);
    check(std::get<CommandEvent>(frame.events.front()).require(0x2c09) == 7);
    auto current = queue.reduce({draw, {}}).front();
    check(!current.get(0x2c08) && current.require(0x2c09) == 7);
    check(previous.require(0x2c08) == 42);
}

void test_rejections() {
    constexpr Address commands = 0x123400010000;
    auto words = build(commands, false);
    CommandReducer queue;
    auto run = [&]{ queue.reduce_ordered({words, {}}, commands); };
    reject([&]{ queue.reduce_ordered({words, {}}, commands + 2); }, "invalid_command_range", 0);
    reject([&]{ queue.reduce_ordered({words, {}}, (Address{1} << 48) - 4); },
           "invalid_command_range", 0);
    // Reject a mutation of every header and payload word within the sync
    // transaction. Attribute a malformed payload to the containing packet.
    for (const auto& p : inspect({words, {}})) {
        if (p.opcode == 0x15) continue;
        for (std::size_t i = p.offset; i <= p.offset + p.payload.size(); ++i) {
            words[i] ^= 1;
            try {
                run();
                throw std::runtime_error("corrupted synchronization accepted");
            } catch (const Error& e) {
                check(e.offset == p.offset && e.operation == words[p.offset]);
            }
            words[i] ^= 1;
        }
    }

    // Both release and acquire variants are valid in isolation, but must
    // agree with the prefix that was actually emitted.
    constexpr std::size_t nop = 11;
    words[nop + 16] = 0x52d;
    reject(run, "sync_order", nop + 15);
    words[nop + 16] = 0x514;
    words[nop + 52] = 0x320;
    reject(run, "sync_order", nop + 45);
    words[nop + 52] = 0xc3a1;
    words[nop + 39] = 2;
    reject(run, "sync_acquire_range", nop + 37);
    words[nop + 39] = 1;
    words[nop + 26] += 8; // DCB wrapper names a different address.
    reject(run, "sync_label", nop + 23);
    words[nop + 26] -= 8;
    words.insert(words.begin() + nop + 27, {0xc0017600, 8, 1});
    reject(run, "sync_order", nop + 27);
    words.erase(words.begin() + nop + 27, words.begin() + nop + 30);

    // A failed reduction rolls back earlier SH writes as well as events.
    words.resize(nop + 45);
    words.insert(words.begin(), {0xc0017600, 8, 1});
    reject([&]{ queue.reduce_ordered({words, {}}, commands - 12); }, "incomplete_sync", words.size());
    Word draw[]{0xc0012d00, 3, 2};
    check(!queue.reduce({draw, {}}).front().get(0x2c08));

    auto alias = build(commands, false);
    const auto label = commands + 48;
    const auto offset = alias.size();
    alias.insert(alias.end(), {0xc0036300, Word(label), Word(label >> 32), 0x80000000, 1});
    std::array<uint8_t, 8> table{};
    Snapshot snapshots[]{{label, table}};
    reject([&]{ queue.reduce_ordered({alias, snapshots}, commands); }, "sync_table_alias", offset);
}

void test_generic_draw_policy() {
    constexpr Address commands = 0x123400010000;
    const std::vector<Word> words{
        0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0,
        0xc0012d00, 120, 2};
    CommandReducer queue;
    reject([&] { queue.reduce_frame({words, {}}, commands); }, "unsupported_draw", 8);
    const auto frame = queue.reduce_frame({words, {}}, commands, FramePolicy::generic);
    const auto& draw = std::get<CommandEvent>(frame.events.back());
    check(draw.count == 120 && draw.first_vertex() == 0 && draw.offset == 8);
}

void test_completion_labels() {
    const WordBuffer commands{0x1000, {0, 0}};
    SyncEvent scratch{SyncOp::write_data, 7, 0x1004, 4, 1};
    const auto written = completion_label(scratch, commands);
    check(written && written->bytes == 4 && written->value == 1);
    scratch.kind = SyncOp::release_mem;
    scratch.address += 4;
    reject([&] { completion_label(scratch, commands); }, "completion_label_outside_dcb_scratch", 7);

    scratch.kind = static_cast<SyncOp>(255);
    reject([&] { completion_label(scratch, commands); }, "unsupported_completion_effect", 7);
    SyncEvent release{SyncOp::standalone_release, 9, 0x2000};
    check(!completion_label(release, commands));
    release.standalone_value = 0x123456789abcdef0;
    for (Word select : {1u, 2u}) {
        release.mask = select << 29;
        const auto label = completion_label(release, commands);
        check(label && label->bytes == 4 * select && label->value == release.standalone_value);
    }
    release.address += 4;
    reject([&] { completion_label(release, commands); }, "unsupported_completion_label", 9);
    release.address = Address{1} << 48;
    reject([&] { completion_label(release, commands); }, "buffer_overflow", 0);
    release.address = 0x2000;
    for (Word mask : {0x60000000u, 0x42000000u, 0xa0000000u}) {
        release.mask = mask;
        reject([&] { completion_label(release, commands); }, "unsupported_completion_release_payload", 9);
    }
}

void test_generic_metadata() {
    constexpr Address commands = 0x123400010000;
    const std::vector<Word> words{
        0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0,
        0xc0065800, 0x80000040, 2, 0, 0x123, 0, 0x1234, 0x1e345,
        0xc0064900, 0x06200514, 0x40010000, 0x12345678, 0, 0x12345678, 0, 3,
        0xc0021018, 1, 7, 0};
    CommandReducer queue;
    const auto frame = queue.reduce_frame({words, {}}, commands, FramePolicy::generic);
    const auto& acquire = std::get<SyncEvent>(frame.events[0]);
    check(acquire.kind == SyncOp::standalone_acquire && acquire.address == 0x12300 &&
          acquire.bytes == 2 * 0x100 && acquire.value == 0x1234 && acquire.mask == 0x1e345 &&
          acquire.standalone_words[0] == 0x80000040);
    const auto& release = std::get<SyncEvent>(frame.events[1]);
    check(release.kind == SyncOp::standalone_release && release.standalone_words[0] == 0x06200514 &&
          release.standalone_value == 0x12345678 && release.address == 0x12345678);
    check(frame.rendering_wait && frame.rendering_wait->offset == 24 &&
          frame.rendering_wait->handle == 1 && frame.rendering_wait->index == 7);
}

}

int main() try {
    test_frame(0x123400010000, false);
    test_frame(0x1234000100a4, true);
    test_frame_rejections();
    test_rejections();
    test_sequence(0x123400010000, false);
    test_sequence(0x1234000100c4, true);
    test_generic_draw_policy();
    test_generic_metadata();
    test_completion_labels();
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
}
