#include "services/scoped_http2.hpp"
#include "scoped_service_fixture.hpp"
#include "checkpoint/archive.hpp"

#include <cstring>
#include <unistd.h>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("HTTP/2 check at line " + std::to_string(line));
}
}

int main() {
    const auto& [create, drop, request, remove, stats, send, abort, status, headers, length, read,
                 box, delete_box, flush, set_box, add_header, auth, connect, recv, timeout, redirect,
                 ssl, set_length, no_length, disable, enable] = scoped_http2_nids;
    constexpr uint32_t bad = 0x817b1100, invalid = 0x817b11fe, address = 0x817b1225,
                       unavailable = 0x817b1065, network = 0x80431063, cancelled = 0x817b1080;
    constexpr uint64_t end = 4096, agent = 32, verb = 64, url = 128, key = 192, value = 256;
    test::ServiceFixture::Memory m;
    auto& bytes = m.pages[0];
    bytes.fill(0xaa);
    auto text = [&](uint64_t p, const auto& literal) {
        std::memcpy(bytes.data()+p, literal, sizeof(literal));
    };
    text(agent, "test");
    text(verb, "GET");
    text(url, "https://example.invalid/offline");
    text(key, "X-Test");
    text(value, "example");
    ScopedHttp2 http;
    auto call = [&](std::string_view nid, uint64_t id, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return http.dispatch(nid, m, {.rdi=id, .rsi=b, .rdx=c, .rcx=d});
    };
    check(http.init({}, false) == invalid && http.init({.rcx=1}, false) == 0x8095f006);
    check(call(create, 1, agent, 3) == bad && http.term(1) == bad);
    const cpu::Registers init{.rsi=1, .rdx=0x100001000ull, .rcx=4};
    const auto ctx = http.init(init, true), other = http.init(init, true);
    check(ctx == 1 && other == 2 && ScopedHttp2{}.term(ctx) == bad);
    check(call(stats, ctx, end-31) == address && bytes.back() == 0xaa);
    check(!call(stats, ctx, end-32) && bytes[end-33] == 0xaa);
    std::array<uint64_t, 4> result{};
    check(scoped_io::get(m, end-32, result) && result == std::array<uint64_t, 4>{init.rdx});
    check(call(stats, 0, end-32) == bad && scoped_io::get(m, end-32, result) && result == std::array<uint64_t, 4>{});
    check(call(stats, 0, 0) == address && call(stats, ctx, UINT64_MAX) == address);

    check(call(create, ctx, agent, 0) == invalid && call(create, ctx, agent, 3, 2) == invalid);
    check(call(create, ctx, UINT64_MAX, 3) == invalid && call(request, ctx, verb, url) == bad);
    check(call(disable, ctx, 1) == 0 && call(enable, ctx, 0x40) == invalid);
    const auto tmpl = call(create, ctx, agent, 3);
    check(tmpl == 3 && call(drop, ctx) == bad && http.term(tmpl) == bad);
    check(call(box, 0xffff) == 0x817b121d && call(box, UINT64_MAX) == 0x817b121d);
    const auto jar = call(box, 0x10000);
    check(!call(flush, jar) && call(set_box, tmpl, ctx) == bad && !call(set_box, tmpl, jar));
    check(call(auth, ctx, 1) == bad && !call(auth, tmpl, 0));
    check(call(connect, tmpl, 0) == invalid && !call(connect, tmpl, 10));
    check(!call(recv, tmpl, 20) && !call(timeout, tmpl, 30));
    check(!call(redirect, tmpl, 51, 52) && !call(ssl, tmpl, 61, 62));
    check(call(add_header, tmpl, key, value, 2) == invalid);
    text(320, "Connection");
    check(call(add_header, 0, 320, value) == 0x804311fe);
    check(call(add_header, tmpl, key, UINT64_MAX) == invalid);
    check(!call(add_header, tmpl, key, value) && !call(add_header, tmpl, key, value, 1));
    check(call(request, tmpl, 0, url) == invalid && call(request, tmpl, verb, end-1) == invalid);
    const auto req = call(request, tmpl, verb, url, 100);
    check(!call(enable, tmpl, 1) && !call(set_box, tmpl, 0) && !call(add_header, tmpl, key, value));
    check(!call(no_length, req) && !call(set_length, req, 64));
    auto inspect = [&](const auto& handles, uint32_t) {
        const auto& settings = handles.at(req).settings;
        check(settings.box == jar && settings.flags == 0x3c && !settings.auth);
        check(settings.connect == 10 && settings.recv == 20 && settings.send == 30);
        check(settings.ssl == std::array<uint64_t, 2>{61, 62} && settings.redirect[1] == 52);
        check(settings.length == 64 && !settings.no_length && settings.names.size() == 2);
        check(handles.at(tmpl).settings.names == std::vector<std::string>{"x-test"});
    };
    http.checkpoint(inspect);
    check(call(add_header, tmpl, key, 0, 1) == invalid);
    http.checkpoint(inspect); // a null append preserves the existing entry
    check(call(add_header, tmpl, key, 0) == invalid);
    auto removed = [&](const auto& handles, uint32_t) { check(handles.at(tmpl).settings.names.empty()); };
    http.checkpoint(removed);
    check(!call(add_header, tmpl, key, value));

    const auto before = bytes;
    for (auto op : {abort, send, read, headers, length, status, remove})
        check(call(op, tmpl, value, 1) == bad);
    check(call(status, req, value) == unavailable && call(headers, req, value) == unavailable);
    check(call(send, req, end-1, 2) == invalid && call(send, req, UINT64_MAX, 2) == invalid);
    m.pages[end] = {};
    check(call(send, req, end-1, 2) == network); // offline takes precedence over declared length
    check(!call(abort, req) && call(send, req, 0, 1) == network);
    check(call(auth, req, 1) == invalid && call(headers, req, value, key) == network);
    check(call(read, req, value, 4) == unavailable && call(length, req, value, key) == unavailable);
    check(bytes == before);
    check(call(status, req, end*2-3) == address && call(status, req, 0) == address);
    for (int i = 0; i < 2; ++i) {
        check(!call(status, req, value));
        uint32_t code = 1;
        check(scoped_io::get(m, value, code) && !code && bytes[value-1] == 0xaa && bytes[value+4] == 'p');
    }
    const auto pending = call(request, tmpl, verb, url);
    check(!call(abort, pending) && !call(abort, pending));
    char path[] = "http2-state-XXXXXX";
    const auto fd = mkstemp(path);
    check(fd >= 0 && !close(fd) && !unlink(path));
    auto state = [&](auto& ar) { ar(http); };
    checkpoint::Archive{}.save(path, {}, state);
    http = {};
    checkpoint::Archive{}.load(path, {}, state);
    check(!unlink(path));
    http.checkpoint(inspect);
    check(call(send, req) == network && call(send, pending) == cancelled && call(headers, pending) == cancelled);
    check(!call(remove, req) && call(send, req) == bad && call(remove, req) == bad);
    const auto sibling = call(create, ctx, 0, 2), child = call(request, sibling, verb, url);
    check(!call(drop, tmpl) && call(send, pending) == bad && call(send, child) == network);
    check(!http.term(ctx) && http.term(ctx) == bad && call(remove, child) == bad && call(drop, sibling) == bad);
    check(!call(flush, jar) && !call(delete_box, jar) && call(delete_box, jar) == bad);
    check(!call(flush, jar) && !call(flush, 0));
    const auto last = call(create, other, 0, 1);
    check(last > child && call(set_box, last, jar) == bad && !http.term(other));
}
