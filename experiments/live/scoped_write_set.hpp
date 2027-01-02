#pragma once
#include "scoped_vertex_matrix.hpp"
#include "scoped_capture.hpp"
#include "scoped_sync_decode.hpp"
#include "gpu/tiled.hpp"
#include "scoped_resources.hpp"
#include "runtime/agc_submit.hpp"
#include "runtime/agc_submission.hpp"

#include "cpu/zero_snapshot.hpp"
#include "gpu/dcc_sample.hpp"
#include "gpu/submission.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

namespace ps5::runtime::live_profile {

struct ScopedDccCopy;

// One paused submission, one publication attempt. CPU copies only. No guest
// code may run between decoding, snapshot collection and publication.
class ScopedWriteSet {
    struct Write {
        uint64_t address;
        size_t offset, size;
        bool owned{}; // offset indexes surfaces instead of the packed byte arrays
    };
    struct Surface {
        std::unique_ptr<uint8_t[]> original;
        std::vector<uint8_t> pending;
    };
    cpu::Engine& engine;
    const services::ScopedMap& mappings;
    const uint64_t mapping_generation;
    const services::ScopedVm* reservations;
    const services::ScopedVm* chain_vm{};
    std::vector<gpu::BufferRange> wave_buffers;
    const services::ScopedMap* deferred_owners{};
    uint64_t submit_descriptor{};
    gpu::WordBuffer commands;
    std::vector<gpu::WordBuffer> parents;
    std::vector<gpu::BufferRange> immutable;
    std::span<const SyncStep> dispatch_effects;
    // The inventory owns the bytes. Sort only views, since PS5S can skip
    // a large range and still include a later, smaller one.
    struct IndexedInputs {
        const IndexedLiveInventory& inventory;
        resource_detail::ShaderOwner owned;
        std::vector<gpu::Snapshot> ranges;

        IndexedInputs(const IndexedLiveInventory& inputs, resource_detail::ShaderOwner owner)
            : inventory(inputs), owned(std::move(owner)),
              ranges(inputs.memory().begin(),inputs.memory().end()) {
            std::ranges::sort(ranges,{},&gpu::Snapshot::address);
        }
    };
    std::unique_ptr<IndexedInputs> indexed;
    std::unique_ptr<IndexedArrayInputs> arrays;
    struct Rg16Sample {
        gpu::TiledSurface surface;
        std::vector<uint8_t> initial;
        std::optional<size_t> output;
    };
    std::map<uint64_t,Rg16Sample> rg16_samples;
    std::map<std::pair<size_t,gpu::Word>,gpu::TiledSurface> rg16_uses;
    size_t rg16_bytes{};
    std::vector<Write> writes;
    struct DccTransfer {
        size_t color, keys, mip_offset, mip_bytes, slice_bytes;
    };
    // Entry indices refer exclusively to a validated pair of dense copy
    // outputs. A same-size ordinary store never grants update authority.
    std::map<uint64_t,DccTransfer> dcc_transfers;
    friend void stage_dcc_copy(ScopedWriteSet&,const services::ScopedMap&,
                               const ScopedDccCopy&,size_t&,size_t);
    // One verified dispatch, one contiguous pending image, possibly several
    // independently checked snapshot and rollback entries.
    struct ComputeImage {
        gpu::BufferRange range;
        size_t first, end;
        bool replaced{};
        // Only a checked R64KB_X BGRA8 dispatch may bind a tiled target.
        std::optional<gpu::TiledSurface> tiled;
        uint32_t rg16_width{};
        bool rendered{};
    };
    std::vector<ComputeImage> compute_images;
    // A split store is still one logical image for forwarding. Keep DCC
    // reservations separate: they must never authorize a standard copy.
    struct SplitCopy { gpu::BufferRange slice; size_t pending_offset; };
    std::vector<SplitCopy> split_copies;
    std::vector<SplitCopy> wave_stores;
    // One R32 store per 256-byte block. Dense tiles are exclusive, so
    // their contiguous pending bytes cannot be superseded individually.
    struct BlockFill {
        gpu::BufferRange slice;
        size_t pending_offset, first_reservation;
        bool consumed{};
    };
    std::vector<BlockFill> block_fills;
    std::map<uint64_t,size_t> scalar_fills;
    std::vector<gpu::BufferRange> split_views;
    // Read and fill reservations cannot authorize a later split destination.
    std::vector<gpu::BufferRange> split_reservations;
    std::vector<gpu::BufferRange> dcc_reservations;
    std::vector<gpu::DccSampleLayout> split_attachments;
    struct ChainAttachment { size_t offset, bytes; };
    std::map<uint64_t,ChainAttachment> chain_attachments;
    std::vector<gpu::Resource> observed_planes;
    size_t observed_plane_bytes{};
    std::map<uint64_t,std::array<uint8_t,64>> split_matrices;
    std::vector<uint8_t> original, pending;
    std::vector<Surface> surfaces;
    size_t owned_bytes{};
    struct CapturedSurface {
        size_t bytes;
        std::unique_ptr<uint8_t[]> data;
    };
    std::map<uint64_t, CapturedSurface> captured;
    size_t captured_bytes{};

    // Read-only storage shared by forwarded zero images and rollback.
    static std::span<const uint8_t> zero_surface(size_t n) {
        if (n > (64u << 20)) throw std::runtime_error("invalid_scoped_attachment");
        static const auto zeros = std::make_unique<uint8_t[]>(64u << 20);
        return {zeros.get(), n};
    }
    // A null owned snapshot denotes an exact all-zero comparison including
    // padding. Use a small hot prefix for the engine's checked comparisons.
    bool matches_zero(uint64_t address, size_t n) const {
        const auto block = cpu::zero_snapshot();
        while (n) {
            const auto part = block.first(std::min(n, block.size()));
            if (!engine.memory().compare_snapshot(address, part).value_or(false)) return false;
            address += part.size();
            n -= part.size();
        }
        return true;
    }
    bool unchanged(const Write& w) const {
        return w.owned && surfaces[w.offset].pending.empty();
    }
    std::span<const uint8_t> snapshot(const Write& w) const {
        if (w.owned && !surfaces[w.offset].original) return zero_surface(w.size);
        if (w.owned) return {surfaces[w.offset].original.get(), w.size};
        return std::span(original).subspan(w.offset, w.size);
    }
    std::span<const uint8_t> output(const Write& w) const {
        if (w.owned) return surfaces[w.offset].pending;
        return std::span(pending).subspan(w.offset, w.size);
    }
    std::map<uint64_t, size_t> spans;
    std::vector<bool> scratch_nops;
    bool closed{};
    size_t attachment_bytes{}, dense_bytes{};

    static bool overlaps(uint64_t a, size_t n, uint64_t b, size_t m) {
        return n && m && (a >= b ? a - b < m : b - a < n);
    }
    const IndexedCommandChain* chain{};
    size_t command_bytes() const {
        return (chain ? chain->root() : commands).words.size() * sizeof(uint32_t);
    }
    bool command_alias(uint64_t address,size_t bytes) const {
        return chain ? chain->overlaps(address,bytes) : overlaps(address,bytes,commands.address,command_bytes());
    }

    void check_dispatch_labels(uint64_t address, size_t n) const {
        for (const auto& step : dispatch_effects)
            if (step.kind == SyncStep::release &&
                overlaps(address,n,step.address,step.mask == UINT32_MAX ? 4 : 8))
                throw std::runtime_error("scoped_write_input_alias");
    }

    void check_input_alias(uint64_t address, size_t n) const {
        check_dispatch_labels(address,n);
        for (const auto& [base,image] : rg16_samples)
            if (!image.output && overlaps(address,n,base,image.surface.size))
                throw std::runtime_error("scoped_write_input_alias");
        for (const auto& r : immutable)
            if (overlaps(address,n,r.address,r.bytes))
                throw std::runtime_error("scoped_write_input_alias");
        if (!indexed) return;
        const auto& ranges = indexed->ranges;
        const auto next = std::ranges::lower_bound(ranges,address,{},&gpu::Snapshot::address);
        if ((next != ranges.end() && next->address-address < n) ||
            (next != ranges.begin() && address-std::prev(next)->address < std::prev(next)->data.size()))
            throw std::runtime_error("scoped_write_input_alias");
    }

    // The descriptor is CPU metadata. Reuse the ABI reader so its padding
    // stays unspecified, while all sixteen bytes remain protected from writes.
    void verify_indexed(std::vector<uint8_t>& scratch) const {
        const auto& inventory = indexed->inventory;
        inventory.validate_owners(engine,mappings,*reservations,indexed->owned);
        cpu::Registers args{};
        args.rdi = inventory.descriptor();
        const auto packet = read_submit_dcb(engine,inventory.diagnostic().submit_pc,args);
        if (packet.commands.address != commands.address || packet.commands.bytes != command_bytes())
            throw std::runtime_error("stale_indexed_descriptor");

        // One comparison per distinct backing, independent of draw count.
        // A declined UMA comparison must use the original checked CPU path.
        // The device-only fallback for writable targets cannot authorize reads.
        auto& memory = engine.memory();
        for (const auto& [address,bytes] : indexed->ranges) {
            if (const auto match = memory.compare_snapshot(address,bytes)) {
                if (!*match) throw gpu::Error{"stale_indexed_dependency",0,address,bytes.size(),"resource"};
                continue;
            }
            scratch.resize(std::min<size_t>(bytes.size(),1u<<20));
            for (size_t at = 0; at < bytes.size(); at += scratch.size()) {
                auto part = std::span(scratch).first(std::min(scratch.size(),bytes.size()-at));
                if (memory.read(address+at,part) != cpu::CopyResult::ok ||
                    std::memcmp(part.data(),bytes.data()+at,part.size()))
                    throw gpu::Error{"stale_indexed_dependency",0,address,bytes.size(),"resource"};
            }
        }
    }

