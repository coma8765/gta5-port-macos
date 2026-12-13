#include "macos/display.hpp"

#include <algorithm>
#include <string_view>
#include <type_traits>

using namespace ps5;
using namespace ps5::services;
static_assert(!std::is_copy_constructible_v<Display>);

static void check(bool ok) {
    if (!ok) throw std::runtime_error("synthetic display mismatch");
}

static void rejects(auto operation, std::string_view reason) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        check(reason == error.what());
        return;
    }
    throw std::runtime_error("invalid display operation accepted");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 8192> pixels{};
    bool readable = true;
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (!readable) return cpu::CopyResult::protected_access;
        const auto offset = address - 0x100002000;
        if (offset > pixels.size() || out.size() > pixels.size() - offset)
            return cpu::CopyResult::unmapped;
        std::copy_n(pixels.begin() + offset, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected display write");
    }
};

int main() {
    VideoOut output, other;
    Memory memory, independent;
    Display display(output, memory), second(other, independent);
    const auto handle = output.open(255, 0, 0, 0);
    constexpr DisplayBuffer a{0x100002000, 32, 32, 128, DisplayFormat::rgba8};
    constexpr DisplayBuffer b{a.address + 4096, 32, 32, 128, DisplayFormat::rgba8};
    auto reg = [&](DisplayBuffer d) { display.register_buffer(handle, 0, d); };
    rejects([&]{ second.register_buffer(handle, 0, a); }, "invalid_display_handle");
    rejects([&]{ display.register_buffer(0, 0, a); }, "invalid_display_handle");
    rejects([&]{ display.register_buffer(handle, Display::max_slots, a); }, "invalid_display_slot");
    rejects([&]{ display.front(); }, "display_queue_empty");
    rejects([&]{ display.submit(handle, 0, 1); }, "display_slot_unregistered");
    rejects([&]{ display.unregister_buffer(handle, 0); }, "display_slot_unregistered");
    rejects([&]{ reg({a.address, 31, 32, 128, a.format}); }, "unsupported_display_buffer");
    rejects([&]{ reg({a.address, 32, 33, 128, a.format}); }, "unsupported_display_buffer");
    rejects([&]{ reg({a.address, 32, 32, 256, a.format}); }, "unsupported_display_buffer");
    rejects([&]{ reg({a.address, 32, 32, 128, DisplayFormat(2)}); }, "unsupported_display_buffer");
    rejects([&]{ reg({UINT64_MAX - 4094, 32, 32, 128, a.format}); }, "display_range_overflow");
    rejects([&]{ reg({b.address + 1, 32, 32, 128, a.format}); }, "display_buffer_unreadable");

    reg(a);
    check(display.buffer(handle, 0).address == a.address);
    rejects([&]{ reg(b); }, "display_slot_registered");
    for (auto address : {a.address - 4095, a.address, a.address + 4095})
        rejects([&]{ display.register_buffer(handle, 1, {address, 32, 32, 128, a.format}); },
                "overlapping_display_buffer");
    display.register_buffer(handle, 1, b);
    rejects([&]{ display.submit(2, 0, 1); }, "invalid_display_handle");
    rejects([&]{ display.unregister_buffer(2, 0); }, "invalid_display_handle");
    rejects([&]{ display.submit(handle, 0, 0); }, "stale_display_fence");
    memory.readable = false;
    rejects([&]{ display.submit(handle, 0, 7); }, "display_buffer_unreadable");
    check(display.pending() == 0);
    memory.readable = true;
    memory.pixels[4095] = 11;
    display.submit(handle, 0, 7);
    memory.pixels[4095] = 22;
    memory.pixels[4096] = 33;
    rejects([&]{ display.submit(handle, 1, 7); }, "stale_display_fence");
    display.submit(handle, 1, 8);
    memory.pixels.fill(44);
    check(display.pending() == 2 && display.front().handle == handle && display.front().slot == 0 &&
          display.front().rgba.back() == 11 && display.front().fence == 7);

    check(other.open(255, 0, 0, 0) == handle);
    rejects([&]{ second.buffer(handle, 0); }, "display_slot_unregistered");
    second.register_buffer(handle, 0, a);
    second.submit(handle, 0, 7);
    check(second.front().rgba.back() == 0);

    rejects([&]{ display.submit(handle, 0, 9); }, "display_slot_busy");
    rejects([&]{ display.unregister_buffer(handle, 1); }, "display_slot_busy");
    rejects([&]{ display.finish(8, FlipResult::presented); }, "display_fence_mismatch");
    rejects([&]{ display.finish(7, FlipResult(99)); }, "invalid_flip_result");
    check(display.pending() == 2 && !display.last_completed() && !display.last_presented());
    check(macos::present_next(display, {}) == 0);
    check(display.last_completed() == 7 && !display.last_presented());
    check(display.front().slot == 1 && display.front().rgba.front() == 33);
    display.submit(handle, 0, 9);
    check(macos::present_next(display, [&](const DisplayFrame& frame) {
        check(frame.fence == 8 && frame.rgba.front() == 33 && display.pending() == 2);
        // AppKit can dispatch another drain while the presenter waits.
        rejects([&]{ macos::present_next(display, {}); }, "display_presenting");
        rejects([&]{ macos::present_next(display, [](const DisplayFrame&) -> int {
            throw std::logic_error("nested presenter called");
        }); }, "display_presenting");
        rejects([&]{ display.finish(8, FlipResult::headless); }, "display_presenting");
        check(macos::present_next(second, {}) == 0 && second.last_completed() == 7);
        check(display.pending() == 2 && display.front().fence == 8);
        check(display.last_completed() == 7 && !display.last_presented());
        return 0;
    }) == 0);
    check(display.pending() == 1 && display.front().fence == 9 && display.front().rgba.back() == 44);
    check(display.last_completed() == 8 && display.last_presented() == 8);
    check(macos::present_next(display, [](const DisplayFrame&) { return 77; }) == 77);
    check(!display.pending() && display.last_completed() == 8 && display.last_presented() == 8);
    display.unregister_buffer(handle, 0);
    reg(a);
    rejects([&]{ display.submit(handle, 0, 9); }, "stale_display_fence");
    display.submit(handle, 0, 10);
    rejects([&] {
        macos::present_next(display, [](const DisplayFrame&) -> int {
            throw std::runtime_error("presentation_error");
        });
    }, "presentation_error");
    check(!display.pending() && display.last_completed() == 8 && display.last_presented() == 8);
    display.submit(handle, 0, 11);
    check(macos::present_next(display, {}) == 0);
    check(display.last_completed() == 11 && display.last_presented() == 8);
}
