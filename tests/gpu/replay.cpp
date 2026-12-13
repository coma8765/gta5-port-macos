#include "gpu/capture.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("synthetic replay mismatch");
}

static CapturedDraw record(Word fence) {
    return {
        .submit_pc = 0x1040, .flip_pc = 0x1060,
        .commands_address = 0x1100, .shader_address = 0x1148, .texture_address = 0x100002000,
        .commands = {0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1, 0xc0012d00, 3, 2,
                     0xc0064900, fence, 0, 0, 0, 0, 0, 0},
        .shader = {0x7e0002ff, 0x3f800000, 0x020f0100, 0x01030000, 0x01030100, 0x01030001},
        .texture = {42},
        .texture_version = 1,
        .sync = {{{SyncKind::submit, fence}, {SyncKind::complete, fence},
                  {SyncKind::flip, fence}, {SyncKind::discard, fence}}}
    };
}

int main() {
    Capture input{17, {record(7), record(8), record(9)}};
    input.draws[1].sync[3].kind = SyncKind::presented;
    input.draws[2].texture[0] = 99;
    input.draws[2].texture_version = 2;
    input.draws[2].shader[1] = 0x3f000000;
    for (int pass = 0; pass < 2; ++pass) {
        unsigned calls = 0;
        check(replay(input, [&](const Frame& frame) {
            check(frame.draw.fence == 7 + calls);
            check(frame.draw.texture[0] == (calls == 2 ? 99 : 42));
            check(frame.texture_version == (calls == 2 ? 2 : 1));
            check(frame.shaders.gain == (calls == 2 ? .5f : 1.f));
            ++calls;
            return 0;
        }) == 0);
        check(calls == 3);
    }
    unsigned calls = 0;
    check(replay(input, [&](const Frame&) { return ++calls == 2 ? 77 : 0; }) == 77);
    check(calls == 2);

    // The texture straddles the last eight command bytes and first eight
    // shader bytes. Matching aliases are valid in both address orders.
    auto alias = record(7);
    alias.texture_address = alias.commands[4] = 0x1140;
    alias.commands[5] = 0;
    alias.texture = {0, 0, 0, 0, 0, 0, 0, 0, 0xff, 2, 0, 0x7e, 0, 0, 0x80, 0x3f};
    check(replay(Capture{1, {alias}}, [&](const Frame& frame) {
        check(frame.draw.texture == alias.texture);
        return 0;
    }) == 0);

    // Even the last record must be checked before the first renderer callback.
    auto rejects = [&](auto mutate, std::string_view reason, std::size_t offset) {
        auto copy = input;
        mutate(copy, copy.draws.back());
        try {
            replay(copy, [](const Frame&) -> int { throw std::runtime_error("partial replay"); });
        } catch (const Error& e) {
            check(reason == e.reason && offset == e.offset);
            check(e.stage != nullptr);
            if (e.draw_index)
                check(*e.draw_index == 2 && e.queue_id == 17 && e.submit_pc == copy.draws.back().submit_pc);
            return e;
        }
        throw std::runtime_error("invalid capture accepted");
    };
    rejects([](Capture& c, auto&){ c.queue_id = 0; }, "invalid_capture_queue", 0);
    rejects([](Capture& c, auto&){ c.draws.clear(); }, "invalid_capture_count", 0);
    rejects([](Capture& c, auto&){ c.draws.resize(max_capture_draws + 1); }, "invalid_capture_count", 0);
    rejects([](auto&, auto& d){ d.flip_pc = 0; }, "missing_capture_pc", 2);
    rejects([](auto&, auto& d){ d.commands_address = UINT64_MAX - 70; }, "command_range", 2);
    rejects([](auto&, auto& d){ d.shader_address = UINT64_MAX - 22; }, "shader_range", 2);
    rejects([](auto&, auto& d){ d.texture_address = UINT64_MAX - 14; }, "texture_range", 2);
    rejects([](auto&, auto& d){ d.shader_address = d.commands_address; }, "snapshot_conflict", 2);
    for (auto byte : {7, 15}) {
        rejects([&](auto&, auto& d) {
            d = alias;
            d.commands[11] = 9;
            d.texture_version = 2;
            for (auto& event : d.sync) event.fence = 9;
            d.texture[byte] ^= 1;
        }, "snapshot_conflict", 2);
    }
    auto fault = rejects([](auto&, auto& d){ d.texture_address += 16; }, "missing_range", 0);
    check(fault.address == 0x100002000 && fault.bytes == 16 && fault.word_address == 0x1100);
    fault = rejects([](auto&, auto& d){ d.texture_version = 1; }, "texture_version_mismatch", 2);
    check(std::string_view(fault.stage) == "metadata" && !fault.operation && !fault.word_address);
    for (Word tail : {0u, 0xffff4900u}) {
        fault = rejects([&](auto&, auto& d){
            d.commands[7] = 0xc001ff00;
            d.commands[10] = tail;
        }, "unsupported_operation", 7);
        check(fault.draw_index == 2 && std::string_view(fault.stage) == "packet");
        check(fault.operation == 0xc001ff00 && fault.word_address == 0x111c);
    }
    fault = rejects([](auto&, auto& d){ d = record(8); }, "stale_fence", 11);
    check(fault.operation == 8 && fault.word_address == 0x112c);
    rejects([](auto&, auto& d){ d.commands[8] = 4; }, "unsupported_draw", 7);
    fault = rejects([](auto&, auto& d){ d.shader[2] |= 1; }, "unsupported_texture_slot", 2);
    check(fault.draw_index == 2 && std::string_view(fault.stage) == "fragment");
    check(fault.operation == 0x020f0101 && fault.word_address == 0x1150);
    fault = rejects([](auto&, auto& d){ d.shader[4] = 0; }, "unsupported_vertex_opcode", 1);
    check(fault.draw_index == 2 && std::string_view(fault.stage) == "vertex");
    check(fault.operation == 0 && fault.word_address == 0x1158);
    fault = rejects([](auto&, auto& d){ std::swap(d.sync[1], d.sync[2]); }, "invalid_sync_order", 9);
    check(std::string_view(fault.stage) == "sync" && !fault.operation && !fault.word_address);
    rejects([](auto&, auto& d){ d.sync[3].kind = SyncKind::flip; }, "invalid_sync_order", 11);
    for (unsigned i = 0; i < 4; ++i)
        rejects([i](auto&, auto& d){ ++d.sync[i].fence; }, "sync_fence_mismatch", 8 + i);
}