    // Ordered forwarding and rollback are keyed by virtual address. Until
    // they can forward across views, reject a second view of the same bytes
    // whenever either access writes. A wave or attachment can take its
    // private output snapshot before append() reserves the final write.
    enum class Access { read, write, load_output };
    std::vector<gpu::BufferRange> alias_loads;
    void check_gpu_alias(uint64_t address, size_t n, Access access) try {
        if (!mappings.has_gpu_aliases()) return;
        if (mapping_generation != mappings.generation())
            throw std::runtime_error("stale_scoped_mapping");
        const auto views = mappings.query_mappings();
        for (const auto& view : views) {
            if (!view.alias_group || !overlaps(address,n,view.address,view.size)) continue;
            const auto offset = address - view.address;
            if (offset >= view.size || n > view.size-offset)
                throw std::runtime_error("scoped_write_physical_alias");
            for (const auto& peer : views) {
                if (!peer.alias_group || peer.physical != view.physical || peer.address == view.address) continue;
                const auto at = peer.address + offset;
                const auto next = spans.lower_bound(at);
                if ((next != spans.end() && next->first-at < n) ||
                    (next != spans.begin() && at-std::prev(next)->first < std::prev(next)->second))
                    throw std::runtime_error("scoped_write_physical_alias");
                for (auto r : alias_loads)
                    if (overlaps(at,n,r.address,r.bytes))
                        throw std::runtime_error("scoped_write_physical_alias");
                if (access == Access::read) check_dispatch_labels(at,n);
                else {
                    if (command_alias(at,n)) throw std::runtime_error("scoped_write_command_alias");
                    check_input_alias(at,n);
                }
            }
            if (access == Access::load_output) alias_loads.push_back({address,n});
            return;
        }
    } catch (...) { discard(); throw; }

    void check_target(uint64_t address, size_t n, Access access = Access::write) {
        if (!address || !n || address > UINT64_MAX - n || !engine.gpu_readable(address, n) ||
            !mappings.gpu_writable(engine, address, n))
            throw std::runtime_error("invalid_scoped_write_target");
        check_gpu_alias(address,n,access);
    }

    void check_compute_part(uint64_t address, size_t n) const {
        const auto view = mappings.direct_view(address,n);
        if (!view) throw std::runtime_error("scoped_dense_missing_owner");
        if (!(view->protection & 0x10)) throw std::runtime_error("scoped_dense_map_read_denied");
        if (!(view->protection & 0x20)) throw std::runtime_error("scoped_dense_map_write_denied");
        if (!engine.gpu_readable(address,n)) throw std::runtime_error("scoped_dense_engine_read_denied");
        if (!engine.gpu_writable(address,n)) throw std::runtime_error("scoped_dense_engine_write_denied");
    }
    void check_compute_image(const ComputeImage& image) const {
        for (size_t i = image.first; i < image.end; ++i)
            check_compute_part(writes[i].address,writes[i].size);
    }

    // Only an explicitly GPU-only, fully owned target may use synchronized
    // device access. Never retry a denied ordinary store as a privileged one.
    bool device_target(uint64_t address, size_t n) const {
        if (!address || !n || address > UINT64_MAX - n) return false;
        return mappings.device_only(address, n) && engine.gpu_readable(address, n) &&
               engine.gpu_writable(address, n);
    }
    bool read_target(uint64_t address, std::span<uint8_t> bytes) {
        check_gpu_alias(address,bytes.size(),Access::read);
        // Indirect scalar reads, images and rollback snapshots are first
        // resolved after the wait. Check their original owner before access.
        if (deferred_owners && !mappings.same_owner(*deferred_owners,address,bytes.size()))
            throw std::runtime_error("stale_scoped_mapping");
        const auto result = engine.memory().read(address, bytes);
        if (result == cpu::CopyResult::ok) return true;
        if (result != cpu::CopyResult::protected_access || !device_target(address, bytes.size())) return false;
        engine.read(address, bytes);
        return true;
    }
    bool write_target(uint64_t address, std::span<const uint8_t> bytes) const {
        const auto result = engine.memory().write(address, bytes);
        if (result == cpu::CopyResult::ok) return true;
        if (result != cpu::CopyResult::protected_access || !device_target(address, bytes.size())) return false;
        engine.write(address, bytes);
        return true;
    }

    // Only a real packet boundary authorizes the fixed scratch NOP. A NOP
    // tag embedded in another packet's payload must not grant write access.
    void check_scratch(size_t offset, uint64_t address) {
        const auto& words = commands.words;
        if (scratch_nops.empty()) {
            scratch_nops.resize(words.size());
            for (size_t i = 0; i < words.size();) {
                const auto h = words[i];
                if (h == 0xffff1000u || h >> 30 == 2) {
                    ++i;
                    continue;
                }
                const size_t count = 2 + ((h >> 16) & 0x3fffu);
                if (h >> 30 != 3 || count > words.size() - i)
                    throw std::runtime_error("invalid_scoped_packet");
                scratch_nops[i] = h == 0xc0081000u;
                i += count;
            }
        }
        if (offset >= words.size() || !scratch_nops[offset])
            throw std::runtime_error("invalid_scoped_scratch_target");
        const auto start = chain ? chain->address(offset,10) : commands.address+offset*4;
        if (address<=start || address%4 || address-start>=40)
            throw std::runtime_error("invalid_scoped_scratch_target");
    }

    void begin() {
        if (closed) throw std::runtime_error("closed_scoped_write_set");
        closed = true; // A failed stage invalidates the entire plan.
    }
    void append(uint64_t address, std::span<const uint8_t> data, bool scratch, bool dense = false,
                std::vector<uint8_t>* transfer = nullptr, std::span<const uint8_t> observed = {}) {
        const auto n = data.size();
        if (n > gpu::max_submission_bytes + attachment_bytes + dense_bytes - bytes())
            throw std::runtime_error("scoped_write_budget");
        check_target(address, n);
        if (!scratch && command_alias(address,n))
            throw std::runtime_error("scoped_write_command_alias");
        check_input_alias(address,n);

        // Identical ranges may be written repeatedly in issue order. All
        // original snapshots are taken before any guest byte changes.
        auto next = spans.lower_bound(address);
        if (next != spans.end() && next->first == address) {
            if (dense || next->second != n) throw std::runtime_error("partial_scoped_write_overlap");
        } else {
            if ((next != spans.end() && next->first - address < n) ||
                (next != spans.begin() && address - std::prev(next)->first < std::prev(next)->second))
                throw std::runtime_error("partial_scoped_write_overlap");
            spans.emplace_hint(next, address, n);
        }
        // The renderer already owns a complete private result. Take it
        // without relocating preceding labels or other multi-MiB images.
        // Always retain an independent guest snapshot, including padding.
        const auto off = transfer ? surfaces.size() : pending.size();
        std::span<uint8_t> before;
        if (transfer) {
            auto it = captured.find(address);
            if (it != captured.end()) {
                if (it->second.bytes != n) throw std::runtime_error("invalid_scoped_attachment");
                surfaces.push_back({std::move(it->second.data), std::move(*transfer)});
                captured_bytes -= n;
                captured.erase(it);
            } else {
                surfaces.push_back({std::make_unique_for_overwrite<uint8_t[]>(n), std::move(*transfer)});
                before = {surfaces.back().original.get(), n};
            }
            owned_bytes += n;
        } else if (!observed.empty()) {
            // The DCC load preceded rendering. Preserve exactly those raw
            // bytes for both stale comparison and rollback, including padding.
            if (observed.size() != n) throw std::runtime_error("invalid_scoped_attachment");
            original.insert(original.end(),observed.begin(),observed.end());
        } else {
            original.resize(off + n);
            before = std::span(original).subspan(off, n);
        }
        if (!before.empty() && !read_target(address, before))
            throw std::runtime_error("unreadable_scoped_write_target");
        if (!transfer) pending.insert(pending.end(), data.begin(), data.end());
        writes.push_back({address, off, n, transfer != nullptr});
        // Dense writes have exclusive ownership. Even an exact later
        // attachment, release or scratch alias must fail before commit.
        if (dense) immutable.push_back({address, n});
        closed = false;
    }

    void bind_commands(const gpu::SubmissionCapture& capture, uint64_t descriptor) {
        gpu::validate_submission(capture);
        if (capture.origin != gpu::Origin::live || !descriptor || descriptor % 8 ||
            descriptor > UINT64_MAX - 16 || !capture.commands.address)
            throw std::runtime_error("invalid_scoped_write_submission");
        commands = capture.commands;
        if (!mappings.gpu_readable(engine, commands.address, command_bytes()) ||
            overlaps(commands.address, command_bytes(), descriptor, 16))
            throw std::runtime_error("invalid_scoped_write_submission");
        submit_descriptor=descriptor;
        immutable.push_back({descriptor, 16});
        for (const auto* w : {&capture.vertex, &capture.fragment})
            if (!w->words.empty()) immutable.push_back({w->address, w->words.size() * sizeof(uint32_t)});
    }

public:
    ScopedWriteSet(cpu::Engine& cpu, const services::ScopedMap& owners,
                   const gpu::SubmissionCapture& capture, uint64_t descriptor,
                   const services::ScopedVm* vm = nullptr, const services::ScopedMap* prior = nullptr)
        : engine(cpu), mappings(owners), mapping_generation(owners.generation()), reservations(vm),
          deferred_owners(prior) {
        bind_commands(capture,descriptor);
        for (const auto& r : capture.resources) immutable.push_back({r.address, r.bytes.size()});
    }

    // Typed buffers and DCC targets on the chain can use the session
    // reservation without authorizing unrelated split copies or fills.
    struct ChainVm { const services::ScopedVm* vm; };
    ScopedWriteSet(cpu::Engine& cpu, const services::ScopedMap& owners,
                   const gpu::SubmissionCapture& capture, uint64_t descriptor, ChainVm scope)
        : ScopedWriteSet(cpu,owners,capture,descriptor) {
        chain_vm = scope.vm;
    }

