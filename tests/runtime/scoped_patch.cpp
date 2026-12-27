#include "scoped_patch.hpp"
#include "scoped_packets.hpp"
#include "scoped_dma.hpp"
#include "scoped_indirect.hpp"
#include "scoped_child_draw.hpp"
#include "scoped_graphics_plan.hpp"
#include "services/memory.hpp"
#include <algorithm>
#include <iostream>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t packet = 0x123400010000ull, page = 16384, out = 0x200000;
constexpr uint64_t label = 0x123456789ab8ull;
using Words = std::array<uint32_t, 16>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped patch mismatch");
}

void predicated_jump() {
    constexpr std::array<uint32_t, 12> commands{
        0xc0022000, 0x31100, 0x10000, 0x1234,
        0xc0023f01, 0x23404, 0x4567, 0x0f200004,
        0xc0022000, 0x1100, 0, 0};
    const auto jump = scoped_predicated_jump(commands);
    check(jump.predicate == packet && jump.child == 0x456700023404ull && jump.count == 4);
    // Nested packet headers in data words do not affect the packet walk.
    validate_scoped_jump_child(std::array<uint32_t, 4>{0x80000000, 0xffff1000, 0xc0001000, 0xc0023f01});
    auto invalid = [](auto fn, std::span<const uint32_t> words, std::string_view why) {
        try { (void)fn(words); }
        catch (const std::runtime_error& e) { check(e.what() == why); return; }
        throw std::runtime_error("invalid scoped jump accepted");
    };
    auto reject = [&](std::span<const uint32_t> words) {
        invalid(scoped_predicated_jump, words, "invalid_scoped_jump");
    };
    reject(std::span(commands).first(11));
    auto mutate = [&](size_t index, uint32_t value) {
        auto copy = commands;
        copy[index] = value;
        reject(copy);
    };
    mutate(0, 0xc0022001);
    mutate(1, 0x11100);
    mutate(2, 8);
    mutate(4, 0xc0023f00);
    mutate(5, 2);
    mutate(6, 0x10000);
    mutate(7, 0x0f200000);
    mutate(7, 0x0f300004); // chained
    mutate(9, 0x31100);
    mutate(10, 1);
    mutate(11, 1);
    for (size_t index : {2, 5}) {
        auto copy = commands;
        copy[index] = copy[index + 1] = 0;
        reject(copy);
    }
    auto overflow = commands;
    overflow[5] = 0xfffffffc;
    overflow[6] = 0xffff;
    reject(overflow);
    auto reject_child = [&](std::span<const uint32_t> words) {
        invalid(validate_scoped_jump_child, words, "invalid_scoped_jump_child");
    };
    reject_child({});
    for (uint32_t head : {0u, 0x40000000u, 0xc0001001u, 0xc0002000u, 0xc0002200u,
                          0xc0003300u, 0xc0003f00u, 0xc0005900u, 0xc0001018u, 0xc000105cu})
        reject_child(std::array<uint32_t, 2>{head, 0});
    reject_child(std::array<uint32_t, 3>{0x80000000, 0xc0017600, 0x8c});
}

