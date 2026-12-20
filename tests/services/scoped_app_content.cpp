#include "services/scoped_app_content.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("app content check at line " + std::to_string(line));
}

void rejects(auto operation, std::string_view expected) {
    try { operation(); }
    catch (const std::runtime_error& e) { check(e.what() == expected); return; }
    throw std::logic_error("unexpected success");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> bytes{};
    bool readable = true, writable = true;
    unsigned reads{}, writes{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        ++reads;
        if (!readable) return cpu::CopyResult::protected_access;
        if (at > bytes.size() || out.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.begin() + at, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        ++writes;
        if (!writable) return cpu::CopyResult::protected_access;
        if (at > bytes.size() || in.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.begin() + at);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    constexpr uint32_t uninitialized = 0x80d90001u, parameter = 0x80d90002u, busy = 0x80d90003u;
    for (unsigned option : {0u, 1u}) {
        services::ScopedAppContent app;
        Memory m;
        auto init = [&](uint64_t input = 32, uint64_t output = 96) {
            return app.dispatch("R9lA82OraNs", m, {.rdi = input, .rsi = output});
        };
        auto mount = [&](uint64_t flags, uint64_t output) {
            return app.dispatch("buYbeLOGWmA", m, {.rdi = flags, .rsi = output});
        };
        check(!app.mounted() && app.path().empty() && !app.load_count());
        rejects([&] { init(); }, "app_content_module_not_loaded");
        rejects([&] { app.load(0x800000b4); }, "unsupported_sysmodule_id");
        rejects([&] { app.load(181); }, "unsupported_sysmodule_id");
        check(app.load(180) == 0 && app.load_count() == 1);
        rejects([&] { app.dispatch("unknown", m, {}); }, "unsupported_app_content_call");
        check(mount(2, 0) == uninitialized && !m.reads && !m.writes);
        check(init(0) == parameter && init(32, 0) == parameter);
        check(init(225) == parameter && init(32, 217) == parameter);
        check(init(UINT64_MAX) == parameter && init(32, UINT64_MAX) == parameter);
        m.readable = false;
        check(init() == parameter);
        m.readable = true;
        for (unsigned i = 0; i < 72; ++i) {
            if (i >= 36 && i < 40) continue;
            auto& byte = m.bytes[i < 32 ? 32 + i : 96 + i - 32];
            byte = 1;
            check(init() == parameter && byte == 1);
            byte = 0;
        }
        check(!m.writes);
        m.bytes[31] = m.bytes[64] = m.bytes[95] = m.bytes[136] = 0xaa;
        std::fill_n(m.bytes.begin() + 100, 4, 0xff);
        auto expected = m.bytes;
        m.writable = false;
        check(init() == parameter && m.bytes == expected && mount(0, 160) == uninitialized);
        m.writable = true;
        std::fill_n(expected.begin() + 100, 4, 0);
        check(init() == 0 && m.bytes == expected);
        check(init(0, 0) == busy && app.load(180) == 0 && app.load_count() == 2);
        check(mount(0, 0) == parameter && mount(2, 160) == parameter);
        check(mount(0, 241) == parameter && mount(1, UINT64_MAX) == parameter);
        m.writable = false;
        check(mount(option, 240) == parameter && !app.mounted() && app.path().empty());
        check(m.bytes == expected);
        m.writable = true;
        m.readable = false;
        std::fill(m.bytes.begin() + 239, m.bytes.end(), 0xcd);
        expected[239] = 0xcd;
        std::copy_n("/temp0", 6, expected.begin() + 240);
        check(mount((1ull << 32) | option, 240) == 0 && m.bytes == expected);
        check(app.mounted() && app.path() == "/temp0");
        check(mount(2, 160) == parameter && mount(1, 0) == parameter);
        check(mount(1, UINT64_MAX) == busy && mount(0, 160) == busy && m.bytes == expected);
        services::ScopedAppContent other;
        check(other.load(180) == 0 && !other.mounted() && other.path().empty());
        check(other.dispatch("buYbeLOGWmA", m, {.rsi = 160}) == uninitialized);
    }
}
