#include "services/scoped_web.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_web_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};

void ssl_queries() {
    // No authorities, peer certificates or name tokens are issued offline.
    Memory m;
    services::ScopedWeb web;
    const auto& [stats, ca, release, issuer, subject, free_name, count, entry, serial, pem] = services::scoped_ssl_nids;
    const auto init = services::scoped_web_nids[2], term = services::scoped_web_nids[3];
    constexpr uint32_t invalid = 0x8095f007, context = 0x8095f006, arg = 0x8095177a;
    auto call = [&](std::string_view nid, uint64_t id, uint64_t token = 0) {
        return web.dispatch(nid, m, {.rdi=id, .rsi=token, .rdx=64, .rcx=128});
    };
    constexpr uint64_t budget = 0x100002000ull, end = 8192, last = end - 32;
    m.data.fill(0xaa);
    check(call(stats, 1, last) == context && m.data[last-1] == 0xaa);
    check(std::all_of(m.data.begin()+last, m.data.end(), [](auto b) { return !b; }));
    check(call(ca, 1) == context && call(init, budget) == 1 && call(init, 4096) == 2);
    check(!call(stats, 1, last));
    std::array<uint64_t, 4> result{};
    check(services::scoped_io::get(m, last, result) && result == std::array<uint64_t, 4>{budget});
    check(!call(stats, 2, last));
    check(services::scoped_io::get(m, last, result) && result == std::array<uint64_t, 4>{4096});
    m.data.fill(0xaa);
    const auto original = m.data;
    for (auto p : std::array<uint64_t, 3>{0, end-23, UINT64_MAX}) {
        check(call(ca, 1, p) == invalid && call(release, 1, p) == arg);
        check(call(stats, 1, p) == invalid && call(stats, 99, p) == invalid);
    }
    check(call(stats, 1, last+1) == invalid);
    for (auto nid : {subject, issuer}) check(!call(nid, 1) && !call(nid, 1, 123) && !call(nid, 99, 123));
    for (auto nid : {count, entry, serial, pem}) {
        check(call(nid, 1) == invalid && call(nid, 1, 123) == invalid && call(nid, 99, 123) == context);
    }
    check(call(free_name, 1) == invalid && !call(free_name, 1, 123) && m.data == original);
    check(call(ca, 1, end-24) == 0x8095f004 && m.data[end-25] == 0xaa);
    check(std::all_of(m.data.end()-24, m.data.end(), [](auto b) { return !b; }));
    check(!call(release, 1, end-24) && !call(term, 1));
    m.data.fill(0xaa);
    check(call(ca, 1, 32) == context && call(free_name, 1, 123) == context && m.data == original);
    check(!call(release, 1, 32) && m.data[31] == 0xaa && m.data[56] == 0xaa);
    check(std::all_of(m.data.begin()+32, m.data.begin()+56, [](auto b) { return !b; }));
    check(!call(stats, 2, last) && !call(term, 2) && call(init, budget) == 3);
}
}

