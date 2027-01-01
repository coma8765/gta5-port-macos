#pragma once
#include "archive_scalar_offset.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace archive_graphics {
// Preserve what() for normal callers. The optional offline probe can also
// identify which operand, readiness or control-flow check rejected the form.
struct LoweringError final : std::runtime_error {
    std::source_location site;
    LoweringError(const std::string& message, std::source_location at)
        : std::runtime_error(message), site(at) {}
};

// The translator proves the operand order, lack of modifiers and uniform
// execution. The saved result is the comparison itself, before branch polarity.
enum class ScalarCompare { zero_neq_src, src_gt_zero, u32_gt_zero, direct_u32_gt_zero, entry_pair_gt_zero };
inline bool unsigned_count(ScalarCompare op) {
    return op == ScalarCompare::u32_gt_zero || op == ScalarCompare::direct_u32_gt_zero;
}
struct ScalarPredicate {
    ScalarCompare op;
    unsigned word;
    bool expected;
    std::array<uint32_t,4> entry{};
};

// Only an intact PC pair can address literal data in its original allocation.
struct ProgramPointer {
    uint64_t address, owner, size;
    bool operator==(const ProgramPointer&) const = default;

    bool contains(uint64_t offset, uint64_t bytes) const {
        return address >= owner && address-owner < size &&
               offset < size-(address-owner) && bytes <= size-(address-owner)-offset;
    }
};

// Offset and width are bytes. The root is a stage user-data register index.
// A child reads its pointer (raw S_LOAD) or V# (S_BUFFER_LOAD) from an
// earlier load, preserving the definition even after register reuse.
struct Read {
    unsigned sgpr, offset, bytes;
    bool raw = false;
    int parent = -1;
    unsigned parent_word = 0;
    unsigned slot = sgpr;
    ScalarOffset soffset{};
    // If a uniform branch was specialized, recheck its outcome on every
    // bind, including when the skipped arm contributed no requests.
    std::optional<bool> expected_zero_f32{};
    std::optional<ScalarPredicate> predicate{};
    std::optional<ProgramPointer> program{};
    bool prefix() const { return !raw && parent < 0 && !soffset; }
    bool zero_f32_source() const { return prefix() && bytes == 4; }
};

// Fallthrough of V_CMP_NEQ_F32 0, src followed by S_CBRANCH_VCCNZ.
// Match rdna_compare condition 13 even for subnormals and unordered inputs.
inline bool scalar_zero_f32(uint32_t bits) { return (bits & 0x7fffffffu) == 0; }

// Only the observed immediate forms: one direct word or a V# supplied
// by an earlier raw x4. bind() validates the pointer, descriptor and ranges.
inline bool predicate_source(const Read& r, std::span<const Read> prior,
                             ScalarCompare op, unsigned word) {
    if (r.raw || r.soffset || r.parent_word || word >= r.bytes/4) return false;
    if (op == ScalarCompare::entry_pair_gt_zero)
        return r.parent == -1 && !word && !r.program && !r.expected_zero_f32 &&
               (r.sgpr == 16 || r.sgpr == 20) && r.offset == 0x6e8 && r.bytes == 8;
    if (op == ScalarCompare::direct_u32_gt_zero)
        return r.parent == -1 && !r.program && r.bytes == 4 && !word && !(r.offset & 3);
    if (r.parent == -1)
        return op == ScalarCompare::src_gt_zero && r.bytes == 4;
    if (unsigned(r.parent) >= prior.size()) return false;
    const auto& parent = prior[r.parent];
    if (!parent.raw || parent.parent != -1 || parent.soffset || parent.bytes != 16 ||
        parent.sgpr != r.sgpr) return false;
    if (op == ScalarCompare::u32_gt_zero)
        return r.bytes == 4 && !word && !parent.program && !parent.parent_word;
    return (op == ScalarCompare::zero_neq_src && r.bytes == 16 && word == 3) ||
           (op == ScalarCompare::src_gt_zero && r.bytes == 4);
}

