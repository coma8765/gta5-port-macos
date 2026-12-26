#include "services/counter.hpp"

#include <stdexcept>

using namespace ps5;
using namespace ps5::services;
using namespace std::chrono_literals;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void bindings() {
    constexpr uint64_t trap = 0x70000020;
    for (bool rate : {true, false}) {
        loader::Binding b{};
        b.symbol = rate ? "BNowx2l588E#C#D" : "fgxnMeTNUtY#C#D";
        b.type = 7;
        b.value = trap;
        b.required = {"libkernel.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
        b.decision = loader::BindingDecision::bound;
        check(counter_frequency_binding(b, trap) == rate && counter_binding(b, trap) != rate,
              "wrong counter binding");
        auto matches = rate ? counter_frequency_binding : counter_binding;
        check(!matches(b, trap + 1), "wrong counter trap");
        b.required.version = "257/2";
        check(!matches(b, trap), "unsupported counter version");
        b.required.version = "257/1";
        b.selected->identity.module = "libc.prx";
        check(!matches(b, trap), "wrong counter provider");
    }
}
}

int main() {
    bindings();
    constexpr uint64_t hz = 0x5f259bb1;
    static_assert(Counter::frequency() == hz);
    constexpr Counter::Time start{22h + 17ns};
    Counter first(start);
    check(first.read(start - 1ns) == 0 && first.read(start) == 0, "leaked clock origin");
    check(first.read(start + 1ns) == 1 && first.read(start + 2ns) == 3, "tick truncation");
    check(first.read(start + 500ms) == hz / 2, "fractional second");
    check(first.read(start + 1s - 1ns) == hz - 2 && first.read(start + 1s) == hz,
          "second boundary");
    const auto ticks = first.read(start + 3s + 500ms);
    check(ticks == 3 * hz + hz / 2 && ticks > UINT32_MAX, "full-width counter");
    check(first.read(start + 3s + 500ms) == ticks && first.read(start + 1s) == ticks &&
          first.read(start - 1s) == ticks, "clock regressed or fabricated ticks");
    Counter next(start + 4s);
    check(next.read(start + 4s) == 0 && first.read(start + 4s) == 4 * hz, "session isolation");
    check(next.read(start + 4s + 24h) == 86400 * hz, "long session conversion");
    Counter crossing(Counter::Time{} - 500ms);
    check(crossing.read(Counter::Time{} + 500ms) == hz, "signed clock boundary");
    Counter extreme(Counter::Time::min());
    check(extreme.read(Counter::Time::max()) == UINT64_MAX &&
          extreme.read(Counter::Time{}) == UINT64_MAX, "counter wrapped");
    Counter paused(start);
    check(paused.read(start + 1s) == hz, "counter pre-pause");
    paused.exclude_host_pause(start + 1s, start + 86s);
    check(paused.read(start + 86s) == hz, "host pause charged");
    paused.exclude_host_pause(start + 87s, start + 97s);
    paused.exclude_host_pause(start + 98s, start + 97s);
    check(paused.read(start + 98s) == 3 * hz, "counter did not resume");
    Counter spanning(Counter::Time::min());
    spanning.exclude_host_pause(Counter::Time::min(), Counter::Time::max() - 1s);
    check(spanning.read(Counter::Time::max()) == hz, "pause extent overflow");
    Counter live;
    const auto now = live.read();
    check(live.read() >= now, "steady clock regressed");
}
