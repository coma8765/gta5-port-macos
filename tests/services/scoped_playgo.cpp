#include "services/scoped_playgo.hpp"

#include <cstring>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("PlayGo check at line " + std::to_string(line));
}
void rejects(auto operation, std::string_view reason) {
    try { operation(); }
    catch (const std::runtime_error& e) { check(e.what() == reason); return; }
    throw std::logic_error("unexpected PlayGo success");
}

struct Tree final : content::Tree {
    std::string file;
    bool fail{};
    std::optional<content::Entry> stat(std::string_view name) const override {
        if (name == "sce_sys") return content::Entry{"sce_sys", 0, true};
        check(name == "playgo-chunkdefs.xml");
        if (name == file) return content::Entry{file};
        return {};
    }
    std::vector<content::Entry> list(std::string_view name) const override {
        check(name == "sce_sys");
        if (fail) throw std::runtime_error("source_io");
        return {{"param.json"}, {file}};
    }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::logic_error("unexpected file read");
    }
};

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4096> bytes{};
    bool writable = true, zero_ids = false;
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (zero_ids) {
            std::ranges::fill(out, 0);
            return cpu::CopyResult::ok;
        }
        if (a > bytes.size() || out.size() > bytes.size() - a) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.begin() + a, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (a > bytes.size() || in.size() > bytes.size() - a) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.begin() + a);
        return cpu::CopyResult::ok;
    }
    template<class T> T at(size_t offset) const {
        T result;
        std::memcpy(&result, bytes.data() + offset, sizeof(T));
        return result;
    }
};
}

int main() {
    constexpr uint32_t handle = 0x80b20009, pointer = 0x80b2000a, size = 0x80b2000b, chunk = 0x80b2000c;
    Tree tree;
    Memory m;
    services::ScopedPlayGo go(tree);
    auto call = [&](std::string_view nid, uint64_t a = 1, uint64_t b = 32, uint64_t c = 2, uint64_t d = 4080) {
        return go.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    rejects([&] { call("ts6GlZOKRrE"); }, "playgo_module_not_loaded");
    rejects([&] { go.load(0x80000083); }, "unsupported_sysmodule_id");
    for (auto file : {"playgo-chunkdefs.xml", "playgo-chunk.dat", "playgo-scenario.json", "playgo-unknown"}) {
        tree.file = file;
        rejects([&] { go.load(131); }, "unsupported_playgo_metadata");
    }
    tree.file = "icon.png";
    tree.fail = true;
    rejects([&] { go.load(131); }, "source_io");
    tree.fail = false;
    check(!go.load_count() && go.load(131) == 0 && go.load(131) == 0 && go.load_count() == 2);
    rejects([&] { call("unknown"); }, "unsupported_playgo_call");

    m.bytes.fill(0xab);
    check(call("M1Gma1ocrGE", 4093) == pointer && call("M1Gma1ocrGE", 0) == pointer);
    check(call("M1Gma1ocrGE", 4092, UINT64_MAX) == 0 && m.at<uint32_t>(4092) == 1 && m.bytes[4091] == 0xab);
    check(!go.initialized() && call("ts6GlZOKRrE", 0) == pointer);
    check(call("ts6GlZOKRrE", 64) == 0 && go.initialized() && call("ts6GlZOKRrE", 64) == 0);
    check(call("rvBSfTimejE", 1, 4092) == 0 && m.at<uint32_t>(4092) == 2);
    check(call("4AAcTU9R3XM", 1, UINT64_MAX) == 0);
    check(call("rvBSfTimejE", 1, 4092) == 0 && m.at<uint32_t>(4092) == UINT32_MAX);
    check(call("Nn7zKwnA5q0", 1, UINT64_MAX, UINT32_MAX, 4092) == 0 && m.at<uint32_t>(4092) == 0);
    check(call("Nn7zKwnA5q0", 1, 0, 0, 0) == pointer);
    for (auto nid : {"uWIYLFkkwqk", "v6EZ-YWRdMs", "-RJWNMK3fC8", "-Q1-u1a7p0g"}) {
        check(call(nid, 2, 0, 0, 0) == handle && call(nid, 1, 0, 0) == pointer);
        check(call(nid, 1, 32, 0) == size && call(nid, 1, UINT64_MAX, 1) == pointer);
        check(call(nid, 1, 4094, 2) == pointer);
        m.bytes[32] = m.bytes[33] = 0;
        m.bytes[34] = 0xe8;
        m.bytes[35] = 3;
        const auto saved = m.bytes;
        check(call(nid) == chunk && m.bytes == saved);
    }
    m.bytes[34] = 0xe7; // 999
    check(call("-Q1-u1a7p0g", 1, 32, 2, 0) == 0);
    check(call("-RJWNMK3fC8") == 0 && m.at<uint64_t>(4080) == 1 && m.at<uint64_t>(4088) == 1);
    check(call("v6EZ-YWRdMs", 1, 32, 2, 4088) == 0 && m.at<uint64_t>(4088) == 0);
    check(call("uWIYLFkkwqk", 1, 32, 2, 32) == 0 && m.at<uint32_t>(32) == 0x03e70303);
    m.bytes.fill(0);
    check(call("uWIYLFkkwqk", 1, 32, 1001, 3000) == size);
    check(call("uWIYLFkkwqk", 1, 32, 1000, 3000) == 0);
    check(std::all_of(m.bytes.begin() + 3000, m.bytes.begin() + 4000, [](auto v) { return v == 3; }));
    check(m.bytes[2999] == 0 && m.bytes[4000] == 0 && call("-Q1-u1a7p0g", 1, 32, 1001) == 0);
    m.zero_ids = true;
    check(call("-Q1-u1a7p0g", 1, 32, 65536) == 0);
    rejects([&] { call("-Q1-u1a7p0g", 1, 32, 65537); }, "playgo_validation_limit");
    m.zero_ids = false;
    const auto before = m.bytes;
    check(call("-RJWNMK3fC8", 1, 32, 2, 4081) == pointer);
    check(call("v6EZ-YWRdMs", 1, 32, 2, UINT64_MAX) == pointer);
    m.writable = false;
    check(call("uWIYLFkkwqk") == pointer && call("-RJWNMK3fC8") == pointer && m.bytes == before);
    check(call("Uco1I0dlDi8", 0) == handle && call("Uco1I0dlDi8") == 0);
    check(call("MPe0EeBGM-E") == 0 && !go.initialized());
    m.writable = true;
    check(call("rvBSfTimejE") == 0 && m.at<uint32_t>(32) == UINT32_MAX);
    services::ScopedPlayGo fresh(tree);
    check(fresh.load(131) == 0 && !fresh.initialized());
    check(fresh.dispatch("rvBSfTimejE", m, {.rdi = 1, .rsi = 32}) == 0 && m.at<uint32_t>(32) == 2);
}
