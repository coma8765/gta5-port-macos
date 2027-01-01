#include "services/scoped_libc_core.hpp"
#include "checkpoint/archive.hpp"

#include "scoped_service_fixture.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped libc core at " + std::to_string(line));
}
void reject(std::string_view reason, auto f) {
    try { f(); }
    catch (const std::runtime_error& e) { check(reason == e.what()); return; }
    check(false);
}

void check_libc() {
    ps5::test::ServiceFixture engine;
    constexpr uint64_t data = 0x200000, end = data + 4096, slot = data + 1024;
    constexpr unsigned thread = 0;
    engine.map(data, 4096, 6);
    engine.map(Heap::base, 4096, 6);
    auto& m = engine.memory();
    Heap heap;
    ScopedLibcCore libc;
    auto call = [&](std::string_view name, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0) {
        return libc.dispatch(name, engine, thread, {.rax=777, .rdi=a, .rsi=b, .rdx=c, .rcx=d}, heap, slot, false);
    };
    auto get = [&]<class T>(uint64_t p, T value, int line=__builtin_LINE()) {
        T x;
        check(scoped_io::get(m, p, x) && x == value, line);
    };
    auto put = [&](uint64_t p, auto value) { check(scoped_io::put(m, p, value)); };
    engine.floats[1] = 4.f;
    check(call(udivti3_nid, 15, 12, 3) == 5 && engine.r11 == 4);
    check(call(udivti3_nid, 17, 2, 1, 1) == 2);
    reject("libc_div_zero", [&] { call(udivti3_nid); });
    engine.set_scalar_result(thread, 3.f);
    check(call("iz2shAGFIxc") == 777 && engine.scalar_args(thread)[0] == 5.f);
    engine.set_scalar_result(thread, -0.f);
    check(call("SAd0Z3wKwLA") == 777 && std::signbit(engine.scalar_args(thread)[0]));
    engine.set_double_result(thread, INFINITY);
    check(call("V02oFv+-JzA") == 1);
    engine.set_double_result(thread, 8.);
    check(!call("V02oFv+-JzA") && call("KGKBeVcqJjc", uint32_t(-1)) == 777 && engine.double_arg(thread) == 4.);
    check(call("owKuegZU4ew") == 777 && engine.double_arg(thread) == 2.);
    check(call("h+J60RRlfnk") == 777 && engine.double_arg(thread) == std::nextafter(2., 0.));
    put(data, uint64_t{1});
    check(call("b-xTWRgI1qw", data) == uint32_t(-2));
    put(data, 0xfff8000000000001ull);
    check(call("b-xTWRgI1qw", data) == 2);
    reject("libc_core_read_denied", [&] { call("b-xTWRgI1qw", end-7); });

    constexpr auto fill = "h8GwqPFbu6I";
    check(!call(fill, end-4, 4, 0x1aa, 4));
    check(call(fill, end-4, 3, 0, 4) == 34 && call(fill, end-4, UINT64_MAX, 0, 0) == 34);
    check(call(fill, 0, 0, 0, 0) == 34);
    reject("memset_write_denied", [&] { call(fill, end-4, 5, 0, 5); });
    get(end-4, 0xaaaaaaaau);
    reject("invalid_scoped_memory_range", [&] { call(fill, UINT64_MAX, 2, 0, 2); });
    put(data, 0x00616261u);
    put(data+8, uint16_t('a'));
    check(call("-kU6bB4M-+k", data, data+8) == 1);
    const auto str = call("g7zzzLDYGw0", data);
    check(heap.owns(str, 4));
    get(str, 0x00616261u);
    reject("invalid_scoped_memory_range", [&] { call(fill, str, 5, 0, 5); });
    check(!call("g7zzzLDYGw0", end-1));
    get(slot, 14u);
    reject("unsupported_strdup_guest_allocator", [&] {
        libc.dispatch("g7zzzLDYGw0", engine, thread, {.rdi=data}, heap, slot, true);
    });
    put(data+8, uint64_t{123});
    check(call(posix_memalign_nid, data+8, 24, 42) == 22);
    check(call(posix_memalign_nid, data+8, 32, UINT64_MAX) == 12);
    get(data+8, uint64_t{123});
    check(ScopedLibcCore::callback_error(posix_memalign_nid, m, {.rdi=data+8,.rsi=7}, slot) == 22);
    check(ScopedLibcCore::callback_error(reallocalign_nid, m, {.rsi=4,.rdx=3}, slot) == 0);
    get(slot, 22u);
    reject("libc_core_write_denied", [&] { call(posix_memalign_nid, end-7, 64, 8); });
    check(heap.in_use() == 16);
    check(!call(posix_memalign_nid, data+8, 64, 42));
    uint64_t p;
    check(scoped_io::get(m, data+8, p) && p % 64 == 0 && heap.owns(p, 42));
    heap.free(p);
    check(!call(reallocalign_nid, str, Heap::capacity, 64) && heap.owns(str, 4));
    p = call(reallocalign_nid, str, 72, 33);
    check(!(p%64) && !heap.owns(str) && heap.owns(p, 72));
    get(p, 0x00616261u);
    heap.free(p);
    put(data, 0x10027u);
    check(call(malloc_stats_fast_nid, data) == 1);
    put(data, 0x10028u);
    put(data+4, 0x12345678u);
    check(!call(malloc_stats_fast_nid, data));
    get(data+4, 0x12345678u);
    get(data+8, Heap::capacity);
    get(data+16, Heap::capacity);
    get(data+24, uint64_t{96});
    get(data+32, uint64_t{0});

    // A guest replacement allocator may query libc about a different arena.
    // A mapped pointer is not a handle until this session creates the mspace.
    constexpr uint64_t arena = data+2048;
    constexpr std::string_view create = "-hn1tcVHq5Q", destroy = "W6SiVSiCDtI";
    auto query = [&](std::string_view nid, uint64_t base, uint64_t record) {
        return libc.dispatch(nid, engine, thread, {.rdi=base, .rsi=record}, heap, slot, true);
    };
    for (auto nid : {"k04jLXu3+Ic", "mfHdJTIvhuo"}) {
        put(slot, 77u);
        put(data, uint64_t{0x1234567800010028});
        put(data+8, uint64_t{111});
        check(query(nid, arena, data) == 22);
        get(data+8, uint64_t{111});
        get(slot, 77u);
        check(call(create, 0, arena, 513, 5) == arena);
        check(query(nid, arena, 0) == 22);
        put(data, uint16_t{39});
        check(query(nid, arena, data) == 22);
        get(data+8, uint64_t{111});
        put(data, uint16_t{48});
        put(data+40, uint64_t{222});
        check(!query(nid, arena, data));
        get(data, uint64_t{0x1234567800010030});
        get(data+8, uint64_t{513});
        get(data+16, uint64_t{513});
        get(data+24, uint64_t{0});
        get(data+32, uint64_t{0});
        get(data+40, uint64_t{222});
        get(slot, 77u);
        reject("libc_core_read_denied", [&] { query(nid, arena, end-1); });
        put(end-16, uint16_t{40});
        put(end-8, uint64_t{999});
        reject("libc_core_write_denied", [&] { query(nid, arena, end-16); });
        get(end-8, uint64_t{999});
        check(!call(destroy, arena));
        check(query(nid, arena, data) == 22);
        get(slot, 77u);
    }
    check(!call(create, 0, arena+1, 128) && !call(create, 0, arena, 95));
    check(!call(create, 0, arena, 128, 2) && !call(create, 0, arena, UINT64_MAX));
    check(call(destroy, arena) == UINT32_MAX);
    get(slot, 22u);
    check(call(create, 0, arena, 128) == arena);
    check(!call(create, 0, arena-16, 96) && !call(create, 0, arena+16, 128));
    check(call(create, 0, arena+128, 96) == arena+128);

    put(data, 0x006425u); // %d
    check(call("3BytPOQgVKc", data+8, 3, data, 1234) == 4);
    get(data+8, uint16_t{0x3231});
    get(data+10, uint8_t{0});
    put(data, 0x006e25u); // %n
    check(call("3BytPOQgVKc", data+8, 3, data, data) == UINT32_MAX);
    get(data+8, uint8_t{0});
    check(call("RBcs3uut1TA", 22, 0, 22) == 34);
    check(!call("RBcs3uut1TA", 22, data, 23));
    get(data, uint8_t{'I'});
    get(data+22, uint8_t{0});
    check(call("DbEnA+MnVIw", 'A', 1) == 'a' && call("DbEnA+MnVIw", 'z', 2) == 'Z');
    check(call("DbEnA+MnVIw", 'A', 42) == 'A');
    get(slot, 22u);
    // One wide character per 16-bit guest unit. A short destination
    // may contain only a prefix of the final multibyte encoding.
    put(data, 0x00ac82e2u);
    check(call("VUzjXknPPBs", 0, data, 0) == 1);
    check(call("VUzjXknPPBs", data+8, data, 3) == 1);
    get(data+8, 0x20acu);
    check(call("v7S7LhP2OJc", 0, data+8, 0) == 3);
    check(call("v7S7LhP2OJc", end-2, data+8, 2) == 2);
    get(end-2, uint16_t{0x82e2});
    put(data, 0x00f041u);
    check(call("VUzjXknPPBs", data+8, data, 2) == UINT64_MAX);
    get(data+8, uint16_t{'A'});
    get(slot, 86u);
    put(end-1, uint8_t{'q'});
    check(call("VUzjXknPPBs", data+8, end-1, 1) == 1);
    reject("libc_core_read_denied", [&] { call("VUzjXknPPBs", data+8, end-1, 2); });
    check(call("5IpoNfxu84U") == 366850414);
    check(call("+KSnjvZ0NMc", 123) == 777 && call("5IpoNfxu84U") == 600247453);
    auto live = heap.malloc(1);
    char path[] = "libc-core-XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0 && !close(fd) && !unlink(path));
    checkpoint::Digest key{};
    auto state = [&](auto& ar) { ar(heap, libc); heap.checkpoint_usage(ar); };
    checkpoint::Archive().save(path, key, state);
    check(call("5IpoNfxu84U") == 890194426);
    heap = {};
    libc = {};
    put(data, uint16_t{40});
    check(query("k04jLXu3+Ic", arena, data) == 22);
    checkpoint::Archive().load(path, key, state);
    check(!query("k04jLXu3+Ic", arena, data));
    get(data+8, uint64_t{128});
    check(!call(destroy, arena+128));
    check(!unlink(path) && heap.owns(live, 1) && heap.peak_in_use() == 96 && heap.in_use() == 16);
    check(call("5IpoNfxu84U") == 890194426);
    reject("unsupported_libc_core", [&] { call("unregistered"); });
}
}

int main() { check_libc(); }