inline bool compare_scalar_f32(ScalarCompare op, uint32_t bits) {
    // Positive subnormals through +infinity, excluding NaNs and both zeros.
    if (op == ScalarCompare::src_gt_zero || op == ScalarCompare::entry_pair_gt_zero)
        return bits > 0 && bits <= 0x7f800000u;
    if (op == ScalarCompare::zero_neq_src) return !scalar_zero_f32(bits);
    throw ps5::gpu::Error{"invalid_scalar_predicate",0};
}
struct Bound { unsigned slot; std::span<const uint8_t> data; };

struct DescriptorRef {
    int load = -2; // -1 is stage user data; nonnegative indexes the read list
    unsigned word{};
    // A synthesized four-word descriptor keeps immutable expressions over
    // this draw's user bank and earlier loads. Never alias mutable SGPRs.
    std::vector<ScalarOffset> computed{};
    std::optional<ProgramPointer> program{};
    bool operator==(const DescriptorRef&) const = default;
};

struct Sample {
    DescriptorRef image, sampler;
    bool volume = false;
    bool load = false; // integer coordinates, no sampler
    bool operator==(const Sample&) const = default;
};

enum class TypedFormat { none, float_x, float_xy, float_xyzw };

struct IndexedBuffer {
    DescriptorRef descriptor;
    unsigned extent; // largest exclusive byte offset within a record
    unsigned formatted_words; // zero for raw DWORD reads
    unsigned slot{}, shape_slot{};
    unsigned formatted_offset{};
    ScalarOffset base_offset{};
    TypedFormat typed{};
};

struct MetalStage {
    std::string source;
    std::vector<Read> reads;
    std::array<unsigned,32> varyings{};
    unsigned m0 = 128;
    bool flat = false;
    bool position = false; // v2:v3 are float pixel XY; verify the input ABI
    std::vector<Sample> samples; // index == Metal texture slot and optional sampler slot
    unsigned user_words{}, user_slot{}; // unmodified pixel user-data prefix
    std::vector<IndexedBuffer> buffers;
};

// Metal uint2 layout. Rebuild from the resolved views on every draw.
// Never derive a stride from another view of the same resource.
inline std::vector<uint32_t> indexed_shapes(std::span<const ps5::gpu::BufferView> views) {
    std::vector<uint32_t> words;
    words.reserve(2*views.size());
    for (const auto& view : views) {
        words.push_back(view.stride / 4);
        words.push_back(view.records);
    }
    return words;
}

// RSRC2 describes the entire initialized bank, including descriptors.
// Only the prefix referenced directly by the pixel function goes to Metal.
inline std::span<const uint32_t> pixel_user_prefix(const MetalStage& ps, uint32_t rsrc2,
                                                  std::span<const uint32_t> user, size_t offset) {
    const unsigned count = ((rsrc2 >> 1) & 31) | ((rsrc2 >> 22) & 32);
    if (count > 32 || user.size() != count || ps.user_words > count ||
        (ps.m0 != 128 && ps.m0 != count))
        throw ps5::gpu::Error{"unsupported_pixel_inputs", offset};
    if (ps.user_words && (ps.user_slot >= 31 ||
        std::ranges::find(ps.reads, ps.user_slot, &Read::slot) != ps.reads.end() ||
        std::ranges::any_of(ps.buffers, [&](const auto& buffer) {
            return buffer.slot == ps.user_slot || buffer.shape_slot == ps.user_slot;
        })))
        throw ps5::gpu::Error{"invalid_pixel_user_slot", offset};
    return user.first(ps.user_words);
}