    // The paused caller retains the inventory and VM through commit. This
    // overload protects the complete inventory, including diagnostic overflow.
    ScopedWriteSet(cpu::Engine& cpu, const services::ScopedMap& owners,
                   const IndexedLiveInventory& inventory, uint64_t descriptor,
                   const services::ScopedVm* vm, resource_detail::ShaderOwner owned)
        : engine(cpu), mappings(owners), mapping_generation(inventory.mapping_generation()), reservations(vm) {
        if (!vm || descriptor != inventory.descriptor())
            throw std::runtime_error("invalid_scoped_write_submission");
        verify_owners();
        chain=inventory.chain();
        bind_commands(inventory.diagnostic(),descriptor);
        if (!chain) validate_agc_submission(engine,inventory.diagnostic(),descriptor);
        indexed = std::make_unique<IndexedInputs>(inventory,std::move(owned));
        std::vector<uint8_t> scratch;
        verify_indexed(scratch);
        verify_owners();
    }
    ScopedWriteSet(cpu::Engine&, const services::ScopedMap&, const IndexedLiveInventory&&,
                   uint64_t, const services::ScopedVm*, resource_detail::ShaderOwner) = delete;
    ScopedWriteSet(const ScopedWriteSet&) = delete;
    ScopedWriteSet& operator=(const ScopedWriteSet&) = delete;

    // Large read-only images are consumed directly from paused shared
    // memory. Protect them before staging any sync or image outputs.
    void protect_image(uint64_t address, size_t bytes) {
        if (closed || !writes.empty() || !bytes || !mappings.gpu_readable(engine, address, bytes) ||
            command_alias(address,bytes))
            throw std::runtime_error("invalid_scoped_image_input");
        check_gpu_alias(address,bytes,Access::read);
        immutable.push_back({address, bytes});
    }

    void pin_array(const IndexedArrayUse& use, std::stop_token stop) try {
        if (closed || !writes.empty()) throw std::runtime_error("invalid_scoped_image_input");
        if (!arrays) arrays=std::make_unique<IndexedArrayInputs>();
        verify_owners();
        arrays->pin(use,stop,[&](uint64_t address,size_t bytes) {
            check_input_alias(address,bytes);
            if (mappings.owns_virtual(address,bytes)) return protect_image(address,bytes);
            if (command_alias(address,bytes) ||
                !split_array_readable(engine,mappings,reservations,address,bytes))
                throw std::runtime_error("invalid_scoped_image_input");
            split_reservations.push_back({address,bytes});
            immutable.push_back({address,bytes});
        },[&](auto a,auto data){return read_target(a,data);});
        verify_owners();
    } catch (...) { discard(); throw; }

    void stream_array(const IndexedArrayUse& use, auto&& upload) try {
        if (!arrays) throw gpu::Error{"unverified_indexed_array",use.draw};
        begin();
        verify_owners();
        arrays->stream(use,[&](auto a,auto data){return read_target(a,data);},upload);
        verify_owners();
        closed=false;
    } catch (...) { discard(); throw; }

    // Only a full, matching R64KB_X output can replace an RG16
    // sample. Before that transition it is protected like any input.
    void pin_rg16(size_t draw, gpu::Word slot, gpu::TiledSurface image) try {
        const auto address=image.address;
        const auto n=image.size;
        validate_feedback_image(image,n);
        verify_owners();
        if (closed || !writes.empty() || slot>24 || slot%4 ||
            !rg16_uses.emplace(std::pair{draw,slot},image).second ||
            !mappings.gpu_readable(engine,address,n) || command_alias(address,n))
            throw gpu::Error{"invalid_indexed_rg16_sample",draw};
        if (auto it=rg16_samples.find(address); it!=rg16_samples.end()) {
            if (it->second.surface!=image) throw gpu::Error{"indexed_rg16_shape_change",draw};
            return;
        }
        check_input_alias(address,n);
        if (n>(8u<<20)-rg16_bytes) throw gpu::Error{"indexed_rg16_sample_budget",draw};
        rg16_bytes+=n;
        Rg16Sample sample{image,std::vector<uint8_t>(n),{}};
        if (!read_target(address,sample.initial))
            throw gpu::Error{"unreadable_indexed_rg16_sample",draw};
        rg16_samples.emplace(address,std::move(sample));
    } catch (...) { discard(); throw; }

    std::vector<uint8_t> read_rg16(size_t draw, gpu::Word slot, gpu::TiledSurface image) try {
        begin();
        verify_owners();
        const auto use=rg16_uses.find({draw,slot});
        if (use==rg16_uses.end() || use->second!=image)
            throw gpu::Error{"unverified_indexed_rg16_sample",draw};
        const auto& sample=rg16_samples.at(image.address);
        const auto bytes=sample.output ? std::span<const uint8_t>(pending).subspan(*sample.output,image.size)
                                       : std::span<const uint8_t>(sample.initial);
        std::vector<uint8_t> result(bytes.begin(),bytes.end());
        rg16_uses.erase(use);
        closed=false;
        return result;
    } catch (...) { discard(); throw; }

    void stage_rg16_transfer(gpu::TiledSurface image, std::span<const uint8_t> data) try {
        begin();
        verify_owners();
        validate_feedback_image(image,data.size());
        check_target(image.address,image.size);
        auto it=rg16_samples.try_emplace(image.address,Rg16Sample{image,{},{}}).first;
        auto& sample=it->second;
        if (sample.surface!=image) throw std::runtime_error("indexed_rg16_shape_change");
        if (sample.output) {
            std::memcpy(pending.data()+*sample.output,data.data(),data.size());
            closed=false;
            return;
        }
        if (image.size>(8u<<20)-dense_bytes) throw std::runtime_error("invalid_scoped_dense_image");
        dense_bytes+=image.size;
        // The immutable write entry takes over the entire protection and
        // the first snapshot. No other alias or partial overlap is relaxed.
        sample.output=pending.size();
        append(image.address,data,false,true,nullptr,sample.initial);
        std::vector<uint8_t>().swap(sample.initial);
    } catch (...) { discard(); throw; }

    // A resolved chain retains the actual address of each command buffer.
    // Revalidate each parent at commit just like the terminal command span.
    void protect_parent(const gpu::WordBuffer& parent) {
        if (parent.words.size() > gpu::max_submission_words)
            throw std::runtime_error("invalid_scoped_chain");
        protect_image(parent.address, parent.words.size() * sizeof(uint32_t));
        parents.push_back(parent);
    }

    // A draw may discover inputs after earlier release labels were staged.
    // Reject dependencies on those writes rather than sampling stale bytes.
    void protect_draw_input(uint64_t address, size_t bytes) {
        check_dispatch_labels(address,bytes);
        if (closed || !bytes || address > UINT64_MAX - bytes ||
            !mappings.gpu_readable(engine, address, bytes) ||
            command_alias(address,bytes))
            throw std::runtime_error("invalid_scoped_draw_input");
        check_gpu_alias(address,bytes,Access::read);
        for (const auto& write : writes)
            if (overlaps(address, bytes, write.address, write.size))
                throw std::runtime_error("scoped_draw_read_after_write");
        immutable.push_back({address, bytes});
    }

    // Only validated whole-tile copies can request a split copy view.
    // Check every mapping intersection of the complete view, including
    // untouched layers. Never infer write permission from coverage alone.
    void check_standard_view(gpu::BufferRange view, size_t offset) {
        const auto [address,n] = view;
        constexpr size_t tile = 65536;
        begin();
        if (!address || !n || address % tile || n % tile || address > UINT64_MAX-n)
            throw std::runtime_error("invalid_scoped_copy_storage");
        if (mappings.owns_virtual(address,n)) {
            closed = false;
            return;
        }
        if (!mappings.covers_virtual(address,n))
            throw gpu::Error{"scoped_copy_unmapped_range",offset,0,n,"target_view"};
        if (!reservations || !reservations->contains(address,n))
            throw gpu::Error{"scoped_copy_split_mapping",offset,0,n,"target_view"};
        for (const auto& m : mappings.query_mappings()) {
            const auto lo = std::max(address,m.address), hi = std::min(address+n,m.address+m.size);
            if (lo >= hi) continue;
            if (lo % tile || hi % tile || (m.protection & 0x30) != 0x30 ||
                !engine.gpu_readable(lo,hi-lo) || !engine.gpu_writable(lo,hi-lo))
                throw gpu::Error{"scoped_copy_invalid_tile_owner",offset,0,n,"target_view"};
        }
        split_views.push_back(view);
        closed = false;
    }

    void stage_standard_slice(uint64_t address, std::span<const uint8_t> data) {
        constexpr size_t tile = 65536;
        if (mappings.owns_virtual(address,data.size())) {
            stage_dense_image(address,data);
            return;
        }
        begin();
        if (data.empty() || data.size() > (4u << 20) || data.size() > (8u << 20) - dense_bytes ||
            address % tile || data.size() % tile ||
            std::ranges::none_of(split_views, [&](auto v) {
                return address >= v.address && data.size() <= v.bytes && address-v.address <= v.bytes-data.size();
            }))
            throw std::runtime_error("invalid_scoped_dense_image");
        const auto start = pending.size();
        for (size_t off = 0; off < data.size(); off += tile) {
            if (off) begin();
            dense_bytes += tile;
            append(address+off,data.subspan(off,tile),false,true);
        }
        // Publish the forwarding record only after every tile succeeded.
        begin();
        split_copies.push_back({{address,data.size()},start});
        closed = false;
    }

private:
    void verify_reservations() const {
        for (auto r : wave_buffers)
            if (!chain_vm || !chain_vm->contains(r.address,r.bytes))
                throw std::runtime_error("stale_scoped_wave_reservation");
        for (const auto& image : compute_images)
            if (image.end - image.first > 1 &&
                (!reservations || !reservations->contains(image.range.address,image.range.bytes)))
                throw std::runtime_error("stale_scoped_dense_reservation");
        for (auto r : split_reservations)
            if (!reservations || !reservations->contains(r.address,r.bytes))
                throw std::runtime_error("stale_scoped_copy_reservation");
        for (auto r : split_views)
            if (!reservations || !reservations->contains(r.address,r.bytes))
                throw std::runtime_error("stale_scoped_copy_reservation");
        const auto* dcc_vm = chain_vm ? chain_vm : reservations;
        for (auto r : dcc_reservations)
            if (!dcc_vm || !dcc_vm->contains(r.address,r.bytes))
                throw std::runtime_error("stale_scoped_dcc_reservation");
    }
    void verify_owners() const {
        if (mapping_generation != mappings.generation())
            throw std::runtime_error("stale_scoped_mapping");
        verify_reservations();
    }
    // Resolve the complete logical plane before looking at any one
    // mapping. A set of independent partial writes is never a producer.
    std::span<const uint8_t> ordered_source(uint64_t address, size_t n, bool checked_dcc = false) const {
        verify_owners();
        for (const auto& image : compute_images) {
            const auto [at,bytes] = image.range;
            if (!overlaps(address,n,at,bytes)) continue;
            if (at != address || bytes != n) throw std::runtime_error("partial_scoped_image_dependency");
            check_compute_image(image);
            return std::span(pending).subspan(writes[image.first].offset,n);
        }
        for (const auto& copy : split_copies) {
            if (!overlaps(address,n,copy.slice.address,copy.slice.bytes)) continue;
            if (address != copy.slice.address || n != copy.slice.bytes)
                throw std::runtime_error("partial_scoped_image_dependency");
            return std::span(pending).subspan(copy.pending_offset,n);
        }
        if (!checked_dcc && !mappings.owns_virtual(address,n))
            throw std::runtime_error("invalid_scoped_image_input");
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
            if (!overlaps(address, n, it->address, it->size)) continue;
            if (address != it->address || n != it->size)
                throw std::runtime_error("partial_scoped_image_dependency");
            return unchanged(*it) ? snapshot(*it) : output(*it);
        }
        return {};
    }

