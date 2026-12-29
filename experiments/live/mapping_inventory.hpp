#pragma once

#include "scoped_layout.hpp"

#include <algorithm>
#include <ostream>
#include <vector>

namespace ps5::runtime::live_profile::mapping_inventory {

struct Span {
    uint64_t start, end;
    const char* reservation;
    size_t module{}, segment{};

    // Only fixed labels and plan indices enter the public report.
    void print(std::ostream& out) const {
        if (reservation) out << R"({"reservation":")" << reservation << R"("})";
        else out << R"({"module":)" << module << R"(,"segment":)" << segment << '}';
    }
};

inline std::vector<Span> segments(const loader::Plan& plan) {
    std::vector<Span> spans;
    constexpr uint64_t limit = 1ull << 47;
    for (size_t i = 0; i < plan.modules.size(); ++i) {
        const auto& image = plan.modules[i];
        uint64_t tail = 0;
        for (size_t j = 0; j < image.module.segments.size(); ++j) {
            const auto& s = image.module.segments[j];
            if (!s.memsz) continue;
            if (image.bias >= limit || s.vaddr >= limit - image.bias ||
                s.memsz > limit - image.bias - s.vaddr)
                throw std::runtime_error("address_limit");
            spans.push_back({image.bias + s.vaddr, scoped_detail::segment_end(image, s, tail), nullptr, i, j});
        }
    }
    return spans;
}

// Count every intersecting pair, including nested intervals. Bound the size
// of the JSON independently of the number of images or conflicts.
inline size_t layout(std::ostream& out, std::vector<Span> spans, StartupHeap heap,
                     uint64_t tls_pages, bool locale, bool defaults) {
    auto reserve = [&](uint64_t start, uint64_t end, const char* name) {
        spans.push_back({start, end, name});
    };
    scoped_detail::reserve_runtime(heap, tls_pages, locale, reserve);
    if (defaults) scoped_detail::reserve_defaults(reserve);
    std::ranges::stable_sort(spans, {}, &Span::start);
    out << R"({"secondary_heap_bytes":)" << secondary_bytes(heap) << R"(,"conflicts":[)";
    constexpr size_t max_details = 64;
    size_t count = 0;
    for (size_t i = 0; i < spans.size(); ++i) {
        const auto& a = spans[i];
        for (size_t j = i + 1; j < spans.size() && spans[j].start < a.end; ++j) {
            const auto& b = spans[j];
            if (++count > max_details) continue;
            if (count != 1) out << ',';
            out << R"({"left":)";
            a.print(out);
            out << R"(,"right":)";
            b.print(out);
            out << R"(,"overlap_bytes":)" << std::min(a.end, b.end) - b.start << '}';
        }
    }
    out << R"(],"conflict_count":)" << count
        << R"(,"truncated":)" << (count > max_details ? "true" : "false") << '}';
    return count;
}

inline size_t report(std::ostream& out, const loader::Plan& plan) {
    const auto spans = segments(plan);
    const auto tls = native_tls_layout(plan.modules, scoped_fs);
    const bool locale = scoped_detail::needs_locale(plan);
    const bool defaults = std::ranges::any_of(plan.bindings, [](const auto& b) {
        return b.selected && b.selected->source == loader::ProviderSource::runtime &&
               b.selected->identity.kind == loader::SymbolKind::function &&
               std::ranges::count(scoped_detail::defaults_traps, b.value);
    });
    out << R"({"module_count":)" << plan.modules.size() << R"(,"segment_count":)" << spans.size()
        << R"(,"default":)";
    const auto conflicts = layout(out, spans, StartupHeap::extended, tls.pages, locale, defaults);
    out << R"(,"extended_mappings":)";
    layout(out, spans, StartupHeap::expanded, tls.pages, locale, defaults);
    out << '}';
    return conflicts;
}
}
