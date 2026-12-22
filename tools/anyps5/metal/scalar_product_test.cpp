#include "scalar_product.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <random>
#include <stdexcept>

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("guarded binary32 product regression");
}

void test_matching() {
    const std::string emitted = R"(
template<typename T>
static inline T spvFMul(T l, T r)
{
#pragma clang fp contract(off)
    return fma(l, r, T(0));
}
struct Output {};
for (;;)
{
    uint _5 = as_type<uint>(spvFMul(spvFMul(_1, 18446744073709551616.0), _2)) & 2147483647u;
    uint _6 = (_3 ^ _4) & 2147483648u;
    uint _7 = as_type<uint>((_5 == 545259520u) ? as_type<float>(_6 | 8388608u) : (((_5 - 1u) < 545259519u) ? as_type<float>(_6) : spvFMul(_1, _2)));
    consume(_5, _6, _7);
}
)";
    auto optimized = bridge::simplify_loop_products(emitted);
    check(optimized.find("uint _7 = spvGuardedProduct(_1, _2, _6);") != std::string::npos);
    check(optimized.find("uint _5 = as_type<uint>") != std::string::npos);
    check(optimized.find(bridge::guarded_product_msl) < optimized.find("struct Output"));
    check(bridge::simplify_loop_products(optimized) == optimized);
    for (std::string pattern : {"for (;;)", "fma(l, r", "545259519u", "_5 - 1u",
                                "_6 | 8388608u", "_1, _2", "_2)) &"}) {
        auto modified = emitted;
        modified.at(modified.find(pattern)) = 'X';
        check(bridge::simplify_loop_products(modified) == modified);
    }
}

void test_product(uint32_t a, uint32_t b) {
    const auto x = std::bit_cast<float>(a), y = std::bit_cast<float>(b);
    const auto sign = (a ^ b) & 0x80000000u;
    const auto raw = std::bit_cast<uint32_t>(std::fma(x, y, 0.f));
    const auto scaled = std::bit_cast<uint32_t>(std::fma(std::fma(x, 0x1p64f, 0.f), y, 0.f)) & 0x7fffffffu;
    const auto original = scaled == 545259520u ? (sign | 8388608u)
                        : (scaled - 1u < 545259519u ? sign : raw);
    if ((raw & 0x7fffffffu) > 8388608u) check(original == raw);
}
}

int main() {
    test_matching();
    constexpr uint32_t edges[] = {0, 1, 0x007fffff, 0x00800000, 0x00800001,
                                  0x3f7fffff, 0x3f800000, 0x3f800001,
                                  0x7f7fffff, 0x7f800000, 0x7fc00001};
    for (auto a : edges) for (auto b : edges)
        for (auto sign : {0u, 0x80000000u}) test_product(a ^ sign, b);
    std::mt19937 rng(93);
    for (int i = 0; i < 100000; ++i) {
        const auto a = rng();
        test_product(a, rng());
    }
}