    // Only the checked mip-chain copy may consume these producer views.
    // Never assemble a plane from unrelated writes or guest snapshots.
    void read_dcc_copy_source(uint64_t address, std::span<uint8_t> data, bool keys, size_t offset) {
        const size_t n=data.size();
        verify_owners();
        exclude_agc_descriptor(submit_descriptor,address,n);
        if (closed || !address || !n || address>UINT64_MAX-n || command_alias(address,n) ||
            !mappings.owns_virtual(address,n) || !engine.gpu_readable(address,n))
            throw std::runtime_error("invalid_scoped_image_input");
        if (keys) {
            // A scalar fill can initialize a larger metadata allocation.
            // Only its prefix is used, and only while it is the latest write.
            auto it=scalar_fills.find(address);
            if (it!=scalar_fills.end()) {
                for (size_t i=writes.size();i>it->second;--i) {
                    const auto& w=writes[i-1];
                    if (!overlaps(address,n,w.address,w.size)) continue;
                    if (i-1==it->second && w.size>=n) {
                        std::memcpy(data.data(),output(w).data(),n);
                        return;
                    }
                    break;
                }
            }
        } else {
            for (auto& fill:block_fills)
                if (fill.slice.address==address && fill.slice.bytes==n) {
                    std::memcpy(data.data(),pending.data()+fill.pending_offset,n);
                    fill.consumed=true;
                    return;
                }
        }
        read_ordered_image(address,data,offset);
    }

    struct DccOwners {
        std::vector<gpu::BufferRange> color, keys;
    };
    // Only the two padded planes of a checked single-level DCC layout
    // qualify. A split requires one reservation containing the pair. No
    // access to the space between planes follows from that reservation.
    enum class DccAccess { sample, indexed_target, chain_target };
    DccOwners dcc_owners(const gpu::DccSampleLayout& layout, DccAccess access) {
        const bool target = access != DccAccess::sample;
        const bool rgba8 = access == DccAccess::chain_target;
        verify_owners();
        const auto [color,keys,width,height] = layout;
        const auto expected = rgba8 ? gpu::rgba8_dcc_layout(color.address,keys.address,width,height)
                                    : gpu::rgb10a2_dcc_layout(color.address,keys.address,width,height);
        const auto invalid = target ? "invalid_scoped_write_target" : "invalid_scoped_image_input";
        if (closed || color.bytes != expected.color.bytes || keys.bytes != expected.keys.bytes)
            throw std::runtime_error(invalid);
        auto owners = [&](gpu::BufferRange plane, size_t alignment) {
            const auto [at,n] = plane;
            if (command_alias(at,n))
                throw std::runtime_error(invalid);
            std::vector<gpu::BufferRange> parts;
            for (const auto& m : mappings.query_mappings()) {
                const auto lo = std::max(at,m.address), hi = std::min(at+n,m.address+m.size);
                if (lo >= hi) continue;
                if (lo % alignment || hi % alignment || !(m.protection & 0x10) ||
                    !engine.gpu_readable(lo,hi-lo) ||
                    (target && (!(m.protection & 0x20) || !engine.gpu_writable(lo,hi-lo))))
                    throw std::runtime_error(invalid);
                parts.push_back({lo,hi-lo});
            }
            // Direct mappings can be installed in any order.
            std::ranges::sort(parts,{},&gpu::BufferRange::address);
            auto cursor = at;
            for (auto [address,bytes] : parts) {
                if (cursor != address) throw std::runtime_error(invalid);
                cursor += bytes;
            }
            if (cursor != at+n) throw std::runtime_error(invalid);
            return parts;
        };
        DccOwners result{owners(color,65536),owners(keys,4096)};
        if (result.color.size() > 1 || result.keys.size() > 1) {
            const auto lo = std::min(color.address,keys.address);
            const auto hi = std::max(color.address+color.bytes,keys.address+keys.bytes);
            const auto* vm = rgba8 ? chain_vm : reservations;
            if (!vm || !vm->contains(lo,hi-lo))
                throw std::runtime_error(invalid);
            dcc_reservations.push_back({lo,hi-lo});
        }
        return result;
    }
    std::vector<uint8_t> load_dcc_plane(gpu::BufferRange plane, const std::vector<gpu::BufferRange>& parts) {
        std::vector<uint8_t> data(plane.bytes);
        for (auto [at,n] : parts)
            read_wave_range(at,std::span(data).subspan(at-plane.address,n),true);
        return data;
    }
    void stage_dcc_plane(gpu::BufferRange plane, const std::vector<gpu::BufferRange>& parts,
                         std::span<const uint8_t> before, std::span<const uint8_t> after) {
        for (auto [at,n] : parts) {
            begin();
            const auto offset = at-plane.address;
            append(at,after.subspan(offset,n),false,true,nullptr,before.subspan(offset,n));
        }
    }
public:
    std::vector<uint8_t> read_dcc_sample(const gpu::DccSampleLayout& layout) try {
        const auto [color,keys,width,height] = layout;
        if (color.bytes > (16u<<20) - observed_plane_bytes ||
            keys.bytes > (16u<<20) - observed_plane_bytes - color.bytes)
            throw gpu::Error{"dcc_sample_budget",0,color.address,color.bytes,"resource"};
        observed_plane_bytes += color.bytes + keys.bytes;
        const auto owners = dcc_owners(layout,DccAccess::sample);
        // Never combine the expanded output of a split attachment with
        // unrelated keys (or its published keys with an older color plane).
        for (const auto& prior : split_attachments) {
            const auto intersects = [&](gpu::BufferRange plane) {
                return overlaps(plane.address,plane.bytes,color.address,color.bytes) ||
                       overlaps(plane.address,plane.bytes,keys.address,keys.bytes);
            };
            if ((intersects(prior.color) || intersects(prior.keys)) &&
                (prior.color.address != color.address || prior.keys.address != keys.address ||
                 prior.width != width || prior.height != height))
                throw std::runtime_error("partial_scoped_image_dependency");
        }
        auto load = [&](gpu::BufferRange plane, const auto& parts) {
            const auto [at,n] = plane;
            if (auto source = ordered_source(at,n,true); !source.empty())
                return std::vector<uint8_t>(source.begin(),source.end());
            immutable.push_back(plane);
            std::vector<uint8_t> data(n);
            for (auto [address,bytes] : parts) {
                auto dst = std::span(data).subspan(address-at,bytes);
                if (!read_target(address,dst)) throw std::runtime_error("unreadable_scoped_copy_image");
                observed_planes.push_back({address,{dst.begin(),dst.end()}});
            }
            return data;
        };
        const auto metadata = load(keys,owners.keys);
        auto pixels = load(color,owners.color);
        gpu::materialize_dcc_sample(layout,pixels,metadata);
        return pixels;
    } catch (...) { discard(); throw; }

    // Read and stage both planes as one attachment. The renderer sees
    // only a private expanded color image. No store is visible to a later
    // consumer until all intersections of both planes have succeeded.
    void stage_dcc_attachment(const gpu::DccSampleLayout& layout, auto&& render) try {
        const auto [color,keys,width,height] = layout;
        if (color.bytes > (4u<<20) || keys.bytes > (4u<<20) ||
            color.bytes + keys.bytes > (8u<<20) - dense_bytes)
            throw std::runtime_error("invalid_scoped_dense_image");
        const auto owners = dcc_owners(layout,DccAccess::indexed_target);
        const auto raw = load_dcc_plane(color,owners.color);
        const auto metadata = load_dcc_plane(keys,owners.keys);
        auto initial = raw;
        gpu::materialize_dcc_sample(layout,initial,metadata);
        const auto pixels = render(std::span<const uint8_t>(initial));
        if (pixels.size() != color.bytes) throw std::runtime_error("invalid_scoped_attachment");
        verify_owners();
        if (color.bytes + keys.bytes > (8u<<20) - dense_bytes)
            throw std::runtime_error("invalid_scoped_dense_image");
        dense_bytes += color.bytes + keys.bytes;
        const auto start = pending.size();
        stage_dcc_plane(color,owners.color,raw,pixels);
        stage_dcc_plane(keys,owners.keys,metadata,std::vector<uint8_t>(keys.bytes,0xff));
        if (owners.color.size() > 1) split_copies.push_back({color,start});
        if (owners.keys.size() > 1) split_copies.push_back({keys,start+color.bytes});
        if (owners.color.size() > 1 || owners.keys.size() > 1) split_attachments.push_back(layout);
    } catch (...) { discard(); throw; }

