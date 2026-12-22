#pragma once
#include <regex>
#include <string>
#include <string_view>

namespace bridge {
// The guest converter tests abs((x * 2^64) * y) against 2^-62 to
// distinguish underflow from rounding to the smallest binary32 normal.
// If abs(x*y) > 2^-126, scaling the first factor by a power of two
// either scales the rounded product exactly or overflows. Neither can
// select an underflow arm. Keep the original correction at the boundary,
// including the zero, signed-zero and smaller-than-normal cases. NaN and
// infinity also cannot yield a tiny scaled product. Leave the subsequent
// guest NaN payload selection in the caller unchanged.
inline constexpr char guarded_product_msl[] = R"(
static inline uint spvGuardedProduct(float x, float y, uint sign)
{
    uint p = as_type<uint>(spvFMul(x, y));
    if ((p & 2147483647u) > 8388608u)
        return p;
    uint scaled = as_type<uint>(spvFMul(spvFMul(x, 18446744073709551616.0), y)) & 2147483647u;
    return scaled == 545259520u ? (sign | 8388608u) : ((scaled - 1u) < 545259519u ? sign : p);
}

)";

// Only the pinned emitter's contiguous three-statement idiom. Backreferences
// prove the same operands, test and sign are used on both paths. Keep the
// original scaled definition for any other uses (dead code otherwise).
inline std::string simplify_loop_products(std::string source) {
    using namespace std;
    const auto start = source.find("for (;;)");
    const auto insert = source.find("\nstruct ");
    const auto mul = source.find(" T spvFMul(T l, T r)\n{\n#pragma clang fp contract(off)\n"
                                 "    return fma(l, r, T(0));\n}");
    if (start == string::npos || insert == string::npos || mul >= insert || insert >= start ||
        source.find("spvGuardedProduct") != string::npos) return source;
    static const regex product(
        R"(uint (_[0-9]+) = as_type<uint>\(spvFMul\(spvFMul\((_[0-9]+), 18446744073709551616\.0\), (_[0-9]+)\)\) & 2147483647u;\n)"
        R"( +uint (_[0-9]+) = \(_[0-9]+ \^ _[0-9]+\) & 2147483648u;\n +uint _[0-9]+ = )"
        R"((as_type<uint>\(\(\1 == 545259520u\) \? as_type<float>\(\4 \| 8388608u\) : )"
        R"(\(\(\(\1 - 1u\) < 545259519u\) \? as_type<float>\(\4\) : spvFMul\(\2, \3\)\)\);))");
    string out;
    size_t copied = 0;
    constexpr string_view prefix = " = as_type<uint>(spvFMul(spvFMul(";
    for (size_t pos = start; (pos = source.find(prefix, pos)) != string::npos; pos += prefix.size()) {
        const auto begin = source.rfind("uint _", pos);
        if (begin == string::npos || pos - begin > 16) continue;
        smatch match;
        if (!regex_search(source.cbegin() + begin, source.cend(), match, product,
                          regex_constants::match_continuous)) continue;
        const auto rhs = begin + match.position(5);
        out.append(source, copied, rhs - copied);
        out += "spvGuardedProduct(" + match[2].str() + ", " + match[3].str() + ", " + match[4].str() + ");";
        copied = begin + match.length();
    }
    if (!copied) return source;
    out.append(source, copied);
    out.insert(insert, guarded_product_msl);
    return out;
}
}