// Validate only the ordered packet plan. No guest writes or DMA are executed.
void child_draw() {
    using W = uint32_t;
    using Words = std::vector<W>;
    auto check = [](bool pass) {
        if (!pass) throw std::runtime_error("child_draw_test");
    };
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::generated;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x800;
    capture.commands = {0x1000, {0xc0022000, 0x31100, 0x2000, 0,
                                 0xc0023f01, 0x3000, 0, 0x0f200000,
                                 0xc0022000, 0x1100, 0, 0}};
    auto put = [&](uint64_t address, const Words& words) {
        auto& item = capture.resources.emplace_back();
        item.address = address;
        item.bytes.resize(4 * words.size());
        std::memcpy(item.bytes.data(), words.data(), item.bytes.size());
    };
    Words cx{0, 0x60, 0x200, 0x70, 0x202, 0xcc0000, 0x10, 3, 0x2f8, 0,
             0x12, 100, 0x13, 200, 0x14, 100, 0x15, 200, 0x1a, 1, 0x1b, 2, 0x1c, 1, 0x1d, 2};
    Words sh{0x80, 123, 0x80, 456}, uc{0x242, 17};
    Words body{0xc0031068, 3, 0, 0, 0, 0xc0001000, 0, 0xc0004600, 0x2c,
               0xc0039f00, 0x4000, 0, 0x80000000, W(cx.size()/2),
               0xc0036300, 0x5000, 0, 0x80000000, W(sh.size()/2),
               0xc0036400, 0x6000, 0, 0x80000000, W(uc.size()/2),
               0xc0002f00, 1, 0xc0012d00, 3, 2, 0xc0011068, 2, 0};
    put(0x2000, {1, 0});
    put(0x3000, body);
    put(0x4000, cx);
    put(0x5000, sh);
    put(0x6000, uc);
    capture.commands.words[7] |= W(body.size());
    const auto jump = scoped_predicated_jump(capture.commands.words);
    ScopedChildState parent;
    parent.shader[0x80] = 1;
    parent.user_config[0x241] = 5;
    const auto result = scoped_noop_child(capture, jump, parent);
    check(result.instances == 1 && result.shader.at(0x80) == 456 && result.user_config.at(0x241) == 5 &&
          result.user_config.at(0x242) == 17 && !result.context_pushed && parent.shader.at(0x80) == 1);
    {
        // Move UC and NUM_INSTANCES ahead of CX and SH, with a NOP in between.
        auto reordered = capture;
        auto packets = body;
        std::rotate(packets.begin()+9, packets.begin()+19, packets.begin()+26);
        std::rotate(packets.begin()+5, packets.begin()+7, packets.begin()+16);
        auto& bytes = reordered.resources.at(1).bytes;
        std::memcpy(bytes.data(), packets.data(), bytes.size());
        const auto actual = scoped_noop_child(reordered, jump, parent);
        check(actual.instances == result.instances && actual.shader == result.shader &&
              actual.user_config == result.user_config);
    }
    auto execute = [&](const Words& packets) {
        auto input = capture;
        auto& bytes = input.resources.at(1).bytes;
        bytes.resize(packets.size() * sizeof(W));
        std::memcpy(bytes.data(), packets.data(), bytes.size());
        input.commands.words[7] = 0x0f200000 | W(packets.size());
        return scoped_noop_child(input, scoped_predicated_jump(input.commands.words), parent);
    };
    // Inherit topology and instance state. Omit event, UC and SH packets.
    parent.user_config[0x242] = 4;
    parent.instances = 2;
    Words varied{0xc0031068, 3, 0, 0, 0,
                 0xc0039f00, 0x4000, 0, 0x80000000, W(cx.size()/2),
                 0xc0012d00, 6, 2, 0xc0002f00, 3, 0xc0012d00, 9, 2,
                 0xc0011068, 2, 0};
    const auto repeated = execute(varied);
    check(repeated.instances == 3 && repeated.shader == parent.shader &&
          repeated.user_config == parent.user_config && !repeated.context_pushed);
    // Override the color ROP while the color mode remains disabled.
    auto direct = varied;
    direct.insert(direct.begin() + 10, {0xc0016900, 0x202, 0, 0xc0017900, 0x242, 17,
                                        0xc0017600, 0x80, 456});
    const auto changed = execute(direct);
    check(changed.shader.at(0x80) == 456 && changed.user_config.at(0x242) == 17);
    auto reject_body = [&](const Words& packets) {
        try { (void)execute(packets); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("unproven_child_accepted");
    };
    for (auto reg : {0x2e5u, 0x2e6u}) {
        auto streamout = varied;
        streamout.insert(streamout.begin() + 10, {0xc0016900, reg, 1});
        reject_body(streamout);
    }
    auto unbalanced = varied;
    unbalanced.resize(unbalanced.size() - 3);
    reject_body(unbalanced);
    // Enabling depth for just the second draw must invalidate the proof,
    // even if a later write restores the disabled state before the pop.
    varied.insert(varied.begin() + 18, {0xc0016900, 0x200, 0x70});
    varied.insert(varied.begin() + 15, {0xc0016900, 0x200, 0x72});
    reject_body(varied);
    auto reject = [&](const gpu::SubmissionCapture& input, const ScopedChildState& inherited) {
        try { (void)scoped_noop_child(input, jump, inherited); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("unproven_child_accepted");
    };
    auto mutate = [&](size_t index, size_t offset, W value) {
        auto copy = capture;
        auto& bytes = copy.resources.at(index).bytes;
        check((offset+1)*4 <= bytes.size());
        std::memcpy(bytes.data()+offset*4, &value, 4);
        reject(copy, parent);
    };
    mutate(1, 1, 1); // push without clear
    mutate(1, 6, 1); // unknown NOP data
    mutate(1, 12, 0);
    mutate(1, 13, 12); // subrange of a larger table
    mutate(1, 25, 0); // invalid instance count
    mutate(1, 27, 0);
    mutate(1, 28, 0x22); // initiator modifier
    mutate(1, 30, 3);
    mutate(2, 1, 0x64); // copy
    mutate(2, 3, 0x72); // depth enabled
    mutate(2, 5, 0xcc0020); // fast clear elimination
    mutate(2, 7, 7); // multisampling
    mutate(2, 15, 101); // depth base
    mutate(2, 25, 1); // stencil high base
    mutate(3, 0, 8); // bound pixel shader
    mutate(3, 0, 0xc8); // incomplete primitive program pair
    mutate(4, 1, UINT32_MAX);
    parent.context_pushed = true;
    reject(capture, parent);
    parent.context_pushed = false;
    parent.shader[8] = 0;
    reject(capture, parent);
}

void graphics_sync() {
    constexpr uint64_t target = packet + (20 + 2) * 4;
    constexpr uint32_t lo = uint32_t(target), hi = uint32_t(target >> 32);
    constexpr std::array<uint32_t, 75> stream{
        0xc0004600, 0x407,
        0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0,
        0xc0004600, 0x2c,
        0xc0065800, 0x4000, 0xfffffffe, 0xff, 1, 0, 0x19, 0,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, lo, hi, 4,
        0xc0064900, 0x06000514, 0x20000000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x06000013, lo, hi, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x103e0,
        0xc0064900, 0x06000528, 0x42000000, uint32_t(label), uint32_t(label >> 32), 7, 0, 0};
    using Unit = ScopedGraphicsUnit;
    std::vector<uint32_t> mixed(stream.begin(), stream.end() - 8);
    mixed.insert(mixed.end(), {0xc0031500, 2, 2, 1, 0x41, 0xc0021018, 2, 1, 0,
                               0xc004105c, 2, 1, 1, 0, 0});
    mixed.insert(mixed.end(), stream.end() - 8, stream.end());
    const auto units = plan_scoped_graphics(mixed, packet);
    check(units.size() == 9 && units[4].effects.back().offset == 59 &&
          units[5].kind == Unit::dispatch && units[5].offset == 67 &&
          units[6].kind == Unit::render_wait && units[7].kind == Unit::flip &&
          units[8].effects.back().interrupt);
    for (auto pos : {68u, 74u, 78u, 79u, 76u}) {
        auto invalid = mixed;
        invalid[pos] = 0;
        bool rejected = false;
        try { (void)plan_scoped_graphics(invalid, packet); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected);
    }
    const auto words = std::span(stream);
    check(scoped_graphics_sync_words(words) == 2 &&
          scoped_graphics_sync_words(words.subspan(2)) == 8 &&
          scoped_graphics_sync_words(words.subspan(20)) == 47 &&
          scoped_graphics_sync_words(words.subspan(67)) == 8 &&
          scoped_graphics_sync_words(std::array<uint32_t, 1>{0xc0031500}) == 0);
    constexpr std::array kinds{SyncStep::event, SyncStep::acquire, SyncStep::event, SyncStep::acquire,
                               SyncStep::nop, SyncStep::dma, SyncStep::release, SyncStep::wait,
                               SyncStep::acquire, SyncStep::release};
    constexpr std::array<size_t, 11> offsets{0, 2, 10, 12, 20, 30, 37, 45, 59, 67, 75};
    for (auto gcr : {0x103c0u, 0x103e0u}) {
        auto input = stream;
        input[66] = gcr;
        const auto steps = decode_scoped_graphics_sync(input, packet);
        check(steps.size() == kinds.size());
        for (size_t i = 0; i < kinds.size(); ++i)
            check(steps[i].kind == kinds[i] && steps[i].offset == offsets[i] &&
                  steps[i].length == offsets[i + 1] - offsets[i]);
        check(steps[0].value == 0x407 && steps[1].value == 0x103c0 && steps[2].value == 0x2c &&
              steps[3].value == 0 && steps[5].address == target && steps[6].address == target &&
              steps[7].address == target && steps[8].value == gcr && input[66] == gcr &&
              steps.back().interrupt && steps.back().address == label && steps.back().value == 7);
    }
    auto invalid = [](std::span<const uint32_t> input, uint64_t base = packet) {
        try { (void)decode_scoped_graphics_sync(input, base); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_scoped_submission");
            return;
        }
        throw std::runtime_error("invalid graphics sync accepted");
    };
    invalid({});
    invalid(words, packet + 1);
    invalid(words, UINT64_MAX - 3);
    invalid(words.first(66));
    invalid(words.first(74));
    invalid(words, packet + 8); // label aliases the NOP header
    invalid(std::array<uint32_t, 6>{0xc004105c, 1, UINT32_MAX, 1, 0, 0});
    auto mutate = [&](size_t index, uint32_t value) {
        auto input = stream;
        input[index] = value;
        invalid(input);
    };
    mutate(1, 0x408);
    mutate(9, 0x103e0);
    mutate(13, 0);
    mutate(32, 1); // nonzero immediate
    mutate(36, 8); // oversized scratch write
    mutate(51, lo + 4);
    mutate(66, 0);
    std::array<uint32_t, 10> early{};
    std::copy_n(stream.begin() + 67, 8, early.begin());
    std::copy_n(stream.begin(), 2, early.begin() + 8);
    invalid(early);
}

Words snapshot(cpu::Engine& engine) {
    std::array<uint8_t, sizeof(Words)> bytes{};
    check(engine.memory().read(packet, bytes) == cpu::CopyResult::ok);
    return std::bit_cast<Words>(bytes);
}

// Record to CPU-only storage, then relocate the GPU-visible copy.
// The guest owns the copy and the choice of aligned label.
void scratch_copy(cpu::Engine& engine) {
    constexpr auto sp = out + 128, dcb = out + 512, bottom = dcb + 56, end = bottom + 1024;
    constexpr ScopedStackBounds stack{out, out + page};
    auto put = [&](uint64_t dest, std::array<uint64_t, 7> fields) {
        engine.write(dest, std::bit_cast<std::array<uint8_t, 56>>(fields));
    };
    put(dcb, {bottom, end, bottom, end, 0x401000});
    check(scoped_nop(engine, {.rsp=sp, .rdi=dcb, .rsi=10}, stack) == bottom);
    put(sp + 8, {0, 0, 4});
    check(scoped_dma_data(engine, {.rsp=sp, .rdi=dcb, .r9=2}, stack) == bottom + 40);
    put(sp + 8, {1, 1});
    check(scoped_release_mem(engine, {.rsp=sp, .rdi=dcb, .rsi=20, .rcx=1}, stack) == bottom + 68);
    put(sp + 8, {1, UINT32_MAX, 400});
    check(scoped_wait_reg_mem(engine, {.rsp=sp, .rdi=dcb, .rdx=3}, stack) == bottom + 100);
    constexpr auto size = 39 * 4;
    auto read = [&](uint64_t address) {
        std::array<uint8_t, size> bytes{};
        engine.read(address, bytes);
        return std::bit_cast<std::array<uint32_t, 39>>(bytes);
    };
    auto original = read(bottom);
    check(services::guest_memcpy(engine.memory(), packet, bottom, size) == packet);
    check(!scoped_payload(engine, {.rdi=out, .rsi=packet}));
    std::array<uint8_t, 8> payload{};
    engine.read(out, payload);
    check(std::bit_cast<uint64_t>(payload) == packet + 4);
    constexpr auto target = packet + 8;
    check(!scoped_patch_dma_dst(engine, {.rdi=packet+40, .rsi=target}));
    check(!scoped_patch_wait(engine, {.rdi=packet+100, .rsi=target}));
    check(!scoped_patch_release(engine, {.rdi=packet+68, .rsi=target}));
    check(read(bottom) == original);
    for (auto index : {14, 20, 31}) {
        original[index] = uint32_t(target);
        original[index + 1] = uint32_t(target >> 32);
    }
    original[27] |= uint32_t(target >> 32);
    original[28] = uint32_t(target);
    check(read(packet) == original);
}

void exercise(cpu::Engine& engine) {
    engine.map(packet, page, 6);
    engine.map(out, page, 6);
    auto put = [&](Words p) {
        engine.write(packet, std::bit_cast<std::array<uint8_t, sizeof(Words)>>(p));
    };
    auto reject = [&](auto fn, cpu::Registers a) {
        const auto before = snapshot(engine);
        try {
            fn(engine, a);
        } catch (const std::runtime_error&) {
            check(snapshot(engine) == before);
            return;
        }
        throw std::runtime_error("invalid patch accepted");
    };
    const cpu::Registers args{.rdi = packet, .rsi = label};
    Words dma{0xc0055000, 1, 2, 3, 4, 5, 6};
    put(dma);
    reject(scoped_patch_dma_dst, args); // CPU-only packet
    engine.protect_data(packet, page, 6);
    check(!scoped_patch_dma_dst(engine, args));
    dma[4] = 0x56789ab8;
    dma[5] = 0x1234;
    check(snapshot(engine) == dma);
    check(!scoped_patch_dma_src(engine, {.rdi = packet, .rsi = 0xfedcba9876543211ull}));
    dma[2] = 0x76543211;
    dma[3] = 0xfedcba98;
    check(snapshot(engine) == dma);
    reject(scoped_patch_dma_dst, {.rdi = packet + 1});
    reject(scoped_patch_dma_dst, {.rdi = UINT64_MAX - 3});
    reject(scoped_patch_release, args);
    engine.protect_data(packet, page, 4);
    reject(scoped_patch_dma_src, args);
    engine.protect_data(packet, page, 6);

    auto payload = [&](uint32_t header, uint64_t expected) {
        put({header});
        check(!scoped_payload(engine, {.rdi = out, .rsi = packet, .rdx = 1ull << 32}));
        std::array<uint8_t, 8> bytes{};
        check(engine.memory().read(out, bytes) == cpu::CopyResult::ok);
        check(std::bit_cast<uint64_t>(bytes) == expected);
    };
    payload(0xc0081000, packet + 4);
    reject(scoped_payload, {.rdi = packet + 8, .rsi = packet});
    reject(scoped_payload, {.rdi = out, .rsi = packet, .rdx = 1});
    payload(0xffff1000, 0);
    put({0xfffe1000});
    reject(scoped_payload, {.rdi = out, .rsi = packet});

    // Direct register data follows the offset. AnyPS5 Cb/src/Registers.cpp
    // emits the offset alone for an empty SH or UC range.
    constexpr uint64_t type = 0xabcdef0100000007ull;
    for (auto header : {0xc0016900u, 0xc0027600u, 0xc0027900u, 0xc0007600u, 0xc0007900u}) {
        const Words direct{header, 0x8c, 0x12345678, 0x87654321};
        put(direct);
        engine.write(out, std::array<uint8_t, 8>{});
        check(!scoped_payload(engine, {.rdi = out, .rsi = packet, .rdx = type}));
        std::array<uint8_t, 8> bytes{};
        check(engine.memory().read(out, bytes) == cpu::CopyResult::ok);
        check(std::bit_cast<uint64_t>(bytes) == packet + 8 && snapshot(engine) == direct);
    }
    auto reject_payload = [&](Words words, uint64_t output, std::string_view reason) {
        put(words);
        constexpr std::array<uint8_t, 8> sentinel{1, 2, 3, 4, 5, 6, 7, 8};
        engine.write(out, sentinel);
        try {
            scoped_payload(engine, {.rdi = output, .rsi = packet, .rdx = type});
        } catch (const std::runtime_error& e) {
            std::array<uint8_t, 8> bytes{};
            check(e.what() == reason && snapshot(engine) == words);
            check(engine.memory().read(out, bytes) == cpu::CopyResult::ok && bytes == sentinel);
            return;
        }
        throw std::runtime_error("invalid payload accepted");
    };
    reject_payload({0xc0081000}, out, "unsupported_agc_payload_type");
    reject_payload({0xc0017602, 0x8c, 42}, out, "unsupported_agc_payload_type");
    reject_payload({0xc0006900, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0026900, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0017600, 0x10000, 42}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0027900, 0xffff}, out, "invalid_agc_payload_packet");
    reject_payload({0xcfff7600, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0017600, 0x8c, 42}, packet + 8, "invalid_agc_payload_output");

    Words write{0xc0043700, 0x46110f00, 4, 0x4321, 0xaaaaaaaa, 0x55555555};
    put(write);
    engine.protect_data(packet, page, 4);
    reject(scoped_patch_write, args);
    engine.protect_data(packet, page, 6);
    reject(scoped_patch_write, {.rdi = packet, .rsi = label + 2});
    check(!scoped_patch_write(engine, {.rdi = packet, .rsi = label + 4}));
    write[2] = 0x56789abc;
    write[3] = 0x1234;
    check(snapshot(engine) == write);
    put({0xc0033700, 0x100200});
    check(!scoped_patch_write(engine, args));
    check(snapshot(engine) == Words{0xc0033700, 0x100200, 0x56789ab8, 0x1234});
    for (auto header : {0xc0033701u, 0xc0023700u, 0xffff3700u, 0xc0031000u}) {
        put({header, 0x100200});
        reject(scoped_patch_write, args);
    }
    for (auto control : {0x100000u, 0x100201u, 0x80100200u}) {
        put({0xc0033700, control});
        reject(scoped_patch_write, args);
    }

    Words wait{0xc0027904, 0x342, 0xc801ffff, 0, 0xc0053c00, 0x13, 3, 0xabcfffff,
               1, UINT32_MAX, 0x19, 0xc0017904, 0x342, 0xc8000000};
    put(wait);
    check(!scoped_patch_wait(engine, {.rdi = packet, .rsi = label + 4}));
    wait[2] = 0xc8011234;
    wait[3] = 0x56789abc;
    wait[6] = 0x56789abf;
    wait[7] = 0xabcc1234;
    check(snapshot(engine) == wait);
    reject(scoped_patch_wait, {.rdi = packet, .rsi = 1ull << 48});
    wait = {0xc0027900, 0x342, 0xc8020000, 0, 0xc0079300, 0, 5, 0,
            0, 0, 0, 0, 0, 0xc0017900, 0x342, 0xc8000000};
    put(wait);
    reject(scoped_patch_wait, {.rdi = packet, .rsi = label + 4});
    check(!scoped_patch_wait(engine, args));
    wait[2] = 0xc8021234;
    wait[3] = 0x56789ab8;
    wait[6] = 0x56789abd;
    wait[7] = 0x1234;
    check(snapshot(engine) == wait);
    wait[13] |= 4;
    put(wait);
    reject(scoped_patch_wait, args);

    Words release{0xc0064900, 0x514, 0x40010000, 0, 0, 1};
    put(release);
    reject(scoped_patch_release, {.rdi = packet, .rsi = label + 4});
    reject(scoped_patch_release, {.rdi = packet});
    check(!scoped_patch_release(engine, args));
    release[3] = 0x56789ab8;
    release[4] = 0x1234;
    check(snapshot(engine) == release);
    put({0xc0044700, 0, 0, 0x20abffff});
    reject(scoped_patch_release, {.rdi = packet, .rsi = 1ull << 48});
    check(!scoped_patch_release(engine, args));
    check(snapshot(engine) == Words{0xc0044700, 0, 0x56789ab8, 0x20ab1234});
}
}

int main() try {
    child_draw();
    graphics_sync();
    predicated_jump();
    auto engine = cpu::unicorn();
    exercise(*engine);
    scratch_copy(*engine);
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