    // Keep the initial raw bytes for stale checks and rollback. Register
    // both planes now, before any later draw or label can alias a slice.
    // The chain owns its expanded pixels until the last draw finishes.
    std::vector<uint8_t> capture_chain_dcc(const gpu::DccSampleLayout& layout,
            std::span<const services::ScopedMap::Pin> scanout = {}) try {
        const auto [color,keys,width,height] = layout;
        // Offscreen only. Waiting on one slot grants no access to another
        // slot's color or metadata. VideoOut already excludes physical aliases.
        for (auto pin : scanout)
            for (auto plane : {color,keys})
                if (overlaps(pin.address,pin.size,plane.address,plane.bytes))
                    throw std::runtime_error("scoped_chain_scanout_alias");
        const auto budget = (64u<<20) - attachment_bytes - captured_bytes;
        if (color.bytes > budget || keys.bytes > budget-color.bytes)
            throw std::runtime_error("invalid_scoped_attachment");
        const auto owners = dcc_owners(layout,DccAccess::chain_target);
        // Only one complete, exclusive typed store can supply the keys.
        // Keep its original write slots for commit and rollback. A partial
        // producer still conflicts with the ordinary destination load.
        auto producer = std::ranges::find_if(wave_stores,[&](const auto& store) {
            return store.slice.address == keys.address && store.slice.bytes == keys.bytes;
        });
        const auto raw = load_dcc_plane(color,owners.color);
        auto pixels = raw;
        std::vector<uint8_t> metadata;
        if (producer == wave_stores.end()) {
            metadata = load_dcc_plane(keys,owners.keys);
            gpu::materialize_rgba8_dcc(layout,pixels,metadata);
        } else {
            auto staged = std::span(pending).subspan(producer->pending_offset,keys.bytes);
            gpu::materialize_rgba8_dcc(layout,pixels,staged);
            std::ranges::fill(staged,0xff);
            wave_stores.erase(producer);
        }
        attachment_bytes += color.bytes+keys.bytes;
        const auto start = pending.size();
        stage_dcc_plane(color,owners.color,raw,pixels);
        if (!metadata.empty())
            stage_dcc_plane(keys,owners.keys,metadata,std::vector<uint8_t>(keys.bytes,0xff));
        chain_attachments.emplace(color.address,ChainAttachment{start,color.bytes});
        return pixels;
    } catch (...) { discard(); throw; }

    void finish_chain_dcc(uint64_t address, std::span<const uint8_t> pixels) {
        begin();
        const auto it = chain_attachments.find(address);
        if (it == chain_attachments.end() || pixels.size() != it->second.bytes)
            throw std::runtime_error("invalid_scoped_attachment");
        std::memcpy(pending.data()+it->second.offset,pixels.data(),pixels.size());
        chain_attachments.erase(it);
        closed = false;
    }

    // Display bindings borrow the capture. Keep the original columns
    // for a final ownership and byte check before publishing any output.
    void protect_vertex_matrix(uint64_t address, std::span<const uint8_t> expected) {
        if (mappings.owns_virtual(address,64)) return;
        begin();
        verify_owners();
        if (expected.size() != 64 || !writes.empty() || command_alias(address,64))
            throw std::runtime_error("invalid_scoped_draw_input");
        if (auto error = vertex_matrix_error(engine,mappings,reservations,address))
            throw std::runtime_error(error);
        auto& bytes = split_matrices[address];
        if (engine.memory().read(address,bytes) != cpu::CopyResult::ok || !std::ranges::equal(bytes,expected))
            throw std::runtime_error("stale_indexed_vertex_buffer");
        immutable.push_back({address,64});
        closed = false;
    }

    // Only the vertex resolver may request a split input. A larger cached
    // backing, a register table or a coincident texture is not a vertex proof.
    void read_ordered_vertex(uint64_t address, std::span<uint8_t> data, size_t offset,
                             gpu::IndexedVertexRead role = gpu::IndexedVertexRead::buffer) try {
        const size_t n = data.size();
        if (mappings.owns_virtual(address,n)) return read_ordered_image(address,data);
        verify_owners();
        exclude_agc_descriptor(submit_descriptor,address,n);
        const bool matrix = role == gpu::IndexedVertexRead::matrix;
        const auto source = matrix ? IndexedOperand::Source::split_matrix : IndexedOperand::Source::vertex_input;
        if (closed || !address || !n || address > UINT64_MAX-n || command_alias(address,n) ||
            (matrix && n != 64) || !indexed || !indexed->inventory.operands().contains({address,n,source}) ||
            !engine.gpu_readable(address,n))
            throw gpu::Error{"invalid_indexed_vertex_buffer",offset,address,n,"resource"};
        if (!reservations || !reservations->contains(address,n))
            throw gpu::Error{"unreserved_indexed_vertex_buffer",offset,address,n,"resource"};
        check_dispatch_labels(address,n);
        for (const auto& w : writes)
            if (overlaps(address,n,w.address,w.size))
                throw std::runtime_error("scoped_draw_read_after_write");

        // verify_indexed checks every mapping's GPU read bit, full coverage
        // and the original bytes at construction and commit. verify_owners
        // pins that generation here. Never read a device-only target as CPU
        // input, or combine pending writes with an old vertex snapshot.
        const auto expected = gpu::resource_range(address,n,indexed->ranges);
        if (engine.memory().read(address,data) != cpu::CopyResult::ok ||
            !std::ranges::equal(expected,data))
            throw gpu::Error{"stale_indexed_vertex_buffer",offset,address,n,"resource"};
        split_reservations.push_back({address,n});
    } catch (...) { discard(); throw; }

    // A copy can consume an entire earlier image without publishing it to
    // guest memory. Never fill a partial dependency from a stale snapshot.
    void read_ordered_image(uint64_t address, std::span<uint8_t> data,
                            std::optional<size_t> copy_offset = {}) {
        const auto n = data.size();
        exclude_agc_descriptor(submit_descriptor,address,n);
        if (closed || !address || !n || address > UINT64_MAX - n ||
            !engine.gpu_readable(address, n) || command_alias(address,n))
            throw std::runtime_error("invalid_scoped_image_input");
        if (auto bytes = ordered_source(address,n); !bytes.empty()) {
            std::memcpy(data.data(),bytes.data(),n);
            return;
        }
        // Retain a guest copy source until commit, just as for split
        // slices. Multiple layers can read the same padded DCC plane.
        if (copy_offset) {
            for (const auto& plane : observed_planes) {
                if (plane.address!=address || plane.bytes.size()!=n) continue;
                std::memcpy(data.data(),plane.bytes.data(),n);
                return;
            }
            if (n > (16u<<20)-observed_plane_bytes)
                throw gpu::Error{"scoped_copy_batch_budget",*copy_offset,0,n,"source_slice"};
        }
        immutable.push_back({address, n});
        if (!read_target(address, data))
            throw std::runtime_error("unreadable_scoped_copy_image");
        if (copy_offset) {
            observed_planes.push_back({address,{data.begin(),data.end()}});
            observed_plane_bytes+=n;
        }
    }

    // A validated uncompressed copy consumes the complete source slice,
    // including padding. Forward a complete staged producer as usual. Never
    // combine a partial pending write with bytes from the original mappings.
    void read_copy_slice(uint64_t address, std::span<uint8_t> data, size_t offset) try {
        constexpr size_t tile = 65536;
        const size_t n = data.size();
        if (mappings.owns_virtual(address,n) || std::ranges::any_of(writes,[&](const auto& w) {
                return overlaps(address,n,w.address,w.size);
            })) return read_ordered_image(address,data,offset);
        verify_owners();
        exclude_agc_descriptor(submit_descriptor,address,n);
        if (closed || !address || !n || n>(4u<<20) || address%tile || n%tile ||
            address>UINT64_MAX-n || command_alias(address,n))
            throw std::runtime_error("invalid_scoped_image_input");
        if (!mappings.covers_virtual(address,n))
            throw gpu::Error{"scoped_copy_unmapped_range",offset,0,n,"source_slice"};
        if (!reservations || !reservations->contains(address,n))
            throw gpu::Error{"scoped_copy_split_mapping",offset,0,n,"source_slice"};
        if (n > (16u<<20)-observed_plane_bytes)
            throw gpu::Error{"scoped_copy_batch_budget",offset,0,n,"source_slice"};
        for (size_t i=0; i<n; i+=tile)
            if (!mappings.gpu_readable(engine,address+i,tile))
                throw gpu::Error{"scoped_copy_invalid_tile_owner",offset,0,n,"source_slice"};
        for (size_t i=0; i<n; i+=tile) {
            auto part = data.subspan(i,tile);
            if (!read_target(address+i,part))
                throw std::runtime_error("unreadable_scoped_copy_image");
            observed_planes.push_back({address+i,{part.begin(),part.end()}});
        }
        observed_plane_bytes += n;
        split_reservations.push_back({address,n});
        immutable.push_back({address,n});
    } catch (...) { discard(); throw; }

    // Labels may be overwritten by other releases in issue order. Keep the
    // dispatch itself disjoint, even when an earlier release already retired.
    void stage_between_releases(std::span<const SyncStep> effects, auto&& dispatch) try {
        if (closed || !dispatch_effects.empty()) throw std::runtime_error("invalid_scoped_dispatch");
        dispatch_effects=effects;
        dispatch();
        dispatch_effects={};
    } catch (...) {
        dispatch_effects={};
        discard();
        throw;
    }

    // Immutable SMEM and texture inputs, or a private initial image for a
    // store. A later store must also pass append's full alias and stale checks.
    void read_wave_range(uint64_t address, std::span<uint8_t> data, bool output) {
        if (output) {
            check_target(address, data.size(), Access::load_output);
            if (closed || command_alias(address,data.size()))
                throw std::runtime_error("invalid_scoped_wave_output");
            check_input_alias(address,data.size());
            for (const auto& w : writes)
                if (overlaps(address, data.size(), w.address, w.size))
                    throw std::runtime_error("partial_scoped_write_overlap");
        } else protect_draw_input(address, data.size());
        if (!read_target(address, data))
            throw std::runtime_error("unreadable_scoped_wave_range");
    }

