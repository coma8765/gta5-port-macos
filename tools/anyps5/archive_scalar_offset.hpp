#pragma once
#include "gpu/scalar_views.hpp"
#include <algorithm>
#include <cstring>
#include <vector>

namespace archive_graphics {
// A small postfix expression over uniform DWORDs. Loads refer to the exact
// earlier request, never a mutable register or a Metal buffer slot.
struct ScalarOffset {
    enum Op { literal, user, loaded, add, sub, mul, bit_and, bit_or, shl, shr,
              equal, unequal, select, extract_lo, extract_hi };
    struct Term {
        Op op;
        unsigned value{}, word{};
        bool operator==(const Term&) const = default;
    };
    std::vector<Term> terms;
    bool operator==(const ScalarOffset&) const = default;
    explicit operator bool() const { return !terms.empty(); }

    static ScalarOffset combine(Op op, ScalarOffset x, const ScalarOffset& y) {
        // Bound expansion when an instruction uses the same result twice.
        if (!x || !y || x.terms.size()+y.terms.size() >= 128) return {};
        x.terms.insert(x.terms.end(),y.terms.begin(),y.terms.end());
        x.terms.push_back({op});
        return x;
    }

    static ScalarOffset three(Op op, ScalarOffset x, const ScalarOffset& y, const ScalarOffset& z) {
        if (!x || !y || !z || x.terms.size()+y.terms.size()+z.terms.size() >= 128) return {};
        x.terms.insert(x.terms.end(),y.terms.begin(),y.terms.end());
        x.terms.insert(x.terms.end(),z.terms.begin(),z.terms.end());
        x.terms.push_back({op});
        return x;
    }

    unsigned resolve(std::span<const uint32_t> users,
                     std::span<const std::span<const uint8_t>> reads) const {
        using namespace ps5::gpu;
        std::vector<Word> stack;
        for (auto [op,value,word] : terms) {
            if (op == literal) stack.push_back(value);
            else if (op == user) {
                if (value >= users.size()) throw Error{"missing_scalar_offset",value};
                stack.push_back(users[value]);
            } else if (op == loaded) {
                if (value >= reads.size() || word >= reads[value].size()/4)
                    throw Error{"invalid_scalar_offset_source",value};
                std::memcpy(&stack.emplace_back(),reads[value].data()+word*4,4);
            } else if (op == select || op == extract_lo || op == extract_hi) {
                if (stack.size() < 3) throw Error{"invalid_scalar_offset",value};
                const auto z = stack.back();
                stack.pop_back();
                const auto y = stack.back();
                stack.pop_back();
                auto& x = stack.back();
                if (op == select) x = x ? y : z;
                else {
                    const unsigned first = z & 63u, width = std::min((z >> 16) & 127u,64u-first);
                    const uint64_t bits = (uint64_t(y) << 32 | x) >> first;
                    const uint64_t field = width == 64 ? bits : bits & ((uint64_t(1) << width)-1u);
                    x = uint32_t(field >> (op == extract_hi ? 32 : 0));
                }
            } else {
                if (stack.size() < 2) throw Error{"invalid_scalar_offset",value};
                const auto y = stack.back();
                stack.pop_back();
                auto& x = stack.back();
                // SALU operations produce 32-bit words. Address addition
                // below is separate and must never wrap.
                switch (op) {
                case equal: x = x == y; break;
                case unequal: x = x != y; break;
                case add: x += y; break;
                case sub: x -= y; break;
                case mul: x *= y; break;
                case bit_and: x &= y; break;
                case bit_or: x |= y; break;
                case shl: x <<= y & 31; break;
                case shr: x >>= y & 31; break;
                default: throw Error{"invalid_scalar_offset",value};
                }
            }
        }
        if (stack.size() != 1) throw Error{"invalid_scalar_offset",0};
        return stack.front();
    }
};
}