// Symbolic scalar memory for SMEM instructions. The stage
// validates instruction encoding and calls wait() only on LGKMCNT(0).
class ScalarMemory {
    struct Definition {
        int load = -1;
        unsigned word{};
        bool pending{};
        std::string expression;
        ScalarOffset value{};
        std::optional<ProgramPointer> program{};
    };
    // GFX10 SGPRs s0..s105 precede the VCC pair. An ordinary
    // descriptor or load may end at s105 but must not straddle VCC.
    static constexpr unsigned general = 106;
    std::array<Definition,108> regs{};
    unsigned first;
    unsigned descriptor_end{}, descriptor_limit = 32;
    static void check(bool ok) {
        if (!ok) throw DataflowError();
    }
public:
    struct DataflowError : std::runtime_error {
        DataflowError() : std::runtime_error("unsupported scalar memory dataflow") {}
    };
    struct SlotLimit : DataflowError {};
    explicit ScalarMemory(unsigned user_base) : first(user_base) { check(first == 0 || first == 8); }
    // The system SGPR following a full 32-word user bank is still a
    // valid interpolation input. It must never become direct user data.
    bool interpolation_input(unsigned reg) const {
        return first == 0 && reg <= 32 && regs[reg].load == -1;
    }
    bool direct(unsigned reg, unsigned count) const {
        if (reg < first || count > 32 || reg > first + 32 - count) return false;
        for (unsigned j = 0; j < count; ++j)
            if (regs[reg+j].load != -1) return false;
        return true;
    }
    // An interpolation input, when present, bounds direct descriptor
    // roots even if they were consumed before the move to M0.
    void descriptor_boundary(unsigned reg) {
        check(first == 0 && descriptor_end <= reg);
        descriptor_limit = reg;
    }
    DescriptorRef reference(unsigned base, unsigned width) {
        check((width == 2 || width == 4 || width == 8) &&
              (base <= general-width || (width == 2 && base == general)));
        if (direct(base, width)) {
            descriptor_end = std::max(descriptor_end,base-first+width);
            check(descriptor_end <= descriptor_limit);
            return {-1,base-first};
        }
        const auto& src = regs[base];
        check(src.load >= 0);
        for (unsigned j = 0; j < width; ++j)
            check(!regs[base+j].pending && regs[base+j].load == src.load &&
                  regs[base+j].word == src.word+j);
        return {src.load,src.word};
    }
    ScalarOffset value(unsigned reg) const {
        check(reg < regs.size() && !regs[reg].pending);
        const auto& r = regs[reg];
        if (direct(reg,1) && reg-first < descriptor_limit)
            return {{{ScalarOffset::user,reg-first}}};
        if (r.load >= 0) return {{{ScalarOffset::loaded,unsigned(r.load),r.word}}};
        return r.value;
    }
    ScalarOffset defined_value(unsigned reg) {
        check(reg < regs.size() && regs[reg].load != -1);
        auto expr = value(reg);
        check(bool(expr));
        for (const auto& term : expr.terms)
            if (term.op == ScalarOffset::user)
                descriptor_end = std::max(descriptor_end,term.value+1);
        check(descriptor_end <= descriptor_limit);
        return expr;
    }
    DescriptorRef composed(unsigned base, bool sampler = false) {
        check(base <= general-4);
        if (direct(base,4)) return reference(base,4);
        const auto& src = regs[base];
        bool intact = src.load >= 0;
        for (unsigned j = 0; j < 4; ++j)
            intact &= regs[base+j].load == src.load && regs[base+j].word == src.word+j;
        if (intact) return reference(base,4);
        // Partial updates of an unverified user descriptor stay unresolved.
        DescriptorRef out;
        for (unsigned n = 0; n < 4; ++n) {
            // Sampler construction must define all four words. A partial
            // overwrite of a loaded descriptor cannot inherit stale fields.
            if (sampler) check(regs[base+n].load == -2);
            out.computed.push_back(defined_value(base+n));
        }
        return out;
    }
    DescriptorRef program_xy(unsigned base) const {
        check(base <= general-4 && !(base & 3));
        const auto pointer = regs[base].program;
        check(pointer && regs[base+1].program == pointer && !(pointer->address & 3));
        auto literal = [&](unsigned reg) {
            const auto expr = value(reg);
            check(expr.terms.size() == 1 && expr.terms.front().op == ScalarOffset::literal);
            return expr.terms.front().value;
        };
        const auto bytes = literal(base+2), control = literal(base+3);
        // RDNA 2 ISA §8.1.4: MTBUF supplies format and identity routing.
        // Only this non-INVALID raw resource control is verified here.
        check(bytes && !(bytes & 3) && pointer->contains(0,bytes) &&
              bytes <= (uint64_t{1} << 48)-pointer->address && control == 0x10005004);
        DescriptorRef out;
        out.program = pointer;
        for (auto word : {uint32_t(pointer->address),uint32_t(pointer->address >> 32),bytes,control})
            out.computed.push_back({{{ScalarOffset::literal,word}}});
        return out;
    }
    void define(unsigned reg, ScalarOffset value) {
        check(reg < regs.size() && !regs[reg].pending);
        regs[reg] = {-2,0,false,{},std::move(value)};
    }
    void program_pair(unsigned reg, ProgramPointer pointer) {
        check(reg < general && !(reg & 1));
        for (unsigned n = 0; n < 2; ++n) {
            invalidate(reg+n);
            regs[reg+n].program = pointer;
        }
    }
    void invalidate(unsigned reg) { define(reg,{}); }
    std::bitset<108> pending_words() const {
        std::bitset<108> result;
        for (unsigned n = 0; n < regs.size(); ++n) result[n] = regs[n].pending;
        return result;
    }
    void restore_pending(const std::bitset<108>& words) {
        for (unsigned n = 0; n < regs.size(); ++n) if (words[n]) {
            check(regs[n].load >= 0);
            regs[n].pending = true;
        }
    }
    void wait() {
        for (auto& r : regs) r.pending = false;
    }
    std::string read(unsigned reg) const {
        check(reg < regs.size() && regs[reg].load >= 0 && !regs[reg].pending);
        return regs[reg].expression;
    }