    // A typed Wave64 buffer can span ordinary device views in one
    // reservation. Keep the same slices for the snapshot and publication
    // so physical aliases and stale bytes are checked for every view.
    std::vector<gpu::BufferRange> read_wave_buffer(uint64_t address, std::span<uint8_t> data) try {
        verify_owners();
        const auto n = data.size();
        if (!address || address % 256 || !n || n % 16 || n > (4u<<20) || address > UINT64_MAX-n)
            throw std::runtime_error("invalid_scoped_write_target");
        if (mappings.owns_virtual(address,n)) {
            read_wave_range(address,data,true);
            return {{address,n}};
        }
        constexpr auto page = services::ScopedVm::page;
        if (!chain_vm || !chain_vm->contains(address,n))
            throw std::runtime_error("invalid_scoped_write_target");
        const auto pages = (address % page + n + page - 1) / page;
        std::vector<gpu::BufferRange> parts;
        for (const auto& m : mappings.query_mappings()) {
            const auto lo = std::max(address,m.address), hi = std::min(address+n,m.address+m.size);
            if (lo >= hi) continue;
            if (!m.ordinary() || m.protection != 0x30 || parts.size() >= pages)
                throw std::runtime_error("invalid_scoped_write_target");
            parts.push_back({lo,hi-lo});
        }
        std::ranges::sort(parts,{},&gpu::BufferRange::address);
        auto cursor = address;
        for (auto [at,len] : parts) {
            if (at != cursor) throw std::runtime_error("invalid_scoped_write_target");
            read_wave_range(at,data.subspan(at-address,len),true);
            cursor += len;
        }
        if (cursor != address+n) throw std::runtime_error("invalid_scoped_write_target");
        wave_buffers.push_back({address,n});
        return parts;
    } catch (...) { discard(); throw; }

    // A scattered store may leave gaps. Keep the original full buffer
    // used to initialize Metal as the stale check and rollback snapshot.
    void stage_record_buffer(uint64_t address, std::span<const uint8_t> before,
                             std::span<const uint8_t> result) {
        begin();
        if (result.empty() || result.size()!=before.size() || result.size()%16 || address%4)
            throw std::runtime_error("invalid_record_buffer");
        append(address,result,false,true,nullptr,before);
    }

private:
    friend struct ScopedIndexedWork;
    // A registered upload can borrow larger source images than a diagnostic
    // capture. Keep the original bytes until the usual stale-input check.
    std::span<const uint8_t> volume_input(gpu::BufferRange r) {
        verify_owners();
        exclude_agc_descriptor(submit_descriptor,r.address,r.bytes);
        if (closed || !r.bytes || r.bytes>(8u<<20) || r.bytes>(16u<<20)-observed_plane_bytes ||
            !mappings.gpu_readable(engine,r.address,r.bytes) || command_alias(r.address,r.bytes))
            throw std::runtime_error("invalid_scoped_volume_input");
        if (auto bytes=ordered_source(r.address,r.bytes); !bytes.empty()) return bytes;
        std::vector<uint8_t> data(r.bytes);
        if (!read_target(r.address,data)) throw std::runtime_error("unreadable_scoped_volume_input");
        observed_plane_bytes+=r.bytes;
        immutable.push_back({r.address,r.bytes});
        observed_planes.push_back({r.address,std::move(data)});
        return observed_planes.back().bytes;
    }

    friend class ScopedWaveMemory;
    // A verified volume store owns both expanded planes. Use the shared
    // attachment ceiling without extending ordinary dense write authority.
    void stage_wave_dcc(uint64_t address, std::span<const uint8_t> color,
                        std::span<const uint8_t> before, gpu::BufferRange keys,
                        std::span<const uint8_t> metadata) {
        begin();
        if (!address || address%65536 || color.empty() || color.size()%65536 ||
            color.size()>(4u<<20) || before.size()!=color.size() ||
            !keys.address || keys.address%4096 || keys.bytes!=color.size()/256 ||
            metadata.size()!=keys.bytes ||
            color.size()+keys.bytes>(64u<<20)-attachment_bytes-captured_bytes)
            throw std::runtime_error("invalid_scoped_wave_dcc_storage");
        attachment_bytes+=color.size()+keys.bytes;
        append(address,color,false,true,nullptr,before);
        begin();
        append(keys.address,std::vector<uint8_t>(keys.bytes,0xff),false,true,nullptr,metadata);
    }

public:
    // Linear images can be smaller than a tile. Keep their own exact
    // extent, but charge them against the same exclusive dense-store budget.
    // A sparse buffer store must retain the snapshot used to initialize
    // untouched records for both stale checks and rollback.
    void stage_wave_image(uint64_t address, std::span<const uint8_t> data,
                          std::span<const uint8_t> observed = {}) {
        begin();
        if (data.empty() || data.size() > (4u << 20) || data.size() > (8u << 20) - dense_bytes ||
            address % 256)
            throw std::runtime_error("invalid_scoped_wave_image");
        dense_bytes += data.size();
        append(address, data, false, true, nullptr, observed);
    }

    size_t size() const { return writes.size(); }
    size_t bytes() const { return pending.size() + owned_bytes; }

    void stage(uint64_t address, std::span<const uint8_t> data) {
        begin();
        append(address, data, false);
    }
    // The single-sample display is written back fully expanded. Resolve
    // its initial CMASK from the most recent exact store (e.g. a compute
    // clear) or the same rollback snapshot commit will revalidate.
    enum class ColorLoad { preserve, clear_zero, require_overwrite };
    [[nodiscard]] ColorLoad stage_color_mask(uint64_t address, size_t n, uint64_t display) {
        begin();
        if (!n || n > (2u << 20) || n % 4096 || address % 4096)
            throw std::runtime_error("invalid_scoped_color_mask");
        append(address, std::vector<uint8_t>(n, 0xff), false);
        closed = true;
        const auto prior = std::span(writes).first(writes.size() - 1);
        const auto it = std::ranges::find(prior.rbegin(), prior.rend(), address, &Write::address);
        const auto mask = it == prior.rend() ? snapshot(writes.back()) : output(*it);
        // append has already rejected partial overlaps. Reserve the range
        // against later stores until the display and its mask retire together.
        immutable.push_back({address, n});
        ColorLoad load = ColorLoad::require_overwrite;
        if (std::ranges::all_of(mask, [&](uint8_t b) { return b == mask.front(); })) {
            if (mask.front() == 0) load = ColorLoad::clear_zero;
            if (mask.front() == 0xff) load = ColorLoad::preserve;
        }
        // An unresolved mask cannot independently authorize a store. The
        // pending display capture blocks commit until its renderer succeeds.
        if (load == ColorLoad::require_overwrite) {
            const auto capture = captured.find(display);
            if (capture == captured.end()) throw std::runtime_error("unsupported_scoped_color_mask");
            const auto size = capture->second.bytes;
            // Prove isolation before rendering. The eventual dense stage
            // repeats these checks against any intervening operations.
            if (command_alias(display,size))
                throw std::runtime_error("scoped_write_command_alias");
            check_input_alias(display,size);
            for (const auto& w : prior)
                if (overlaps(display, size, w.address, w.size))
                    throw std::runtime_error("partial_scoped_write_overlap");
        }
        closed = false;
        return load;
    }
    void stage_scalar_fill(uint64_t address, size_t records, uint32_t value) {
        begin();
        if (!records || records%64 || records>gpu::max_submission_bytes/4 || address%4)
            throw std::runtime_error("invalid_scoped_fill_layout");
        const std::vector<uint32_t> data(records,value);
        scalar_fills[address]=writes.size();
        append(address,{reinterpret_cast<const uint8_t*>(data.data()),records*4},false);
    }
    // Preserve the untouched bytes of each structured record. Reuse the
    // large-store budget and exclusive overlap rules for whole tile ranges.
    void stage_strided_fill(uint64_t address, size_t records, size_t stride,
                            std::span<const uint8_t> value) {
        begin();
        constexpr size_t tile = 65536;
        if (!records || !stride || value.empty() || value.size() > stride ||
            records > (4u << 20) / stride || tile % stride || address % tile)
            throw std::runtime_error("invalid_scoped_fill_layout");
        const auto bytes = records * stride;
        if (bytes % tile)
            throw std::runtime_error("invalid_scoped_fill_layout");
        // This allowance never extends to arbitrary command or
        // attachment writes. Each tile remains independently
        // owned and is rechecked by commit before the first store.
        if (!mappings.owns_virtual(address, bytes)) {
            if (!reservations || !reservations->contains(address, bytes) ||
                !mappings.covers_virtual(address, bytes))
                throw std::runtime_error("unowned_scoped_fill");
            split_reservations.push_back({address,bytes});
        }
        // A completed DCC read can be followed by a fresh fill of the
        // exact same blocks. Keep the original rollback spans and padding.
        if (stride==256 && value.size()==4) {
            for (auto& fill:block_fills) {
                if (!fill.consumed || fill.slice.address!=address || fill.slice.bytes!=bytes) continue;
                verify_owners();
                for (size_t i=0;i<immutable.size();++i) {
                    if (i>=fill.first_reservation && i-fill.first_reservation<bytes/tile) continue;
                    if (overlaps(address,bytes,immutable[i].address,immutable[i].bytes))
                        throw std::runtime_error("scoped_write_input_alias");
                }
                for (const auto& [base,surface]:captured)
                    if (overlaps(address,bytes,base,surface.bytes))
                        throw std::runtime_error("scoped_write_input_alias");
                for (size_t off=0;off<bytes;off+=tile) check_target(address+off,tile);
                for (size_t off=0;off<bytes;off+=stride)
                    std::memcpy(pending.data()+fill.pending_offset+off,value.data(),value.size());
                fill.consumed=false;
                closed=false;
                return;
            }
        }
        if (bytes > (8u << 20) - dense_bytes)
            throw std::runtime_error("invalid_scoped_fill_layout");
        const auto first_reservation=immutable.size();
        const auto start=pending.size();
        std::vector<uint8_t> data(tile), before(tile);
        for (size_t off = 0; off < bytes; off += tile) {
            if (off) begin();
            check_target(address + off, tile);
            if (!read_target(address + off, before))
                throw std::runtime_error("unreadable_scoped_write_target");
            data=before;
            for (size_t i = 0; i < tile; i += stride)
                std::memcpy(data.data() + i, value.data(), value.size());
            dense_bytes += tile;
            append(address + off, data, false, true, nullptr, before);
        }
        if (stride==256 && value.size()==4) {
            begin();
            block_fills.push_back({{address,bytes},start,first_reservation});
            closed=false;
        }
    }
    // One-level full-tile stores have their own aggregate allowance.
    void stage_dense_image(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (data.empty() || data.size() > (4u << 20) || data.size() > (8u << 20) - dense_bytes ||
            address % 65536 || data.size() % 65536)
            throw std::runtime_error("invalid_scoped_dense_image");
        dense_bytes += data.size();
        append(address, data, false, true);
    }
private:
    friend void stage_scoped_compute(const gpu::SubmissionCapture&, const ScopedDispatchState&, ScopedWriteSet&);

