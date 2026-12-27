#include "ps5/content.hpp"
#include "services/guest_files.hpp"
#include "services/save_stat.hpp"
#include <stop_token>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

using namespace ps5::content;

void check(bool pass) {
    if (!pass) throw std::runtime_error("content_mismatch");
}

#ifdef __APPLE__
std::string sha256(const Bytes& bytes) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), CC_LONG(bytes.size()), digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}
#endif

void walk(const Tree& tree, const Tree* reference, const std::string& parent,
          size_t& files, size_t& dirs) {
    auto list = tree.list(parent);
    if (reference) check(list.size() == reference->list(parent).size());
    for (auto& item : list) {
        auto path = parent.empty() ? item.name : parent + "/" + item.name;
        if (reference) {
            auto expected = reference->stat(path);
            check(expected && expected->directory == item.directory && expected->size == item.size);
        }
        if (item.directory) {
            ++dirs;
            walk(tree, reference, path, files, dirs);
        } else {
            ++files;
            if (!reference) continue;
            auto expected = reference->read(path, 0, item.size);
            auto actual = tree.read(path, 0, item.size);
            check(actual == expected);
#ifdef __APPLE__
            check(sha256(actual) == sha256(expected));
#endif
            for (size_t at = 0; at < item.size; at += 777) {
                auto part = tree.read(path, at, std::min<uint64_t>(777, item.size - at));
                check(std::equal(part.begin(), part.end(), expected.begin() + at));
            }
            check(tree.read(path, item.size, 0).empty());
            try {
                tree.read(path, item.size, 1);
                check(false);
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "file_range");
            }
        }
    }
}

namespace {
struct Memory final : ps5::cpu::GuestMemory {
    using Result = ps5::cpu::CopyResult;
    std::array<uint8_t, 1024> bytes{};

    Result read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address) return Result::unmapped;
        std::copy_n(bytes.begin() + address, out.size(), out.begin());
        return Result::ok;
    }
    Result write(uint64_t address, std::span<const uint8_t> data) override {
        if (address > bytes.size() || data.size() > bytes.size() - address) return Result::unmapped;
        std::copy(data.begin(), data.end(), bytes.begin() + address);
        return Result::ok;
    }
};

// Exercise the generated fixtures through the guest ABI. Compare the exact
// stat records and directory entries across both backends, including inode IDs.
auto guest_files(const Tree& tree) {
    using namespace ps5::services;
    Memory memory;
    std::stop_source stop;
    GuestFiles files(tree, stop.get_token());
    constexpr uint64_t path = 16, info = 128, descriptor = 256, out = 384, listing = 400;
    constexpr uint64_t error = 0x80020000u, io_error = 0xffffffff80020000ull;
    const auto& [open, read, pread, seek, close, dents, entries] = fallback_file_nids;
    const auto fstat = scoped_fd_meta_nids[0];
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return files.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    auto name = [&](std::string_view value) {
        check(value.size() < info - path);
        std::copy(value.begin(), value.end(), memory.bytes.begin() + path);
        memory.bytes[path + value.size()] = 0;
    };
    auto invalid = [&](std::string_view value, unsigned code) {
        name(value);
        check(call(open, path) == error + code);
        check(call(kernel_stat_nid, path, info) == error + code);
    };
    invalid("/app0/../eboot.bin", 22);
    invalid("/app0//sce_sys", 22);
    invalid("/app01/eboot.bin", 13);
    invalid("/app0/missing", 2);
    invalid("/app0/eboot.bin/child", 20);

    auto inspect = [&] {
        const auto fd = call(open, path);
        check(fd >= 3 && fd <= INT32_MAX);
        check(call(kernel_stat_nid, path, info) == 0);
        check(call(fstat, fd, descriptor) == 0);
        const auto first = memory.bytes.begin() + info;
        check(std::equal(first, first + 120, memory.bytes.begin() + descriptor));
        return fd;
    };
    name("/app0/sce_sys/");
    const auto dir = inspect();
    check(call(read, dir, out, 4) == io_error + 21);
    const auto count = call(dents, dir, listing, memory.bytes.size() - listing);
    check(count > 24 && count <= memory.bytes.size() - listing);
    check(call(close, dir) == 0);

    name("/app0/sce_sys/12345678901234🌐");
    check(call(open, path, 0x400) == error + 30); // O_TRUNC
    const auto fd = inspect();
    check(memory.bytes[info + 72] == 0 && memory.bytes[info + 73] == 37);
    check(call(seek, fd, 4094) == 4094);
    check(call(read, fd, out, 4) == 4);
    for (unsigned i = 0; i < 4; ++i) check(memory.bytes[out + i] == uint8_t(254 + i));
    check(call(pread, fd, out, 1, 19) == 1 && memory.bytes[out] == 19);
    check(call(seek, fd, 0, 1) == 4098);
    check(call(seek, fd, -1, 0) == io_error + 22);
    check(call(seek, fd, -1, 2) == 256 * 37 - 1);
    check(call(read, fd, out, 4) == 1 && memory.bytes[out] == 255);
    check(call(read, fd, out, 4) == 0);
    check(call(close, fd) == 0);
    const auto next = call(open, path);
    check(next >= 3 && next != fd && next <= INT32_MAX);
    check(call(read, fd, out, 1) == io_error + 9);
    check(call(fstat, fd, info) == error + 9);
    check(call(close, fd) == error + 9);

    stop.request_stop();
    try {
        call(read, next, out, 1);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "cancelled");
    }
    check(memory.bytes[out] == 255);
    return memory.bytes;
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 2 && argc != 3) return 2;
        auto tree = open_tree(argv[1]);
        auto app = describe(*tree);
        size_t files = 0, dirs = 0;
        if (argc == 3) {
            auto reference = open_tree(argv[2]);
            check(app == describe(*reference));
            check(!tree->stat("sce_sys/missing"));
            walk(*tree, reference.get(), "", files, dirs);
            check(guest_files(*tree) == guest_files(*reference));
        } else {
#ifdef __APPLE__
            walk(*tree, nullptr, "", files, dirs);
            check(files == 26 && dirs == 6 && app.entry == "eboot.bin" &&
                  app.title == "ANIMAL WELL" && app.title_id == "PPSA22520" &&
                  app.version == "01.000.011");
            auto entry = tree->stat(app.entry);
            check(entry && entry->size == 36264122);
            auto bytes = tree->read(app.entry, 0, entry->size);
            check(sha256(bytes) == "f47f00463f9b3b3e5e0b5e8ccd0318fc944e2eb649009fa4530a351aa5beb0d4");
#else
            return 77;
#endif
        }
    } catch (const std::runtime_error& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