    // Call at the verified uniform compare, before emitting either arm.
    // A skipped arm must create neither an SGPR definition nor a buffer argument.
    bool specialize_zero_f32(unsigned reg, std::span<Read> reads,
                             std::span<const uint32_t> users,
                             std::span<const ps5::gpu::Snapshot> memory) const;
    // Optional pattern recognition must not demand a pending word or
    // mistake a copied expression for the original SMEM destination.
    std::optional<unsigned> retired_count_load(unsigned reg) const noexcept {
        if (reg > general) return {};
        const auto& src = regs[reg];
        if (src.pending || src.load < 0 || src.word) return {};
        return unsigned(src.load);
    }
    bool supports_compare_f32(ScalarCompare op, unsigned reg, std::span<const Read> reads) const {
        if (unsigned_count(op) || reg >= general) return false;
        const auto& src = regs[reg];
        return !src.pending && src.load >= 0 && unsigned(src.load) < reads.size() &&
               predicate_source(reads[src.load],reads.first(src.load),op,src.word);
    }
    bool specialize_compare_f32(ScalarCompare op, unsigned reg, std::span<Read> reads,
                                std::span<const uint32_t> users,
                                std::span<const ps5::gpu::Snapshot> memory) const;

    void load(std::vector<Read>& reads, std::string& args, bool buffer, unsigned base,
              unsigned dst, unsigned count, unsigned offset, unsigned soffset = 125,
              bool pair_tables = false) {
        ScalarOffset dynamic;
        if (soffset != 125) { // GFX10 null
            dynamic = value(soffset);
            check(bool(dynamic));
            // A later M0 move can narrow the initialized pixel user bank.
            for (const auto& term : dynamic.terms)
                if (term.op == ScalarOffset::user)
                    descriptor_end = std::max(descriptor_end,term.value+1);
            check(descriptor_end <= descriptor_limit);
        }
        const unsigned width = buffer ? 4 : 2;
        check(!(base % 2) && !(offset % 4) &&
              (count == 1 || count == 2 || count == 4 || count == 8 || count == 16) &&
              (dst <= general-count || (dst >= 106 && dst <= 108-count)) &&
              !(dst % std::min(count,4u)));
        for (unsigned j = 0; j < count; ++j) check(!regs[dst+j].pending);
        check(base <= regs.size()-width);
        const auto program = regs[base].program;
        if (program) {
            check(!buffer && !dynamic && program == regs[base+1].program &&
                  program->address % 4 == 0 && program->contains(offset,count*4));
        }
        const auto src = program ? DescriptorRef{-1,0} : reference(base,width);
        const bool root = src.load == -1;
        check(root || unsigned(src.load) < reads.size());
        Read request{root ? src.word : reads[src.load].sgpr, offset, count*4, !buffer,
                     src.load, root ? 0 : src.word};
        request.program = program;
        request.soffset = std::move(dynamic);
        // Bind raw, register-offset and indirect requests as exact subspans. No preceding
        // table bytes or guest pointers are needed by the Metal function.
        const bool prefix = request.prefix();
        std::array<bool,31> used{};
        check(request.slot < used.size());
        bool reuse = false;
        for (const auto& previous : reads) {
            check(previous.slot < used.size());
            used[previous.slot] = true;
            if (previous.sgpr == request.sgpr && previous.parent == request.parent &&
                previous.parent_word == request.parent_word && previous.raw == request.raw &&
                previous.soffset == request.soffset && previous.program == program &&
                (prefix || (previous.offset == offset && previous.bytes == request.bytes))) {
                request.slot = previous.slot;
                reuse = true;
            }
        }
        // On a vertex retry, share two adjacent immediate raw x4 reads
        // through the same untouched user pointer. The second request
        // must bind the entire 32-byte span in one snapshot. Its SGPRs
        // still become ready only at their own wait.
        unsigned first_word = 0;
        if (pair_tables && !reuse && root && !buffer && count == 4 && !program &&
            !request.soffset && offset >= 16 && !(offset & 15u)) {
            for (const auto& prior : reads) {
                if (!prior.raw || prior.parent != -1 || prior.program || prior.soffset ||
                    prior.sgpr != request.sgpr || prior.bytes != 16 || prior.offset != offset-16) continue;
                request.slot = prior.slot;
                request.offset = prior.offset;
                request.bytes = 32;
                first_word = 4;
                reuse = true;
                break;
            }
        }
        if (!reuse && used[request.slot]) {
            request.slot = unsigned(std::ranges::find(used, false) - used.begin());
            if (request.slot == used.size()) throw SlotLimit{};
        }
        const auto name = "b" + std::to_string(request.slot);
        if (!reuse) {
            if (!args.empty()) args += ", ";
            args += "const device uint* " + name + " [[buffer(" + std::to_string(request.slot) + ")]]";
        }
        for (unsigned j = 0; j < count; ++j)
            regs[dst+j] = {int(reads.size()), first_word+j, true,
                           name + "[" + std::to_string((prefix ? offset/4 : first_word)+j) + "]"};
        reads.push_back(request);
    }
};

