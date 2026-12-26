#pragma once

#include "indexed_fills.hpp"
#include "gpu/indexed_grid_proof.hpp"

namespace ps5::gpu {
// Called only for a successfully committed, freshly reduced single root.
// As with AnyPS5 DepthSurface.cpp fillNoteAfter / HtileFillCovers, retain
// a covering write, never merely an observation of zero backing. The
// consumer must still prove currency, DB layout and the zero clear value.
inline std::optional<BufferRange> indexed_htile_fill(const SubmissionCapture& capture,
        const IndexedQueue& queue, std::span<const Resource> committed,
        std::span<const IndexedGridProof> proofs) try {
    if (proofs.empty() || !capture.commands.address || queue.skipped_context_pairs) return {};
    const GridStep *fill = nullptr, *trailing = nullptr;
    size_t ordinal = 0, candidate = 0;
    for (const auto& step : queue.steps) {
        if (const auto* grid = std::get_if<GridStep>(&step)) {
            if (ordinal >= proofs.size()) return {};
            const auto& proof = proofs[ordinal];
            if (proof.segment != capture.commands.address || proof.offset != grid->offset ||
                (ordinal && proofs[ordinal-1].offset >= proof.offset)) return {};
            if (!proof.image && proof.images.empty()) {
                fill = grid;
                candidate = ordinal;
                trailing = nullptr;
            } else if (fill) {
                trailing = grid;
            }
            ++ordinal;
        } else if (std::holds_alternative<IndexedDrawStep>(step)) {
            fill = trailing = nullptr;
        }
    }
    if (!fill || ordinal != proofs.size() || ordinal-candidate > 2) return {};
    const auto& proof = proofs[candidate];
    if (proof.accesses.size() != 2) return {};
    // The verified scalar kernel consumes s[4:7] and writes s[0:3].
    // Match the original, pre-normalization V#s from the authenticated ABI.
    const auto& read = proof.accesses[0];
    const auto& write = proof.accesses[1];
    if (!read.read || read.written || write.read || !write.written || write.specialized) return {};
    for (Word i = 0; i < 4; ++i)
        if (register_value(fill->registers,0x2e40+i) != write.descriptor[i] ||
            register_value(fill->registers,0x2e44+i) != read.descriptor[i]) return {};

    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const auto producer = indexed_fills_detail::resolve(capture,*fill,memory,false);
    const auto range = producer.output;
    auto zero = [](auto&& bytes) { return std::ranges::all_of(bytes,[](uint8_t b){return !b;}); };
    if (range.address % 32768 || range.bytes % 32768 || !zero(producer.value)) return {};
    auto overlaps = [](BufferRange a, BufferRange b) {
        return a.address < b.address ? b.address-a.address < a.bytes : a.address-b.address < b.bytes;
    };
    // Committed writes are coalesced by output identity. A later image
    // write must be independently disjoint even if its bytes are all zero.
    if (trailing) {
        const auto& next = proofs[candidate+1];
        if (!next.image || !next.images.empty() ||
            std::ranges::any_of(next.accesses,[](const auto& a){return a.written;})) return {};
        const auto buffers = resolve_indexed_compute_buffers(capture,*trailing,memory,next.accesses);
        const auto image = resolve_indexed_compute_image(capture,*trailing,memory,buffers,*next.image);
        const auto it = std::ranges::find(committed,image.range.address,&Resource::address);
        if (image.texel_bytes != 1 || image.volume || image.keys.bytes ||
            overlaps(range,image.range) || it == committed.end() ||
            it->bytes.size() != image.range.bytes) return {};
    }
    const auto& program = producer.program;
    auto conflicts = [&](BufferRange target) {
        return overlaps(target,producer.constants) ||
               overlaps(target,{program.header_address,program.header.size()}) ||
               overlaps(target,{program.code_address,program.code.size()});
    };
    bool found = false;
    for (const auto& r : committed) {
        const BufferRange target{r.address,r.bytes.size()};
        if (conflicts(target)) return {};
        if (!overlaps(target,range)) continue;
        if (found || r.address != range.address || target.bytes != range.bytes || !zero(r.bytes)) return {};
        found = true;
    }
    for (const auto& step : queue.steps) {
        const auto* sync = std::get_if<SyncStep>(&step);
        if (!sync || (sync->kind != SyncStep::release && sync->kind != SyncStep::dma)) continue;
        const BufferRange target{sync->address,sync->kind == SyncStep::release ? 8u : 4u};
        if (conflicts(target) || overlaps(target,range)) return {};
    }
    return found ? std::optional{range} : std::nullopt;
} catch (const Error&) {
    return {};
}
}
