#include "precise_arithmetic.hpp"
#include <stdexcept>

int main() {
    const std::string untouched =
        "[[clang::optnone]] T spvFAddOther(T l, T r)\n{\n    return l;\n}\n"
        "[[clang::optnone]] F spvQuantizeToF16(F fval)\n{\n    return fval;\n}\n"
        "[[clang::optnone]] T spvFMul(T, T);\n";
    std::string input = untouched, expected = untouched;
    for (const std::string name : {"spvFAdd", "spvFSub", "spvFMul", "spvFMulVectorMatrix",
                                   "spvFMulMatrixVector", "spvFMulMatrixMatrix"}) {
        const std::string signature = " T " + name + "(T l, T r)\n{\n";
        const std::string body = "    return fma(l, r, T(0));\n}\n";
        input += "[[clang::optnone]]" + signature + body;
        expected += "static inline __attribute__((always_inline))" + signature +
                    "#pragma clang fp contract(off)\n" + body;
    }
    const auto result = bridge::inline_precise_arithmetic(input);
    if (result != expected || bridge::inline_precise_arithmetic(result) != result)
        throw std::runtime_error("unexpected helper rewrite or changed arithmetic");
}