// Caller supplies the contiguous initialized stage user-data prefix.
// Keep snapshots alive and unchanged until Metal has consumed all bytes.
inline std::vector<Bound> bind(std::span<const Read> reads,
                               std::span<const uint32_t> user_data,
                               std::span<const ps5::gpu::Snapshot> memory) {
    using namespace ps5::gpu;
    struct Range { Address base{}; std::size_t bytes{}; };
    std::array<Range,31> slots{};
    std::vector<std::span<const uint8_t>> resolved;
    for (const auto& r : reads) {
        const auto& [slot, displacement, bytes, raw, parent, word, output, dynamic, expected, pred, program] = r;
        if (pred && !predicate_source(r,reads.first(resolved.size()),pred->op,pred->word))
            throw Error{"invalid_scalar_predicate",slot};
        unsigned offset = displacement;
        if (dynamic) {
            const int64_t sum = int64_t(dynamic.resolve(user_data,resolved)) + int32_t(displacement);
            if (sum < 0 || sum + bytes > int64_t(UINT32_MAX) + 1)
                throw Error{"scalar_offset_overflow",slot,0,bytes,"resource"};
            offset = unsigned(sum);
        } else if (Address(offset)+bytes > Address(UINT32_MAX)+1) {
            throw Error{"scalar_offset_overflow",slot,0,bytes,"resource"};
        }
        const unsigned width = raw ? 2 : 4;
        if (output >= slots.size() || parent < -1 || slot % 2 || slot >= 32)
            throw Error{"invalid_scalar_descriptor_slot", slot, 0, 0, "resource"};
        if (bytes != 4 && bytes != 8 && bytes != 16 && bytes != 32 && bytes != 64)
            throw Error{"invalid_scalar_load_width", slot, 0, bytes, "resource"};
        std::array<Word,4> indirect{};
        std::span<const Word> source;
        if (program) {
            if (!raw || parent != -1 || word || dynamic || !program->contains(offset,bytes) ||
                !std::ranges::any_of(memory,[&](const auto& m) {
                    return m.address == program->owner && m.data.size() == program->size;
                }))
                throw Error{"invalid_program_read",slot};
            resource_range(program->owner,program->size,memory);
            indirect[0] = uint32_t(program->address);
            indirect[1] = uint32_t(program->address >> 32);
            source = indirect;
        } else if (parent < 0) {
            if (word || slot+width > 32 || slot+width > user_data.size())
                throw Error{"invalid_scalar_descriptor_slot", slot, 0, 0, "resource"};
            source = user_data.subspan(slot,width);
            if (pred && pred->op == ScalarCompare::entry_pair_gt_zero &&
                !std::ranges::equal(source,pred->entry))
                throw Error{"stale_scalar_predicate",slot};
        } else {
            if (unsigned(parent) >= resolved.size() || reads[parent].sgpr != slot ||
                word > 16 || word+width > resolved[parent].size()/4)
                throw Error{"invalid_scalar_parent", slot, 0, 0, "resource"};
            std::memcpy(indirect.data(), resolved[parent].data()+word*4, width*4);
            source = indirect;
        }
        Address base;
        if (raw) {
            base = source[0] | (Address(source[1]) << 32);
            if (!base || base % 4) throw Error{"invalid_scalar_pointer", slot, base, bytes, "resource"};
            check_resource_range(base, Address(offset)+bytes);
        } else {
            const Float4Buffer view(source, source[2]);
            base = view.address();
            if (offset > view.size_bytes() || bytes > view.size_bytes()-offset)
                throw Error{"buffer_bounds", slot, base, bytes, "resource"};
        }
        if (offset % 4)
            throw Error{"unaligned_buffer", slot, base+offset, bytes, "resource"};

        const bool prefix = r.prefix();
        const Address start = prefix ? base : base+offset;
        const std::size_t length = (prefix ? std::size_t(offset) : 0)+bytes;
        auto& range = slots[output];
        if (range.bytes && range.base != start)
            throw Error{"scalar_slot_conflict", output, start, length, "resource"};
        range = {start, std::max(range.bytes,length)};
        resolved.push_back(resource_range(base+offset,bytes,memory));
        if (pred) {
            Word bits;
            std::memcpy(&bits,resolved.back().data()+pred->word*4,sizeof(bits));
            const bool result = unsigned_count(pred->op)
                ? bits != 0 : compare_scalar_f32(pred->op,bits);
            if (result != pred->expected)
                throw Error{"stale_scalar_predicate",slot};
        }
        if (expected) {
            if (!r.zero_f32_source()) throw Error{"invalid_scalar_predicate",slot};
            Word bits;
            std::memcpy(&bits,resolved.back().data(),sizeof(bits));
            if (scalar_zero_f32(bits) != *expected)
                throw Error{"stale_scalar_predicate",slot};
        }
    }
    std::vector<Bound> bindings;
    for (unsigned i = 0; i < slots.size(); ++i)
        if (slots[i].bytes)
            bindings.push_back({i, resource_range(slots[i].base, slots[i].bytes, memory)});
    return bindings;
}

