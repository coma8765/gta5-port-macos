#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string>

using namespace ps5;
using namespace ps5::runtime;

namespace {
template <class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

void expect_throw(auto&& fn, const char* message) {
    try { fn(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

void stage(const char* name, auto&& fn) {
    try { fn(); }
    catch (const std::runtime_error& error) { throw std::runtime_error(std::string(name) + ":" + error.what()); }
}

struct Fixture {
    static constexpr uint64_t cpu_base = 0x100000;
    static constexpr uint64_t frame = cpu_base + 0x1810;
    static constexpr uint64_t descriptor = frame - 0x468;
    static constexpr uint64_t bottom = descriptor + 56;
    static constexpr uint64_t top = bottom + 0x400;
    static constexpr uint64_t gpu_base = 0x400000;
    static constexpr uint64_t gpu_top = gpu_base + 4 * 1024 * 1024;
    static constexpr uint64_t dcb = gpu_base + 0x100;
    static constexpr uint64_t copied = gpu_base + 0x2000;
    static constexpr uint64_t callback = 0x822bb0;

    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    std::array<uint64_t, 7> descriptor_state{bottom, top, bottom, top, callback, 0,
                                              0xa5a5a5a500000000ull};

    Fixture() {
        engine->map(cpu_base, 16384, 6);
        engine->map(gpu_base, 4 * 1024 * 1024, 6);
        engine->protect_data(gpu_base, 4 * 1024 * 1024, 6);
        std::array<uint32_t, 256> untouched{};
        untouched.fill(0xcdcdcdcd);
        put(*engine, descriptor, descriptor_state);
        put(*engine, bottom, untouched);
        put(*engine, dcb, std::array<uint64_t, 7>{gpu_base, gpu_top, copied,
                                                   gpu_top - 0x1000, 0, 0, 0});
    }

};

void test_real_transaction(bool surface) {
    Fixture f;
    DynamicScratchState state;
    const cpu::Registers nop{.rsp = Fixture::frame - 0x488, .rdi = Fixture::descriptor,
                             .rsi = 10, .rbp = Fixture::frame};
    if (state.scratch(*f.engine, nop, ScratchOp::nop) != Fixture::bottom)
        throw std::runtime_error("scratch nop returned wrong cursor");
    const cpu::Registers write{.rsp = Fixture::frame - 0x498, .rdi = Fixture::descriptor,
        .rsi = 4, .r8 = Fixture::descriptor - 4, .r9 = 1, .rbp = Fixture::frame};
    put(*f.engine, write.rsp + 8, std::array<uint64_t, 2>{0, 1});
    put(*f.engine, write.r8, uint32_t{0});
    if (state.scratch(*f.engine, write, ScratchOp::write) != Fixture::bottom + 40)
        throw std::runtime_error("scratch write returned wrong cursor");
    const cpu::Registers release{.rsp = Fixture::frame - 0x4f8, .rdi = Fixture::descriptor,
        .rsi = uint64_t(surface ? 0x2d : 0x14), .rcx = 1,
        .rbp = Fixture::frame - 0x4f8 + 0x48};
    put(*f.engine, release.rsp + 8, std::array<uint64_t, 6>{1, 1, 0, 1, 0, 0});
    put(*f.engine, release.rbp, Fixture::frame);
    put(*f.engine, release.rbp + 8, Fixture::callback + 0x1007d);
    if (state.scratch(*f.engine, release, ScratchOp::release) != Fixture::bottom + 60)
        throw std::runtime_error("scratch release returned wrong cursor");
    const cpu::Registers wait{.rsp = Fixture::frame - 0x4a8, .rdi = Fixture::descriptor,
                              .rdx = 3, .rbp = Fixture::frame};
    put(*f.engine, wait.rsp + 8, std::array<uint64_t, 3>{1, UINT32_MAX, 0x190});
    if (state.scratch(*f.engine, wait, ScratchOp::wait) != Fixture::bottom + 92)
        throw std::runtime_error("scratch wait returned wrong cursor");
    if (!state.ready()) throw std::runtime_error("scratch wait did not arm copy");

    const cpu::Registers copy{.rsp = Fixture::descriptor - 0x50,
                              .rdi = Fixture::copied, .rsi = Fixture::bottom,
                              .rdx = sizeof(scratch_words)};
    put(*f.engine, copy.rsp + 8, std::array<uint64_t, 4>{Fixture::dcb,
        Fixture::bottom + 60, Fixture::bottom, Fixture::bottom + 40});
    auto wrong_copy = copy;
    wrong_copy.rdi += 8;
    expect_throw([&] { state.copy(*f.engine, wrong_copy); },
                 "copy accepted destination unrelated to live DCB cursor");
    if (!state.copy(*f.engine, copy) || state.ready() || !state.expects_patch())
        throw std::runtime_error("real scratch copy did not publish relocated packet");
    std::array<uint8_t, sizeof(scratch_words)> copied{};
    if (f.engine->memory().read(Fixture::copied, copied) != cpu::CopyResult::ok ||
        copied != std::bit_cast<decltype(copied)>(scratch_template(surface)))
        throw std::runtime_error("scratch copy readback mismatch");

    const uint64_t label = (Fixture::copied + 11) & ~uint64_t{7};
    auto dcb_bytes = std::array<uint8_t, 56>{};
    if (f.engine->memory().read(Fixture::dcb, dcb_bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("DCB readback failed");
    auto dcb = std::bit_cast<std::array<uint64_t, 7>>(dcb_bytes);
    dcb[2] = Fixture::copied + sizeof(scratch_words);
    put(*f.engine, Fixture::dcb, dcb);
    const cpu::Registers payload{.rdi = Fixture::gpu_base + 0x4000,
                                 .rsi = Fixture::copied};
    dcb[2] += 4;
    put(*f.engine, Fixture::dcb, dcb);
    expect_throw([&] { state.patch(*f.engine, payload, PatchOp::payload); },
                 "payload patch accepted changed DCB");
    dcb[2] -= 4;
    put(*f.engine, Fixture::dcb, dcb);
    auto wrong_label = payload;
    wrong_label.rsi += 8;
    expect_throw([&] { state.patch(*f.engine, wrong_label, PatchOp::payload); },
                 "payload patch accepted wrong source label");
    if (state.patch(*f.engine, payload, PatchOp::payload) != 0)
        throw std::runtime_error("payload patch returned nonzero");
    std::array<uint8_t, 8> payload_bytes{};
    if (f.engine->memory().read(payload.rdi, payload_bytes) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(payload_bytes) != Fixture::copied + 4)
        throw std::runtime_error("payload patch output mismatch");
    if (state.patch(*f.engine, {.rdi = Fixture::copied + 40, .rsi = label}, PatchOp::write) != 0 ||
        state.patch(*f.engine, {.rdi = Fixture::copied + 92, .rsi = label}, PatchOp::wait) != 0 ||
        state.patch(*f.engine, {.rdi = Fixture::copied + 60, .rsi = label}, PatchOp::release) != 0)
        throw std::runtime_error("scratch patch returned nonzero");
    auto expected = scratch_template(surface);
    expected[12] = uint32_t(label);
    expected[13] = uint32_t(label >> 32);
    expected[18] = uint32_t(label);
    expected[19] = uint32_t(label >> 32);
    expected[25] |= uint32_t(label >> 32);
    expected[26] = uint32_t(label);
    expected[29] = uint32_t(label);
    expected[30] = uint32_t(label >> 32);
    std::array<uint8_t, sizeof(scratch_words)> patched{};
    if (f.engine->memory().read(Fixture::copied, patched) != cpu::CopyResult::ok ||
        patched != std::bit_cast<decltype(patched)>(expected))
        throw std::runtime_error("patched scratch packet readback mismatch");
    expect_throw([&] { state.patch(*f.engine, {.rdi = Fixture::copied + 60, .rsi = label},
                                   PatchOp::release); },
                 "replayed release patch accepted before acquire");

    const cpu::Registers acquire_range{.rsp = Fixture::cpu_base + 0x300,
                                       .rdi = Fixture::dcb, .rsi = 1, .rcx = 0x9000,
                                       .r8 = label, .r9 = 32};
    put(*f.engine, acquire_range.rsp + 8, uint32_t{0x190});
    const auto range_packet = state.acquire(*f.engine, acquire_range);
    if (range_packet != Fixture::copied + sizeof(scratch_words))
        throw std::runtime_error("range acquire returned wrong packet address");
    std::array<uint32_t, 8> range_words{};
    std::array<uint8_t, sizeof(range_words)> range_bytes{};
    if (f.engine->memory().read(range_packet, range_bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("range acquire packet read failed");
    range_words = std::bit_cast<decltype(range_words)>(range_bytes);
    const auto blocks = uint32_t(((label & 255) + 32 + 255) >> 8);
    if (range_words != std::array<uint32_t, 8>{0xc0065800, 0x80000000, blocks, 0,
                                               uint32_t(label >> 8), uint32_t(label >> 40), 0x19, 0x9000})
        throw std::runtime_error("range acquire packet mismatch");
    const cpu::Registers acquire_global{.rsp = Fixture::cpu_base + 0x300,
                                        .rdi = Fixture::dcb, .rdx = 0x7fc0,
                                        .rcx = uint64_t(surface ? 0x320 : 0xc3a1),
                                        .r8 = 0x100, .r9 = UINT64_MAX};
    const auto global_packet = state.acquire(*f.engine, acquire_global);
    if (global_packet != range_packet + 8 * sizeof(uint32_t))
        throw std::runtime_error("global acquire returned wrong packet address");
    std::array<uint32_t, 8> global_words{};
    std::array<uint8_t, sizeof(global_words)> global_bytes{};
    if (f.engine->memory().read(global_packet, global_bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("global acquire packet read failed");
    global_words = std::bit_cast<decltype(global_words)>(global_bytes);
    const uint32_t mask = surface ? 0x320 : 0xc3a1;
    if (global_words != std::array<uint32_t, 8>{0xc0065800, 0x7fc0, 0xfffffffe, 0xff,
                                                1, 0, 0x19, mask})
        throw std::runtime_error("global acquire packet mismatch");
    std::array<uint8_t, 56> final_dcb_bytes{};
    if (f.engine->memory().read(Fixture::dcb, final_dcb_bytes) != cpu::CopyResult::ok ||
        std::bit_cast<std::array<uint64_t, 7>>(final_dcb_bytes)[2] != global_packet + 32)
        throw std::runtime_error("global acquire did not advance DCB cursor");
    if (state.active() || state.ready() || state.expects_patch())
        throw std::runtime_error("acquire did not reset scratch state");
}

void test_negatives() {
    Fixture f;
    DynamicScratchState state;
    const cpu::Registers nop{.rsp = Fixture::frame - 0x488, .rdi = Fixture::descriptor,
                             .rsi = 10, .rbp = Fixture::frame};
    if (state.copy(*f.engine, {.rdi = Fixture::copied,
                               .rsi = Fixture::bottom,
                               .rdx = sizeof(scratch_words)}))
        throw std::runtime_error("copy before wait accepted");
    state.scratch(*f.engine, nop, ScratchOp::nop);
    expect_throw([&] { state.scratch(*f.engine, nop, ScratchOp::nop); },
                 "duplicate scratch start accepted");
    auto wrong = nop;
    wrong.rdi += 8;
    expect_throw([&] { state.scratch(*f.engine, wrong, ScratchOp::write); },
                 "wrong descriptor accepted");
    expect_throw([&] { state.acquire(*f.engine, {.rdi = Fixture::dcb}); },
                 "acquire before release accepted");
    state.reset();
    put(*f.engine, Fixture::descriptor, f.descriptor_state);
    state.scratch(*f.engine, nop, ScratchOp::nop);
}
}

int main() {
    test_real_transaction(false);
    test_real_transaction(true);
    test_negatives();
    return 0;
}
