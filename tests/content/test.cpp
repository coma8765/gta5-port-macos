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
    bytes[set] = 0x85; bytes[set+1] = 2;
    bytes[set+32] = 0xc0; bytes[set+33] = 3; bytes[set+35] = 9;
    put(set+40, 3u); put(set+52, 3u); put(set+56, 3u);
    bytes[set+64] = 0xc1;
    for (unsigned i = 0; i < 9; ++i) bytes[set+66+2*i] = "eboot.bin"[i];
    uint16_t sum = 0;
    for (unsigned i = 0; i < 96; ++i)
        if (i != 2 && i != 3) sum = std::rotr(sum, 1) + bytes[set+i];
    put(set+2, sum);
    text(boot+1024, "abc");
    return bytes;
}

int main() {
    auto root = fs::current_path() / ("content-" + std::to_string(getpid()));
    check(fs::create_directory(root));
    std::ofstream(root/"eboot.bin") << "abc";
    fs::create_symlink("eboot.bin", root/"other");
    auto dir = open_source(root);
    check(dir("eboot.bin") == Bytes{'a','b','c'});
    check(!dir("EBOOT.BIN"));
    expect_error([&] { dir("../eboot.bin"); }, "invalid_name");
    expect_error([&] { dir("other"); }, "not_regular_file");
    auto bytes = miniature();
    auto image = open_image(bytes);
    check(dir("eboot.bin") == image("eboot.bin"));
    check(!image("backup"));
    fs::remove_all(root);
    bytes[5*4096+512+2] ^= 1;
    expect_error([&] { open_image(bytes); }, "exfat_directory");
    bytes[4*4096+72] = 1;
    expect_error([&] { open_image(bytes); }, "pfsc_index");
    bytes.pop_back();
    expect_error([&] { open_image(bytes); }, "image_truncated");
}
