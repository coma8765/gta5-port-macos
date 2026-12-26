#include "runtime/outer_clock.hpp"

#include <stdexcept>

using Timer = ps5::runtime::OuterClock;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("outer clock mismatch");
}

int main() {
    Timer clock(true, 100);
    Timer::Scope dispatch(Timer::dispatch, 110);
    Timer::Scope engine(Timer::engine, 120);
    Timer::Scope nested(Timer::publication, 125);
    Timer::Scope wait(Timer::wait, 126);
    wait.finish(140);
    nested.finish(145);
    engine.finish(150);
    Timer::retry();
    Timer::Scope second(Timer::engine, 152);
    second.finish(160);
    dispatch.finish(170);
    dispatch.finish(171); // explicit close and destructor charge exactly once

    Timer::Scope service(Timer::handler, 180);
    Timer::Scope publish(Timer::publication, 181);
    Timer::Scope drain(Timer::wait, 184);
    drain.finish(190);
    publish.finish(195);
    service.finish(200);
    Timer::Scope capture(Timer::capture, 210);
    capture.finish(230);
    auto row = clock.close(1, 90, 240);
    check(row.valid && row.prefix == 10 && row.retries == 1);
    check(row.elapsed == decltype(row.elapsed){40, 22, 18, 6, 20, 14, 20});
    check(row.visits == decltype(row.visits){0, 1, 2, 1, 1, 2, 2});

    {
        Timer disabled(false, 0);
        Timer::Scope ignored(Timer::handler, 999);
        Timer::retry();
    }
    row = clock.close(2, 240, 245);
    check(row.valid && row.prefix == 0 && row.retries == 0);
    check(row.elapsed == decltype(row.elapsed){5} && row.visits == decltype(row.visits){});
    Timer::Scope empty(Timer::handler, 245);
    empty.finish(245);
    row = clock.close(3, 245, 245);
    check(row.valid && row.visits[Timer::handler] == 1 && row.elapsed == decltype(row.elapsed){});
    check(!clock.close(4, 244, 250).valid);
    check(!clock.close(6, 250, 260).valid);
    check(!clock.close(7, 260, 259).valid);

    // Exceptions restore the enclosing phase and preserve the handler count.
    Timer unwind(true, 0);
    auto fail = [](int) -> int { throw 1; };
    try {
        Timer::payload(fail, 0);
        check(false);
    } catch (int value) {
        check(value == 1);
    }
    const auto end = Timer::ns(Timer::Clock::now());
    row = unwind.close(1, 0, end);
    check(row.valid && row.visits[Timer::handler] == 1 &&
          row.elapsed[Timer::other] + row.elapsed[Timer::handler] == end);
}
