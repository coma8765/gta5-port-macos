#include "runtime/smem_plan.hpp"
#include "gpu/draw_requirements.hpp"

#include <bit>
#include <bitset>
#include <map>
#include <new>

namespace ps5::runtime::smem {
// Record the visit order including revisits. No user values, descriptor
// addresses, ranges or copied shader bytes are kept in this table.
struct SiteTable {
    struct Site {
        gpu::Word pc, users;
        std::bitset<108> outstanding;
    };
    struct Entry {
        std::size_t resource, start, count, first, last, work;
        bool tags, compared;
    };
    const gpu::SubmissionCapture& source;
    std::array<Site, 512> visits;
    std::array<Entry, 64> keys;
    std::size_t size{}, used{};
    bool complete{};

    explicit SiteTable(const gpu::SubmissionCapture& capture) : source(capture) {}
    const Entry* match(std::size_t index, std::size_t start, std::size_t users,
                       const gpu::Resource& current) {
        for (std::size_t i = 0; i < size; ++i) {
            auto& key = keys[i];
            if (key.resource != index || key.start != start || key.count != users) continue;
            // Each pass has one immutable resource vector. Re-establish
            // equality on the first use of the key in every full pass.
            if (!key.compared) {
                if (source.resources[index] != current) return nullptr;
                key.compared = true;
            }
            return &key;
        }
        return nullptr;
    }

    void add(std::size_t pc, gpu::Word users, std::bitset<108> pending, gpu::Word op) {
        auto& key = keys[size];
        if (key.last >= visits.size()) {
            key.last = visits.size() + 1; // never publish a truncated list
            return;
        }
        visits[key.last++] = {gpu::Word(pc), users, pending};
        key.tags |= op < 8 && (1u << (op & 7)) >= 4;
    }
};

namespace {
using gpu::Word;
using gpu::Address;
using gpu::Error;

// GFX10 wave64, RDNA 1.0 ISA, scalar and vector instruction encodings.
// Track only unchanged entry SGPRs. A load may overwrite its own base.
// Follow only complete descriptors from validated, materialized direct reads.
struct Budget {
    std::size_t words = 1u << 20;
    std::size_t work = 1u << 20;
};
constexpr std::size_t max_words = 65536;
constexpr std::size_t max_reads = 4096;


struct Provenance {
    Word users = UINT32_MAX;
    // An outstanding writer on either incoming path may still complete.
    // Keep this independent of descriptor tags and intervening ALU kills.
    std::bitset<108> outstanding{};
    // Only a whole, aligned quartet can supply a buffer descriptor.
    std::array<Address, 26> descriptors{};
    bool join(const Provenance& other) {
        const auto old = *this;
        users &= other.users;
        outstanding |= other.outstanding;
        for (std::size_t i = 0; i < descriptors.size(); ++i)
            if (descriptors[i] != other.descriptors[i]) descriptors[i] = 0;
        return users != old.users || descriptors != old.descriptors ||
               outstanding != old.outstanding;
    }
};

// One frame-plan pass owns its storage. Only the small flags need clearing
// per draw. First reach assigns the whole incoming state before any join
// or pending read. No shader bytes, addresses or analysis results are cached.
struct Scratch {
    struct Flags { bool reached{}, payload{}; };
    struct Reference { Provenance& incoming; bool& reached; bool& payload; };
    std::vector<Provenance> states;
    std::vector<Flags> flags;
    std::vector<std::size_t> pending;

    void reset(std::size_t words) {
        if (states.size() < words) states.resize(words);
        flags.assign(words, Flags{});
        pending.clear();
    }
    Reference operator[](std::size_t i) {
        return {states[i], flags[i].reached, flags[i].payload};
    }
};

// The planner checks alignment, allocation size, each instruction and
// extension index before reading. Use the existing little-endian reader
// directly on the immutable resource, without aliasing bytes as Word*.
struct RegisteredWords {
    const gpu::Resource& resource;
    std::size_t size() const { return resource.bytes.size() / 4; }
    Word operator[](std::size_t i) const {
        return Word(gpu::fragment_resource::read(resource, i * 4, 4));
    }
};

template<class Code = std::span<const Word>>
struct Planner {
    Code code;
    std::span<const Word> users;
    Budget& budget;
    Plan& out;
    bool storage;
    bool direct_only{};
    std::span<const gpu::Snapshot> snapshots{};
    std::size_t pc{};
    Provenance live{};
    SiteTable* record{};

