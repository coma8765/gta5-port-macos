#include "../../src/cpu/reference.hpp"
#include "macos/display.hpp"
#include "runtime/session.hpp"

#include <cstring>
#include <iostream>
#include <string_view>

namespace {
#include "video.inc"
using namespace ps5;
using namespace std::chrono_literals;

constexpr uint64_t base = 0x100001000;
constexpr unsigned page = 4096;
static_assert(sizeof(video_bin) <= page);

uint32_t narrow(uint64_t value) {
    if (value > UINT32_MAX) throw std::runtime_error("video_argument_overflow");
    return static_cast<uint32_t>(value);
}

void check_frame(const services::DisplayFlip& flip, unsigned i) {
    // Independent samples from the background, nose, window and exhaust.
    constexpr uint32_t samples[][3]{
        {0xff6850ff, 0xffede132, 0xff45d6ff},
        {0xfff2faff, 0xfff2faff, 0xff6850ff},
        {0xffede132, 0xff45d6ff, 0xff381719}
    };
    auto pixel = [&](unsigned x, unsigned y) {
        uint32_t rgba;
        std::memcpy(&rgba, flip.rgba.data() + 4 * (32 * y + x), 4);
        return rgba;
    };
    if (flip.slot != i % 2 || flip.fence != 7 + i || pixel(0, 0) != 0xff381719 ||
        pixel(16, 10) != samples[i][0] || pixel(16, 18) != samples[i][1] ||
        pixel(16, 26) != samples[i][2])
        throw std::runtime_error("unexpected_display_frame");
}

// Fixed generated trap protocol. Only embedded fixture code is executable.
int run(const Present& present) {
    auto engine = cpu::unicorn();
    engine->map(base, page, 5);
    engine->map(base + page, 2 * page, 6);
    engine->write(base, video_bin);
    const auto thread = engine->create({.rip = base});
    runtime::Session session(*engine, std::array{thread}, 256, 64,
                             std::chrono::steady_clock::now() + 30s);
    services::VideoOut ports;
    services::Display display(ports, engine->memory());
    auto service = [&](unsigned offset) {
        auto event = session.dispatch(std::array{runtime::Trap{base + offset, base + offset + 1}});
        if (event.thread != thread || event.exit.reason != cpu::Reason::service)
            throw std::runtime_error("video_service: " + event.exit.detail);
        return event.exit.state;
    };

    const auto open = service(64);
    const auto handle = ports.open(open.rdi, open.rsi, open.rdx, open.rcx);
    engine->set_r11(thread, handle);
    for (unsigned i = 0; i < 2; ++i) {
        const auto r = service(96);
        display.register_buffer(narrow(r.rdi), narrow(r.rsi), {
            r.rdx, narrow(r.rcx), narrow(r.rax), 128, services::DisplayFormat(narrow(r.r11))});
        if (display.buffer(handle, i).address != base + (i + 1) * page)
            throw std::runtime_error("unexpected_display_address");
        engine->set_r11(thread, 0);
    }

    for (unsigned i = 0; i < 3; ++i) {
        const auto r = service(128);
        display.submit(narrow(r.rdi), narrow(r.rsi), narrow(r.rdx));
        check_frame(display.front(), i);
        std::cout << "generated flip handle=" << handle << " slot=" << r.rsi
                  << " fence=" << r.rdx << '\n';
        if (int rc = macos::present_next(display, present)) return rc;
        if (display.pending() || display.last_completed() != r.rdx ||
            display.last_presented() != (present ? r.rdx : 0))
            throw std::runtime_error("unexpected_flip_completion");
        engine->set_r11(thread, display.last_completed());
    }
    service(160); // Guest checked the final completion before reaching this trap.
    display.unregister_buffer(handle, 0);
    display.unregister_buffer(handle, 1);
    std::cout << "completed=" << display.last_completed()
              << " presented=" << display.last_presented() << '\n';
    return 0;
}
}

int main(int argc, char** argv) try {
    if (argc == 1) return run({});
    if (argc == 2 && std::string_view(argv[1]) == "--present") return with_window(run);
    std::cerr << "usage: gpu_video [--present]\n";
    return 2;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
