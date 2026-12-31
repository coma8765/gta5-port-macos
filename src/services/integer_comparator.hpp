#pragma once
#include "services/compare.hpp"
#include <algorithm>
#include <array>
#include <span>

namespace ps5::services {
// Prove a leaf comparator by following the provenance of the two arguments.
// Only leading unsigned keys and private, aligned SysV red-zone spills are
// representable. No calls, external stores, indirect jumps or unproved loads.
class IntegerComparator {
    enum Value { unknown, left, right, lhs, rhs, minus_one, bit, zero, one, occupied };
    std::span<const uint8_t> code;
    std::array<Value, 32> slots{};
    Value a{}, c{};
    size_t width{};
    size_t pc{};

    bool take(std::initializer_list<uint8_t> op) {
        if (op.size() > code.size()-pc || !std::equal(op.begin(), op.end(), code.begin()+pc)) return false;
        pc += op.size();
        return true;
    }
    static bool pointer(Value v) { return v == left || v == right; }

    // A stack slot is initialized once on a path. Reserve both halves of
    // pointer spills, so partial reads or overlapping aliases fail closed.
    bool spill(Value& v, bool wide, bool store) {
        if (pc == code.size()) return false;
        const unsigned depth = 256u-code[pc++];
        if (depth > 128 || depth % (wide ? 8 : 4)) return false;
        const auto i = depth/4-1;
        if (store) {
            if (slots[i] != unknown || (wide && slots[i-1] != unknown)) return false;
            slots[i] = v;
            if (wide) slots[i-1] = occupied;
        } else {
            v = slots[i];
        }
        return v != unknown && v != occupied && v != bit && pointer(v) == wide;
    }

    bool key(Value& v, size_t bytes) {
        if (!pointer(v) || (width && width != bytes)) return false;
        width = bytes;
        v = v == left ? lhs : rhs;
        return true;
    }

    bool forward() {
        if (code.size()-pc < 4) return false;
        uint32_t skip;
        std::memcpy(&skip, code.data()+pc, sizeof(skip));
        pc += 4;
        if (skip >= code.size()-pc) return false;
        pc += skip;
        return true;
    }

    // CMP is consumed immediately. Signed conditions are equivalent only
    // after zero-extending both 16-bit operands to 32 bits.
    bool compare(Value b, int relation) {
        if (a != lhs || b != rhs) return false;
        if (take({0x0f,0x83}) || (width==2 && take({0x0f,0x8d}))) { // JAE / JGE
            if (code.size()-pc < 4) return false;
            if (relation >= 0) return forward();
            pc += 4;
            return true;
        }
        if (!take({0x0f,0x97,0xc0}) && !(width==2 && take({0x0f,0x9f,0xc0}))) return false;
        a = bit; // SETA / SETG changes AL only.
        return true;
    }

    size_t prove(int relation) {
        while (pc < code.size()) {
            if (take({0x90})) continue;
            if (take({0xc3})) return a == (relation<0 ? minus_one : relation>0 ? one : zero) ? width : 0;
            if (take({0x48,0x89,0x7c,0x24}) || take({0x48,0x89,0x74,0x24})) {
                auto arg = code[pc-2]==0x7c ? left : right;
                if (!spill(arg,true,true)) return 0;
            } else if (take({0x48,0x89,0x44,0x24})) {
                if (!spill(a,true,true)) return 0;
            } else if (take({0x48,0x8b,0x44,0x24}) || take({0x48,0x8b,0x4c,0x24})) {
                if (!spill(code[pc-2]==0x44 ? a : c,true,false)) return 0;
            } else if (take({0x89,0x44,0x24}) || take({0x8b,0x44,0x24})) {
                if (!spill(a,false,code[pc-3]==0x89)) return 0;
            } else if (take({0x8b,0x00})) {
                if (!key(a,4)) return 0;
            } else if (take({0x0f,0xb7,0x00}) || take({0x0f,0xb7,0x09})) {
                if (!key(code[pc-1]==0 ? a : c,2)) return 0;
            } else if (take({0x3b,0x44,0x24})) {
                Value b{};
                if (!spill(b,false,false) || !compare(b,relation)) return 0;
            } else if (take({0x39,0xc8}) || take({0x3b,0xc1})) {
                if (!compare(c,relation)) return 0;
            } else if (take({0xb8,0xff,0xff,0xff,0xff})) {
                a = minus_one;
            } else if (take({0xe9})) {
                if (!forward()) return 0;
            } else if (take({0x24,0x01})) {
                if (a != bit) return 0;
            } else if (take({0x0f,0xb6,0xc0})) {
                if (a != bit) return 0;
                a = relation > 0 ? one : zero;
            } else return 0;
        }
        return 0;
    }
    explicit IntegerComparator(std::span<const uint8_t> body) : code(body) {}
public:
    static constexpr size_t max_bytes = 128;
    static size_t unsigned_key(std::span<const uint8_t> body) {
        if (body.size() > max_bytes) return 0;
        if (body.size() >= ascending_u32_key.size() && std::ranges::equal(body.first(ascending_u32_key.size()), ascending_u32_key)) return 4;
        const auto width = IntegerComparator(body).prove(-1);
        return width && IntegerComparator(body).prove(0)==width &&
               IntegerComparator(body).prove(1)==width ? width : 0;
    }
};
} // namespace ps5::services