// Offset expressions index logical SMEM requests. A reused Metal slot
// may cover multiple reads, including a prefix before the requested bytes.
inline uint32_t resolve_word(const ScalarOffset& expr, std::span<const Read> reads,
                             std::span<const Bound> buffers, std::span<const uint32_t> user) {
    std::vector<std::span<const uint8_t>> sources;
    for (const auto& read : reads) {
        const auto b = std::ranges::find(buffers,read.slot,&Bound::slot);
        const auto start = read.prefix() ? read.offset : 0u;
        if (b == buffers.end() || start > b->data.size() || read.bytes > b->data.size()-start)
            throw ps5::gpu::Error{"invalid_scalar_offset_source",read.slot};
        sources.push_back(b->data.subspan(start,read.bytes));
    }
    return expr.resolve(user,sources);
}

// A direct scalar pair can share its Metal slot with longer prefixes.
// Keep the logical request index and the complete descriptor. The bound
// word is always the high DWORD, independent of the uploaded prefix size.
struct ScalarFloatSource {
    unsigned load, root, slot, offset, bits, mode;
    std::array<uint32_t,4> view;
    bool operator==(const ScalarFloatSource&) const = default;

    static bool direct_pair(const Read& r) {
        return r.prefix() && r.parent == -1 && !r.parent_word && !r.program && r.bytes == 8 &&
               !r.predicate && !r.expected_zero_f32 && !(r.offset & 3);
    }
    static bool supported(std::optional<unsigned> mode) {
        return mode && *mode <= 255 && !(*mode & 3u); // binary32 round-to-nearest
    }

