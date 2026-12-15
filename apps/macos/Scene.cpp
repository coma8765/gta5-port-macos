#include "Scene.hpp"
#include "macos/pad_channel.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <cstring>
#include <time.h>

namespace ps5::macos {
namespace {
// Only the 120-byte PadData record is writable. No guest execution is
// involved in this generated input-to-render exercise.
struct Record final : cpu::GuestMemory {
    std::array<uint8_t, 120> bytes{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        return cpu::CopyResult::protected_access;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (address != 1 || data.size() != bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(data.begin(), data.end(), bytes.begin());
        return cpu::CopyResult::ok;
    }
};

int movement(int stick, bool low, bool high) {
    if (low != high) return low ? -2 : 2;
    const int offset = stick - 128;
    if (std::abs(offset) <= 13) return 0;
    return (offset < 0 ? -1 : 1) * (std::abs(offset) >= 96 ? 2 : 1);
}
}

struct Scene::Impl {
    std::shared_ptr<GuestKeyboard> keyboard;
    PadChannel channel;
    PadChannel::Cursor cursor;
    std::array<uint64_t, PadChannel::capacity> events{};
    services::Pad pad;
    uint32_t handle{};
    uint64_t timestamp{};
    Impl() {
        pad.initialize();
        handle = pad.open(1, 0, 0, 0);
    }
    SceneState state;
    std::array<uint8_t, 10> previous{0,0,0,0,128,128,128,128};
};

Scene::Scene(std::shared_ptr<GuestKeyboard> keyboard, EventClock clock)
    : impl_(std::make_unique<Impl>()) {
    if (!keyboard) throw std::invalid_argument("missing scene input");
    auto& s = *impl_;
    s.keyboard = std::move(keyboard);
    s.keyboard->reset();
    s.pad.bind([&s] { return s.channel.sample(s.cursor, s.timestamp); });
    s.keyboard->observe([&s, clock](auto input, bool reset, bool motion) {
        const auto time = clock ? clock() : clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000;
        auto sequence = s.channel.publish(input, reset, motion);
        s.events[sequence % s.events.size()] = time;
    });
}

Scene::Scene(services::Pad::Source input) : impl_(std::make_unique<Impl>()) {
    if (!input) throw std::invalid_argument("missing scene input");
    impl_->pad.bind(std::move(input));
}

Scene::~Scene() {
    if (!impl_->keyboard) return;
    impl_->keyboard->observe({});
    impl_->keyboard->reset();
}

void Scene::resetInput() {
    auto& s = *impl_;
    if (s.keyboard) s.keyboard->reset();
    // Pause discards queued transitions without reporting an artificial
    // input latency sample after resume.
    s.events.fill(0);
    s.state.action = false;
}

SceneState Scene::step(uint64_t timestamp_us) {
    auto& s = *impl_;
    s.timestamp = timestamp_us;
    Record record;
    s.pad.read(record, s.handle, 1, 1);
    auto& bytes = record.bytes;
    uint32_t buttons;
    std::memcpy(&buttons, bytes.data(), sizeof(buttons));
    auto& state = s.state;
    state.input_us = 0;
    if (!std::equal(s.previous.begin(), s.previous.end(), bytes.begin())) {
        state.input_us = s.events[s.cursor.sequence % s.events.size()];
        std::copy_n(bytes.begin(), s.previous.size(), s.previous.begin());
    }
    state.x = std::clamp(state.x + movement(bytes[4], buttons & 0x80, buttons & 0x20), 14, 306);
    state.y = std::clamp(state.y + movement(bytes[5], buttons & 0x10, buttons & 0x40), 14, 166);
    state.action = buttons & 0xf000;
    return state;
}

gpu::SubmissionCapture Scene::capture(SceneState state) {
    // Keep the generated shaders, descriptors, four fills and three draws
    // intact. Change the red source clear to white for vertex tinting.
    auto capture = observed_fixture();
    constexpr std::array<uint32_t,4> red{0xff0000ff,0xff0000ff,0xff0000ff,0xff0000ff};
    auto clear = std::ranges::search(capture.commands.words, red);
    if (clear.empty()) throw std::runtime_error("missing fixture clear");
    std::ranges::fill(clear, 0xffffffff);

    // The second draw builds the landscape. The third copies it and adds
    // a two-facet marker sampled from the bright center of the horizon.
    struct Vertex {
        float x, y, u, v;
        uint32_t rgba;
        uint32_t padding[3]{};
    };
    static_assert(sizeof(Vertex) == 32);
    auto point = [](int x, int y, uint32_t rgb, bool marker = false) {
        auto rgba = 0xff000000 | (rgb & 255) << 16 | (rgb & 0xff00) | (rgb >> 16);
        return Vertex{float(x), float(y), marker ? 160.f : float(x), marker ? 119.f : float(y), rgba};
    };
    std::array<Vertex, 36> vertices;
    auto out = vertices.begin();
    auto quad = [&](Vertex tl, Vertex tr, Vertex bl, Vertex br) {
        for (auto v : {tl,tr,bl,tr,br,bl}) *out++ = v;
    };
    quad(point(0,0,0x101739), point(320,0,0x12335a),
         point(0,120,0xff9986), point(320,120,0xffefd0));
    auto peak = [&](int l, int x, int y, int r, int ridge, uint32_t light, uint32_t dark) {
        for (auto v : {point(l,120,0x123455), point(x,y,light), point(ridge,120,0x226178),
                       point(x,y,dark), point(r,120,0x101f39), point(ridge,120,0x102942)})
            *out++ = v;
    };
    peak(-64, 52, 44, 151, 79, 0x54b2b5, 0x23456a);
    peak(177, 271, 67, 383, 249, 0x478fa3, 0x23355c);
    quad(point(0,120,0x4aaaaa), point(320,120,0x4b9eb5),
         point(0,180,0x081832), point(320,180,0x0d2341));
    quad(point(0,0,0xffffff), point(320,0,0xffffff),
         point(0,180,0xffffff), point(320,180,0xffffff));
    const int x = std::clamp(state.x,14,306), y = std::clamp(state.y,14,166);
    const int radius = state.action ? 13 : 8;
    const auto left = state.action ? 0x92ffff : 0xffffb6;
    const auto right = state.action ? 0x00bfef : 0xff7418;
    for (auto v : {point(x-radius,y,left,true), point(x,y-radius,left,true), point(x,y+radius,left,true),
                   point(x,y-radius,right,true), point(x+radius,y,right,true), point(x,y+radius,right,true)})
        *out++ = v;
    auto stream = std::ranges::find(capture.resources, 0x2000000, &gpu::Resource::address);
    if (stream == capture.resources.end() || stream->bytes.size() != sizeof(vertices))
        throw std::runtime_error("unexpected fixture vertex layout");
    std::memcpy(stream->bytes.data(), vertices.data(), sizeof(vertices));
    return capture;
}

std::unique_ptr<ObservedBatch> Scene::batch(SceneState state) {
    return std::make_unique<ObservedBatch>(capture(state));
}
}