    // A verified dense dispatch or complete linear attachment owns this range.
    // Unlike tiled copies, this packed byte stream can be divided at VM
    // page boundaries. No intersection authorizes any other operation.
    void stage_compute_image(uint64_t address, std::span<const uint8_t> data, uint32_t rg16_width = 0,
                             std::span<const uint8_t> observed = {}) {
        begin();
        verify_owners();
        const auto n = data.size();
        // Only a complete RG16 clear can supersede a rendered RG16 plane.
        // The first allocation still owns the snapshot and rollback slots.
        if (rg16_width && observed.empty()) {
            for (auto& image : compute_images) {
                if (!image.rendered || image.rg16_width != rg16_width ||
                    image.range.address != address || image.range.bytes != n) continue;
                check_compute_image(image);
                std::memcpy(pending.data()+writes[image.first].offset,data.data(),n);
                image.rendered = false;
                closed = false;
                return;
            }
        }
        if (!address || !n || n > (4u<<20) || n > (8u<<20) - dense_bytes ||
            address % 65536 || n % 65536 || address > UINT64_MAX-n)
            throw std::runtime_error("invalid_scoped_dense_image");
        std::vector<gpu::BufferRange> parts;
        if (mappings.owns_virtual(address,n)) {
            parts.push_back({address,n});
        } else {
            constexpr auto page = services::ScopedVm::page;
            for (const auto& m : mappings.query_mappings()) {
                const auto lo = std::max(address,m.address), hi = std::min(address+n,m.address+m.size);
                if (lo >= hi) continue;
                if (lo % page || hi % page || parts.size() >= n/page)
                    throw std::runtime_error("scoped_dense_invalid_intersection");
                parts.push_back({lo,hi-lo});
            }
            if (parts.empty()) throw std::runtime_error("scoped_dense_missing_owner");
            std::ranges::sort(parts,{},&gpu::BufferRange::address);
            auto cursor = address;
            for (auto [at,len] : parts) {
                if (cursor > at) throw std::runtime_error("scoped_dense_owner_overlap");
                if (cursor < at) throw std::runtime_error("scoped_dense_owner_gap");
                cursor += len;
            }
            if (cursor != address+n) throw std::runtime_error("scoped_dense_owner_gap");
            if (!reservations) throw std::runtime_error("scoped_dense_missing_vm");
            if (!reservations->contains(address,n))
                throw std::runtime_error("scoped_dense_split_reservation");
        }
        for (auto [at,len] : parts) check_compute_part(at,len);
        const auto first = writes.size();
        dense_bytes += n;
        for (auto [at,len] : parts) {
            const auto raw = observed.empty() ? observed : observed.subspan(at-address,len);
            append(at,data.subspan(at-address,len),false,true,nullptr,raw);
            begin();
        }
        compute_images.push_back({{address,n},first,writes.size(),false,{},rg16_width});
        closed = false;
    }
public:
    // A linear attachment need not have a compute clear. Load its actual
    // contents only on first use. Even a full alias with an untyped store
    // must not bypass the producer and layout checks for pending images.
    void stage_bgra_load(gpu::BufferRange color, uint32_t width, uint32_t height,
                         size_t offset, auto&& draw) try {
        const auto [address,n] = color;
        if (!width || !height || width>16384 || height>16384 || width%64 ||
            n!=size_t(width)*height*4 || address%65536 || n%65536 || n>(4u<<20) ||
            n>(8u<<20)-dense_bytes)
            throw gpu::Error{"invalid_indexed_bgra_load",offset};
        verify_owners();
        for (const auto& w : writes)
            if (overlaps(address,n,w.address,w.size))
                throw gpu::Error{"missing_indexed_pass_clear",offset};
        std::vector<uint8_t> initial(n);
        read_wave_range(address,initial,true);
        // Reserve before encoding. Keep the version token local to this
        // one load so no later draw can claim a compute clear.
        const auto index = compute_images.size();
        stage_compute_image(address,initial,0,initial);
        const auto result = draw(std::span<const uint8_t>(initial));
        if (result.size()!=n) throw gpu::Error{"invalid_indexed_pass_result",offset};
        replace_dense_image({this,index},address,initial,result);
    } catch (...) { discard(); throw; }

    // Load, render and replace one complete linear RG16 plane. No other
    // attachment, clear format or partial alias can lend its pending bytes.
    void stage_rg16_draw(gpu::BufferRange color, uint32_t width, uint32_t height, auto&& draw) try {
        const auto [address,n] = color;
        if (closed || !width || !height || width>16384 || height>16384 ||
            width%128 || height%128 || address%65536 || n!=size_t(width)*height*4 || n>(4u<<20))
            throw std::runtime_error("invalid_rg16_attachment");
        verify_owners();
        std::vector<uint8_t> initial(n);
        size_t index = 0;
        while (index<compute_images.size() && compute_images[index].range.address!=address) ++index;
        if (index==compute_images.size()) {
            read_wave_range(address,initial,true);
            stage_compute_image(address,initial,width,initial);
        } else {
            const auto& plane = compute_images[index];
            if (plane.rg16_width!=width || plane.range.bytes!=n)
                throw std::runtime_error("mismatched_rg16_attachment");
            read_ordered_image(address,initial);
        }
        const auto result = draw(std::span<const uint8_t>(initial));
        begin();
        verify_owners();
        auto& plane = compute_images.at(index);
        check_compute_image(plane);
        auto pixels = std::span(pending).subspan(writes[plane.first].offset,n);
        if (result.size()!=n || !std::ranges::equal(pixels,initial))
            throw std::runtime_error("invalid_rg16_version");
        std::memcpy(pixels.data(),result.data(),n);
        plane.rendered = true;
        closed = false;
    } catch (...) { discard(); throw; }

    // Only the queue owner wrapping one verified dense compute dispatch
    // obtains a producer. Ordinary feedback, copy and attachment stores
    // do not grant permission to replace their output.
    class DenseProducer {
        friend class ScopedWriteSet;
        const ScopedWriteSet* journal;
        size_t index;
        DenseProducer(const ScopedWriteSet* owner, size_t i) : journal(owner), index(i) {}
    };
    [[nodiscard]] DenseProducer stage_dense_compute(auto&& execute) {
        if (closed) throw std::runtime_error("closed_scoped_write_set");
        const auto index = compute_images.size(), first = writes.size();
        try { execute(); }
        catch (...) { closed = true; throw; }
        begin();
        if (compute_images.size() != index + 1 || compute_images.back().first != first ||
            compute_images.back().end != writes.size())
            throw std::runtime_error("invalid_scoped_image_producer");
        closed = false;
        return {this, index};
    }
    // Bind the layout to the very dispatch we stage. An arbitrary callback
    // producing the same uniform bytes cannot establish a tile equation.
    [[nodiscard]] DenseProducer stage_tiled_compute(const gpu::SubmissionCapture& capture,
                                                   const ScopedDispatchState& state) try {
        const auto at = state.offset;
        const auto& user = state.user;
        const auto& words = commands.words;
        if (capture.commands != commands || at < 14 || at > words.size() ||
            words[at-14] != 0xc00c7600 || words[at-13] != 0x240 ||
            !std::equal(user.begin(),user.begin()+12,words.begin()+at-12) ||
            user[3] != 0xd1b00f2e || !decode_scoped_image_store(state.code))
            throw std::runtime_error("invalid_tiled_image_producer");
        // Reject packet-shaped data inside another packet (including NOPs).
        for (size_t i = 0; i < at-14;) {
            const auto h = words[i];
            const size_t n = 2 + ((h >> 16) & 0x3fff);
            if (h >> 30 != 3 || n > at-14-i)
                throw std::runtime_error("invalid_tiled_image_producer");
            i += n;
        }
        // A reduced scalar capture may omit most of the inventory. Require
        // the exact Float4 read and the same bytes as the protected input.
        const auto scalar = scoped_image_store_input(state.code,user);
        if (!scalar) throw std::runtime_error("invalid_tiled_image_producer");
        const auto [address,n] = *scalar;
        const auto it = std::ranges::find_if(capture.resources,[&](const auto& r) {
            return r.address == address && r.bytes.size() == n;
        });
        if (it == capture.resources.end()) throw std::runtime_error("missing_scoped_compute_range");
        if (indexed) {
            if (!indexed->inventory.operands().contains({address,n,IndexedOperand::Source::mapping}) ||
                !std::ranges::equal(it->bytes,gpu::resource_range(address,n,indexed->ranges)))
                throw std::runtime_error("mismatched_indexed_inventory");
        } else {
            protect_draw_input(address,n);
        }
        const auto producer = stage_dense_compute([&] { stage_scoped_compute(capture,state,*this); });
        auto& image = compute_images[producer.index];
        // encode_dense_image has proved the format, single level and slice,
        // ownership extent, full 128x128 blocks and matching dispatch grid.
        const auto surface = gpu::rgba_tiles(image.range.address,
            1+(user[1]>>30)+((user[2]&4095)<<2), 1+(user[2]>>14));
        if (surface.size != image.range.bytes)
            throw std::runtime_error("invalid_tiled_image_producer");
        image.tiled = surface;
        return producer;
    } catch (...) { discard(); throw; }

