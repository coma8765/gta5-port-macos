#include "services/scoped_file_meta.hpp"
#include "services/fallback_files.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("file metadata check at line " + std::to_string(line));
}

constexpr uint64_t length = (1ull << 33) + 3;
struct Tree final : content::Tree {
    mutable int stats{};
    std::vector<content::Entry> list(std::string_view) const override {
        throw std::logic_error("unexpected list");
    }
    std::optional<content::Entry> stat(std::string_view name) const override {
        ++stats;
        if (name == "file") return content::Entry{"file", length};
        return {};
    }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::logic_error("unexpected read");
    }
};

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 512> data{};
    bool writable = true;
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a > data.size() || out.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin() + a, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> bytes) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (a > data.size() || bytes.size() > data.size() - a) return cpu::CopyResult::unmapped;
        std::copy(bytes.begin(), bytes.end(), data.begin() + a);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    Tree tree;
    Memory m;
    services::FallbackFiles files(tree);
    auto call = [&](std::string_view nid, uint64_t arg, uint64_t arg2 = 0) {
        return files.dispatch(nid, m, {.rdi = arg, .rsi = arg2});
    };
    m.data.fill(0xab);
    std::memcpy(m.data.data() + 8, "/app0/file", 11);
    std::memcpy(m.data.data() + 32, "rb", 3);
    const auto fd = call("1G3lF1Gg1k8", 8);
    check(fd == 3);
    check(call("oib76F-12fk", fd, 123) == 123);
    const auto before = m.data;
    check(call("kBwCPsYX-m4", 123, 0) == 0x80020009);
    for (uint64_t addr : std::array<uint64_t, 3>{0, 393, UINT64_MAX})
        check(call("kBwCPsYX-m4", fd, addr) == 0x8002000e);
    m.writable = false;
    check(call("kBwCPsYX-m4", fd, 392) == 0x8002000e);
    check(m.data == before);
    m.writable = true;
    check(files.metadata.copy_out(m, 64, "", 0, true) == 0);
    check(files.metadata.copy_out(m, 64, "file", length, false) == 0);
    check(call("kBwCPsYX-m4", fd | (1ull << 40), 392) == 0);
    std::array<uint8_t, 120> expected{};
    expected[4] = 2;
    expected[8] = 0x24;
    expected[9] = 0x81;
    expected[10] = 1;
    expected[72] = 3;
    expected[76] = 2;
    expected[80] = 1;
    expected[83] = 1;
    expected[89] = 2;
    for (auto at : {64, 392}) check(std::equal(expected.begin(), expected.end(), m.data.begin() + at));
    check(m.data[391] == 0xab && tree.stats == 1);
    check(call("fTx66l5iWIA", fd) == 0);
    check(call("VW3TVZiM4-E", fd, 0) == 0x80020016);
    check(files.dispatch("oib76F-12fk", m, {.rdi = fd, .rdx = 1}) == 123);
    check(call("UK2Tl2DWUns", fd) == 0);
    for (auto nid : services::scoped_fd_meta_nids) check(call(nid, fd, 64) == 0x80020009);
    check(call("VW3TVZiM4-E", fd, UINT64_MAX) == 0x80020016);

    const auto stream = call("xeYO4u7uyJ0", 8, 32);
    check(files.owns_stream(stream));
    check(call("pkYiKw09PRA", stream, length) == 0);
    check(call("SHlt7EhOtqA", stream, 504) == 0);
    uint64_t saved{};
    std::memcpy(&saved, m.data.data() + 504, 8);
    check(saved == length);
    check(call("AEuF3F2f8TA", stream) == UINT32_MAX && call("LxcEU+ICu8U", stream));
    m.data[511] = 0xff;
    check(call("7PkSz+qnTto", stream, 504) == UINT32_MAX && call("LxcEU+ICu8U", stream));
    m.data[511] = 0;
    m.data[504] = 1;
    check(call("7PkSz+qnTto", stream, 504) == 0 && !call("LxcEU+ICu8U", stream));
    check(call("5qP1iVQkdck", stream) == length - 2);
    auto rejects = [&](auto nid, uint64_t addr, std::string_view reason) {
        try { call(nid, stream, addr); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        throw std::logic_error("accepted invalid position");
    };
    m.writable = false;
    rejects("SHlt7EhOtqA", 504, "invalid_guest_position");
    for (auto nid : services::scoped_position_nids) {
        rejects(nid, 0, "invalid_guest_position");
        rejects(nid, 505, "invalid_guest_position");
        rejects(nid, UINT64_MAX, "invalid_guest_position");
    }
    check(call("5qP1iVQkdck", stream) == length - 2);
    check(call("uodLYyUip20", stream) == 0);
    for (auto nid : services::scoped_position_nids) rejects(nid, 504, "invalid_guest_stream");
}
