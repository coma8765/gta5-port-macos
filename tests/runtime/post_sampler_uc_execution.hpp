#pragma once

#include "runtime/agc_post_sampler_uc_origin.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// This is the smallest executable seam available without reproducing the
// large DT_INIT/MainCall state machine. It executes real Unicorn instructions
// through the indirect CALL and service-return ABI, then uses the production
// PostSamplerUc continuation. Session-owned selector/import binding and
// caller-depth rebasing remain explicitly outside this fixture.
inline void test_post_sampler_uc_execution() {
    using namespace ps5;
    using namespace ps5::runtime;

    constexpr uint64_t code = 0x400000, call_pc = code + 0x100, wrapper = code + 0x200;
    constexpr uint64_t copy_service = code + 0x300, add_service = code + 0x310;
    constexpr uint64_t call_return = call_pc + 6, copy_service_return = wrapper + 0x36;
    constexpr uint64_t add_service_return = wrapper + 0x56, wrapper_return = 0x630000;
    constexpr uint64_t receiver = 0x500238, root_slot = 0x500040, root = 0x500100;
    constexpr uint64_t dcb = 0x600000, update = 0x700000, source = update - 0xa8;
    constexpr uint64_t base = 0x800000;
    constexpr uint64_t end = base + 0x200, tail = base + 4 * 1024 * 1024 - 0x3000;
    constexpr uint64_t destination = tail + sizeof(UcPair);
    constexpr uint64_t producer = update - 0x70, intermediary_frame = update - 0x50;
    constexpr uint64_t match_sp = producer - 0x1a8;
    constexpr uint64_t update_return = 0x610000, layout = 0xd10000;
    constexpr uint64_t packet = base + 0x100;

    auto engine = cpu::unicorn();
    const auto map = [&](std::string_view name, uint64_t address, uint64_t size, unsigned flags) {
        try { engine->map(address, size, flags); }
        catch (const std::exception& error) {
            throw std::runtime_error(std::string(name) + ": " + error.what());
        }
    };
    map("code", code, 4096, 5);
    map("receiver", receiver & ~4095ull, 4096, 6);
    map("dcb", dcb, 4096, 6);
    map("stack", update - 0x10000, 0x20000, 6);
    map("commands", base, 4 * 1024 * 1024, 6);
    engine->protect_data(base, 4 * 1024 * 1024, 6);
    map("layout", layout, 4096, 6);

    auto write = [&](uint64_t address, std::span<const uint8_t> bytes) { engine->write(address, bytes); };
    auto word = [&](uint64_t address, uint64_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    auto dword = [&](uint64_t address, uint32_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 4>>(value));
    };
    auto imm64 = [](uint8_t opcode, uint64_t value) {
        std::array<uint8_t, 10> out{0x48, opcode};
        const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(value);
        std::copy(bytes.begin(), bytes.end(), out.begin() + 2);
        return out;
    };

    // At the stopped PC the real CPU executes CALL [rax+0xb8]. The receiver
    // member points to a generated wrapper that performs two real service ABI
    // calls at the stack depth required by the pinned origin.
    write(call_pc, std::array<uint8_t, 6>{0xff,0x90,0xb8,0,0,0});
    std::vector<uint8_t> body{0x48,0x81,0xec,0xc8,0x01,0,0, 0x48,0x8d,0x6c,0x24,0x30};
    const auto append = [&](auto bytes) { body.insert(body.end(), bytes.begin(), bytes.end()); };
    append(imm64(0xbf, destination));
    append(imm64(0xbe, source));
    append(imm64(0xba, sizeof(UcPair)));
    append(imm64(0xb8, copy_service));
    body.insert(body.end(), {0xff,0xd0});
    const auto copy_end = wrapper + body.size();
    const auto packet_load = imm64(0xbf, packet);
    body.insert(body.end(), packet_load.begin(), packet_load.end());
    append(imm64(0xbe, 1));
    append(imm64(0xb8, add_service));
    body.insert(body.end(), {0xff,0xd0});
    const auto add_end = wrapper + body.size();
    body.insert(body.end(), {0x48,0x81,0xc4,0xc8,0x01,0,0,0xc3});
    write(wrapper, body);
    write(copy_service, std::array<uint8_t, 2>{0xcc,0xc3});
    write(add_service, std::array<uint8_t, 2>{0xcc,0xc3});
    write(call_return, std::array<uint8_t, 1>{0xcc});

    if (copy_end != copy_service_return || add_end != add_service_return)
        throw std::runtime_error("generated wrapper return layout drifted");
    word(receiver + PostSamplerEdges::first_member, wrapper);
    word(root_slot, root);
    word(update + 8, update_return);
    word(update - 0x20, receiver);
    const cpu::Registers match_args{.rsp = match_sp, .rbp = match_sp + 0x38};
    word(match_args.rbp, producer);
    word(match_args.rbp + 8, wrapper_return);
    word(producer, intermediary_frame);
    word(producer + 8, 0x620000);
    word(intermediary_frame, update);
    word(intermediary_frame + 8, call_return);
    word(update + 8, update_return);
    word(update - 0x20, receiver);
    dword(dcb + 0x41c, 4);
    engine->write(dcb, std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{base, base + 4 * 1024 * 1024, end, tail}));
    const UcPair old_pair{0x111, 0x222};
    engine->write(tail, std::bit_cast<std::array<uint8_t, sizeof(old_pair)>>(old_pair));
    engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(indirect::Packet)>>(indirect::Packet{
        indirect::uc, uint32_t(tail), uint32_t(tail >> 32), 0x80000000u, 1}));
    const UcPair layout_pair{0x242, 0x20};
    const UcPair source_pair = expected_uc_pair(layout_pair, 4);
    engine->write(layout, std::bit_cast<std::array<uint8_t, sizeof(layout_pair)>>(layout_pair));
    engine->write(source, std::bit_cast<std::array<uint8_t, sizeof(source_pair)>>(source_pair));

    const PostSamplerUcProfile profile{call_pc, call_return, wrapper, 0x620000, wrapper,
                                      copy_service_return, add_service_return, root_slot, dcb};
    const CommandAllocation allocation{dcb, base, 9, end, tail};
    RegisterList active{packet, tail, 1, 0, 2};
    PublishedList saved{indirect::uc};
    saved.list = active;
    std::ranges::copy(std::bit_cast<std::array<uint8_t, sizeof(old_pair)>>(old_pair), saved.bytes.begin());
    const cpu::Registers initial{.rip = call_pc, .rsp = update - 0x40, .rax = receiver, .rbp = update};
    const auto thread = engine->create(initial);
    engine->set_service_stop(thread, call_pc);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto stopped = engine->run(thread, 1000, deadline);
    if (stopped.reason != cpu::Reason::stopped || stopped.state.rip != call_pc)
        throw std::runtime_error("CPU did not stop before qualified indirect CALL");

    const auto read_word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine->memory().read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("generated frame word unreadable");
        return std::bit_cast<uint64_t>(bytes);
    };
    const auto pin = PostSamplerUcPin::capture(profile, stopped.state, allocation, update, update_return,
                                                root, layout, read_word);
    if (!pin || !pin->matches(profile, cpu::Registers{.rsp = match_sp, .rbp = match_sp + 0x38},
                              wrapper_return, update_return, read_word))
        throw std::runtime_error("CPU-captured origin did not match generated continuation");
    if (PostSamplerUcPin::capture(profile, stopped.state, allocation, 0, update_return,
                                  root, layout, read_word))
        throw std::runtime_error("zero sampler owner bypassed post-sampler pin");
    if (pin->matches(profile, cpu::Registers{.rsp = match_sp, .rbp = match_sp + 0x38},
                     wrapper_return + 8, update_return, read_word))
        throw std::runtime_error("unrelated wrapper return bypassed origin pin");

    engine->set_service_stop(thread, 0);
    auto event = engine->run(thread, 1000, deadline);
    if (event.reason != cpu::Reason::service || event.trap_pc != copy_service || event.state.rsp != match_sp)
        throw std::runtime_error("qualified CPU path did not reach UC copy service: " + event.detail +
                                 " trap=" + std::to_string(event.trap_pc) +
                                 " rsp=" + std::to_string(event.state.rsp));
    std::stop_source cancelled;
    cancelled.request_stop();
    try {
        PostSamplerUc rejected;
        rejected.copy(*engine, event.state, pin->origin, allocation, active, saved, cancelled.get_token());
        throw std::runtime_error("cancelled UC publication was accepted");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "invalid_post_sampler_uc_copy") throw;
    }
    if (active.pending || saved.list.pending)
        throw std::runtime_error("cancelled UC publication mutated ownership");
    PostSamplerUc continuation;
    const auto copy_result = continuation.copy(*engine, event.state, pin->origin, allocation, active, saved, {});
    engine->set_rax(thread, copy_result);
    event = engine->run(thread, 1000, deadline);
    if (event.reason != cpu::Reason::service || event.trap_pc != add_service || event.state.rsp != match_sp)
        throw std::runtime_error("qualified CPU path did not reach matching UC add service");
    if (!pin->matches(profile, event.state, wrapper_return, update_return, read_word))
        throw std::runtime_error("add service lost the pinned caller chain: rsp=" + std::to_string(event.state.rsp) +
                                 " rbp=" + std::to_string(event.state.rbp));
    const auto add_result = continuation.add(*engine, event.state, pin->origin, allocation, active, saved, {});
    engine->set_rax(thread, add_result);
    event = engine->run(thread, 1000, deadline, call_return);
    if (event.reason != cpu::Reason::stopped || event.state.rip != call_return || event.state.rsp != update - 0x40)
        throw std::runtime_error("qualified UC continuation did not retire to caller");
    if (active.count != 2 || active.pending || saved.list.count != 2 || continuation.pending() ||
        read_word(destination) != std::bit_cast<uint64_t>(source_pair))
        throw std::runtime_error("qualified UC continuation failed to publish one pair");

    // The production Session also rejects an interposed UC return and clears
    // ownership on cancellation. Those checks need its private selector state;
    // this fixture records the smallest extraction needed for that end-to-end
    // assertion instead of duplicating the selector in a fake dispatcher.
    continuation.reset();
    if (continuation.pending()) throw std::runtime_error("cancelled ownership did not retire");
}
