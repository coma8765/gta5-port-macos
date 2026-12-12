// This comparison is deliberately outside module discovery. A backup is never
// considered by the runtime, even when every loadable byte agrees.
#include "ps5/content.hpp"
#include "ps5/loader.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    auto tree = ps5::content::open_tree(argv[1]);
    auto file = [&](std::string_view path) {
        auto item = tree->stat(path);
        if (!item || item->directory) throw std::runtime_error("missing_comparison_input");
        return tree->read(path, 0, item->size);
    };
    auto canonical = file(ps5::content::describe(*tree).entry);
    auto backup = file("eboot.bin.bak_20260710_185300");
    auto actual = ps5::loader::inspect(canonical);
    auto reference = ps5::loader::inspect(backup);
    if (actual.segments.size() != 5 || reference.segments.size() != 5 ||
        actual.module_kind != "self" || reference.module_kind != "elf") return 1;
    for (size_t i = 0; i < actual.segments.size(); ++i) {
        auto a = actual.segments[i], b = reference.segments[i];
        if (a.offset == b.offset || a.vaddr != b.vaddr || a.filesz != b.filesz ||
            !std::equal(canonical.begin() + a.offset, canonical.begin() + a.offset + a.filesz,
                        backup.begin() + b.offset))
            throw std::runtime_error("segment_backing_mismatch");
    }
    // Check the diagnostic correlation independently of the linker's
    // selected scope. A matching prefix is never a complete symbol match.
    auto candidate = ps5::loader::inspect(file("sce_module/libc.prx"), false);
    unsigned partial = 0, absent = 0;
    for (const auto& r : actual.relocations) {
        if (r.type != 1 && r.type != 6) continue;
        const auto& name = actual.symbols.at(r.symbol).name;
        unsigned matches = 0;
        for (const auto& symbol : candidate.symbols) {
            if (!symbol.section) continue;
            if (symbol.name == name) throw std::runtime_error("unexpected_full_match");
            if (symbol.name.starts_with(name.substr(0, 11))) ++matches;
        }
        if (matches == 1 && name.ends_with("#D#E")) ++partial;
        if (!matches && name.ends_with("#C#D")) ++absent;
    }
    if (partial != 4 || absent != 1) throw std::runtime_error("candidate_correlation_changed");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
