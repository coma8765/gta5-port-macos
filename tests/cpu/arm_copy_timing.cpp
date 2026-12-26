#include "cpu/arm_copy_timing.hpp"
#include <stdexcept>
#include <thread>

using T = ps5::cpu::ArmCopyTiming;

int main() {
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("copy scope mismatch");
    };
    T off(false), on(true);
    {
        T::Body body(off);
        T::Transfer copy(8);
        copy.direct();
    }
    check(!off.take().transfers);
    {
        T::Transfer other(10);
        T::Retirement r;
    }
    {
        T::Body body(on);
        body.resolved(T::Path::list);
        T::Transfer copy(32);
        T::Retirement r;
        T::Retirement inner;
        T::Transfer nested(256);
        std::thread([] { T::Transfer unrelated(2); }).join();
    }
    {
        T::Body body(on);
        body.resolved(T::Path::scratch);
        { T::Retirement r; }
        T::Transfer copy(24);
        copy.direct();
    }
    try {
        T::Body body(on);
        throw 1;
    } catch (int) {}
    { T::Transfer unrelated(10); }
    const auto c = on.take();
    check(c.bodies == 3 && c.scratch == 1 && c.list == 1 && c.ordinary == 1);
    check(c.transfers == 2 && c.bytes == 56 && c.direct == 1 && c.direct_bytes == 24);
    check(c.retirements == 2 && c.retirement_ns >= c.nested_ns && c.transfer_ns >= c.nested_ns);
    check(c.body_ns >= c.transfer_ns + c.retirement_ns - c.nested_ns);
    check(!on.take().bodies);
}
