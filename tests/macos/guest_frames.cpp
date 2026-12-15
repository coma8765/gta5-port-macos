#include "macos/frame_queue.hpp"
#include "macos/guest_keyboard.hpp"

#include <stdexcept>
using namespace ps5::macos;
void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

int main() {
    for (bool flip_first : {false, true}) {
        FrameQueue a;
        GuestKeyboard keyboard;
        keyboard.key(49, true);
        FrameId old{a.session(), 1, 9, 0};
        check(a.submit(old), "A rejected");
        a.complete(old);
        a.flip(old);
        check(a.ready() == old, "A did not reach Metal");
        keyboard.reset();
        FrameQueue b;
        FrameId current{b.session(), 1, 9, 0};
        check(b.submit(current), "B rejected");
        b.presented(old, 4);
        b.copied(old);
        b.flip(old);
        b.complete(old);
        check(!b.retire() && !b.ready() && !keyboard.sample(5).buttons, "stale callback");
        if (flip_first) b.flip(current);
        else b.complete(current);
        check(!b.ready(), "premature submission");
        if (flip_first) b.complete(current);
        else b.flip(current);
        check(b.ready() == current && !b.ready(), "missing or duplicate submission");
        b.presented(old, 7);
        b.copied(old);
        check(!b.retire(), "stale credit");
        if (flip_first) b.presented(current, 8);
        else b.copied(current);
        check(!b.retire(), "early retirement");
        if (flip_first) b.copied(current);
        else b.presented(current, 8);
        auto receipt = b.retire();
        check(receipt && receipt->id == current && receipt->presented == 8 && !receipt->error, "credit");
        b.presented(current, 9);
        check(!b.retire(), "duplicate credit");
    }
    FrameQueue queue;
    FrameId first{queue.session(), 1, 1, 0}, second{queue.session(), 2, 1, 1};
    FrameId third{queue.session(), 3, 2, 0};
    check(queue.submit(first) && !queue.submit(third), "busy slot reused");
    check(queue.submit(second) && !queue.submit({queue.session(), 3, 1, 2}), "in-flight cap");
    queue.complete(second);
    queue.flip(second);
    queue.flip(first);
    queue.complete(third);
    check(!queue.ready(), "out-of-order or wrong generation");
    queue.complete(first);
    check(queue.ready() == first && queue.ready() == second, "submission order");
    queue.copied(second);
    queue.presented(second, 14);
    check(!queue.retire(), "out-of-order credit");
    queue.presented(first, 0);
    queue.presented(first, 1);
    queue.copied(first);
    auto drop = queue.retire();
    check(drop && drop->error && !drop->presented, "credited dropped drawable");
    auto shown = queue.retire();
    check(shown && shown->id == second && shown->presented == 14, "second lost");
    check(!queue.submit(first) && queue.submit(third), "stale sequence or slot leak");
    queue.flip(third);
    queue.complete(third);
    check(queue.ready() == third, "slot reuse");
    queue.copied(third, "presentation_command");
    auto error = queue.retire();
    check(error && error->error && !error->presented, "command failure");
}