    // Both spans are complete guest-layout bytes. The caller proves the
    // attachment's BGRA selectors and passes its decoded R64KB_X geometry.
    void replace_tiled_image(DenseProducer producer, gpu::TiledSurface surface,
                             std::span<const uint8_t> consumed, std::span<const uint8_t> result) {
        replace_compute_image(producer,surface.address,surface,consumed,result);
    }
    void replace_dense_image(DenseProducer producer, uint64_t address,
                             std::span<const uint8_t> consumed, std::span<const uint8_t> result) {
        replace_compute_image(producer,address,std::nullopt,consumed,result);
    }
private:
    // Match the complete version consumed by the draw, including padding.
    // Only the private output changes. Retain the original snapshot, dense
    // budget, exclusive immutable reservation and rollback slot.
    void replace_compute_image(DenseProducer producer, uint64_t address,
                               std::optional<gpu::TiledSurface> tiled,
                               std::span<const uint8_t> consumed, std::span<const uint8_t> result) {
        begin();
        if (producer.journal != this || producer.index >= compute_images.size())
            throw std::runtime_error("invalid_scoped_image_producer");
        auto& image = compute_images[producer.index];
        const auto n = image.range.bytes;
        if (image.replaced || image.rg16_width || image.tiled != tiled || image.range.address != address ||
            n != result.size() || consumed.size() != n)
            throw std::runtime_error("invalid_scoped_image_producer");
        verify_owners();
        check_compute_image(image);
        auto bytes = std::span(pending).subspan(writes[image.first].offset,n);
        if (!std::ranges::equal(bytes, consumed))
            throw std::runtime_error("stale_scoped_image_version");
        for (const auto& [base, surface] : captured)
            if (overlaps(address, n, base, surface.bytes))
                throw std::runtime_error("scoped_write_input_alias");
        std::memcpy(bytes.data(), result.data(), n);
        image.replaced = true;
        closed = false;
    }
public:
    // Permit one checked display attachment in addition to the ordinary
    // packet budget. Keep the same alias checks and atomic rollback.
    void stage_attachment(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (attachment_bytes || captured_bytes || data.empty() || data.size() > (64u << 20) ||
            address % 65536 || data.size() % 65536)
            throw std::runtime_error("invalid_scoped_attachment");
        attachment_bytes = data.size();
        append(address, data, false);
    }
    // Retain the first checked read as the immutable stale/rollback image.
    // The renderer borrows it only to initialize the private output. All
    // alias checks still run when the finished surface is staged.
    std::span<const uint8_t> capture_chain_surface(uint64_t address, size_t n, bool* zero = nullptr) {
        begin();
        if (!n || n > (64u << 20) - attachment_bytes - captured_bytes ||
            address % 65536 || n % 65536 || captured.contains(address))
            throw std::runtime_error("invalid_scoped_attachment");
        check_target(address, n, Access::load_output);
        std::unique_ptr<uint8_t[]> data;
        std::span<const uint8_t> result;
        if (zero) *zero = matches_zero(address, n);
        if (zero && *zero) result = zero_surface(n);
        else {
            data = std::make_unique_for_overwrite<uint8_t[]>(n);
            if (!read_target(address, {data.get(), n}))
                throw std::runtime_error("unreadable_scoped_write_target");
            result = {data.get(), n};
        }
        captured.emplace(address, CapturedSurface{n, std::move(data)});
        captured_bytes += n;
        closed = false;
        return result;
    }
    // A prior pass may have replaced an initially zero image. Only accept
    // the exact immutable span still borrowed from this complete capture.
    bool is_zero_capture(uint64_t address, std::span<const uint8_t> source) const {
        const auto it = captured.find(address);
        return it != captured.end() && !it->second.data && source.size() == it->second.bytes &&
               source.data() == zero_surface(source.size()).data();
    }
    // Retain command, alias, and budget checks even when publication is
    // redundant. An empty owned output is legal only for this exact case.
    void stage_unchanged_zero(uint64_t address) {
        const auto it = captured.find(address);
        if (it == captured.end() || it->second.data) {
            closed = true;
            throw std::runtime_error("invalid_scoped_attachment");
        }
        std::vector<uint8_t> empty;
        stage_surface(address, zero_surface(it->second.bytes), &empty);
    }
    // Multiple offscreen passes may share the same aggregate image budget.
    // Each distinct allocation is published just once after forwarding.
    void stage_chain_surface(uint64_t address, std::span<const uint8_t> data) {
        stage_surface(address, data, nullptr);
    }
    void stage_owned_chain_surface(uint64_t address, std::vector<uint8_t>&& data) {
        stage_surface(address, data, &data);
    }
private:
    void stage_surface(uint64_t address, std::span<const uint8_t> data, std::vector<uint8_t>* transfer) {
        begin();
        const auto reserved = transfer && captured.contains(address) ? captured.at(address).bytes : 0;
        if (data.empty() || data.size() > (64u << 20) - attachment_bytes - (captured_bytes - reserved) ||
            address % 65536 || data.size() % 65536)
            throw std::runtime_error("invalid_scoped_attachment");
        attachment_bytes += data.size();
        append(address, data, false, true, transfer);
    }
public:
    void stage_scratch(size_t nop_word_offset, uint64_t address, uint32_t value) {
        static_assert(std::endian::native == std::endian::little);
        begin();
        check_scratch(nop_word_offset, address);
        append(address, std::bit_cast<std::array<uint8_t, 4>>(value), true);
    }

    void discard() { closed = true; }
    void commit(std::stop_token stop = {}) {
        begin();
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        // Recheck DCC and compute ownership before reading retained planes.
        // Ordinary journals still diagnose a missing target before a
        // replacement mapping with otherwise identical permissions.
        if (indexed || !split_matrices.empty() || !observed_planes.empty() || !dcc_reservations.empty() || !compute_images.empty())
            verify_owners();
        else verify_reservations();
        for (const auto& image : compute_images) check_compute_image(image);
        if (!captured.empty() || !chain_attachments.empty()) throw std::runtime_error("incomplete_scoped_attachment");
        auto& memory = engine.memory();
        std::vector<uint8_t> live;
        auto verify = [&](const gpu::WordBuffer& buffer) {
            live.resize(buffer.words.size() * sizeof(uint32_t));
            if (!mappings.gpu_readable(engine, buffer.address, live.size()) ||
                memory.read(buffer.address, live) != cpu::CopyResult::ok ||
                std::memcmp(live.data(), buffer.words.data(), live.size()))
                throw std::runtime_error("stale_scoped_commands");
        };
        for (const auto& parent : parents) verify(parent);
        if (!chain) verify(commands); // verify_indexed checks every physical segment.
        if (indexed) verify_indexed(live);
        if (!rg16_uses.empty()) throw gpu::Error{"unbound_indexed_rg16_sample",rg16_uses.begin()->first.first};
        for (const auto& [base,sample] : rg16_samples) {
            verify_owners();
            if (sample.output) continue; // checked against the original write below
            live.resize(sample.initial.size());
            if (!mappings.gpu_readable(engine,base,live.size()) ||
                !read_target(base,live) || live!=sample.initial)
                throw std::runtime_error("stale_indexed_rg16_sample");
        }
        if (arrays) {
            verify_owners();
            arrays->verify([&](auto a,auto data){return read_target(a,data);});
        }
        // No guest store until every snapshot, including the original
        // compressed inputs, has compared equal.
        auto matches = [&](uint64_t address, std::span<const uint8_t> before, bool stream) {
            if (stream)
                if (const auto match = memory.compare_snapshot(address,before)) return *match;
            live.resize(stream ? std::min<size_t>(before.size(),1u<<20) : before.size());
            for (size_t at = 0; at < before.size(); at += live.size()) {
                auto part = std::span(live).first(std::min(live.size(),before.size()-at));
                if (!read_target(address+at,part) ||
                    std::memcmp(part.data(),before.data()+at,part.size())) return false;
            }
            return true;
        };
        for (const auto& [address,bytes] : split_matrices) {
            live.resize(bytes.size());
            if (vertex_matrix_error(engine,mappings,reservations,address) ||
                memory.read(address,live) != cpu::CopyResult::ok || !std::ranges::equal(live,bytes))
                throw std::runtime_error("stale_indexed_vertex_buffer");
        }
        for (const auto& [address,bytes] : observed_planes) {
            if (!mappings.gpu_readable(engine,address,bytes.size()) || !matches(address,bytes,true))
                throw std::runtime_error("stale_scoped_image_input");
        }
        for (const auto& w : writes) {
            check_target(w.address, w.size);
            const bool valid = unchanged(w) ? matches_zero(w.address,w.size)
                                            : matches(w.address,snapshot(w),w.owned);
            if (!valid) throw std::runtime_error("stale_scoped_write_target");
        }
        // A remapped allocation can have the same address, permissions and
        // bytes. The paused submission still belongs to the previous owner.
        verify_owners();
        size_t attempted = 0;
        try {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            for (const auto& w : writes) {
                ++attempted;
                if (unchanged(w)) continue;
                if (!write_target(w.address, output(w)))
                    throw std::runtime_error("scoped_write_failed");
            }
            // The caller can retire a flip as soon as commit returns. A stop
            // during writeback must restore labels and attachments together.
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
        } catch (...) {
            bool restored = true;
            while (attempted) {
                const auto& w = writes[--attempted];
                if (unchanged(w)) continue;
                try {
                    if (!write_target(w.address, snapshot(w)))
                        restored = false;
                } catch (...) { restored = false; }
            }
            if (!restored) throw std::runtime_error("scoped_write_rollback_failed");
            throw;
        }
    }
};
}
