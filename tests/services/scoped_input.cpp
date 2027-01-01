#include "services/batch5.hpp"
#include "services/scoped_input.hpp"
#include "scoped_service_fixture.hpp"
#include "checkpoint/archive.hpp"

#include <unistd.h>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped input check at line " + std::to_string(line));
}
}

int main() {
    test::ServiceFixture::Memory memory;
    auto& bytes = memory.pages[0];
    constexpr uint64_t end = 4096, sample = 256;
    constexpr uint32_t user = ScopedUser::initial_user;
    ScopedPad pad;
    const auto& [extended, parse, deadband, motion, tilt] = scoped_pad_extra_nids;
    auto controller = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
        return pad.dispatch(nid, memory, {.rdi=a, .rsi=b, .rdx=c});
    };
    constexpr uint32_t invalid = 0x80920001, bad_handle = 0x80920003;
    for (auto nid : scoped_pad_extra_nids) check(controller(nid, 1) == bad_handle);
    check(!controller(pad_init_nid, 0) && controller(motion, 1) == bad_handle);
    check(controller(pad_open_nid, user) == 1);
    for (auto nid : scoped_pad_extra_nids) check(controller(nid, 2) == bad_handle);

    // The virtual pad has no motion samples. Observe the three port settings
    // through its checkpoint, independently of the neutral input record.
    auto settings = [&](bool angular, bool enabled, bool correction) {
        auto inspect = [&](Pad&, bool, const auto&, uint32_t, bool a, bool b, bool c, bool) {
            check(a == angular && b == enabled && c == correction);
        };
        pad.checkpoint(inspect);
    };
    settings(false, true, true);
    check(!controller(deadband, 1, 1));
    settings(true, true, true);
    check(!controller(motion, 1, 0x100));
    settings(true, false, true);
    check(!controller(tilt, 1, 0) && controller(motion, 0, 1) == bad_handle);
    settings(true, false, false);

    bytes.fill(0xaa);
    check(controller(extended, 1, end-19) == invalid && bytes.back() == 0xaa);
    check(!controller(extended, 1, end-20) && bytes[end-21] == 0xaa &&
          std::all_of(bytes.end()-20, bytes.end(), [](auto v) { return !v; }));
    bytes.fill(0xaa);
    check(!controller(scoped_pad_nids[1], 1, sample) && bytes[sample+76] == 1);
    for (uint64_t src : std::array<uint64_t, 3>{0, end-76, UINT64_MAX-75})
        check(controller(parse, 1, src, end-24) == invalid && bytes.back() == 0xaa);
    for (uint64_t dst : std::array<uint64_t, 3>{0, end-23, UINT64_MAX-22})
        check(controller(parse, 1, sample, dst) == invalid && bytes.back() == 0xaa);
    std::array<uint8_t, 24> record{};
    check(!controller(parse, 1, sample, end-24) && bytes[end-25] == 0xaa);
    check(scoped_io::get(memory, end-24, record) && record == std::array<uint8_t, 24>{0, 0, 0, 0, 1});
    bytes.back() = 0;
    check(!controller(parse, 1, end-77, end-24));
    check(scoped_io::get(memory, end-24, record) && record == std::array<uint8_t, 24>{});
    check(!controller(scoped_pad_nids[0], 1) && !controller(extended, 1, sample));
    check(controller(pad_open_nid, user) == 1);
    settings(true, false, false);

    // The same user can probe a special device alongside the standard pad.
    constexpr uint32_t special = 0x20;
    check(controller(pad_open_nid, user, 2) == special);
    check(controller(pad_open_nid, user, 2, 1) == 0x809b0003);
    check(controller(pad_open_nid, user, 2) == 0x80920004);
    check(!ScopedPad{}.known_handle(special) && pad.known_handle(special));
    check(pad.connected(1) && !pad.connected(special));
    int polls{};
    pad.bind([&] { ++polls; return Pad::Input{.buttons=1}; });
    // A later client may initialize Pad again with both ports live.
    check(!controller(pad_init_nid, 0) && !polls);
    check(controller(pad_open_nid, user) == 0x80920004);
    check(controller(pad_open_nid, user, 2) == 0x80920004);
    check(pad.connected(1) && pad.known_handle(special));
    settings(true, false, false);
    bytes.fill(0xaa);
    check(controller(extended, special, end-19) == invalid && bytes.back() == 0xaa);
    std::array<int32_t, 5> device{};
    check(!controller(extended, special, end-20) && bytes[end-21] == 0xaa);
    check(scoped_io::get(memory, end-20, device) && device == std::array<int32_t, 5>{-1});
    check(!controller(pad_controller_information_nid, special, end-28) && bytes[end-29] == 0xaa);
    check(std::all_of(bytes.end()-28, bytes.end(), [](auto v) { return !v; }));
    check(controller(pad_read_nid, special, sample, 0) == invalid);
    check(controller(pad_read_nid, special, sample, 65) == invalid);
    check(controller(pad_read_nid, special, end-119, 1) == invalid);
    check(controller(scoped_pad_nids[1], special, 0) == invalid);
    check(controller(pad_read_nid, special, sample, 64) == 1 && bytes[sample+120] == 0xaa);
    std::array<uint8_t, 120> disconnected{}, data{};
    std::fill_n(disconnected.begin()+4, 4, 128);
    disconnected[26] = disconnected[34] = 0x80;
    disconnected[27] = disconnected[35] = 0x3f;
    check(scoped_io::get(memory, sample, data) && data == disconnected);
    check(!controller(scoped_pad_nids[1], special, end-120) && !polls);
    check(scoped_io::get(memory, end-120, data) && data == disconnected);
    check(!controller(motion, special, 1) && !controller(deadband, special, 0));
    check(controller(pad_set_vibration_nid, special, 0) == invalid);
    check(!controller(pad_set_vibration_nid, special, sample));
    settings(true, false, false);
    check(controller(pad_read_nid, 1, sample, 1) == 1 && polls == 1 && bytes[sample] == 1);
    check(!controller(parse, special, sample, end-24));
    check(scoped_io::get(memory, end-24, record) && record == std::array<uint8_t, 24>{});
    pad.bind({});
    check(!controller(scoped_pad_nids[0], special) && !pad.known_handle(special));
    check(controller(extended, special, sample) == bad_handle && pad.known_handle(1));
    check(controller(pad_open_nid, user, 2) == special);

    Batch5 batch;
    const auto& [info, resources] = scoped_keyboard_nids;
    auto call = [&](std::string_view nid, uint64_t id = 0, uint64_t output = 0) {
        cpu::Registers r{.rdi=id, .rsi=output};
        return batch.dispatch(nid, memory, r);
    };
    constexpr uint32_t not_open = 0x80bc0002, address = 0x80bc0031;
    bytes.fill(0xaa);
    check(call(info, 0, 0) == address && call(info, 0, sample) == not_open);
    check(call(resources, user, 0) == not_open);
    cpu::Registers request{.rdi=user, .rsi=sample};
    check(!batch.dispatch("eaFXjfJv3xs", memory, request)); // sceImeKeyboardOpen
    check(call(info, 0, 0) == address && call(info, 7, sample) == 0x80bc0023 && bytes[sample] == 0xaa);
    check(call(resources, user+1, 0) == not_open);
    for (uint64_t dst : std::array<uint64_t, 3>{0, end-23, UINT64_MAX-22})
        check(call(resources, user, dst) == address && bytes.back() == 0xaa);
    check(call(resources, user, end-24) == 0x80bc0004 && bytes[end-25] == 0xaa);
    std::array<uint32_t, 6> ids{};
    check(scoped_io::get(memory, end-24, ids) && ids == std::array<uint32_t, 6>{user});

    const auto& [init, status, terminate] = scoped_remoteplay_nids;
    constexpr uint32_t argument = 0x80fc0001, inactive = 0x80fc0004;
    check(call(status) == inactive && call(terminate) == inactive);
    check(call(init, sample, 0x17ff) == argument && call(init, UINT64_MAX, 0x1800) == argument);
    check(!call(init) && call(init, sample, 1) == 0x80fc0003);
    bytes.fill(0xaa);
    check(call(status, user, end-3) == argument && call(status) == argument && bytes.back() == 0xaa);
    check(ScopedRemoteplay{}.dispatch(status, memory, {.rsi=sample}) == inactive);

    char path[] = "input-state-XXXXXX";
    const auto fd = mkstemp(path);
    check(fd >= 0 && !close(fd) && !unlink(path));
    auto state = [&](auto& ar) { ar(pad, batch); };
    checkpoint::Archive{}.save(path, {}, state);
    pad = {};
    batch = {};
    checkpoint::Archive{}.load(path, {}, state);
    check(!unlink(path));
    settings(true, false, false);
    check(pad.known_handle(special) && !controller(scoped_pad_nids[0], special));
    check(pad.known_handle(1) && call(info, 0, sample) == 0x80bc0023);
    check(!batch.dispatch("PMVehSlfZ94", memory, request)); // sceImeKeyboardClose
    check(call(resources, user, sample) == not_open && call(info, 0, sample) == not_open);
    uint32_t result{};
    check(!call(status, UINT32_MAX, end-4) && bytes[end-5] == 0xaa);
    check(scoped_io::get(memory, end-4, result) && !result);
    check(!call(terminate) && call(status, user, sample) == inactive && bytes[sample] == 0xaa);
    memory.pages[end] = {};
    check(!call(init, sample, 0x1800) && !call(terminate));
}