    void kill(Word first, Word width = 2) {
        for (auto i = first/4; i < live.descriptors.size() && i*4 < first+width; ++i)
            live.descriptors[i] = 0;
        if (first < 32) live.users &= ~(((1u << width) - 1) << first);
    }
    Word user(Word i) const {
        if (i >= users.size() || !(live.users & (1u << i)))
            throw Error{"smem_unknown_source", pc};
        return users[i];
    }
    Word extension() const {
        if (pc + 1 >= code.size()) throw Error{"truncated_shader", pc};
        return code[pc + 1];
    }

    std::array<Word,4> descriptor(Word base) const {
        if (base % 4 || base/4 >= live.descriptors.size())
            throw Error{"invalid_buffer_descriptor", pc};
        const auto address = live.descriptors[base/4];
        if (!address) return {user(base), user(base+1), user(base+2), user(base+3)};
        for (Word i = base; i < base + 4; ++i)
            if (live.outstanding[i]) throw Error{"smem_missing_wait", pc};
        const auto bytes = gpu::resource_range(address, 16, snapshots);
        std::array<Word,4> result{};
        for (unsigned i = 0; i < bytes.size(); ++i)
            result[i/4] |= Word(bytes[i]) << (8*(i%4));
        return result;
    }

    std::optional<Range> load(Word w) {
        const Word ext = extension(), op = (w >> 18) & 255;
        const Word base = (w & 63) * 2, dst = (w >> 6) & 127;
        // Only ordinary loads with nonnegative signed displacement,
        // no cache-policy, fault or reserved bits.
        if ((w & 0x3e000) || (ext & 0x01f00000) || op > 12 || (op & 7) > 4)
            throw Error{"unsupported_smem", pc};
        const Word width = 1u << (op & 7);
        if (dst + width > 108 || (dst < 106 && dst + width > 106) || dst % std::min(width, 4u))
            throw Error{"smem_destination", pc};
        for (Word i = dst; i < dst + width; ++i)
            if (live.outstanding[i]) throw Error{"smem_pending_write", pc};
        if (direct_only && op >= 8) {
            for (Word i = dst; i < dst + width; ++i) live.outstanding.set(i);
            kill(dst, width);
            return {};
        }
        const Word soffset = ext >> 25;
        // A varying offset has no exact host address here. Permit only
        // bounded storage with a validated descriptor. The Metal consumer
        // still has to prove its SPIR-V array-length guard independently.
        const bool dynamic = storage && op >= 8 && soffset == 106;
        const Address offset = (ext & 0x1fffff) + Address(soffset == 125 || dynamic ? 0 : user(soffset));
        const std::size_t bytes = width * sizeof(Word);
        if (offset % 4 || offset > UINT32_MAX) throw Error{"invalid_interval", pc};
        Range result{};
        if (op < 8) {
            const Address pointer = user(base) | (Address(user(base + 1)) << 32);
            if (!pointer || pointer % 4) throw Error{"invalid_interval", pc};
            gpu::check_resource_range(pointer, offset + bytes);
            result = {pointer + offset, bytes, pointer};
        } else {
            const auto words = descriptor(base);
            const gpu::Float4Buffer buffer(words, words[2]);
            if (offset + bytes > buffer.size_bytes()) throw Error{"buffer_bounds", pc};
            result = {buffer.address() + offset, bytes};
            // Metal binds storage from the descriptor base. The phase view
            // must also cover the complete record used by first-draw capture.
            if (storage) {
                result = {buffer.address(), std::size_t(offset + bytes)};
                if (dynamic || buffer.records() == gpu::phase_buffer_records)
                    result.bytes = buffer.size_bytes();
            }
        }
        for (Word i = dst; i < dst + width; ++i) live.outstanding.set(i);
        kill(dst, width);
        if (op < 8 && !direct_only && width >= 4)
            for (Word i = 0; i < width; i += 4)
                live.descriptors[(dst+i)/4] = result.address + 4*i;
        return result;
    }

