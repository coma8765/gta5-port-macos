#include "scoped_service_fixture.hpp"
#include "services/batch3.hpp"
#include "services/scoped_game_update.hpp"
#include "services/scoped_guest_dialogs.hpp"
#include "services/scoped_network.hpp"
#include "services/scoped_optional.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("plugin network check at line " + std::to_string(line));
}
}

int main() {
    test::ServiceFixture::Memory m;
    auto& bytes = m.pages[0];
    bytes.fill(0xaa);
    constexpr uint64_t error = 32, in = 64, out = 128;
    ScopedWeb web;
    ScopedNetwork network;
    auto net = [&](std::string_view nid, uint64_t a) {
        return network.dispatch(nid, m, {.rdi=a}, error, web);
    };
    uint32_t word{};
    check(net("Rbvt+5Y2iEw", 0xff0102) == 0x201);
    check(net("zJGf8xjFnQE", 9) == 0x80410109 && scoped_io::get(m, error, word) && word == 9);
    check(net("JO4yuTuMoKI", 4093) == 0x80412107 && net("JO4yuTuMoKI", in) == 0x80412111);
    check(scoped_io::put(m, in, 16u) && net("JO4yuTuMoKI", in) == 0x80412108 && bytes[in+4] == 0xaa);

    Batch3 ctl;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0) {
        cpu::Registers r{.rdi=a, .rsi=b, .rdx=c};
        return ctl.dispatch(nid, m, r);
    };
    constexpr uint64_t user = 0x100000042;
    constexpr auto add = "UJ+Z7Q+4ck0", remove = "Rqm2OnZMCz0";
    check(!call(add, 7, user, out) && !call(add, 8, 2, out) && !call(remove, 0));
    check(!call(add, 9, user, out) && scoped_io::get(m, out, word) && !word);
    std::vector<Batch3::Pair> snapshot;
    auto take = [&](uint64_t target, uint64_t arg) { snapshot.push_back({target,arg}); };
    ctl.collect_disconnected(take);
    check(!call(remove, 1) && !call(add, 10, 3, out));
    check(snapshot == std::vector<Batch3::Pair>{{9,user},{8,2}});
    snapshot.clear();
    ctl.collect_disconnected(take);
    check(snapshot == std::vector<Batch3::Pair>{{10,3}} && !call(Batch3::check_callback_nid));
    check(!call(add, 11, 4, out));
    ctl.reset_callbacks();
    check(!call(Batch3::check_callback_nid) && call(remove, 0) == 0x80412104);

    ScopedOptional optional;
    auto signal = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0) {
        return optional.dispatch(nid, m, {.rdi=a, .rsi=b, .rdx=c});
    };
    const auto& [init, term] = scoped_signaling_nids;
    const auto& [prepare, activate, local] = scoped_signaling_plugin_nids;
    constexpr uint32_t inactive = 0x80553301, bad = 0x80553303, unavailable = 0x80552d06;
    check(signal(local, 0, out) == inactive && scoped_io::put(m, in, std::array<uint64_t,5>{0,4096}));
    check(!signal(init, in) && signal(local) == bad && signal(local, 0, out) == unavailable);
    check(signal(prepare, 1000) == bad && signal(activate, 1000, in) == bad &&
          signal(prepare, 1000, in) == 0x80553308);
    check(!signal(scoped_signaling_extra_nids[5], in, out) && scoped_io::get(m, out, word) && word == 1000);
    check(signal(prepare, word, in) == unavailable && signal(activate, word, in, out) == unavailable);
    check(scoped_io::get(m, out, word) && word == 1000 && !signal(term) && signal(prepare, word, in) == inactive);

    ScopedGuestDialogs commerce;
    check(!commerce.dispatch("uKTDW8hk-ts", m, {.rdi=42}) && !commerce.store_icon_visible());
    ScopedGameUpdate updates;
    auto latest = [&](uint64_t label, uint64_t result) {
        return updates.dispatch("0g0+Oq9xcI0", m, {.rsi=label, .rdx=result});
    };
    check(latest(in, out) == 0x80412801 && !updates.dispatch(scoped_game_update_nids[0], m, {}));
    check(latest(4096-19, out) == 0x80412803 && latest(in, UINT64_MAX) == 0x80412803);
    check(!latest(in, out) && bytes[out+7] == 0xaa && !bytes[out+8] && bytes[out+9] == 0xaa);
}
