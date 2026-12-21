#pragma once
#include <string>
#include <string_view>

namespace bridge {
// SPIRV-Cross emits optnone templates for NoContraction before MSL 3.2.
// Keep their bodies (including explicit FMAs) and prohibit contraction
// locally. Never change the math mode of the caller or unrelated helpers.
inline std::string inline_precise_arithmetic(std::string source) {
    constexpr std::string_view attr = "[[clang::optnone]]";
    constexpr std::string_view names[] = {
        "spvFAdd", "spvFSub", "spvFMul", "spvFMulVectorMatrix",
        "spvFMulMatrixVector", "spvFMulMatrixMatrix"
    };
    for (size_t pos = 0; (pos = source.find(attr, pos)) != std::string::npos; pos += attr.size()) {
        if (pos && source[pos - 1] != '\n') continue;
        const auto end = source.find('\n', pos);
        if (end == std::string::npos || source.compare(end, 3, "\n{\n")) continue;
        const std::string_view line(source.data() + pos, end - pos);
        const auto args = line.find('(');
        if (args == line.npos || !line.ends_with(')')) continue;
        const auto space = line.rfind(' ', args);
        if (space == line.npos) continue;
        const auto name = line.substr(space + 1, args - space - 1);
        for (auto target : names) {
            if (target != name) continue;
            source.insert(end + 3, "#pragma clang fp contract(off)\n");
            source.replace(pos, attr.size(), "static inline __attribute__((always_inline))");
            break;
        }
    }
    return source;
}
}
