#pragma once

#include "runtime/native_unwind.hpp"

namespace ps5::runtime {
// Private, deterministic input to arm_static.discover. Only inspect_main's
// checked snapshot is used. A proposal never resolves a runtime binding.
inline std::string native_seeds(const NativeText& text) {
    const auto& rx = text.single_range();
    const auto& module = text.image.module;
    const auto bias = text.image.bias;
    const auto start = rx.base - bias;
    std::set<std::pair<uint64_t, std::string_view>> seeds;
    auto add = [&](uint64_t pc, std::string_view source) {
        if (seeds.size() <= 500000 && pc >= rx.base && pc - rx.base < rx.bytes.size())
            seeds.emplace(pc - rx.base, source);
    };
    if (module.init) add(bias + *module.init, "init");
    if (!module.versioned && !module.ambiguous_symbols) {
        for (const auto& s : module.symbols) {
            // Defined STT_FUNC only. Even a zero-size symbol needs a
            // file-backed first byte. Check before adding the load bias.
            if ((s.info & 15) != 2 || (s.info >> 4) > 2 || !s.section || s.section >= 0xff00 ||
                s.value < start || s.value - start >= rx.bytes.size() ||
                s.size > rx.bytes.size() - (s.value - start)) continue;
            add(bias + s.value, "symbol");
        }
    }
    // Only ordinary R_X86_64_RELATIVE is independent of provider selection.
    // Compact tables omit these entries from relocations and reject PLT relatives.
    if (module.compact_relative) {
        for (const auto& r : module.relative) add(r.value(bias), "relative");
    } else {
        for (const auto& r : module.relocations)
            if (!r.plt && r.type == 8)
                add(loader::Relative{r.vaddr, r.addend}.value(bias), "relative");
    }
    const auto unwind = unwind_starts(text, add);
    std::string out = module.module_kind + " " + std::string(unwind) + "\n";
    // Match the shared proposal limit. Never select a partial oversized batch.
    if (seeds.size() > 500000) return out + "overflow\n";
    for (const auto& [offset, source] : seeds)
        out += std::to_string(offset) + " " + std::string(source) + "\n";
    return out;
}
}
