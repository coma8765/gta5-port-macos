#pragma once

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace scoped_fixture {
// Generated ELF headers, with identity file/virtual offsets.
struct Elf {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0xb000);
    template<class T> void put(size_t at, T value) {
        if (at + sizeof(T) > bytes.size()) throw std::runtime_error("fixture overflow");
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    explicit Elf(uint16_t type) {
        put(0, 0x464c457fu);
        bytes[4] = 2;
        bytes[5] = bytes[6] = 1;
        put(7, uint16_t{0x209});
        put(16, type);
        bytes[18] = 62;
        bytes[32] = bytes[52] = 64;
        bytes[54] = 56;
    }
    void segment(uint32_t kind, uint32_t flags, uint64_t at, uint64_t size, uint64_t mem) {
        const auto ph = 64 + bytes[56]++ * 56;
        put(ph, kind);
        put(ph + 4, flags);
        put(ph + 8, at);
        put(ph + 16, at);
        put(ph + 32, size);
        put(ph + 40, mem);
        put(ph + 48, uint64_t{8});
    }
};

// Small synthetic data provider with one shared RTTI node and stop.
inline Elf libc_image(bool init_env = false) {
    Elf lib(0xfe18);
    lib.segment(1, 1, 0x1000, 4096, 4096);
    lib.segment(1, 4, 0x2000, 4096, 4096);
    lib.segment(1, 6, 0x3000, 8192, 16384);
    lib.segment(1, 0, 0x7000, 16384, 16384);
    uint32_t name = 1, count = 1;
    auto text = [&](std::string s) {
        const auto at = name;
        std::memcpy(lib.bytes.data() + 0x7000 + name, s.c_str(), s.size() + 1);
        name += s.size() + 1;
        return at;
    };
    auto symbol = [&](std::string nid, uint64_t at, uint64_t size) {
        const auto sym = 0x7400 + count++ * 24;
        lib.put(sym, text(nid + "#D#A"));
        lib.put(sym + 4, 0x10311u);
        lib.put(sym + 8, at);
        lib.put(sym + 16, size);
    };
    uint64_t rela = 0x9000;
    auto ptr = [&](uint64_t at, uint64_t value) {
        lib.put(rela, at);
        lib.put(rela + 8, uint64_t{8});
        lib.put(rela + 16, value);
        rela += 24;
    };
    symbol("P330P3dFF68", 0x2000, 4);
    symbol("FQ9NFbBHb5Y", 0x2010, 8);
    unsigned i = 0;
    for (auto nid : {"1TDo-ImqkJc", "2sWzhYqFH4E", "H8AprKeZtNg"}) {
        const auto s = 0x3000 + 512 * i, buf = 0x5000 + 256 * i;
        symbol(nid, s, 456);
        for (int j = 1; j <= 5; ++j) ptr(s + j * 8, buf + (j == 2 ? 256 : 0));
        ptr(s + 48, s + 126);
        ptr(s + 56, s + 68);
        ++i;
    }
    symbol("5PfqUBaQf4g", 0x5400, 96);
    symbol("wiR+rIcbnlc", 0x5500, 24);
    symbol("H4fcpQOpc08", 0x5600, 4);
    int bss = 0x5700;
    for (auto nid : {"Qoo175Ig+-k", "Cv+zC4EjGMA", "eVFYZnYNDo0", "E14mW8pVpoE"})
        symbol(nid, bss += 8, 8);
    int vt = 0x4000;
    auto table = [&](const char* nid, int size) {
        symbol(nid, vt, size);
        ptr(vt + 8, 0x3800);
        for (int j = 16; j < size; j += 8) ptr(vt + j, 0x1000);
        vt += 128;
    };
    for (auto nid : {"byV+FWlAnB4", "pZ9WXcClPO8", "9ByRMdo7ywg"}) table(nid, 80);
    for (auto nid : {"apHKv46QaCw", "-L+-8F0+gBc", "yLE5H3058Ao"}) table(nid, 48);
    table("aK1Ymf-NhAs", 104);
    table("1kZFcktOm+s", 112);
    ptr(0x3800, 0x4010);
    ptr(0x3808, 0x2020);
    lib.bytes[0x2020] = 'X';
    if (init_env) {
        // The scoped launcher also checks libc's single-RET initializer.
        const auto sym = 0x7400 + count * 24;
        symbol("bzQExy189ZI", 0x1000, 1);
        lib.put(sym + 4, 0x10312u);
        lib.bytes[0x1000] = 0xc3;
    }
    lib.put(0x7800, 1u);
    lib.put(0x7804, count);
    const auto libc = text("libc");
    const uint64_t tags[]{0x61000043, (257ull << 32) + libc, 0x61000047, (0x30001ull << 32) + libc,
                          14, text("libc.prx"), 5, 0x7000, 10, name, 6, 0x7400, 11, 24, 4, 0x7800,
                          7, 0x9000, 8, rela - 0x9000, 9, 24, 0, 0};
    std::memcpy(lib.bytes.data() + 0x8000, tags, sizeof(tags));
    lib.segment(2, 0, 0x8000, sizeof(tags), sizeof(tags));
    return lib;
}
}
