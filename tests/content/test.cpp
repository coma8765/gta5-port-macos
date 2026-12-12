#include "content/content.hpp"

#include <bit>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

using namespace ps5::content;
namespace fs = std::filesystem;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("content expectation failed");
}

template<class F> static void expect_error(F action, std::string_view reason) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::runtime_error("accepted invalid content");
}

static constexpr std::string_view names[] = {
    "eboot.bin", "123456789012345", "1234567890123456", "libSceAgcDriver.prx"
};

static void checksum(Bytes& bytes, size_t set) {
    uint16_t sum = 0;
    const size_t len = (1 + bytes[set+1]) * 32;
    for (size_t i = 0; i < len; ++i)
        if (i != 2 && i != 3) sum = std::rotr(sum, 1) + bytes[set+i];
    std::memcpy(bytes.data() + set + 2, &sum, sizeof sum);
}

static Bytes miniature() {
    constexpr size_t block = 4096;
    Bytes bytes(block * 6);
    auto put = [&](size_t offset, auto value) {
        std::memcpy(bytes.data() + offset, &value, sizeof value);
    };
    auto text = [&](size_t offset, std::string_view value) {
        std::memcpy(bytes.data() + offset, value.data(), value.size());
    };
    put(0, 2u); put(8, 0x1332a0bu); put(0x20, block); put(0x40, 1u);
    for (unsigned i = 0; i < 3; ++i) {
        auto inode = block + i * 168;
        put(inode + 8, i == 2 ? block * 2 : block);
        put(inode + 0x60, i == 2 ? 2u : 1u);
        put(inode + 0x64, 2u + i);
        put(inode + 0x68, UINT32_MAX);
    }
    put(block*2, 1u); put(block*2+4, 3u); put(block*2+8, 5u);
    put(block*2+12, 24u); text(block*2+16, "uroot");
    put(block*3, 2u); put(block*3+4, 2u); put(block*3+8, 7u);
    put(block*3+12, 24u); text(block*3+16, "a.exfat");
    auto pfsc = block * 4;
    text(pfsc, "PFSC"); put(pfsc+16, block); put(pfsc+24, 64u);
    put(pfsc+32, block); put(pfsc+40, block); put(pfsc+64, block); put(pfsc+72, 2*block);
    auto boot = block * 5;
    text(boot+3, "EXFAT   "); put(boot+72, 8u); put(boot+88, 1u);
    put(boot+92, 7u); put(boot+96, 2u); bytes[boot+108] = 9;
    auto set = boot+512;
    unsigned cluster = 3;
    for (auto name : names) {
        bytes[set] = 0x85;
        bytes[set+1] = 1 + (name.size() + 14) / 15;
        bytes[set+32] = 0xc0; bytes[set+33] = 3; bytes[set+35] = name.size();
        put(set+40, name.size()); put(set+52, cluster); put(set+56, name.size());
        text(boot + (cluster - 1)*512, name);
        auto record = set + 64;
        while (!name.empty()) {
            bytes[record] = 0xc1;
            auto part = name.substr(0, 15);
            for (size_t i = 0; i < part.size(); ++i) bytes[record+2+2*i] = part[i];
            name.remove_prefix(part.size());
            record += 32;
        }
        checksum(bytes, set);
        set = record;
        ++cluster;
    }
    return bytes;
}

int main() {
    auto root = fs::current_path() / ("content-" + std::to_string(getpid()));
    check(fs::create_directory(root));
    for (auto name : names) std::ofstream(root/name) << name;
    fs::create_symlink("eboot.bin", root/"other");
    auto dir = open_source(root);
    check(!dir("EBOOT.BIN"));
    expect_error([&] { dir("../eboot.bin"); }, "invalid_name");
    expect_error([&] { dir("other"); }, "not_regular_file");
    auto bytes = miniature();
    auto image = open_image(bytes);
    for (auto name : names) {
        check(dir(name) == Bytes(name.begin(), name.end()));
        check(dir(name) == image(name));
    }
    check(!image("backup"));
    fs::remove_all(root);
    // Keep checksums valid while corrupting the two-record, 16-character name.
    constexpr size_t set = 5*4096 + 512 + 2*96;
    auto malformed = [&](size_t field, uint8_t value, std::string_view reason) {
        auto bad = bytes;
        bad[set + field] = value;
        checksum(bad, set);
        expect_error([&] { open_image(bad); }, reason);
    };
    malformed(35, 0, "exfat_name");
    malformed(35, 15, "exfat_name");
    malformed(35, 31, "exfat_name");
    malformed(96, 0xc0, "exfat_name");
    malformed(99, 1, "exfat_unicode");
    bytes[5*4096+512+2] ^= 1;
    expect_error([&] { open_image(bytes); }, "exfat_directory");
    bytes[4*4096+72] = 1;
    expect_error([&] { open_image(bytes); }, "pfsc_index");
    bytes.pop_back();
    expect_error([&] { open_image(bytes); }, "image_truncated");
}