    // Decode the boundary and invalidate possible scalar destinations.
    // No vector values or condition bits are used to authorize addresses.
    unsigned ordinary(Word w) {
        const Word src = w & 511, dst = (w >> 16) & 127;
        if (!(w >> 31)) {
            const auto op = w >> 25;
            const bool extra = src == 249 || src == 250 || src == 255 || src == 233 || src == 234;
            const bool k = op == 32 || op == 33 || op == 44 || op == 45 || op == 55 || op == 56;
            if (k && extra) throw Error{"unsupported_vector_literal", pc};
            if (op == 63 && ((w >> 9) & 255) == 2) kill((w >> 17) & 255, 1);
            if (op == 62 && src == 249 && (extension() & 0x8000)) kill((extension() >> 8) & 127);
            return 1 + (extra || k);
        }
        if (w >> 30 == 2) {
            const Word family = (w >> 23) & 127;
            if (family == 125) { // SOP1
                const Word op = (w >> 8) & 255;
                if (op < 3 || op > 46 || (op >= 32 && op <= 35))
                    throw Error{"unsupported_scalar_control", pc};
                kill(dst, (op == 3 || op == 11) ? 1 : 2);
                return 1 + ((w & 255) == 255);
            }
            if (family >= 96 && family < 125) { // SOPK, exclude calls and register writes
                if (family - 96 > 15) throw Error{"unsupported_scalar_control", pc};
                kill(dst, 1);
                return 1;
            }
            if (family != 126) { // SOP2. SOPC only writes SCC.
                if (family > 55) throw Error{"unsupported_scalar_control", pc};
                kill(dst);
            }
            return 1 + ((w & 255) == 255 || ((w >> 8) & 255) == 255);
        }
        switch (w >> 26) {
        case 0x32: return 1; // VINTRP
        case 0x33: // VOP3P
        case 0x35: { // VOP3
            const Word op = (w >> 16) & 1023, operands = extension();
            if (w >> 26 == 0x35) {
                if (op < 256 || op == 0x182 || op == 0x360) kill(w & 255);
                if ((op >= 0x128 && op <= 0x12a) || op == 0x16d || op == 0x16e ||
                    op == 0x176 || op == 0x177 || op == 0x30f || op == 0x310 || op == 0x319)
                    kill((w >> 8) & 127);
            }
            return 2 + ((operands & 511) == 255 || ((operands >> 9) & 511) == 255 ||
                        ((operands >> 18) & 511) == 255);
        }
        case 0x36: case 0x37: case 0x38: case 0x3a: case 0x3e: return 2;
        case 0x3c: return 2 + ((w >> 1) & 3); // MIMG NSA words
        default: throw Error{"unsupported_shader_encoding", pc};
        }
    }

    void issue(Word w, std::map<std::size_t, Range>& reads) {
        if (auto range = load(w)) reads.insert_or_assign(pc, *range);
        if (reads.size() + out.size() > max_reads) throw Error{"planner_budget", pc};
    }

    bool replay(const SiteTable& table, const SiteTable::Entry& key) {
        // The full walker can create value-dependent descriptor joins.
        // Rerun it whenever any direct instruction could write a tag.
        if ((!direct_only && key.tags) || key.work > budget.work) return false;
        std::map<std::size_t, Range> reads;
        try {
            for (auto i = key.first; i < key.last; ++i) {
                const auto& site = table.visits[i];
                pc = site.pc;
                live.users = site.users;
                live.outstanding = site.outstanding;
                issue(code[pc], reads);
            }
        } catch (const Error&) {
            return false; // ordinary walk determines the exact first error
        }
        budget.words -= code.size();
        budget.work -= key.work;
        for (const auto& [at, range] : reads) out.push_back(range);
        return true;
    }

