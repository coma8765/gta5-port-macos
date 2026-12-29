#pragma once

#include "runtime/native_unwind.hpp"

namespace ps5::runtime {
// Match arm_static.MAX_METADATA_PROPOSALS and retain the source packing threshold.
inline constexpr size_t native_seed_limit = 1'000'000;
inline constexpr size_t separate_source_limit = 500'000;

// Private, deterministic input to arm_static.discover. Only inspect_main's
// checked snapshot is used. A proposal never resolves a runtime binding.
inline std::string native_seeds(const NativeText& text) {
    const auto& rx = text.single_range();
    const auto& module = text.image.module;
    const auto bias = text.image.bias;
    const auto start = rx.base - bias;
    enum Source { init, relative, symbol, frame };
    constexpr std::string_view names[] = {"init", "relative", "symbol", "unwind"};
    struct Seed { uint8_t mask{}; uint32_t length{}; };
    std::map<uint64_t, Seed> seeds;
    size_t proposals = 0;
    auto add = [&](uint64_t pc, Source source, uint32_t length = 0) {
        if (seeds.size() > native_seed_limit || pc < rx.base || pc - rx.base >= rx.bytes.size()) return;
        auto& seed = seeds[pc - rx.base];
        const auto bit = 1u << source;
        if (!(seed.mask & bit)) ++proposals;
        seed.mask |= bit;
        if (source == frame) seed.length = length;
    };
    if (module.init) add(bias + *module.init, init);
    if (!module.versioned && !module.ambiguous_symbols) {
        for (const auto& s : module.symbols) {
            // Defined STT_FUNC only. Even a zero-size symbol needs a
            // file-backed first byte. Check before adding the load bias.
            if ((s.info & 15) != 2 || (s.info >> 4) > 2 || !s.section || s.section >= 0xff00 ||
                s.value < start || s.value - start >= rx.bytes.size() ||
                s.size > rx.bytes.size() - (s.value - start)) continue;
            add(bias + s.value, symbol);
        }
    }
    // Only ordinary R_X86_64_RELATIVE is independent of provider selection.
    // Compact tables omit these entries from relocations and reject PLT relatives.
    if (module.compact_relative) {
        for (const auto& r : module.relative) add(r.value(bias), relative);
    } else {
        for (const auto& r : module.relocations)
            if (!r.plt && r.type == 8)
                add(loader::Relative{r.vaddr, r.addend}.value(bias), relative);
    }
    const auto unwind = unwind_starts(text, [&](uint64_t pc, uint32_t length) { add(pc, frame, length); });
    std::string out = module.module_kind + " " + std::string(unwind) + "\n";
    if (seeds.size() > native_seed_limit) return out + "overflow\n";
    // Discovery counts rows. Keep the existing source labels when they fit,
    // otherwise emit one sorted, lossless source combination per start.
    for (const auto& [offset, seed] : seeds) {
        const auto prefix = std::to_string(offset) + " ";
        out += prefix;
        bool first = true;
        for (size_t i = 0; i < std::size(names); ++i) {
            if (!(seed.mask & (1u << i))) continue;
            if (!first) out += proposals > separate_source_limit ? "+" : "\n" + prefix;
            out += names[i];
            if (i == frame && seed.length) out += " " + std::to_string(seed.length);
            first = false;
        }
        out += '\n';
    }
    return out;
}
}
