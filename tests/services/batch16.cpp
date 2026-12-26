#include "scoped_providers.hpp"
#include "services/scoped_media.hpp"
#include <cstring>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch16 line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 512> bytes{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at >= bytes.size() || out.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + at, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (at == denied) return cpu::CopyResult::protected_access;
        if (at >= bytes.size() || in.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + at, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    uint64_t get(size_t at) const {
        uint64_t result{};
        std::memcpy(&result, bytes.data() + at, sizeof(result));
        return result;
    }
};

void requests() {
    Memory m;
    ScopedWeb session;
    ScopedMedia media;
    auto web = [&](size_t i, uint64_t a = 0, uint64_t b = 0) {
        return session.dispatch(scoped_web_nids[i], m, {.rdi = a, .rsi = b});
    };
    auto request = [&](size_t i, uint64_t id, uint64_t content = 0) {
        return media.dispatch(media_web_nids[i], m,
                              {.rdi = id, .rsi = 8, .rdx = 16, .rcx = 24, .r8 = content, .r9 = 64}, false, false,
                              false, &session);
    };
    constexpr uint32_t bad = 0x80553402, lib_missing = 0x80553404, user_missing = 0x80553405,
                       request_missing = 0x80553406;
    const auto lib = web(10);
    const auto user = web(12, lib, 7);
    const auto other = web(12, lib, 8);
    check(user == 0x10001 && other == 0x10002);
    check(request(1, 0) == lib_missing && request(1, user + 2) == user_missing);
    m.bytes[32] = 1;
    check(request(1, user, 32) == 0x80553408 && request(1, user, 508) == bad);
    m.denied = 64;
    check(request(1, user) == bad && !m.get(64));
    const auto prefix = uint64_t(user) << 32;
    check(request(2, prefix + 1) == request_missing);
    m.denied = 0;
    check(!request(1, user) && m.get(64) == prefix + 2);
    const auto id = m.get(64);
    check(!request(0, id) && !request(4, id));
    check(!request(1, other) && m.get(64) == (uint64_t(other) << 32) + 1);
    const auto second = m.get(64);
    check(!request(2, id) && request(2, id) == request_missing && request(4, id) == request_missing);
    check(!web(13, other) && request(2, second) == user_missing);
    check(!request(1, user) && !web(11, lib) && request(2, m.get(64)) == lib_missing);
    check(!request(3, user));
}

void events() {
    Memory m;
    runtime::live_profile::ScopedUds state;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return state.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    m.bytes[8] = 16;
    m.bytes[16] = 1;
    m.bytes[48] = 'k';
    m.bytes.back() = 'x';
    check(!state.load(uds_module_id) && !call(uds_initialize_nid, 8));
    constexpr auto create = "p+GcLqwpL9M", set = "MfDb+4Nln64";
    constexpr auto bad_name = uint32_t(-2141900531), invalid = uint32_t(-2141900542);
    for (auto p : {0, 32, 511})
        check(call(create, p, 0, 64, 80) == bad_name);
    m.bytes[80] = 117;
    m.denied = 64;
    const auto before = m.bytes;
    check(call(create, 48, 0, 64, 80) == invalid && m.bytes == before);
    m.denied = 0;
    check(!call(create, 48, 0, 64, 80));
    const auto root = m.get(80);
    check(!call("74ASEqxSnkM", root, 48, 0, 96));
    const auto child = m.get(96);
    check(call(set, root, 48, 511) == invalid && call(set, root, 48, UINT64_MAX) == invalid);
    check(!call("YE4dbtbz6OE", child, 48, 2));
    check(!call(set, root, 48, 32));
    check(call("YE4dbtbz6OE", child, 48, 2) == uint32_t(-2141900519));
    check(!call("wG+84pnNIuo", m.get(64)));
}

void context() {
    Memory m;
    ScopedNp np;
    check(!np.load(0x115));
    const auto& [params, destroy, ctor, init, term] = scoped_np_nids;
    auto call = [&](std::string_view id, uint64_t p, uint64_t out = 0) {
        return np.dispatch(id, m, {.rdi = p, .rsi = out});
    };
    m.bytes[128] = 1;
    check(!call(params, 32) && !call(ctor, 128) && !m.get(128));
    check(!call(init, 32, 128));
    auto token = m.get(128);
    bool rejected = false;
    try {
        call(ctor, 128);
    } catch (const std::runtime_error& e) {
        rejected = std::string_view(e.what()) == "np_web_live_context_reconstruction";
    }
    check(rejected && token && token == m.get(128) && !call(term, 128));
    check(!call(destroy, 32) && !np.unload(0x115));
}
} // namespace

int main() {
    requests();
    events();
    context();
}