    void borrowed(std::size_t index, std::size_t start, SiteTable& table, ProgramCopies& copies,
                  Scratch* scratch) {
        if (const auto* key = table.match(index, start, users.size(), code.resource)) {
            // A failed replay must not change the walker's initial state.
            auto trial = *this;
            if (trial.replay(table, *key)) {
                ++copies.site_hits;
                copies.site_work += key->work - (key->last - key->first);
                return;
            }
        } else if (direct_only && table.size < table.keys.size()) {
            table.keys[table.size] = {index, start, users.size(), table.used, table.used, 0, false, true};
            record = &table;
        }
        const auto before = budget.work;
        walk(start/4, scratch);
        if (record) {
            auto& key = table.keys[table.size];
            if (key.last <= table.visits.size()) {
                key.work = before - budget.work;
                table.used = key.last;
                ++table.size;
            }
        }
    }

    void walk(std::size_t entry, Scratch* scratch = nullptr) {
        if (users.size() > 32) throw Error{"stage_user_count_overflow", entry};
        if (code.size() > max_words || code.size() > budget.words)
            throw Error{"planner_code_budget", entry};
        budget.words -= code.size();
        if (entry >= code.size()) throw Error{"fragment_entry_outside_code", entry};
        if (scratch) {
            scratch->reset(code.size());
            return visit(entry, *scratch, scratch->pending);
        }
        struct Node { Provenance incoming{}; bool reached{}, payload{}; };
        std::vector<Node> nodes(code.size());
        std::vector<std::size_t> pending;
        visit(entry, nodes, pending);
    }

