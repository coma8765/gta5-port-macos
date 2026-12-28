#include "runtime/outer_clock.hpp"

#include <stdexcept>

using Timer = ps5::runtime::OuterClock;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("outer clock mismatch");
}

static void boundaries() {
    using Kind = Timer::Kind;
    Timer clock(true, 0, true);
    Timer::Scope call(Timer::dispatch, 1);
    Timer::Scope a(Timer::engine, 4);
    a.finish(6);
    Timer::retry();
    Timer::Scope b(Timer::engine, 10);
    b.finish(11);
    call.finish(13);
    Timer::Scope math(Timer::handler, 18, Kind::scalar);
    math.finish(20);
    Timer::Scope ret(Timer::dispatch, 26, Kind::checked);
    Timer::Scope c(Timer::engine, 33);
    Timer::Scope publication(Timer::publication, 34);
    publication.finish(44);
    c.finish(45, true);
    ret.finish(53);
    Timer::Scope next(Timer::dispatch, 62);
    Timer::Scope d(Timer::engine, 63);
    d.finish(64);
    next.finish(65);
    Timer::Scope imports(Timer::handler, 75, Kind::dynamic);
    imports.finish(76);
    // A requested return can fall back to a normal engine run.
    Timer::Scope fallback(Timer::dispatch, 77, Kind::checked);
    Timer::Scope e(Timer::engine, 78);
    e.finish(79);
    fallback.finish(80);
    Timer::Scope interrupted(Timer::publication, 81);
    interrupted.finish(82);
    Timer::Scope split(Timer::handler, 84, Kind::dynamic);
    split.finish(85);
    auto row = clock.close(1, 0, 86);
    const auto& v = row.boundaries;
    check(row.valid && row.retries == 1 && v.checked == 2 && v.fast == 1 && v.fast_ns == 2);
    check(row.elapsed[Timer::engine] == 7 && row.elapsed[Timer::publication] == 11);
    check(v.enter == 4 && v.leave == 3 && v.ret_enter == 8 && v.ret_leave == 9 &&
          v.retry == 4 && !v.dispatch_rest && row.elapsed[Timer::dispatch] == 28);
    check(v.to_scalar == 5 && v.to_dynamic == 10 && !v.to_handler && v.from_handler == 7 &&
          v.resume == 9 && v.other_rest == 5 && row.elapsed[Timer::other] == 36);
    auto idle = clock.close(2, 86, 90);
    check(idle.valid && idle.boundaries.other_rest == 4 && !idle.boundaries.checked &&
          !idle.boundaries.fast_ns);
    Timer::Scope wrong(Timer::dispatch, 91);
    Timer::Scope run(Timer::engine, 92);
    run.finish(93, true);
    wrong.finish(94);
    check(!clock.close(3, 90, 95).valid);
}

static void upper_only() {
    // The two CPU scopes use no clock. These zero timestamps would invalidate
    // any ordinary clock started at 100. A publication still has its own clock.
    Timer clock(true, 100, false, true);
    {
        Timer::Scope call(Timer::dispatch);
        Timer::Scope first(Timer::engine, 0);
        Timer::Scope publication(Timer::publication, 110);
        Timer::Scope wait(Timer::wait, 110);
        wait.finish(130);
        publication.finish(134);
        Timer::retry();
        Timer::Scope second(Timer::engine, 0);
    }
    Timer::Scope callback(Timer::handler, 140);
    Timer::Scope nested(Timer::publication, 143);
    nested.finish(145);
    callback.finish(150);
    {
        Timer::Scope ret(Timer::dispatch, Timer::Kind::checked);
        Timer::Scope engine(Timer::engine, 0);
    }
    Timer::Scope capture(Timer::capture, 158);
    capture.finish(163);
    auto row = clock.close(1, 93, 166);
    check(row.valid && row.prefix == 7 && row.retries == 1 && row.boundaries.checked == 1);
    check(row.visits == decltype(row.visits){0, 2, 3, 1, 1, 2, 1});
    check(row.elapsed == decltype(row.elapsed){27, 0, 0, 8, 5, 6, 20});
    row = clock.close(2, 166, 170);
    check(row.valid && row.elapsed[Timer::other] == 4 && !row.boundaries.checked);
}

static void compiled_scalar(bool upper) {
    Timer clock(true, 100, !upper, upper);
    Timer::Scope call(Timer::dispatch, 102);
    Timer::Scope engine(Timer::engine, 104);
    Timer::Scope scalar(Timer::handler, 109, Timer::Kind::scalar);
    scalar.finish(114);
    engine.finish(120);
    Timer::compiled_returns(1);
    call.finish(123);
    const auto row = clock.close(1, 100, 125);
    check(row.valid && row.boundaries.checked == 1 && row.boundaries.fast == 1);
    check(row.visits == decltype(row.visits){0, 3, 3, 1, 0, 0, 0});
    check(row.elapsed[Timer::handler] == 5 && row.elapsed[Timer::engine] == (upper ? 0 : 11));
    check(row.elapsed[Timer::dispatch] == (upper ? 0 : 5) && row.elapsed[Timer::other] == (upper ? 20 : 4));
}

int main() {
    compiled_scalar(false);
    compiled_scalar(true);
    boundaries();
    upper_only();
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
    check(!row.boundaries.enter && !row.boundaries.retry && !row.boundaries.other_rest);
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
