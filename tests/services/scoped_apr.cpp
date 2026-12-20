#include "services/scoped_apr.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("APR check at line " + std::to_string(line));
}
void rejects(auto action, std::string_view reason) {
    try { action(); }
    catch (const std::runtime_error& e) { check(e.what() == reason); return; }
    throw std::logic_error("APR unexpectedly accepted");
}

constexpr uint64_t large = (1ull << 34) + 23;
struct Tree final : content::Tree {
    mutable unsigned stats{};
    std::optional<content::Entry> stat(std::string_view name) const override {
        ++stats;
        if (name == "dir/a") return content::Entry{"a", large};
        if (name == "dir/b") return content::Entry{"b", 0};
        if (name == "dir") return content::Entry{"dir", 0, true};
        if (name == "dir/a/b") throw std::runtime_error("not_directory");
        if (name == "broken") throw std::runtime_error("source_io");
        if (name.size() == 1017) return content::Entry{"long", 8};
        return {};
    }
    std::vector<content::Entry> list(std::string_view) const override {
        throw std::logic_error("unexpected list");
    }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::logic_error("unexpected file read");
    }
};

struct Memory final : cpu::GuestMemory {
    content::Bytes data = content::Bytes(131072, 0xab);
    bool writable = true;
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at > data.size() || out.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + at, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (at > data.size() || in.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + at, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    void put(size_t at, uint64_t value) { std::memcpy(data.data() + at, &value, 8); }
    void text(size_t at, std::string value) { std::memcpy(data.data() + at, value.c_str(), value.size() + 1); }
    template<class T = uint32_t> T get(size_t at) const {
        T v;
        std::memcpy(&v, data.data() + at, sizeof(v));
        return v;
    }
};
}

int main() {
    Memory m;
    Tree tree;
    services::ScopedFileMeta metadata;
    services::ScopedApr apr(tree, metadata);
    constexpr uint64_t table = 64, ids = 128, sizes = 160, index = 192, prefix = 256;
    constexpr uint32_t untouched = 0xabababab;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b, uint64_t c = 0, uint64_t d = 0,
                    uint64_t e = 0, uint64_t f = 0) {
        return apr.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d, .r8 = e, .r9 = f});
    };
    auto failed = [&](uint32_t result, uint32_t code) {
        return result == UINT32_MAX && apr.last_error() == code;
    };
    m.put(table, 320);
    m.put(table + 8, 352);
    m.put(table + 16, 384);
    m.text(320, "/app0/dir/a");
    m.text(352, "/app0/dir/b");
    m.text(384, "/app0/dir/a");
    check(call("gEpBkcwxUjw", table, 3, ids, sizes, index) == 0);
    check(m.get(ids) == 0 && m.get(ids + 4) == 1 && m.get(ids + 8) == 0 && m.get(ids + 12) == untouched);
    check(m.get<uint64_t>(sizes) == large && !m.get<uint64_t>(sizes + 8) &&
          m.get<uint64_t>(sizes + 16) == large && m.get(index) == untouched && tree.stats == 2);
    check(call("WvEu7yl3Ivg", 0, 512) == 0 && m.get<uint64_t>(512) == large);
    check(!metadata.copy_out(m, 640, "dir/a", large, false));
    check(!call("ApkYaHb8Sek", 0, 800) && std::equal(m.data.begin()+640, m.data.begin()+760, m.data.begin()+800));
    for (auto nid : {"WvEu7yl3Ivg", "ApkYaHb8Sek"}) {
        check(failed(call(nid, 2, 0), 45) && failed(call(nid, 1, 0), 22));
        check(failed(call(nid, 1, UINT64_MAX), 14));
        m.writable = false;
        check(failed(call(nid, 0, 512), 14));
        m.writable = true;
    }
    check(!call("WT-5NKy42fw", table, 1, ids, index) && apr.last_error() == 14);
    m.text(prefix, "/app0/dir/");
    m.text(320, "b");
    m.text(352, "missing");
    m.put(ids + 8, 456);
    m.put(sizes + 16, 321);
    check(failed(call("w5fcCG+t31g", prefix, table, 3, ids, sizes, index), 2));
    check(m.get(ids) == 1 && m.get(ids + 4) == UINT32_MAX && m.get(ids + 8) == 456 &&
          m.get<uint64_t>(sizes + 8) == 0 && m.get<uint64_t>(sizes + 16) == 321 && m.get(index) == 1);
    check(failed(call("i3HWvW35jao", prefix, table, 2, ids, 0), 2));
    m.text(352, "a");
    check(!call("i3HWvW35jao", prefix, table, 2, ids, index) && m.get(ids + 4) == 0);
    check(!call("w5fcCG+t31g", prefix, table, 2, ids, 0, index));
    check(!call("i3HWvW35jao", UINT64_MAX, table, 0, ids, index));
    check(failed(call("i3HWvW35jao", UINT64_MAX, table, 1, ids, index), 14));
    check(failed(call("i3HWvW35jao", 0, table, 0, ids), 22));
    check(failed(call("WT-5NKy42fw", 0, 0, ids), 22) && failed(call("WT-5NKy42fw", table, 0, 0), 22));
    check(failed(call("gEpBkcwxUjw", table, 0, ids, 0), 22));
    check(failed(call("WT-5NKy42fw", UINT64_MAX, 1, ids, index), 14));
    m.put(table, UINT64_MAX);
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 14) && m.get(index) == 1 && m.get(ids) == 1);
    m.put(table, 0);
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2) && !m.get(index) && m.get(ids) == UINT32_MAX);
    m.put(table, 1024);
    for (auto path : {"", "/app01/dir/a", "/app0/../dir/a", "/app0/dir//a", "/app0/dir/./a",
                      "/app0/dir\\a", "/app0/dir", "/app0/dir/a/b", "/app0/dir/A", "/temp0/file"}) {
        m.text(1024, path);
        check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2));
    }
    check(failed(call("WT-5NKy42fw", table, 1, ids, UINT64_MAX), 14));
    m.text(1024, "/app0/broken");
    rejects([&] { call("WT-5NKy42fw", table, 1, ids); }, "source_io");
    m.text(1024, "/app0/dir/a");
    check(failed(call("gEpBkcwxUjw", table, 1, ids, UINT64_MAX, index), 14) && m.get(ids) == 0);
    check(failed(call("WT-5NKy42fw", table, 1, UINT64_MAX), 14));
    services::ScopedApr other(tree, metadata);
    check(other.dispatch("WvEu7yl3Ivg", m, {.rsi = 512}) == UINT32_MAX && other.last_error() == 45);
    rejects([&] { call("eYAh2vlCY-U", table, 1, ids); }, "unsupported_apr_call");
    rejects([&] { call("WT-5NKy42fw", table, 65537, ids); }, "apr_batch_limit");
    std::string path = "/app0/";
    for (int i = 0; i < 3; ++i) path += std::string(254, 'x') + "/";
    path += std::string(252, 'y');
    check(path.size() == 1023);
    m.text(1024, path + "x");
    check(failed(call("WT-5NKy42fw", table, 1, ids, index), 2));
    m.text(1024, path);
    for (unsigned i = 0; i < 8193; ++i) m.put(4096 + 8*i, 1024);
    rejects([&] { call("WT-5NKy42fw", 4096, 8193, 80000); }, "apr_path_budget");
    check(m.get(80000) == 2 && m.get(80000 + 8191*4) == 2 && m.get(80000 + 8192*4) == untouched);
}
