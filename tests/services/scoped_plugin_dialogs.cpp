#include "checkpoint/archive.hpp"
#include "scoped_service_fixture.hpp"
#include "services/scoped_guest_dialogs.hpp"
#include "services/scoped_optional.hpp"
#include "services/scoped_peripherals.hpp"
#include <unistd.h>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("plugin dialog check at line " + std::to_string(line));
}
}

int main() {
    test::ServiceFixture::Memory m;
    ScopedGuestDialogs guest;
    ScopedOptional optional;
    ScopedPeripherals peripherals;
    auto& bytes = m.pages[0];
    bytes.fill(0xaa);
    auto call = [&](std::string_view nid, uint64_t p = 0) {
        return guest.dispatch(nid, m, {.rdi=p});
    };
    constexpr uint64_t param = 32, out = 4096-40;
    constexpr uint32_t inactive = 0x8a7c0001, bad = 0x8a7c0003, busy = 0x8a7c0005;
    const auto& [init, open, poll, result, close, term] = guest_vr_setup_nids;
    check(!call(poll) && call(open) == bad && call(close) == inactive && call(term) == inactive);
    check(call(result) == bad && call(result, out) == inactive && bytes[out] == 0xaa);
    check(scoped_io::put(m, param, uint64_t{56}) && scoped_io::put(m, param+8, uint16_t{}));
    check(call(open, param) == inactive && !call(init) && call(init) == 0x8a7c0002);
    check(call(poll) == 1 && call(result, out) == busy);
    uint32_t code{};
    check(scoped_io::get(m, out, code) && code == 1 && bytes[out+4] == 0xaa);
    for (auto p : std::array<uint64_t,3>{0,4096-55,UINT64_MAX}) check(call(open, p) == bad);
    for (auto index : {0, 8, 9}) {
        bytes[param+index] ^= 1;
        check(call(open, param) == bad && call(poll) == 1);
        bytes[param+index] ^= 1;
    }
    check(!call(open, param) && call(poll) == 3 && !call(close) && call(poll) == 3);
    check(call(result, 4093) == bad && call(result, UINT64_MAX) == bad && bytes.back() == 0xaa);

    const auto& [invite, send, update, finish, report] = guest_invitation_nids;
    check(call(report) == 0x80b80003 && !call(invite) && call(report) == 0x80b8000d);
    check(!call(send, param) && call(report, out) == 0x80b80005);
    auto error = [&](std::string_view nid, uint64_t p = 0) {
        return optional.dispatch(nid, m, {.rdi=p});
    };
    const auto& [show, status, end] = scoped_error_extra_nids;
    check(!error(status) && error(end) == 0x80ed0001);
    check(!error(scoped_error_nids.front()) && error(status) == 1);
    check(error(show, param) == 0x80ed0003 && scoped_io::put(m, param, 16u));
    check(!error(show, param) && error(show, param) == 0x80ed0005);

    constexpr uint32_t uninitialized = 0x80b80003, invalid = 0x80b8000a, missing = 0x80b8000d;
    const auto cookie = browser_cookie_nids.front();
    auto browser = [&](std::string_view nid, uint64_t p = 0) {
        return peripherals.dispatch(nid, m, {.rdi=p});
    };
    check(browser(cookie) == uninitialized && !browser(browser_nids[0]));
    for (auto p : std::array<uint64_t,3>{0,4096-279,UINT64_MAX}) check(browser(cookie, p) == missing);
    check(scoped_io::put(m, param, std::array<uint64_t,35>{280,2048,4096}));
    auto& value = m.pages[4096];
    std::fill(bytes.begin()+2048, bytes.end(), 0xaa);
    value.fill('b');
    value.back() = 0;
    check(browser(cookie, param) == invalid); // address is too long
    bytes.back() = 0;
    value.back() = 'b';
    check(browser(cookie, param) == invalid); // cookie is too long
    value.back() = 0;
    check(!browser(cookie, param));
    for (auto index : {0, 24, 279}) {
        bytes[param+index] ^= 1;
        check(browser(cookie, param) == invalid);
        bytes[param+index] ^= 1;
    }
    check(!browser(browser_nids[1], param) && browser(cookie) == 0x80b80006);

    char path[] = "plugin-dialogs-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0 && !::close(fd) && !unlink(path));
    auto visit = [&](auto& ar) { ar(guest, optional, peripherals); };
    checkpoint::Archive{}.save(path, {}, visit);
    guest = {};
    optional = {};
    peripherals = {};
    checkpoint::Archive{}.load(path, {}, visit);
    check(!unlink(path));
    check(browser(cookie, param) == 0x80b80006 && browser(browser_nids[3]) == 3 && !browser(cookie, param));
    peripherals.reset(0xab);
    check(browser(cookie) == uninitialized);
    check(error(status) == 3 && error(show, param) == 0x80ed0003);
    check(scoped_io::put(m, param, 16u) && !error(show, param) && !error(end) && !error(status));
    check(!call(result, 4092) && scoped_io::get(m, 4092, code) && code == 1 && bytes[4091] == 0xaa);
    check(!call(term) && call(term) == inactive && !call(init));
    guest.reset(0x130);
    check(!call(poll) && call(update) == 3 && call(report, out+1) == missing);
    std::array<uint32_t,10> response{};
    check(!call(report, out) && scoped_io::get(m, out, response));
    check(response == std::array<uint32_t,10>{0,1} && bytes[out-1] == 0xaa);
    check(!call(finish) && call(report, out) == uninitialized);
}
