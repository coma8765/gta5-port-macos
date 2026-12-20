#include "scoped_video.hpp"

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
    const auto handle = call(open, {.rdi = 255});
    check(handle == 1);
    reject(open, {.rdi = 255}, "video_out_already_open");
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
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
