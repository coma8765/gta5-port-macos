#include "checkpoint/archive.hpp"
#include "scoped_service_fixture.hpp"
#include "services/scoped_media.hpp"
#include "services/scoped_np_manager.hpp"
#include "services/scoped_optional.hpp"
#include <unistd.h>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("offline platform check at line " + std::to_string(line));
}
}

int main() {
    test::ServiceFixture::Memory memory;
    auto& bytes = memory.pages[0];
    constexpr uint64_t end = 4096, init_at = 64, params = 128, session = 192, output = 256;
    bytes.fill(0xaa);
    ScopedNpManager manager;
    auto reach = [&](uint64_t at) {
        return manager.dispatch("e-ZuhGEoeC4", memory, {.rdi=UINT32_MAX, .rsi=at});
    };
    for (uint64_t at : std::array<uint64_t,3>{0, end-3, UINT64_MAX})
        check(reach(at) == 0x80550003 && bytes[end-3] == 0xaa);
    uint32_t state{};
    check(!reach(end-4) && bytes[end-5] == 0xaa && scoped_io::get(memory, end-4, state) && !state);

    ScopedOptional optional;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0, uint64_t e=0) {
        return optional.dispatch(nid, memory, {.rdi=a, .rsi=b, .rdx=c, .rcx=d, .r8=e});
    };
    const auto& [init, handler, stop] = scoped_rudp_nids;
    constexpr uint32_t inactive = 0x80770001, invalid = 0x80770004, small = 0x80770007;
    check(call(stop) == inactive && call(handler) == inactive);
    check(call(init, 0, 0xc58) == invalid && call(init, 8, UINT32_MAX) == invalid);
    check(call(init, UINT64_MAX-7, 0xc58) == invalid);
    check(call(init, 9, 0xc58) == small && call(init, 8, 0xc57) == small);
    check(!call(init, 8, 0xc58) && call(init) == 0x80770002);
    check(!call(handler, 32, 21) && !call(handler, 88, 42) && call(handler) == 0x80770022);
    auto registration = [&](uint64_t target, uint64_t arg) {
        auto inspect = [&](bool, bool, uint32_t, const auto&, const auto&, const auto& rudp) {
            check(rudp.handler == target && rudp.argument == arg);
        };
        optional.checkpoint(inspect);
    };
    registration(88, 42);

    const auto& [start, term] = scoped_signaling_nids;
    const auto& [activate, deactivate, destroy, info, status, create2, create] = scoped_signaling_extra_nids;
    constexpr uint32_t uninitialized = 0x80553301, bad = 0x80553303, full = 0x80553307, missing = 0x80553308;
    check(create == "GtuZGmN-tKw" && create2 == "aBuX0PX-T7I");
    check(call(create) == uninitialized && call(create2) == uninitialized && call(term) == uninitialized);
    check(scoped_io::put(memory, init_at, std::array<uint64_t,5>{0, 4096}));
    check(!call(start, init_at) && call(start, init_at) == 0x80553302);
    const auto initial = bytes;
    for (auto nid : {create, create2}) {
        for (uint64_t at : std::array<uint64_t,3>{0, end-55, UINT64_MAX})
            check(call(nid, at, output) == bad && bytes == initial);
        for (uint64_t at : std::array<uint64_t,3>{0, end-3, UINT64_MAX})
            check(call(nid, params, at) == bad && bytes == initial);
    }
    auto open = [&](std::string_view nid, uint32_t user, uint32_t expected) {
        check(scoped_io::put(memory, params, user));
        check(!call(nid, params, output) && scoped_io::get(memory, output, state) && state == expected);
        check(bytes[output-1] == 0xaa && bytes[output+4] == 0xaa);
    };
    open(create, 0, 1000);
    check(call(create2, params, output) == full);
    for (uint32_t i = 1; i < 10; ++i) open(create2, i, 1000+i);
    check(scoped_io::put(memory, params, 10u));
    for (auto nid : {create, create2})
        check(call(nid, params, output) == full && scoped_io::get(memory, output, state) && state == 1009);
    check(!call(destroy, 1002) && call(destroy, 1002) == missing);
    open(create, 10, 1012);

    ScopedWeb web;
    ScopedMedia media;
    auto query = [&](size_t index, uint64_t id, uint64_t a=0, uint64_t b=0) {
        return media.dispatch(media_web_nids[index], memory, {.rdi=id, .rsi=a, .rdx=b}, false, false, &web);
    };
    constexpr uint64_t pool = (1ull << 34) + 55;
    check(query(7, 1) == 0x80553404);
    const auto library = web.dispatch(scoped_web_nids[10], memory, {.rsi=pool});
    check(library == 1 && !query(7, library));
    const auto other = web.dispatch(scoped_web_nids[10], memory, {.rsi=1234});
    check(other == 2 && !query(7, other, end-32));
    uint64_t budget{};
    check(scoped_io::get(memory, end-32, budget) && budget == 1234);

    char path[] = "platform-state-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0 && !close(fd) && !unlink(path));
    auto visit = [&](auto& ar) { ar(optional, web); };
    checkpoint::Archive{}.save(path, {}, visit);
    optional = {};
    web = {};
    checkpoint::Archive{}.load(path, {}, visit);
    check(!unlink(path));
    registration(88, 42);
    check(!call(stop) && call(stop) == inactive);
    registration(0, 0);
    check(!call(init, 8, 0xc58) && !call(handler, 1));
    optional.reset(0x21);
    check(call(handler, 1) == inactive);
    registration(0, 0);

    check(call(deactivate, 1002) == missing && call(deactivate, 1012) == 0x8055330a);
    check(call(info, 1012, 0, 0, output) == 0x8055330c && call(status, 1012, 0, output) == 0x8055330c);
    for (auto mode : {1u, 2u}) {
        check(scoped_io::put(memory, session, std::array<uint32_t,2>{mode, 2-mode}));
        check(call(activate, 1012, params, 0, session, output) == bad);
    }
    check(scoped_io::put(memory, session, std::array<uint32_t,2>{2,1}));
    const auto saved = bytes;
    check(call(activate, 1012, params, 0, session, output) == 0x80552d06 && saved == bytes);
    check(!call(term) && call(destroy, 1012) == uninitialized);
    check(!call(start, init_at) && call(destroy, 1012) == missing);
    open(create, 10, 1000);
    optional.reset(0x112);
    check(call(destroy, 1000) == uninitialized && !call(start, init_at));
    open(create2, 10, 1000);
    check(call(create, params, output) == full);
    check(scoped_io::put(memory, end-56, 11u));
    check(!call(create, end-56, output) && scoped_io::get(memory, output, state) && state == 1001);

    const auto before = bytes;
    for (uint64_t at : {end-31, UINT64_MAX})
        check(query(7, library, at) == 0x80553402 && bytes == before);
    std::array<uint64_t,4> stats{};
    check(!query(7, library, end-32) && bytes[end-33] == 0xaa);
    check(scoped_io::get(memory, end-32, stats) && stats == std::array<uint64_t,4>{pool});
    const auto user = web.dispatch(scoped_web_nids[12], memory, {.rdi=library, .rsi=17});
    check(!media.dispatch(media_web_nids[1], memory, {.rdi=user, .rsi=16, .rdx=24, .rcx=32, .r9=output},
                          false, false, &web));
    uint64_t request{};
    check(scoped_io::get(memory, output, request) && request);
    check(scoped_io::put(memory, 16, uint32_t{'A'}) && scoped_io::put(memory, 24, uint32_t{'B'}));
    check(!query(0, request, 16, 24)); // Request header A: B
    check(scoped_io::put(memory, end-8, uint64_t{2}));
    const auto original = bytes;
    // A request header is never a response. Exercise exact capacity for
    // "B\0", a missing field and short or out-of-bounds destinations.
    constexpr uint32_t unavailable = 0x80553406;
    auto header = [&](uint64_t field, uint64_t at, uint64_t capacity) {
        const auto result = media.dispatch("hksbskNToEA", memory,
            {.rdi=request, .rsi=field, .rdx=at, .rcx=capacity}, false, false, &web);
        check(result == unavailable && bytes == original);
    };
    check(media_web_nids[6] == "HwP3aM+c85c");
    for (uint64_t field : {16u, 24u}) {
        for (uint64_t at : std::array<uint64_t,4>{end-8, end-7, 0, UINT64_MAX})
            check(query(6, request, field, at) == unavailable && bytes == original);
        header(field, end-2, 2);
        header(field, end-1, 1);
        header(field, end-1, 2);
        header(field, 0, 0);
        header(field, UINT64_MAX, UINT64_MAX);
    }
    for (size_t i : {5, 6}) check(query(i, UINT64_MAX) == unavailable && bytes == original);
    check(!web.dispatch(scoped_web_nids[11], memory, {.rdi=library}));
    check(query(7, library, output) == 0x80553404 && bytes == original);
    check(query(2, request) == 0x80553404);
}
