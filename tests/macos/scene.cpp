#include "Scene.hpp"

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
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