    // Check identity before following changed pointers or touching a
    // resource from the previously selected path.
    void validate(std::span<const Read> reads, std::span<const uint32_t> users,
                  std::optional<unsigned> current) const {
        using ps5::gpu::Error;
        if (!supported(current) || *current != mode)
            throw Error{"invalid_loop_float_mode",load};
        if (load >= reads.size() || !direct_pair(reads[load]) ||
            reads[load].sgpr != root || reads[load].slot != slot || reads[load].offset != offset)
            throw Error{"invalid_loop_scalar_request",load};
        if (root > 28 || root+4 > users.size() || !std::ranges::equal(view,users.subspan(root,4)))
            throw Error{"stale_loop_descriptor",load};
    }

    void verify_word(std::span<const Read> reads, std::span<const Bound> buffers,
                     std::span<const uint32_t> users) const {
        const ScalarOffset high{{{ScalarOffset::loaded,load,1}}};
        if (resolve_word(high,reads,buffers,users) != bits)
            throw ps5::gpu::Error{"stale_loop_scalar",load};
    }
};

inline bool ScalarMemory::specialize_compare_f32(ScalarCompare op, unsigned reg,
        std::span<Read> reads, std::span<const uint32_t> users,
        std::span<const ps5::gpu::Snapshot> memory) const {
    check(supports_compare_f32(op,reg,reads));
    const auto& src = regs[reg];
    auto& request = reads[src.load];
    // Bind only through the defining request, before adding the selected arm.
    const auto prior = reads.first(src.load+1);
    const auto buffers = archive_graphics::bind(prior,users,memory);
    const bool result = compare_scalar_f32(op,resolve_word(value(reg),prior,buffers,users));
    request.predicate = ScalarPredicate{op,src.word,result};
    return result;
}

inline bool ScalarMemory::specialize_zero_f32(unsigned reg, std::span<Read> reads,
        std::span<const uint32_t> users, std::span<const ps5::gpu::Snapshot> memory) const {
    check(reg < general && !regs[reg].pending);
    const auto& src = regs[reg];
    check(src.load >= 0 && unsigned(src.load) < reads.size() && src.word == 0);
    auto& request = reads[src.load];
    check(request.zero_f32_source());
    // Resolve the logical request, even when a larger prefix shares its slot.
    const auto prior = reads.first(src.load+1);
    const auto buffers = archive_graphics::bind(prior,users,memory);
    const bool zero = scalar_zero_f32(resolve_word(value(reg),prior,buffers,users));
    request.expected_zero_f32 = zero;
    return zero;
}

// Resolve a texture or sampler descriptor against the same stage's validated
// bindings. This copies only the descriptor words, never the texture data.
template <unsigned N>
inline std::array<uint32_t,N> descriptor(DescriptorRef ref, std::span<const Read> reads,
                                        std::span<const Bound> bindings,
                                        std::span<const uint32_t> user_data) {
    static_assert(N == 4 || N == 8);
    auto check = [&](bool ok) {
        if (!ok) throw ps5::gpu::Error{"invalid_graphics_descriptor", ref.word, 0, N*4, "resource"};
    };
    std::array<uint32_t,N> result{};
    if (!ref.computed.empty()) {
        check(N == 4 && ref.computed.size() == N && ref.load == -2 && ref.word == 0);
        for (unsigned n = 0; n < N; ++n) result[n] = resolve_word(ref.computed[n],reads,bindings,user_data);
    } else if (ref.load == -1) {
        check(ref.word <= 32-N && ref.word+N <= user_data.size());
        std::copy_n(user_data.begin()+ref.word, N, result.begin());
    } else {
        check(ref.load >= 0 && unsigned(ref.load) < reads.size());
        const auto& r = reads[ref.load];
        check(ref.word <= 16-N && (ref.word+N)*4 <= r.bytes);
        const auto binding = std::ranges::find(bindings, r.slot, &Bound::slot);
        const std::size_t start = (r.prefix() ? r.offset : 0) + std::size_t(ref.word)*4;
        check(binding != bindings.end() && start+sizeof(result) <= binding->data.size());
        std::memcpy(result.data(), binding->data.data()+start, sizeof(result));
    }
    return result;
}