    void visit(std::size_t entry, auto& nodes, std::vector<std::size_t>& pending) {
        // Intersect unchanged registers at every join. Revisiting a block
        // can only lose proofs. Reject branches into decoded payload words.
        unsigned instructions = 0, steps = 0;
        auto enqueue = [&](std::size_t at) {
            if (at >= code.size() || nodes[at].payload) throw Error{"planner_branch_target", pc};
            auto&& node = nodes[at];
            if (node.reached) {
                if (!node.incoming.join(live)) return;
            } else {
                if (++instructions > 16384) throw Error{"planner_instruction_budget", at};
                node.incoming = live;
                node.reached = true;
            }
            pending.push_back(at);
        };
        enqueue(entry);
        std::map<std::size_t, Range> reads;
        bool ended = false;
        while (!pending.empty()) {
            pc = pending.back();
            pending.pop_back();
            if (++steps > 65536 || !budget.work) throw Error{"planner_work_budget", pc};
            --budget.work;
            live = nodes[pc].incoming;
            const Word w = code[pc];
            unsigned length = 1;
            if (w >> 26 == 0x3d) {
                if (record) record->add(pc, live.users, live.outstanding, (w >> 18) & 255);
                issue(w, reads);
                length = 2;
            } else if ((w & 0xff800000) == 0xbf800000) { // SOPP
                const Word op = (w >> 16) & 127;
                if (op == 12 && (w & 0x3f00) == 0) // S_WAITCNT lgkmcnt(0)
                    live.outstanding.reset();
                if (op == 1) {
                    ended = true;
                    continue;
                }
                if (op == 2 || (op >= 4 && op <= 9)) {
                    const auto target = int64_t(pc) + 1 + std::bit_cast<int16_t>(uint16_t(w));
                    if (target < 0) throw Error{"planner_branch_target", pc};
                    enqueue(std::size_t(target));
                    if (op == 2) continue;
                } else if (op != 0 && op != 12 && op != 32 && op != 33) {
                    throw Error{"unsupported_scalar_control", pc};
                }
            } else length = ordinary(w);
            if (length > code.size() - pc) throw Error{"truncated_shader", pc};
            for (unsigned i = 1; i < length; ++i) {
                if (nodes[pc+i].reached) throw Error{"planner_branch_target", pc+i};
                nodes[pc+i].payload = true;
            }
            enqueue(pc + length);
        }
        if (!ended) throw Error{"missing_fragment_end", entry};
        for (const auto& [at, range] : reads) out.push_back(range);
    }
};
}

Plan plan_program(std::span<const Word> code, std::size_t entry, std::span<const Word> users) {
    Budget budget;
    Plan out;
    Planner<>{code, users, budget, out, false}.walk(entry);
    return out;
}

static Plan frame_plan(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame,
                       bool direct_only, ProgramCopies* copies = nullptr, Scratch* scratch = nullptr,
                       SiteTable* sites = nullptr) {
    using namespace gpu::fragment_resource;
    validate_capture(capture);
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    Plan out;
    Budget budget;
    std::size_t draws = 0;
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<gpu::CommandEvent>(&event);
        if (!draw || draw->kind != gpu::CommandKind::draw) continue;
        if (++draws > gpu::max_generic_audit_draws) throw Error{"draw_audit_limit", draw->offset};
        const auto program = lookup(capture, reduced_draw_binding(capture, *draw, false), false, true);
        const auto config = draw->get(0x2c0b);
        if (!config) throw Error{"missing_fragment_user_count", draw->offset};
        const Word count = ((*config >> 1) & 31) | (((*config >> 27) & 1) << 5);
        if (count > 32 || (*config >> 28)) throw Error{"invalid_fragment_user_count", draw->offset};
        std::array<Word, 32> users{};
        for (Word i = 0; i < count; ++i) {
            const auto value = draw->get(0x2c0c + i);
            if (!value) throw Error{"missing_fragment_user_word", draw->offset};
            users[i] = *value;
        }
        const auto& resource = program.resource;
        const auto start = program.binding.entry() - resource.address;
        if ((start | resource.bytes.size()) % 4) throw Error{"unaligned_code", draw->offset};
        const auto words = resource.bytes.size() / 4;
        if (words > max_words || words > budget.words) throw Error{"planner_code_budget", draw->offset};
        if (copies) {
            Planner<RegisteredWords> planner{{resource}, std::span(users).first(count), budget,
                                             out, true, direct_only, snapshots};
            if (sites) {
                const auto index = std::size_t(&resource - capture.resources.data());
                planner.borrowed(index, start, *sites, *copies, scratch);
            } else planner.walk(start/4, scratch);
            ++copies->avoided;
            copies->bytes += resource.bytes.size();
        } else {
            std::vector<Word> code(words);
            for (std::size_t i = 0; i < words; ++i) code[i] = Word(read(resource, i*4, 4));
            Planner<>{code, std::span(users).first(count), budget, out, true, direct_only, snapshots}.walk(start/4);
        }
    }
    if (!draws) throw Error{"missing_draw", 0};
    return out;
}

ProgramSites::ProgramSites(gpu::SubmissionCapture capture)
    : registered(std::move(capture)), sites(new (std::nothrow) SiteTable(registered)) {}
ProgramSites::~ProgramSites() = default;

Plan ProgramSites::roots(const gpu::FrameCommands& frame, ProgramCopies& copies, bool reuse_scratch) {
    if (sites) {
        sites->size = sites->used = 0;
        sites->complete = false;
    }
    Scratch scratch;
    auto out = frame_plan(registered, frame, true, &copies, reuse_scratch ? &scratch : nullptr, sites.get());
    if (sites) sites->complete = true;
    return out;
}

Plan ProgramSites::ranges(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame,
                          ProgramCopies& copies, bool reuse_scratch) {
    if (sites) for (std::size_t i = 0; i < sites->size; ++i) sites->keys[i].compared = false;
    Scratch scratch;
    return frame_plan(capture, frame, false, &copies, reuse_scratch ? &scratch : nullptr,
                      sites && sites->complete ? sites.get() : nullptr);
}

Plan plan_borrowed(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame,
                   bool direct_only, ProgramCopies& copies, bool reuse_scratch) {
    Scratch scratch;
    return frame_plan(capture, frame, direct_only, &copies, reuse_scratch ? &scratch : nullptr);
}

Plan roots(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame) {
    return frame_plan(capture, frame, true);
}

Plan plan(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame) {
    return frame_plan(capture, frame, false);
}
}
