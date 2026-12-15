#include "Scene.hpp"
#include "macos/pad_channel.hpp"

#include <iostream>
#include <string_view>

using namespace ps5::macos;

namespace {
uint64_t now;
uint64_t event_time() { return now; }
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void input() {
    auto keyboard = std::make_shared<GuestKeyboard>();
    Scene scene(keyboard, event_time);
    auto state = scene.step(10);
    require(state.x == 160 && state.y == 90 && !state.action && !state.input_us, "initial scene");
    now = 15;
    keyboard->key(2, true);
    state = scene.step(20);
    require(state.x == 162 && state.y == 90 && state.input_us == 15, "missing D through Pad");
    state = scene.step(21);
    require(state.x == 164 && state.input_us == 0, "hold repeated an event");
    now = 22;
    keyboard->reset();
    state = scene.step(23);
    require(state.x == 164 && state.input_us == 22, "focus loss");
    now = 24;
    keyboard->key(49, true);
    now = 25;
    keyboard->key(49, false);
    state = scene.step(30);
    require(state.action && state.input_us == 24, "missed action edge");
    state = scene.step(31);
    require(!state.action && state.input_us == 25, "missed action release");
    now = 32;
    keyboard->controller({0x4010, 0});
    state = scene.step(33);
    require(state.action && state.y == 88 && state.x == 162, "controller buttons and stick");
    now = 34;
    keyboard->controller({}, true);
    state = scene.step(35);
    require(!state.action && state.y == 88 && state.x == 162 && state.input_us == 34, "disconnect");
    now = 36;
    keyboard->controller({0, 180});
    now = 37;
    keyboard->controller({0, 240});
    state = scene.step(38);
    require(state.x == 164 && state.input_us == 37, "coalesced motion event");
    keyboard->key(49, true);
    scene.resetInput();
    state = scene.step(39);
    require(!state.action && !state.input_us && state.x == 164, "pause leaked an edge");
    keyboard->controller({0, 255, 0});
    for (int i = 0; i < 200; ++i) state = scene.step(40 + i);
    require(state.x == 306 && state.y == 14, "escaped the scene");
    keyboard->controller({0, 0, 255});
    for (int i = 0; i < 200; ++i) state = scene.step(240 + i);
    require(state.x == 14 && state.y == 166, "escaped the scene");

}

constexpr uint16_t space = 49, key_d = 2;

// Force every slot to hold distinct older metadata, leaving Cross sampled
// as held. Queue unobserved movement before focus loss to catch stale input.
void wrapped_focus() {
    auto keyboard = std::make_shared<GuestKeyboard>();
    Scene scene(keyboard, event_time);
    constexpr auto taps = PadChannel::capacity * 3;
    for (size_t i = 0; i < taps; ++i) {
        now = 1000 + i * 10;
        keyboard->key(space, true);
        auto pressed = scene.step(now + 1);
        require(pressed.action && pressed.input_us == now, "wrong timestamp while wrapping");
        now += 3;
        keyboard->key(space, false);
        auto released = scene.step(now + 1);
        require(!released.action && released.input_us == now, "lost release while wrapping");
    }
    now = 4000;
    keyboard->key(space, true);
    require(scene.step(4001).action, "initial Cross missing");
    now = 4002;
    keyboard->key(key_d, true);
    now = 4003;
    keyboard->reset();
    // Fill the entire retained history after reset, including a fresh Cross
    // tap. The reset itself must still be observable before the new press.
    constexpr unsigned history = 32;
    for (unsigned i = 0; i < history; ++i) {
        now = 5000 + i * 7;
        keyboard->key(space, i % 2 == 0);
    }
    auto neutral = scene.step(6000);
    require(!neutral.action && neutral.input_us == 4003 && neutral.x == 160, "wrapped focus reset");
    for (unsigned i = 0; i < history; ++i) {
        auto edge = scene.step(6001 + i);
        require(edge.action == (i % 2 == 0) && edge.x == 160, "wrong edge after refocus");
        require(edge.input_us == 5000 + i * 7, "stale event time after refocus");
    }
    require(scene.step(6100).input_us == 0, "refocus replayed a timestamp");
}

void overflow_and_motion() {
    auto keyboard = std::make_shared<GuestKeyboard>();
    Scene scene(keyboard, event_time);
    // One more change than the retained history collapses to the latest
    // snapshot. A subsequent release and motion must still arrive in order.
    for (unsigned i = 0; i < 33; ++i) {
        now = 7000 + i;
        keyboard->key(space, i % 2 == 0);
    }
    auto latest = scene.step(7100);
    require(latest.action && latest.input_us == 7032, "overflow selected stale press");
    require(scene.step(7101).input_us == 0, "overflow replayed old history");
    now = 7102;
    keyboard->key(space, false);
    for (unsigned i = 0; i < 100; ++i) {
        now = 7103 + i;
        keyboard->controller({0, uint8_t(i % 2 ? 255 : 0)});
    }
    auto release = scene.step(7300);
    require(!release.action && release.input_us == 7102 && release.x == 160,
            "coalesced motion replaced a release");
    auto motion = scene.step(7301);
    require(motion.x == 162 && motion.input_us == 7202, "wrong coalesced motion time");
    // The producer can update the same analog slot after its first poll.
    now = 7302;
    keyboard->controller({0, 0});
    auto reverse = scene.step(7303);
    require(reverse.x == 160 && reverse.input_us == 7302, "lost same-slot axis reversal");
    auto held = scene.step(7304);
    require(held.x == 158 && !held.input_us, "stationary stick repeated an event");
}

void disconnect_and_pause() {
    auto keyboard = std::make_shared<GuestKeyboard>();
    Scene scene(keyboard, event_time);
    now = 8000;
    keyboard->key(key_d, true);
    now = 8001;
    keyboard->controller({0x4000});
    auto move = scene.step(8010);
    require(move.x == 162 && !move.action && move.input_us == 8000, "keyboard setup");
    auto both = scene.step(8011);
    require(both.x == 164 && both.action && both.input_us == 8001, "controller setup");
    now = 8020;
    keyboard->controller({}, true);
    now = 8021;
    keyboard->key(space, true);
    auto detached = scene.step(8030);
    require(detached.x == 166 && !detached.action && detached.input_us == 8020,
            "disconnect lost held keyboard movement");
    auto fresh = scene.step(8031);
    require(fresh.x == 168 && fresh.action && fresh.input_us == 8021, "missed new keyboard action");

    now = 8040;
    scene.resetInput();
    now = 8050;
    keyboard->key(space, true);
    auto paused = scene.step(8060);
    require(!paused.action && !paused.input_us && paused.x == 168, "pause credited an event");
    auto resumed = scene.step(8061);
    require(resumed.action && resumed.input_us == 8050 && resumed.x == 168, "lost post-pause press");
}

int metal() {
    BatchRenderer renderer;
    auto keyboard = std::make_shared<GuestKeyboard>();
    Scene scene(keyboard);
    std::vector<uint8_t> still, moved, action, restored;
    auto first = Scene::batch(scene.step(1));
    require(first->image_count() == 4 && first->draw_count() == 3, "wrong workload");
    if (int rc = first->run(renderer, still)) return rc;
    keyboard->key(2, true);
    for (int i = 2; i <= 21; ++i) scene.step(i);
    keyboard->key(2, false);
    if (int rc = Scene::batch(scene.step(22))->run(renderer, moved)) return rc;
    require(still != moved, "moving the player did not change any rendered pixel");
    keyboard->key(49, true);
    if (int rc = Scene::batch(scene.step(23))->run(renderer, action)) return rc;
    keyboard->reset();
    if (int rc = Scene::batch(scene.step(24))->run(renderer, restored)) return rc;
    require(restored == moved, "focus reset did not restore the idle marker");
    for (const auto *frame : {&still, &moved, &action})
        require(frame->size() == 320 * 180 * 4, "invalid readback extent");
    auto pixel = [](const auto& frame, int x, int y) {
        std::array<uint8_t,4> rgba;
        std::copy_n(frame.data() + (y*320+x)*4, 4, rgba.begin());
        return rgba;
    };
    auto idle = pixel(still, 163, 90);
    require(idle[0] > 240 && idle[1] < 110 && idle[2] < 35 &&
            pixel(moved, 203, 90) == idle && pixel(moved, 163, 90) != idle, "marker position");
    auto active = pixel(action, 210, 90);
    require(active[0] < 10 && active[1] > 100 && active[2] > 120 &&
            active != pixel(moved, 210, 90), "action color or size");
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 320; ++x) {
            if (std::abs(y-90) <= 13 && (std::abs(x-160) <= 13 || std::abs(x-200) <= 13))
                continue;
            require(pixel(still,x,y) == pixel(moved,x,y) && pixel(moved,x,y) == pixel(action,x,y),
                    "movement modified the background");
        }
    }
    return 0;
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--metal") return metal();
    input();
    wrapped_focus();
    overflow_and_motion();
    disconnect_and_pause();
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return 1;
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