// Verify the complete structured V# before exposing a dynamic index to
// Metal. Only identity 32-bit lanes need no format conversion. An untyped
// load can span several words but may not cross a record boundary.
inline ps5::gpu::BufferView indexed_view(const IndexedBuffer& request,
        const std::array<uint32_t,4>& words, std::span<const ps5::gpu::Snapshot> memory,
        std::span<const Read> reads = {}, std::span<const Bound> buffers = {},
        std::span<const uint32_t> users = {}, unsigned vertex_count = 0) {
    using namespace ps5::gpu;
    const Address base = words[0] | (Address(words[1] & 65535) << 32);
    const Word stride = words[1] >> 16, count = words[2];
    if (!base || base % 4 || stride >= 0x4000 || stride % 4)
        throw Error{"invalid_indexed_buffer", 0, base, 0, "resource"};
    if (const auto& p = request.descriptor.program) {
        // OOB_SELECT=1 checks only the index (zero here). Require a
        // zero-based contiguous draw and prove id*8 + immediate + XY
        // without wrapping either the byte offset or the guest address.
        if (request.typed != TypedFormat::float_xy || request.formatted_words != 2 ||
            request.base_offset || stride || words[3] != 0x10005004 ||
            words != descriptor<4>(request.descriptor,reads,buffers,users))
            throw Error{"unsupported_buffer_control",3,base,0,"resource"};
        if (base != p->address || !p->contains(0,count) || count % 4 || !vertex_count ||
            request.formatted_offset > 4095 || request.formatted_offset % 4 ||
            request.extent != request.formatted_offset+8 ||
            Address(vertex_count-1)*8 + request.extent > count ||
            !std::ranges::any_of(memory,[&](const auto& m) {
                return m.address == p->owner && m.data.size() == p->size;
            }))
            throw Error{"buffer_bounds",2,base,request.extent,"resource"};
        resource_range(p->owner,p->size,memory);
        return {base,0,count,resource_range(base,count,memory)};
    }
    // Keep typed views separate even when the same SGPRs are used for
    // both MTBUF and MUBUF. Typed vectors require exact identity routing.
    const auto control = words[3];
    const bool scalar = control == 0x14204 || control == 0x1014fac;
    const bool rgba = control == 0x4dfac;
    const auto lanes = request.formatted_words;
    const auto valid = [&] {
        if (request.typed != TypedFormat::none && request.base_offset) return false;
        switch (request.typed) {
        case TypedFormat::none: return (scalar && lanes <= 1) || (rgba && lanes <= 4);
        case TypedFormat::float_x:
            // R32_FLOAT supplies its own format. Only X must route from X.
            return !lanes && (scalar || rgba || control == 0x16204 || control == 0x16fac);
        case TypedFormat::float_xy: return control == 0x40fac && lanes == 2;
        case TypedFormat::float_xyzw: return rgba && lanes >= 2 && lanes <= 4;
        }
        return false;
    };
    if (!valid()) throw Error{"unsupported_buffer_control", 3, base, 0, "resource"};
    const unsigned format_bytes = rgba ? 16u : control == 0x40fac ? 8u : 4u;
    const Address bytes = Address(stride)*count;
    // A formatted read may select only the first lanes of a full float4.
    // Prove that the entire format fits, including its immediate offset.
    const auto offset = request.base_offset ? resolve_word(request.base_offset,reads,buffers,users) : 0u;
    if (!count || !request.extent || request.extent % 4 || offset % 4 || offset > stride ||
        request.extent > stride-offset ||
        (request.formatted_words && (request.formatted_offset > stride-offset ||
         format_bytes > stride-offset-request.formatted_offset)) || bytes > UINT32_MAX)
        throw Error{"buffer_bounds", 2, base, request.extent, "resource"};
    const auto contents = resource_range(base,bytes,memory);
    return {base+offset, stride, count, contents.subspan(offset)};
}
}
