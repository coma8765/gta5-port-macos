#include "services/scoped_stat.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped stat check at line " + std::to_string(line));
}

constexpr uint64_t length = (1ull << 33) + 1;
struct Tree final : content::Tree {
    mutable unsigned calls{};
    std::vector<content::Entry> list(std::string_view) const override {
        throw std::logic_error("unexpected list");
    }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::logic_error("unexpected file read");
    }
    std::optional<content::Entry> stat(std::string_view name) const override {
        ++calls;
        if (name.empty() || name == "dir") return content::Entry{std::string(name), 0, true};
        if (name == "dir/file") return content::Entry{"file", length};
        if (name == "dir/file/x") throw std::runtime_error("not_directory");
        if (name == "broken") throw std::runtime_error("source_io");
        if (name == "huge") return content::Entry{"huge", UINT64_MAX};
        return {};
    }
};

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 2048> data{};
    bool writable = true;
    unsigned writes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > data.size() || out.size() > data.size() - address) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        ++writes;
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > data.size() || bytes.size() > data.size() - address) return cpu::CopyResult::unmapped;
        std::copy(bytes.begin(), bytes.end(), data.begin() + address);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    Tree tree;
    services::ScopedFileMeta metadata;
    services::ScopedStat service(tree, metadata);
    Memory mem;
    constexpr uint64_t output = 1927;
    auto call = [&](std::string name, uint64_t target = 1927) {
        check(name.size() <= 1024);
        std::memcpy(mem.data.data() + 1, name.c_str(), name.size() + 1);
        return service.stat(mem, 1, target);
    };
    auto verify = [&](std::string name, uint32_t inode, bool dir) {
        mem.data.fill(0xab);
        check(call(name) == 0);
        std::array<uint8_t, 120> expected{};
        auto field = [&](unsigned offset, auto value) {
            std::memcpy(expected.data() + offset, &value, sizeof(value));
        };
        field(4, inode);
        field(8, uint16_t(dir ? 0040555 : 0100444));
        field(10, uint16_t(dir ? 2 : 1));
        field(72, dir ? uint64_t{} : length);
        field(80, dir ? uint64_t{} : uint64_t{16777217});
        field(88, uint32_t(dir ? 65536 : 512));
        check(std::equal(expected.begin(), expected.end(), mem.data.begin() + output));
        check(mem.data[output - 1] == 0xab && mem.data.back() == 0xab);
    };
    mem.writable = false;
    check(call("/app0") == 0x8002000e);
    mem.writable = true;
    verify("/app0/dir/file", 1, false);
    verify("/app0", 2, true);
    verify("/app0/", 2, true);
    verify("/app0/dir/", 3, true);
    verify("/app0/dir", 3, true);
    verify("/app0/dir/file", 1, false);

    const auto writes = mem.writes, calls = tree.calls;
    const auto before = mem.data;
    check(call("") == 0x80020002);
    check(call("/app01/file") == 0x8002000d);
    check(call("/savedata0/file") == 0x8002000d);
    for (auto p : {"/app0/../x", "/app0/./x", "/app0//", "/app0/a//b", "/app0/dir\\file"})
        check(call(p) == 0x80020016);
    check(call("/app0/" + std::string(256, 'a')) == 0x8002003f);
    check(call(std::string(1024, 'a')) == 0x8002003f);
    check(service.stat(mem, 0, output) == 0x8002000e);
    check(service.stat(mem, 2047, output) == 0x8002000e);
    check(tree.calls == calls);
    check(call("/app0/missing", 0) == 0x80020002);
    check(call("/app0/dir/file/", 0) == 0x80020014);
    check(call("/app0/dir/file/x") == 0x80020014);
    check(call("/app0/broken") == 0x80020005);
    check(call("/app0/huge") == 0x80020054);
    check(call("/app0", 0) == 0x8002000e);
    check(call("/app0", UINT64_MAX - 118) == 0x8002000e);
    check(mem.writes == writes);
    check(call("/app0", output + 2) == 0x8002000e);
    mem.writable = false;
    check(call("/app0") == 0x8002000e);
    check(std::equal(before.begin() + output, before.end(), mem.data.begin() + output));
    mem.writable = true;
    check(call("/app0", output + 1) == 0);
    check(call("/app0/dir/file", 1) == 0 && mem.data[5] == 1);
    auto temp = [&](std::string name) {
        std::memcpy(mem.data.data()+1, name.c_str(), name.size()+1);
        return service.stat(mem, 1, output, "/temp0");
    };
    const auto prior = tree.calls;
    check(call("/temp0") == 0x8002000d);
    check(temp("/temp0") == 0 && temp("/temp0/") == 0);
    check(temp("/temp0/unwritten") == 0x80020002 && temp("/temp01") == 0x8002000d);
    check(temp("/temp0/../app0") == 0x80020016 && tree.calls == prior);
}
