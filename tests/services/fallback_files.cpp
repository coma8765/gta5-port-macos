#include "services/fallback_files.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("fallback files check at line " + std::to_string(line));
}

constexpr uint64_t length = (1ull << 32) + 17;
struct Tree final : content::Tree {
    mutable unsigned stats{};
    bool fail{}, truncated{};
    std::vector<content::Entry> list(std::string_view) const override {
        throw std::logic_error("unexpected directory access");
    }
    std::optional<content::Entry> stat(std::string_view path) const override {
        ++stats;
        if (fail) throw std::runtime_error("stat");
        if (path == "dir") return content::Entry{"dir", 0, true};
        if (path == "dir/data") return content::Entry{"data", length};
        if (path == "huge") return content::Entry{"huge", UINT64_MAX};
        return std::nullopt;
    }
    content::Bytes read(std::string_view path, uint64_t offset, size_t n) const override {
        check(path == "dir/data" && offset < length && n <= length - offset);
        check(n > 0 && n <= (1u << 20));
        if (fail) throw std::runtime_error("read");
        content::Bytes data(n - truncated);
        for (size_t i = 0; i < data.size(); ++i)
            data[i] = uint8_t((offset + i) ^ ((offset + i) >> 32));
        return data;
    }
};

struct Memory final : cpu::GuestMemory {
    static constexpr uint64_t base = 1ull << 33;
    content::Bytes data = content::Bytes((1u << 20) + 4096);
    bool writable{true};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        const auto at = address - base;
        if (at > data.size() || out.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + at, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (!writable) return cpu::CopyResult::protected_access;
        const auto at = address - base;
        if (at > data.size() || bytes.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy(bytes.begin(), bytes.end(), data.begin() + at);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    Tree tree;
    Memory memory;
    services::FallbackFiles files(tree), other(tree);
    const auto& [op, rd, pr, sk, cl] = services::fallback_file_nids;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return files.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    constexpr auto base = Memory::base, out = base + 4096;
    constexpr uint64_t err = 0x80020000u, io = 0xffffffff80020000ull;
    auto open_path = [&](std::string_view path, unsigned flags = 0) {
        std::copy(path.begin(), path.end(), memory.data.begin());
        memory.data[path.size()] = 0;
        return call(op, base, flags);
    };
    check(call(op, 0) == err + 14);
    check(call(op, base - 1) == err + 14);
    std::fill_n(memory.data.begin(), 4096, 'x');
    check(call(op, base) == err + 63);
    for (auto path : {"dir/data", "/app01/data", "/other/file"})
        check(open_path(path) == err + 13);
    for (auto path : {"/app0/../a", "/app0/./a", "/app0/a/", "/app0//a", "/app0/a\\b"})
        check(open_path(path) == err + 22);
    for (auto flags : {1, 2, 8, 0x200, 0x400})
        check(open_path("/app0/dir/data", flags) == err + 30);
    check(open_path("/app0/dir/data", 0x10000) == err + 22);
    check(tree.stats == 0);
    check(open_path("/app0/missing") == err + 2);
    check(open_path("/app0/dir") == err + 21);
    check(open_path("/app0/huge") == err + 84);
    tree.fail = true;
    check(open_path("/app0/dir/data") == err + 5);
    tree.fail = false;
    const auto fd = open_path("/app0/dir/data");
    check(fd >= 3 && fd <= INT32_MAX);
    check(other.dispatch(cl, memory, {.rdi = fd}) == err + 9);
    check(call(rd, fd, 0, 0) == 0);
    check(call(rd, fd, out, 3) == 3 && memory.data[4098] == 2);
    check(call(pr, fd, out, 5, length - 2) == 2 && memory.data[4096] == (15 ^ 1));
    check(call(pr, fd, out, 1, UINT64_MAX) == io + 22);
    check(call(rd, fd, out, UINT64_MAX) == io + 22);
    check(call(rd, fd, UINT64_MAX, 2) == io + 14);
    check(call(rd, fd, 0, 1) == io + 14);
    check(call(rd, fd, base + memory.data.size() - 1, 2) == io + 14);
    memory.writable = false;
    check(call(rd, fd, out, 1) == io + 14);
    memory.writable = true;
    tree.fail = true;
    check(call(rd, fd, out, 1) == io + 5);
    tree.fail = false;
    tree.truncated = true;
    check(call(rd, fd, out, 2) == io + 5);
    tree.truncated = false;
    check(memory.data[4096] == (15 ^ 1) && call(sk, fd, 0, 1) == 3);
    check(call(sk, fd, UINT64_MAX, 1) == 2);
    check(call(sk, fd, UINT64_MAX, 2) == length - 1);
    check(call(rd, fd, out, 4) == 1 && memory.data[4096] == (16 ^ 1));
    check(call(rd, fd, out, 4) == 0);
    check(call(sk, fd, INT64_MAX) == INT64_MAX);
    check(call(sk, fd, 1, 1) == io + 84);
    check(call(sk, fd, 1ull << 63, 1) == io + 22);
    check(call(sk, fd, 0, 3) == io + 22);
    check(call(sk, fd, 0, 1) == INT64_MAX);
    check(call(sk, fd) == 0 && call(rd, fd, out, length) == (1u << 20));
    check(call(cl, fd) == 0 && call(cl, fd) == err + 9);
    const auto& [fo, fc, fr, line, get, fs, fs2, ft, ft2, eof, failed] = services::fallback_stdio_nids;
    memory.data[128] = 'w';
    memory.data[129] = 0;
    check(!call(fo, base, base + 128));
    memory.data[128] = 'r';
    const auto token = call(fo, base, base + 128);
    check(token > UINT32_MAX && !call(ft, token));
    check(call(line, out, 32, token) == out && call(ft2, token) == 11 && memory.data[4107] == 0);
    check(call(get, token) == 11 && call(fr, out, 2, 4, token) == 4 && call(ft, token) == 20);
    check(call(fs, token, -3, 2) == 0 && call(fr, out, 2, 2, token) == 1 && call(eof, token));
    check(!call(fs2, token) && !call(eof, token));
    check(!call(fr, out, UINT64_MAX, 2, token) && call(failed, token) && !call(ft, token));
    check(!call(fc, token));
    bool stale = false;
    try { call(ft, token); } catch (const std::runtime_error&) { stale = true; }
    check(stale);
    for (unsigned i = 0; i < 64; ++i) check(call(op, base) <= INT32_MAX);
    check(call(op, base) == err + 24);
    check(call(rd, fd, out, 1) == io + 9);
    try { call("unsupported", fd); }
    catch (const std::runtime_error&) { return 0; }
    return 1;
}
