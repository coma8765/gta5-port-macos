#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

// The checked and generated paths share string aggregation. Pin independent
// results for each mode, including cases where legacy SSE emulation differs.
template<class Model>
void check_strings(const auto& op) {
    if (std::memcmp(op.bytes, "\xc4\xe3\x79", 3) || op.bytes[3] < 0x61 || op.bytes[3] > 0x63) return;
    using Bytes = std::array<uint8_t, 16>;
    auto check = [&](Bytes a, Bytes b, int na, int nb, unsigned flags, unsigned index, uint64_t mask) {
        Model m;
        m.flags = 0xad7;
        m.r[0] = 0xabcdef0000000000ULL | uint32_t(na);
        m.r[1] = UINT64_MAX;
        m.r[2] = 0x9876540000000000ULL | uint32_t(nb);
        m.hi[0][0] = m.hi[0][1] = UINT64_MAX;
        std::memcpy(m.lo[(op.bytes[4] >> 3) & 7], a.data(), 16);
        std::memcpy(m.lo[op.bytes[4] & 7], b.data(), 16);
        op.run(m);
        if (!m.ok || m.flags != (0x202 | flags)) throw std::runtime_error(op.name);
        if (op.bytes[3] == 0x62) {
            if (m.r[1] != UINT64_MAX || m.modified != 1 || m.lo[0][0] != mask ||
                m.lo[0][1] || m.hi[0][0] || m.hi[0][1]) throw std::runtime_error(op.name);
        } else if (m.modified || m.r[1] != index) throw std::runtime_error(op.name);
    };
    switch (op.bytes[5]) {
    case 0x00: // Equal any. Explicit lengths count embedded zeroes.
        check({}, {}, 0, 0, 0xc0, 16, 0);
        check({1,2,3}, {2,4,3}, -3, 3, 0x8c1, 0, 5);
        if (op.bytes[3] == 0x61) {
            check({1,2}, {1}, 0, 1, 0xc0, 16, 0);
            check({0,2}, {2,0,1}, -2, -3, 0x8c1, 0, 3);
        }
        break;
    case 0x40: check({1,2,3}, {2,4,3}, 3, 3, 0x8c1, 2, 0xff00ff); break;
    case 0x06: // Signed byte range [-128,2], unmatched final lower bound.
        check({128,2,127}, {1,254,127,8}, 3, 4, 0x8c1, 0, 3);
        break;
    case 0x47: // Signed word range [-32768,2], expanded mask.
        check({0,128,2,0}, {1,0,254,255,255,127}, 2, 3, 0x8c1, 1, 0xffffffff);
        break;
    case 0x08: check({}, {}, 0, 0, 0x8c1, 0, 0xffff); break;
    case 0x19: check({1,0,2}, {1,0,3,0,4}, 2, 3, 0xc1, 1, 6); break;
    case 0x3a: check({1,2}, {1,3,4}, 2, 3, 0xc1, 1, 0xfffe); break;
    case 0x0c: { // Ordered prefix at the very end of a full register.
        Bytes b;
        b.fill(255);
        b.back() = 1;
        check({1,2,3}, b, 3, INT32_MIN, 0x81, 15, 0x8000);
        break;
    }
    case 0x4d: check({1,0,2}, {1,0,2,0,1}, 2, 3, 0x8c1, 0, 0xffff); break;
    case 0xff: check({1}, {1,0,1}, 1, 2, 0xc0, 8, 0); break;
    }
}