int main() {
    ssl_queries();
    constexpr std::array<std::string_view, 24> imports{
        "dgJBaeJnGpo", "K7RlrTkI-mw", "hdpVEUDFW3s", "0K1yQ6Lv-Yc",
        "A9cVMUtEp4Y", "Ik-KpLTlf7Q", "0gYjPTR-6cY", "4I8vEpuEhZ8", "3JCe3lCbQ8A", "YiBUtz-pGkc",
        "+o9816YQhqQ", "bEvXpcEk200", "sk54bi6FtYM", "9X9+cneTGUU",
        "WV1GwM32NgY", "fIATVMo4Y1w", "MsaFhR+lPE4", "KJdPcOGmK58", "NNVf18SlbT8",
        "fY3QqeNkF8k", "hOnIlcGrO6g", "lxtHJMwBsaU", "PmyrbbJSFz0", "AAj9X+4aGYA"};
    static_assert(imports == services::scoped_web_nids);
    const auto& [create, destroy, ssl_init, ssl_term, init, term, add, remove, init2, term2,
                 np_init, np_term, np_create, np_delete,
                     handle, drop_handle, filter, drop_filter, push, subscribe,
                     unsubscribe, subscribe_push, unsubscribe_push, start_push] = imports;
    constexpr uint32_t bad_id = 0x80431100, before = 0x80431001, bad_string = 0x804311fe;
    services::ScopedWeb web, other;
    Memory memory;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
        return web.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = c}, 8);
    };
    std::memcpy(memory.data.data() + 32, "pool", 5);
    std::memcpy(memory.data.data() + 64, "agent", 6);
    std::memset(memory.data.data() + 256, 'x', 4096);
    check(call(term, 1) == before && call(add, 1) == before);
    check(call(create, 0, 0) == 0x80410116 && memory.data[8] == 22);
    check(call(create, 0, UINT32_MAX) == 0x80410116);
    check(call(create, UINT64_MAX, 1) == 0x8041010e && memory.data[8] == 14);
    check(call(create, 256, 1) == 0x8041013f && memory.data[8] == 63);
    const auto pool = call(create, 32, 4096);
    check(pool == 1 && memory.data[8] == 63);
    check(call(ssl_init, 0) == 0x80020016);
    check(call(init, pool, 1, 4096) == bad_id);
    const auto ssl = call(ssl_init, 1ULL << 32);
    check(ssl == 1 && call(init, 2, ssl, 4096) == bad_id);
    check(call(init2, pool, ssl) == 0x817b11fe);
    check(web.dispatch(init2, memory, {.rsi = 2, .rcx = 1}) == 0x8095f006);
    const auto h2 = web.dispatch(init2, memory, {.rdi = pool, .rsi = ssl, .rcx = 4});
    check(h2 == 1 && other.dispatch(term2, memory, {.rdi = h2}) == 0x817b1100);
    check(call(term2, h2) == 0 && call(term2, h2) == 0x817b1100);
    const auto lib = call(np_init, h2, 4096);
    check(lib == 1 && call(np_create, 0, 1) == 0x80553403);
    check(call(np_create, lib, UINT32_MAX) == 0x80553402);
    const auto user = call(np_create, lib, 42);
    check(user == 0x10001 && call(np_create, lib, 42) == 0x8055340a);
    const auto h = call(handle, lib);
    check(h == 1 && call(handle, 0) == 0x80553404);
    check(call(drop_handle, lib, 2) == 0x8055340d && call(drop_handle, lib, h) == 0);
    check(call(filter, lib, h) == 2 && call(drop_filter, lib, 2) == 0);
    check(call(push, user, 0) == 0x80553402 && call(push, user, 32) == 0x80553406);
    check(call(subscribe, user, 2) == 0x80553402 && call(subscribe, user, 2, 128) == 3);
    check(call(subscribe_push, user, 2, 128) == 4 && call(unsubscribe_push, user, 4) == 0);
    check(call(unsubscribe, user, 3) == 0 && call(start_push, user, 8192 - 37) == 0);
    check(call(start_push, user, 8192 - 36) == 0x80553402);
    check(other.dispatch(np_delete, memory, {.rdi = user}) == 0x80553404);
    check(call(np_delete, user) == 0 && call(np_delete, user) == 0x80553405);
    check(call(np_create, lib, 42) == 0x10002 && call(np_term, lib) == 0);
    check(call(np_delete, 0x10002) == 0x80553404 && call(np_term, lib) == 0x80553404);
    const auto context = call(init, pool | (1ULL << 32), ssl, 4096);
    check(context == 1 && call(add, 2, 64) == bad_id);
    check(call(add, context, UINT64_MAX) == bad_string && call(add, context, 256) == bad_string);
    const auto first = call(add, context, 64, 1);
    check(first == 2 && call(term, first) == bad_id && call(remove, context) == bad_id);
    check(other.dispatch(term, memory, {.rdi = context}) == before);
    check(other.dispatch(destroy, memory, {.rdi = pool}) == 0x80410109);
    check(other.dispatch(ssl_term, memory, {.rdi = ssl}) == 0x8095f006);
    const auto second = call(init, pool, ssl, 4096);
    check(second == 3 && call(add, second) == 4);
    check(call(term, context) == 0 && call(remove, first) == bad_id && call(add, context) == bad_id);
    check(call(remove, 4) == 0 && call(remove, 4) == bad_id);
    check(call(destroy, pool) == 0 && call(destroy, pool) == 0x80410109 && memory.data[8] == 9);
    check(call(create, 0, 1) == 2 && call(add, second) == bad_id);
    check(call(term, second) == 0 && call(term, second) == before);
    const auto third = call(init, 2, ssl, 4096);
    check(third == 5 && call(ssl_term, ssl) == 0 && call(ssl_term, ssl) == 0x8095f006);
    check(call(add, third) == bad_id && call(term, third) == 0);

    services::ScopedWeb full;
    auto bounded = [&](std::string_view nid, uint64_t a, uint64_t b = 0) {
        return full.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = 1});
    };
    for (uint32_t i = 1; i <= 32; ++i) {
        check(bounded(create, 0, 1) == i && bounded(ssl_init, 1) == i);
        check(bounded(init, i, i) == i);
    }
    check(bounded(create, 0, 1) == 0x80410117 && bounded(ssl_init, 1) == 0x809517d5);
    check(bounded(init, 1, 1) == 0x80431022);
    for (uint32_t i = 33; i <= 160; ++i) check(bounded(add, 1) == i);
    check(bounded(add, 1) == 0x80431022 && bounded(term, 1) == 0 && bounded(add, 2) == 161);
}
