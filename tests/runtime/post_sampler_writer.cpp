#include "runtime/agc_post_sampler_writer.hpp"
#include "runtime/agc_post_sampler_tail.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_payload.hpp"
#include "services/memory.hpp"

#include <stdexcept>
#include <bit>

using namespace ps5::runtime;

static int exercise_operation(const PostSamplerWriter& prototype,
                              const CommandAllocation& allocation) {
    auto engine = ps5::cpu::preparation_engine();
    constexpr uint64_t sp = 0x100008, base = 0x300000, dcb = 0x200000;
    constexpr uint64_t current = base + 56, top = base + 4 * 1024 * 1024;
    engine->map(sp - 8, 16384, 6);
    engine->map(base, 4 * 1024 * 1024, 6);
    engine->protect_data(base, 4 * 1024 * 1024, 6);
    engine->map(dcb, 4096, 6);
    auto put = [&](uint64_t at, uint64_t value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    const std::array<uint64_t, 7> descriptor{base, top, current, top - 3 * 4096, 0, 0, 0};
    engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(descriptor)>>(descriptor));
    constexpr uint64_t header = (uint64_t{0x8c} << 32) | 0xc00c7600;
    put(base, header);
    put(base, header);

    auto writer = prototype;
    writer.allocation = {dcb, base, allocation.generation, current, top - 3 * 4096};
    writer.reserved_end = current + 56;
    writer.index = 0;
    writer.calls[0].rsp = sp;
    writer.calls[1].rsp = sp + 32;
    writer.calls[1].output = sp + 48;
    writer.calls[2].rsp = sp + 32;
    writer.pin.origin.allocation = writer.allocation;
    writer.profile.intermediary = sp + 0x780;
    writer.profile.call_return = 0x200100;
    writer.profile.intermediary_return = 0x200000 + 0x1c85f;
    writer.pin.target = writer.profile.intermediary;
    writer.pin.receiver = sp + 0x500;
    writer.pin.origin.invocation = sp + 0x600;
    writer.pin.producer_frame = sp + 0x700;
    writer.pin.intermediary_frame = sp + 0x780;
    writer.update_return = 0x200200;
    put(writer.pin.intermediary_frame, writer.pin.origin.invocation);
    put(writer.pin.intermediary_frame + 8, writer.profile.call_return);
    put(writer.pin.origin.invocation + 8, writer.update_return);
    put(writer.pin.origin.invocation - 0x20, writer.pin.receiver);
    put(writer.pin.producer_frame, writer.pin.intermediary_frame);
    put(writer.pin.producer_frame + 8, 0x200000 + 0x1c87c);
    put(writer.calls[0].rsp + 0x68, writer.calls[0].rsp + 0x98);
    put(writer.calls[0].rsp + 0x70, 0x200000 + 0x24edd);

    ps5::cpu::Registers reserve{};
    reserve.rsp = sp;
    reserve.rdi = dcb;
    reserve.rsi = 0x8c;
    reserve.rcx = 12;
    if (ps5::runtime::agc_primitive_reserve(*engine, reserve, current) != current)
        return 10;
    writer.advance();
    std::array<uint8_t, 8> cursor{};
    engine->read(dcb + 16, cursor);
    if (std::bit_cast<uint64_t>(cursor) != current + 56)
        return 11;

    ps5::cpu::Registers payload{};
    payload.rsp = sp + 32;
    payload.rdi = sp + 48;
    payload.rsi = current;
    payload.rdx = 1;
    put(payload.rsp + 40, current);
    if (ps5::runtime::agc_payload(*engine, payload, 0x8c))
        return 12;
    std::array<uint8_t, 8> payload_output{};
    engine->read(payload.rdi, payload_output);
    if (std::bit_cast<uint64_t>(payload_output) != current + 8)
        return 13;
    writer.advance();

    ps5::cpu::Registers copy{};
    copy.rsp = sp + 32;
    copy.rbp = sp + 0x68;
    copy.rdi = current + 8;
    copy.rsi = base + 8;
    copy.rdx = 48;
    put(copy.rsp + 8, current);
    auto word = [&](uint64_t at) {
        std::array<uint8_t, 8> bytes{};
        if (engine->memory().read(at, bytes) != ps5::cpu::CopyResult::ok) return uint64_t{};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (!writer.copy_matches(*engine, copy, writer.profile, 0x200000, dcb,
                             base, current, current + 56, word))
        return 14;
    if (writer.copy_matches(*engine, copy, writer.profile, 0x200000, dcb,
                            base, current, current, word)) return 15;
    put(writer.pin.producer_frame + 8, writer.profile.intermediary_return);
    if (writer.copy_matches(*engine, copy, writer.profile, 0x200000, dcb,
                            base, current, current + 56, word)) return 16;
    put(writer.pin.producer_frame + 8, 0x200000 + 0x1c87c);
    std::array<uint8_t, 48> source{};
    source.fill(0xa7);
    engine->write(base + 8, source);
    if (ps5::services::guest_memcpy(engine->memory(), current + 8, base + 8, 48) != current + 8)
        return 17;
    std::array<uint8_t, 48> destination{};
    engine->read(current + 8, destination);
    return destination == source ? 0 : 18;
}

int main() {
    PostSamplerPrimitive primitive;
    primitive.calls.resize(4);
    primitive.calls.front().rsp = 0x4f00;
    primitive.pin.origin.allocation = {0x100, 0x2000, 7, 0x9000, 0x8800};
    primitive.pin.producer_frame = 0x50a8;
    primitive.pin.intermediary_frame = 0x50c8;
    const CommandAllocation allocation{0x100, 0x2000, 7, 0x9000, 0x8800};
    PlatformCall sh{Service::sh_direct, 1, 2, 0x5110, 0x100, 0x24793, 0x900000, 0x23010};
    PlatformCall payload{Service::payload, 3, 4, 0x5130, 0x5140, 0x100, 0x900000, 0x27e00};
    PlatformCall copy{Service::copy, 5, 6, 0x5110, 0, 0, 48, 0};
    auto writer = PostSamplerWriter::rebase(sh, payload, copy, primitive, 0x5110, allocation);
    if (writer.calls.size() != 3 || writer.calls[0].rsp != 0x5010 ||
        writer.calls[1].rsp != 0x5030 || writer.calls[1].output != 0x5040 ||
        writer.calls[0].length != sh.length || writer.calls[0].options != sh.options ||
        writer.calls[1].source != payload.source || writer.calls[1].length != payload.length ||
        writer.calls[1].options != payload.options || writer.calls[2].length != 48)
        return 1;
    auto word = [](uint64_t) { return uint64_t{}; };
    ps5::cpu::Registers state{};
    state.rsp = writer.calls[0].rsp;
    if (!writer.selects(0, state, writer.calls[0].trap_pc, writer.calls[0].return_pc,
                        allocation.descriptor, allocation.base, allocation.generation,
                        allocation.end, allocation.tail, false, word)) return 3;
    if (writer.selects(0, state, writer.calls[0].trap_pc, writer.calls[0].return_pc + 1,
                       allocation.descriptor, allocation.base, allocation.generation,
                       allocation.end, allocation.tail, false, word)) return 4;
    writer.advance();
    state.rsp = writer.calls[1].rsp;
    if (!writer.selects(1, state, writer.calls[1].trap_pc, writer.calls[1].return_pc,
                        allocation.descriptor, allocation.base, allocation.generation,
                        writer.reserved_end, allocation.tail, false, word)) return 5;
    writer.advance();
    state.rsp = writer.calls[2].rsp;
    if (writer.selects(2, state, writer.calls[2].trap_pc, writer.calls[2].return_pc,
                       allocation.descriptor, allocation.base, allocation.generation,
                       allocation.end, allocation.tail, false, word)) return 6;
    if (!writer.selects(2, state, writer.calls[2].trap_pc, writer.calls[2].return_pc,
                        allocation.descriptor, allocation.base, allocation.generation,
                        writer.reserved_end, allocation.tail, false, word)) return 7;
    if (writer.selects(2, state, writer.calls[2].trap_pc, writer.calls[2].return_pc,
                       allocation.descriptor, allocation.base, allocation.generation,
                       writer.reserved_end, allocation.tail, true, word)) return 8;
    if (exercise_operation(writer, allocation) != 0) return 9;
    // The tail token is prepared while the writer still has its 0x24edd
    // inner return, then authorizes the post-return 0x24ee9 frame without
    // rereading the old frame. This models the production timing boundary.
    auto owner = writer;
    constexpr uint64_t tail_base = 0x400000, tail_end = tail_base + 0x200;
    owner.index = 2;
    owner.generation = 7;
    owner.allocation = {0x100, tail_base, 7, tail_end, tail_base + 0x3f7500};
    owner.reserved_end = tail_end;
    owner.profile.intermediary = 0x750000;
    owner.profile.call_return = 0x200100;
    owner.profile.intermediary_return = 0x200000 + 0x1c85f;
    owner.pin.target = owner.profile.intermediary;
    owner.pin.receiver = 0x710000;
    owner.pin.origin.invocation = 0x720000;
    owner.pin.producer_frame = 0x730000;
    owner.pin.intermediary_frame = 0x740000;
    owner.update_return = 0x200200;
    owner.calls[0].rsp = 0x500000;
    const auto restored_tail = tail_base + 0x400000 - 0x8a80;
    RestoredDrawSync published{};
    published.tail = restored_tail;
    const uint64_t old_return = 0x200000 + 0x1c87c;
    const uint64_t new_return = 0x200000 + 0x24ee9;
    bool post_return = false;
    auto tail_word = [&](uint64_t at) {
        if (at == owner.pin.intermediary_frame) return owner.pin.origin.invocation;
        if (at == owner.pin.intermediary_frame + 8) return owner.profile.call_return;
        if (at == owner.pin.origin.invocation + 8) return owner.update_return;
        if (at == owner.pin.origin.invocation - 0x20) return owner.pin.receiver;
        if (at == owner.pin.producer_frame) return owner.pin.intermediary_frame;
        if (at == owner.pin.producer_frame + 8) return old_return;
        if (at == owner.calls[0].rsp + 0x68) return owner.calls[0].rsp + 0x98;
        if (at == owner.calls[0].rsp + 0x70) return post_return ? new_return : 0x200000 + 0x24edd;
        if (at == owner.calls[0].rsp + 0x98) return new_return;
        return uint64_t{};
    };
    auto tail = PostSamplerTail::seed(owner, published, owner.allocation, tail_end,
                                      owner.calls[0].rsp, 0x200000, tail_word);
    post_return = true;
    ps5::cpu::Registers tail_state{};
    tail_state.rsp = owner.calls[0].rsp + 64;
    tail_state.rbp = tail_state.rsp + 0x28;
    tail_state.rdx = 512;
    tail_state.rsi = tail.source;
    tail_state.rdi = tail.destination;
    if (!tail.matches(tail_state, owner.allocation.descriptor, 7, tail_end,
                      tail.destination, tail_word) ||
        tail.matches(tail_state, owner.allocation.descriptor, 7, tail_end,
                     owner.allocation.tail, tail_word)) return 10;
    tail.tail_returned();
    tail.descriptor_vertices = {};
    tail.descriptor_valid = true;
    tail.descriptor_selected(PostSamplerTail::Alternative::stream_views, tail.destination);
    tail.descriptor_returned();
    if (!tail.owns(PostSamplerTail::Alternative::stream_views) ||
        tail.owns(PostSamplerTail::Alternative::vertex_copy)) return 11;
    if (!tail.permits_config(Service::uc_copy) || tail.permits_config(Service::uc_add)) return 12;
    tail.config_copied();
    if (tail.permits_config(Service::uc_copy) || !tail.permits_config(Service::uc_add)) return 13;
    tail.config_added();
    tail.published_draw();
    if (!tail.published || tail.phase != 4 || tail.permits_config(Service::uc_add)) return 14;
    tail.complete();
    if (tail.pending) return 15;
    bool rejected = false;
    try { PostSamplerWriter::rebase(sh, payload, copy, primitive, 0x5110,
                                    {0x100, 0x2000, 8, 0x9000, 0x8800}); }
    catch (const std::runtime_error&) { rejected = true; }
    return rejected ? 0 : 2;
}
