#include "gpu/queue.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("synthetic queue mismatch");
}

static void rejects(auto operation, std::string_view reason, std::size_t offset) {
    try {
        operation();
    } catch (const Error& error) {
        check(error.reason == reason && error.offset == offset);
        return;
    }
    throw std::runtime_error("invalid synthetic queue operation accepted");
}

int main() {
    FrameQueue queue;
    std::array<uint8_t, 16> pixels{42};
    Snapshot texture[]{{0x100002000, pixels}};
    Word words[]{0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1, 0xc0012d00, 3, 2,
                 0xc0064900, 7, 0, 0, 0, 0, 0, 0};
    Word fragment[]{0x7e0002ff, 0x3f000000, 0x020f0100};
    auto submit = [&]() -> const Frame& { return queue.submit({words, texture}, triangle_vertex, fragment); };
    rejects([&]{ queue.complete(7); }, "no_pending_frame", 0);
    const auto& first = submit();
    fragment[1] = 0x3f800000;
    check(first.shaders.gain == .5f);
    pixels[0] = 99;
    words[11] = 8;
    check(first.draw.fence == 7 && first.draw.texture[0] == 42 && first.texture_version == 1);
    rejects(submit, "queue_busy", 0);
    rejects([&]{ queue.complete(8); }, "completion_fence_mismatch", 11);
    rejects([&]{ queue.flip(7); }, "unexpected_flip", 10);
    check(!queue.last_completed() && !queue.last_flipped() && !queue.last_presented());

    queue.complete(7);
    rejects([&]{ queue.complete(7); }, "duplicate_completion", 10);
    rejects([&]{ queue.flip(8); }, "flip_fence_mismatch", 11);
    rejects([&]{ queue.presented(7); }, "unexpected_presentation", 10);
    check(queue.last_completed() == 7 && !queue.last_flipped() && !queue.last_presented());

    queue.flip(7);
    rejects([&]{ queue.flip(7); }, "unexpected_flip", 10);
    rejects([&]{ queue.presented(8); }, "presentation_fence_mismatch", 11);
    rejects(submit, "queue_busy", 0);
    check(queue.last_flipped() == 7 && !queue.last_presented());
    queue.presented(7);
    check(queue.last_presented() == 7);
    rejects([&]{ queue.presented(7); }, "no_pending_frame", 0);

    // Invalid submissions cannot advance either the fence or the texture version.
    words[11] = 6;
    rejects(submit, "stale_fence", 11);
    words[11] = 8;
    words[8] = 4;
    rejects(submit, "unsupported_draw", 7);
    words[8] = 3;
    fragment[2] |= 1;
    rejects(submit, "unsupported_texture_slot", 2);
    fragment[2] = 0x020f0100;
    pixels[0] = 42;
    check(submit().texture_version == 1);
    rejects([&]{ queue.discard(7); }, "discard_fence_mismatch", 11);
    queue.discard(8);
    rejects(submit, "stale_fence", 11);
    check(queue.last_completed() == 7 && queue.last_flipped() == 7);

    words[11] = 9;
    pixels[0] = 99;
    check(submit().texture_version == 2);
    queue.complete(9);
    queue.flip(9);
    rejects([&]{ queue.presented(7); }, "presentation_fence_mismatch", 11);
    queue.discard(9);
    check(queue.last_completed() == 9 && queue.last_flipped() == 9 && queue.last_presented() == 7);

    words[11] = 10;
    words[5] = 2;
    texture[0].address = 0x200002000;
    check(submit().texture_version == 3);
    queue.complete(10);
    queue.flip(10);
    queue.presented(10);
    check(queue.last_presented() == 10);
}
