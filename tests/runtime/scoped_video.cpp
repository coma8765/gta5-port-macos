#include "scoped_video.hpp"

#include <algorithm>

using namespace ps5;
namespace live = ps5::runtime::live_profile;

namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("scoped_video_test_failed");
}
}

int main() try {
    constexpr auto open = services::video_out_open_nid;
    constexpr auto attr = services::video_attribute_nid;
    constexpr auto group = services::video_buffers_nid;
    live::ScopedVideo video;
    constexpr std::array<std::string_view, 3> nids{"utPrVdxio-8", "uquVH4-Du78", "SbU3dwp80lQ"};
    check(live::scoped_video_nids == nids);
    const auto& [output_status, close_port, flip_status] = nids;
    for (size_t i = 0; i < nids.size(); ++i) {
        const auto pc = live::traps + 2 * live::page + 0x600 + 2 * i;
        check(video.handles(pc, nids[i]) && !video.handles(pc + 1, nids[i]) &&
              !video.handles(pc, nids[(i + 1) % nids.size()]));
    }
    check(video.handles(live::video_trap, open) && !video.handles(live::video_trap + 1, open));
    check(video.handles(live::user_trap + 86, attr) && video.handles(live::user_trap + 88, group));
    check(!video.handles(live::user_trap + 86, group) && !video.handles(live::user_trap + 88, attr));
    check(!video.handles(live::video_trap, group) && !video.handles(live::user_trap, "unknown"));

    constexpr uint64_t slot = 0x100000, stack = slot + 24, attribute = slot + 64, entries = slot + 160;
    constexpr uint64_t base = 0x9000000000, size = services::VideoBuffers::buffer_size;
    auto engine = cpu::unicorn();
    engine->map(slot, 0x4000, 6);
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto call = [&](std::string_view nid, const cpu::Registers& r) {
        return video.dispatch(*engine, mappings, nid, r);
    };
    auto reject = [&](std::string_view nid, cpu::Registers r, std::string_view reason) {
        try { call(nid, r); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason);
            return;
        }
        throw std::runtime_error("accepted_invalid_video_call");
    };
    cpu::Registers set{.rsp = stack, .rax = 0xabc, .rdi = attribute, .rsi = 0x8000000022000000ULL,
                       .rcx = 3840, .r8 = 2160};
    store(stack + 8, std::array<uint64_t, 2>{});
    reject(attr, set, "invalid_video_attribute");
    reject(open, {.rdi = 1}, "unsupported_video_out_configuration");
    constexpr uint32_t address_error = 0x80290002, handle_error = 0x8029000b;
    constexpr uint64_t end = slot + 0x4000, read_only = end + 0x1000;
    engine->map(read_only, 4096, 4);
    auto closed = [&] {
        check(call(close_port, {.rdi = 1}) == handle_error);
        for (auto nid : {output_status, flip_status}) {
            check(call(nid, {.rdi = 1}) == address_error);
            check(call(nid, {.rdi = 1, .rsi = end - 128}) == handle_error);
        }
    };
    closed();
    engine->protect_data(slot, 0x4000, 6);
    constexpr uint64_t buffer = slot + 512, words = slot + 768;
    store(buffer, std::array<uint64_t, 7>{words, words + 512, words, words + 512});
    const cpu::Registers flip{.rdi = buffer, .rsi = 1, .rdx = 2, .rcx = 3, .r8 = 0x123456789abcdef0};
    check(!video.record_flip(*engine, flip, {}) && !video.record_wait(*engine, flip));
    const auto handle = call(open, {.rdi = 255});
    check(handle == 1);
    check(video.record_flip(*engine, flip, {}) == words && video.record_wait(*engine, flip) == words + 24);
    const std::array<uint32_t, 10> packets{0xc004105c, 1, 2, 3, 0x9abcdef0, 0x12345678,
                                           0xc0021018, 1, 2, 0};
    std::array<uint8_t, sizeof(packets)> raw{};
    check(engine->memory().read(words, raw) == cpu::CopyResult::ok &&
          std::bit_cast<decltype(packets)>(raw) == packets);
    reject(open, {.rdi = 255}, "video_out_already_open");
    auto status = [&](std::string_view nid, auto expected) {
        constexpr auto bytes = sizeof(expected);
        std::array<uint8_t, bytes + 8> poison, observed{};
        poison.fill(0xa5);
        const auto address = end - bytes;
        engine->write(address - 8, poison);
        check(call(nid, {.rdi = 2, .rsi = address}) == handle_error);
        for (auto dest : std::array<uint64_t, 4>{0, address + 1, read_only, UINT64_MAX - 1})
            check(call(nid, {.rdi = handle, .rsi = dest}) == address_error);
        engine->read(address - 8, observed);
        check(observed == poison);
        check(call(nid, {.rdi = 0x100000000ULL | handle, .rsi = address}) == 0);
        engine->read(address - 8, observed);
        const auto raw = std::bit_cast<std::array<uint8_t, bytes>>(expected);
        std::copy(raw.begin(), raw.end(), poison.begin() + 8);
        check(observed == poison);
    };
    // The virtual output is 2160p SDR at 59.94 Hz. No flip has completed.
    const std::array<uint32_t, 12> display{2, 1, 3};
    std::array<uint32_t, 32> idle{};
    idle[6] = idle[7] = UINT32_MAX; // flipArg = -1
    idle[14] = UINT32_MAX;          // currentBuffer = -1
    status(output_status, display);
    status(flip_status, idle);
    check(call(close_port, {.rdi = 2}) == handle_error);
    check(!call(close_port, {.rdi = handle}));
    closed();
    reject(attr, set, "invalid_video_attribute");
    check(call(open, {.rdi = 255}) == handle && !video.registration(1));
    status(output_status, display);
    status(flip_status, idle);
    auto bad = set;
    bad.rsp = UINT64_MAX - 7;
    reject(attr, bad, "init_stack_unreadable");
    bad.rsp = slot + 0x4000 - 16;
    reject(attr, bad, "init_stack_unreadable");
    store(stack + 16, uint64_t{1});
    reject(attr, set, "unsupported_video_attribute");
    store(stack + 16, uint64_t{0});
    check(call(attr, set) == set.rax);

    cpu::Registers reg{.rsp = stack, .rdi = handle, .rcx = entries, .r8 = 2, .r9 = attribute};
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + size});
    bad = reg;
    bad.rdi = 2;
    reject(group, bad, "invalid_video_port");
    store(stack + 8, uint64_t{1});
    reject(group, reg, "unsupported_video_buffer_group");
    store(stack + 8, uint64_t{0});
    auto all = [](uint64_t, uint64_t) { return true; };
    auto map = [&](uint64_t offset, uint64_t prot = 0x32) {
        store(slot, base + offset);
        check(!mappings.map(*engine, {.rdi = slot, .rsi = size, .rdx = prot, .rcx = 0x10, .r8 = offset},
                            all, all));
    };
    map(0);
    reject(group, reg, "video_buffer_unmapped");
    check(!video.registration(1));
    map(2 * size, 2);
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + 2 * size});
    check(mappings.owns_virtual(base + 2 * size, size) && !engine->gpu_readable(base + 2 * size, size));
    reject(group, reg, "video_buffer_unmapped");
    check(!video.registration(1));
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + size});
    map(size);
    check(call(group, reg) == 0);
    const auto* registered = video.registration(1);
    check(registered && registered->addresses == std::array<uint64_t, 2>{base, base + size});
    check(!video.registration(2) && !live::ScopedVideo{}.registration(1));
    reject(group, reg, "video_buffers_already_registered");
    check(call(close_port, {.rdi = handle}) == 0x80290009 && video.registration(1) == registered);
    status(flip_status, idle);
    reject(open, {.rdi = 255}, "video_out_already_open");
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
