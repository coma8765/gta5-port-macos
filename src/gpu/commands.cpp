#include "gpu/commands.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/sync.hpp"

#include <algorithm>
#include <bitset>
#include <limits>
#include <string_view>

namespace ps5::gpu {
void Error::at_word(const char* where, std::span<const Word> words) {
    stage = where;
    if (offset < words.size()) operation = words[offset];
}

void Error::locate(Address commands, Address vertex, Address fragment) {
    if (!stage || !operation) return;
    const std::string_view name(stage);
    Address base;
    if (name == "packet") base = commands;
    else if (name == "vertex") base = vertex;
    else if (name == "fragment") base = fragment;
    else return;
    if (offset <= (std::numeric_limits<Address>::max() - base) / sizeof(Word))
        word_address = base + offset * sizeof(Word);
}

namespace {
void check_range(Address address, std::size_t bytes, std::size_t offset) {
    if (bytes && bytes - 1 > std::numeric_limits<Address>::max() - address)
        throw Error{"range_overflow", offset, address, bytes};
}

class Memory {
    std::vector<Snapshot> ranges;
public:
    explicit Memory(std::span<const Snapshot> input) try {
        if (input.size() > 65536) throw Error{"snapshot_limit", 0};
        for (auto range : input) {
            if (range.data.empty()) continue;
            check_range(range.address, range.data.size(), 0);
            ranges.push_back(range);
        }
        std::ranges::sort(ranges, {}, &Snapshot::address);
        for (std::size_t i = 1; i < ranges.size(); ++i) {
            const auto& prev = ranges[i-1];
            if (ranges[i].address - prev.address < prev.data.size())
                throw Error{"overlapping_snapshot", 0, ranges[i].address};
        }
    } catch (Error& e) {
        e.stage = "resource";
        throw;
    }

    void read(Address address, std::span<uint8_t> out, std::size_t offset) const {
        check_range(address, out.size(), offset);
        auto it = std::ranges::upper_bound(ranges, address, {}, &Snapshot::address);
        if (it != ranges.begin()) --it;
        while (!out.empty()) {
            if (it == ranges.end() || address < it->address || address - it->address >= it->data.size())
                throw Error{"missing_range", offset, address, out.size()};
            auto data = it->data.subspan(address - it->address);
            const auto n = std::min(data.size(), out.size());
            std::copy_n(data.begin(), n, out.begin());
            out = out.subspan(n);
            if (!out.empty()) address += n;
            ++it;
        }
    }
};

Packet next_packet(std::span<const Word> words, std::size_t& cursor) {
    const auto offset = cursor;
    const Word header = words[offset];
    if ((header >> 30) != 3) throw Error{"expected_type3", offset};
    const auto length = 2 + ((header >> 16) & 0x3fff);
    if (length > words.size() - offset) throw Error{"truncated_packet", offset};
    cursor += length;
    return {offset, (header >> 8) & 0xff, words.subspan(offset + 1, length - 1)};
}

Address pointer(std::span<const Word> words) {
    return (Address(words[1]) << 32) | words[0];
}

void validate(Packet& p, const Memory& memory, std::size_t& budget) {
    const auto w = p.payload;
    switch (p.opcode) {
    case 0x9f: // CX
    case 0x63: // SH
    case 0x64: { // UC
        if (w.size() != 4 || w[2] != 0x80000000 || (w[0] & 3) || !w[3] || w[3] > 0x3fff)
            throw Error{"unsupported_table", p.offset};
        p.address = pointer(w);
        const auto bytes = 8 * w[3];
        if (bytes > budget) throw Error{"table_limit", p.offset};
        budget -= bytes;
        std::vector<uint8_t> data(bytes);
        memory.read(p.address, data, p.offset);
        for (std::size_t i = 0; i < bytes; i += 4)
            p.pairs.push_back(data[i] | (Word(data[i+1]) << 8) |
                              (Word(data[i+2]) << 16) | (Word(data[i+3]) << 24));
        break;
    }
    case 0x76:
        if (w.size() < 2 || w[0] >= 0x400 || w.size()-1 > 0x400 - w[0])
            throw Error{"unsupported_sh_range", p.offset};
        p.first_register = 0x2c00 + w[0];
        break;
    case 0x2d:
        if (w.size() != 2) throw Error{"invalid_draw", p.offset};
        break;
    case 0x49:
        if (w.size() != 7) throw Error{"invalid_release", p.offset};
        break;
    }
}
}

std::vector<Packet> inspect(Submission input, RegisterTables tables) try {
    if (input.words.size() > 65536) throw Error{"invalid_count", 0, 0, 0, "metadata"};
    std::vector<Packet> stream;
    for (std::size_t cursor = 0; cursor < input.words.size();)
        stream.push_back(next_packet(input.words, cursor));
    const Memory memory(input.snapshots);
    std::size_t budget = 65536 * sizeof(Word); // bound repeated table expansion
    for (auto& p : stream) {
        const bool cx_or_sh = p.opcode == 0x9f || p.opcode == 0x63;
        if (cx_or_sh && tables == RegisterTables::c1_uc_only) continue;
        if ((cx_or_sh || p.opcode == 0x64) && (input.words[p.offset] & 0xff))
            throw Error{"unsupported_table", p.offset};
        // AnyPS5 Pm4::Validate and ReadIndirectRegisters allow an aligned
        // backing address with zero pairs in all three banks. Such lists
        // reference no bytes and cannot establish a new shader binding.
        if (tables == RegisterTables::indexed && (cx_or_sh || p.opcode == 0x64) &&
            p.payload.size() == 4 &&
            !(p.payload[0] & 3) && p.payload[2] == 0x80000000 && !p.payload[3]) continue;
        validate(p, memory, budget);
    }
    return stream;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}

// Bank-relative indices in the generated fixtures. Keep the three banks
// disjoint even if a malformed table tries to write past the last register.
namespace {
constexpr Word sh = 0x2c00, cx = 0xa000, uc = 0xc000;
constexpr Word bank_size = 0x400;

// A split CX restore may bind depth and color in consecutive lists.
// Require two independent, nonempty tables. Neither repeated restore
// packets nor skipped invalid register pairs can extend the flush proof.
bool split_context_restore(const Packet& a, const Packet& b) {
    if (a.pairs.empty() || b.pairs.empty()) return false;
    if (a.address < b.address ? b.address-a.address < a.pairs.size()*sizeof(Word)
                              : a.address-b.address < b.pairs.size()*sizeof(Word)) return false;
    std::bitset<bank_size> first;
    for (size_t i=0; i<a.pairs.size(); i+=2) {
        if (a.pairs[i] >= bank_size) return false;
        first.set(a.pairs[i]);
    }
    for (size_t i=0; i<b.pairs.size(); i+=2)
        if (b.pairs[i] >= bank_size || first.test(b.pairs[i])) return false;
    return true;
}
}

struct RegisterFile {
    // At most one new page per changed word and one directory per event.
    // Both are bounded by inspect's word and expansion limits.
    static constexpr Word page_size = 64;
    using Page = std::array<std::optional<Word>, page_size>;
    std::array<std::shared_ptr<Page>, 3 * bank_size / page_size> pages;

    static Word index(Word reg) {
        if (reg - sh < bank_size) return reg - sh;
        if (reg - cx < bank_size) return reg - cx + bank_size;
        if (reg - uc < bank_size) return reg - uc + 2 * bank_size;
        return 3 * bank_size;
    }

    std::optional<Word> get(Word reg) const {
        const auto i = index(reg);
        if (i >= 3 * bank_size || !pages[i / page_size]) return {};
        return (*pages[i / page_size])[i % page_size];
    }

    void set(Word reg, Word value) {
        const auto i = index(reg);
        auto& page = pages.at(i / page_size);
        if (!page) page = std::make_shared<Page>();
        else if (page.use_count() > 1) page = std::make_shared<Page>(*page);
        (*page)[i % page_size] = value;
    }
};

std::optional<Word> register_value(const std::shared_ptr<const RegisterFile>& state, Word absolute) {
    return state ? state->get(absolute) : std::nullopt;
}

std::optional<Word> CommandEvent::get(Word absolute) const {
    return register_value(state, absolute);
}

Word CommandEvent::require(Word absolute) const {
    if (auto value = get(absolute)) return *value;
    throw Error{"missing_register", offset, absolute};
}

namespace {
// Decode only the forms emitted by runtime/agc_{event,scratch,patch,acquire}.hpp.
// Compare the entire header, including the special 0x04 flags on both DCB tags.
SyncEvent decode_generic_standalone(const Packet& p, Word header) {
    const auto w = p.payload;
    if (w.size() != 7) throw Error{"invalid_standalone_packet", p.offset};
    std::array<Word, 7> raw{};
    std::ranges::copy(w, raw.begin());
    if (header == 0xc0065800u) {
        if ((w[0] & ~0x86007fc0u) || w[2] > 0xff || w[4] > 0xffffff || w[5] > 0xffff ||
            (w[6] & ~0x7ffffu) || ((w[6] & 0x4000u) && !(w[6] & 0x8000u)))
            throw Error{"invalid_standalone_acquire", p.offset};
        const auto blocks = uint64_t(w[1]) | (uint64_t(w[2]) << 32);
        const auto page = uint64_t(w[3]) | (uint64_t(w[4]) << 32);
        const bool whole = (w[0] & 0x04004000u) != 0;
        if (whole ? (page != 1 || blocks != (uint64_t{1} << 40) - 2) : false)
            throw Error{"invalid_standalone_acquire", p.offset};
        return {SyncOp::standalone_acquire, p.offset, page << 8, blocks << 8,
                uint32_t(w[5]), w[6], w[0], raw, 0};
    }
    if (header == 0xc0064900u) {
        constexpr Word action_mask = 0x3f | 0x700 | 0xfff000 | 0x06000000;
        if ((w[0] & ~action_mask) || (w[1] & ~0xe7030000u) || w[6] > 0x7ffffff)
            throw Error{"invalid_standalone_release", p.offset};
        const auto index = (w[0] >> 8) & 7;
        const auto encoded_action = w[0] & 0x3f;
        const auto control = (w[0] >> 12) & 0xfff;
        if ((index != 5 && index != 6) || (encoded_action >= 0x2f && index != 6) ||
            ((control & 0x300) == 0x100))
            throw Error{"invalid_standalone_release", p.offset};
        const auto address = uint64_t(w[2]) | (uint64_t(w[3]) << 32);
        const auto value = uint64_t(w[4]) | (uint64_t(w[5]) << 32);
        const auto interrupt = (w[1] >> 24) & 7;
        const auto data_select = (w[1] >> 29) & 7;
        const auto bad_alignment = address &&
            ((data_select == 2 || data_select == 3) ? (address % 8 != 0) : (address % 4 != 0));
        if (interrupt == 4 ? (address || value) : (data_select == 5 ? (w[5] != 0) : false) ||
            (interrupt != 4 && bad_alignment))
            throw Error{"invalid_standalone_release", p.offset};
        return {SyncOp::standalone_release, p.offset, address, 0, 0, w[1], w[0], raw, value};
    }
    throw Error{"unsupported_sync", p.offset};
}

SyncEvent decode_sync(const Packet& p, Word header, Address commands) {
    const auto w = p.payload;
    const auto at = p.offset;
    switch (header) {
    case 0xc0004600:
        if (w[0] == 0x410 || w[0] == 46 || w[0] == 44)
            return {SyncOp::event_write, at, 0, 0, w[0]};
        break;
    case 0xc0081000:
        if (std::ranges::all_of(w, [](Word v){ return !v; })) {
            const auto label = (commands + at * 4 + 11) & ~Address{7};
            return {SyncOp::nop, at, label, 32};
        }
        break;
    case 0xc0033700:
        if (w[0] == 0x100200 && !w[3])
            return {SyncOp::write_data, at, pointer(w.subspan(1)), 4, w[3]};
        break;
    case 0xc0064900:
        if ((w[0] == 0x514 || w[0] == 0x52d) && w[1] == 0x20010000 && w[4] == 1 && !w[5] && !w[6])
            return {SyncOp::release_mem, at, pointer(w.subspan(2)), 4, w[4], 0, w[0]};
        break;
    case 0xc0027904:
        if (w[0] == 0x342 && (w[1] >> 16) == 0xc801)
            return {SyncOp::wait_begin, at, (Address(w[1] & 0xffff) << 32) | w[2], 4};
        break;
    case 0xc0053c00:
        if (w[0] == 0x13 && w[3] == 1 && w[4] == UINT32_MAX && w[5] == 0x19)
            return {SyncOp::wait_reg_mem, at, pointer(w.subspan(1)), 4, w[3], w[4]};
        break;
    case 0xc0017904:
        if (w[0] == 0x342 && w[1] == 0xc8000000) return {SyncOp::wait_end, at};
        break;
    case 0xc0065800:
        if (w[0] == 0x80000000 && (w[1] == 1 || w[1] == 2) && !w[2] && w[4] <= 0xff &&
            w[5] == 0x19 && w[6] == 0x9000)
            return {SyncOp::acquire_range, at, pointer(w.subspan(3)) << 8, w[1] * 256, 0, w[6]};
        if (w[0] == 0x7fc0 && w[1] == 0xfffffffe && w[2] == 0xff && w[3] == 1 && !w[4] &&
            w[5] == 0x19 && (w[6] == 0x320 || w[6] == 0xc3a1))
            return {SyncOp::acquire_global, at, 256, pointer(w.subspan(1)) << 8, 0, w[6]};
        break;
    default:
        throw Error{"unsupported_operation", at};
    }
    throw Error{"unsupported_sync", at};
}

}

std::vector<CommandEvent> CommandReducer::reduce(Submission input) {
    return reduce_impl(input, 0, nullptr);
}

IndexedQueue CommandReducer::reduce_indexed(Submission input, Address commands,
                                             IndexedRegisterPolicy registers) {
    // Address zero selects unanchored scratch validation in the standalone
    // decoder. A queue must always validate labels against its actual DCB.
    if (!commands) throw Error{"invalid_command_range", 0, commands, input.words.size_bytes(), "metadata"};
    IndexedQueue queue;
    reduce_impl(input, commands, nullptr, nullptr, FramePolicy::generic, &queue, registers);
    return queue;
}

std::vector<OrderedEvent> CommandReducer::reduce_ordered(Submission input, Address commands, FramePolicy policy) {
    std::vector<OrderedEvent> ordered;
    reduce_impl(input, commands, &ordered, nullptr, policy);
    return ordered;
}

FrameCommands CommandReducer::reduce_frame(Submission input, Address commands, FramePolicy policy) {
    FrameCommands frame{};
    reduce_impl(input, commands, &frame.events, &frame, policy);
    return frame;
}

std::vector<CommandEvent> CommandReducer::reduce_impl(Submission input, Address commands,
                                                       std::vector<OrderedEvent>* ordered,
                                                       FrameCommands* frame, FramePolicy policy,
                                                       IndexedQueue* indexed, IndexedRegisterPolicy registers) try {
    auto current = state;
    std::shared_ptr<RegisterFile> pending;
    std::vector<CommandEvent> events;
    SyncState sync;
    if ((ordered || indexed) && (commands % 4 || commands >= (Address{1} << 48) ||
                                 input.words.size_bytes() > (Address{1} << 48) - commands))
        throw Error{"invalid_command_range", 0, commands, input.words.size_bytes(), "metadata"};
    auto emit = [&](CommandEvent event) {
        if (ordered) ordered->emplace_back(event);
        else events.push_back(event);
        pending.reset();
    };
    const auto packets = inspect(input, indexed ? RegisterTables::indexed : RegisterTables::all);
    std::span<const Packet> body = packets;
    if (frame) {
        const bool reset_packet = !body.empty() && input.words[0] == 0xc0001200;
        if ((!reset_packet && policy != FramePolicy::generic) ||
            (reset_packet && body[0].payload[0] > 15))
            throw Error{"unsupported_frame_reset", 0};
        const size_t flip_index = reset_packet ? 1 : 0;
        const size_t flip_offset = reset_packet ? 2 : 0;
        const size_t prefix_count = flip_index + 1;
        if (body.size() < prefix_count || input.words[flip_offset] != 0xc004105c)
            throw Error{reset_packet ? "unsupported_frame_flip" : "unsupported_frame_reset", flip_offset};
        const auto w = body[flip_index].payload;
        const auto argument = pointer(w.subspan(3));
        // Generic decoding records a positive port and nonnegative slot.
        // Only the consumer has the current registration for this submission.
        const bool valid_request = policy == FramePolicy::generic
            ? w[0] && w[0] <= INT32_MAX && w[1] <= INT32_MAX
            : w[0] == 1 && w[1] <= 1;
        if (!valid_request || w[2] != 1 || argument)
            throw Error{"unsupported_frame_flip", flip_offset};
        if (body.size() == prefix_count) throw Error{"missing_frame_body", input.words.size()};
        frame->reset_state = reset_packet ? body[0].payload[0] : no_frame_reset_packet;
        frame->flip = {body[flip_index].offset, w[0], w[1], w[2], argument};
        current.reset(); // Commit the reset only if the entire body is valid.
        auto packet_count = body.size() - prefix_count;
        if (policy == FramePolicy::generic) {
            const auto& terminal = body.back();
            if (input.words[terminal.offset] == 0xc0021018u) {
                if (terminal.payload.size() != 3 || terminal.payload[2])
                    throw Error{"invalid_rendering_wait", terminal.offset};
                frame->rendering_wait = RenderingWaitRequest{
                    terminal.offset, terminal.payload[0], terminal.payload[1]};
                --packet_count;
            }
        }
        // Retain the original command base and extent for label and alias checks.
        body = body.subspan(prefix_count, packet_count);
    }
    uint64_t indexed_budget = generic_vertex_budget;
    // The indexed buffer store permits a stronger global acquire only
    // immediately after its partial flush. Keep this proof local to one
    // reduction, even when a queue inherits registers from a prior DCB.
    enum class BufferLaunch { none, shader, users, image_users, grid, context, split_context, flushed };
    const Packet* first_context = nullptr;
    auto launch = BufferLaunch::none;
    // An indexed draw or scratch sequence validates several complete
    // packets together. Skip only the interiors of those checked spans.
    std::size_t consumed = 0;
    for (const auto& p : body) {
        if (p.offset < consumed) continue;
        const auto header = input.words[p.offset];
        if ((header & 0xff) && !(ordered && p.opcode == 0x79))
            throw Error{"unsupported_operation", p.offset};
        // Indirect tables are read from the pre-execution snapshots. A table
        // aliasing the mutable command buffer could see a stale scratch label.
        if ((ordered || indexed) && !p.pairs.empty() &&
            (p.address < commands ? commands - p.address < p.pairs.size() * sizeof(Word)
                                  : p.address - commands < input.words.size_bytes()))
            throw Error{"sync_table_alias", p.offset, p.address, p.pairs.size() * sizeof(Word)};
        if (sync.active() && (p.opcode == 0x76 || !p.pairs.empty() || p.opcode == 0x2d || p.opcode == 0x15))
            throw Error{"sync_order", p.offset};
        auto write = [&](Word bank, Word index, Word value) {
            if (index >= bank_size || (allowed && !allowed(bank + index)))
                throw Error{"unsupported_register", p.offset};
            const auto reg = bank + index;
            if (current && current->get(reg) == value) return;
            if (!pending) {
                pending = current ? std::make_shared<RegisterFile>(*current)
                                  : std::make_shared<RegisterFile>();
                current = pending;
            }
            pending->set(reg, value);
        };
        const auto w = p.payload;
        if (indexed) {
            const auto previous = launch;
            launch = BufferLaunch::none;
            const auto remaining = input.words.subspan(p.offset);
            if (const auto length = graphics_sync_words(remaining)) {
                if (length > remaining.size()) throw Error{"unsupported_sync", p.offset};
                try {
                    const auto base = commands + p.offset * sizeof(Word);
                    Word label = 0;
                    const bool after_flush = previous == BufferLaunch::flushed;
                    for (auto step : decode_graphics_sync(remaining.first(length), base, after_flush)) {
                        step.offset += p.offset;
                        if (header == 0xc0004600 && step.kind == SyncStep::event && step.value == 0x407 &&
                            (previous == BufferLaunch::grid || previous == BufferLaunch::context ||
                             previous == BufferLaunch::split_context))
                            launch = BufferLaunch::flushed;
                        if (step.interrupt && length != remaining.size())
                            throw Error{"unsupported_sync", step.offset};
                        if (step.kind == SyncStep::release && step.mask == UINT32_MAX) label = Word(step.value);
                        if (step.kind == SyncStep::wait && (!label || (label & step.mask) != step.value))
                            throw Error{"unsupported_sync", step.offset};
                        indexed->steps.emplace_back(step);
                    }
                } catch (const std::runtime_error&) {
                    throw Error{"unsupported_sync", p.offset};
                }
                consumed = p.offset + length;
                continue;
            }
            if (header == 0xc0002f00) {
                const auto indices = decode_queue_draw_packet(input.words, p.offset);
                if (!indices) throw Error{"unsupported_indexed_draw", p.offset};
                const uint64_t vertices = uint64_t(indices->count) * indices->instances;
                if (vertices > indexed_budget) throw Error{"index_limit", p.offset};
                indexed_budget -= vertices;
                // Both sequences program VGT_INDEX_TYPE immediately before the draw.
                write(uc, 0x243, input.words[indices->draw_offset - 1]);
                indexed->steps.emplace_back(IndexedDrawStep{*indices, current});
                pending.reset();
                consumed = indices->next_offset;
                continue;
            }
            if (header == 0xc0031500) {
                if (!w[0] || !w[1] || !w[2] || (w[3] != 0x41 && w[3] != 0x61))
                    throw Error{"unsupported_dispatch", p.offset};
                if (((previous == BufferLaunch::users && w[1] == 1) ||
                     previous == BufferLaunch::image_users) && w[2] == 1 && w[3] == 0x41)
                    launch = BufferLaunch::grid;
                indexed->steps.emplace_back(GridStep{p.offset, w[0], w[1], w[2], w[3], current});
                pending.reset();
                continue;
            }
            if ((header == 0xc0039f00 || header == 0xc0036300 || header == 0xc0036400) &&
                p.pairs.empty()) {
                // Only CX consumes a context-restore slot. Empty SH/UC lists
                // cannot bridge a grid/flush gap or arm a shader launch.
                if (header == 0xc0039f00 && previous == BufferLaunch::grid) {
                    first_context = nullptr;
                    launch = BufferLaunch::context;
                }
                continue;
            }
            if (p.opcode != 0x76 && p.pairs.empty()) throw Error{"unsupported_operation", p.offset};
            if (header == 0xc0036300 && p.address)
                launch = BufferLaunch::shader;
            // A buffer launch can carry one or two four-word descriptors.
            // Binding and access permissions remain execution checks.
            else if (previous == BufferLaunch::shader && w[0] == 0x240 &&
                     (header == 0xc0047600 || header == 0xc0087600))
                launch = BufferLaunch::users;
            // A 2D image grid supplies a T# plus four additional user
            // words. Image binding and write extents are execution checks.
            else if (previous == BufferLaunch::shader && header == 0xc00c7600 && w[0] == 0x240)
                launch = BufferLaunch::image_users;
            // A second independent CX table still cannot change SH or issue
            // work. Both lists are applied by the normal reducer below.
            else if (header == 0xc0039f00 && p.address) {
                if (previous == BufferLaunch::grid) {
                    first_context = &p;
                    launch = BufferLaunch::context;
                } else if (previous == BufferLaunch::context && first_context &&
                           split_context_restore(*first_context,p)) {
                    launch = BufferLaunch::split_context;
                }
            }
        }
        switch (p.opcode) {
        case 0x76:
            for (Word i = 1; i < w.size(); ++i) write(sh, w[0] + i - 1, w[i]);
            break;
        case 0x9f:
        case 0x63:
        case 0x64: {
            const auto bank = p.opcode == 0x9f ? cx : p.opcode == 0x63 ? sh : uc;
            for (std::size_t i = 0; i < p.pairs.size(); i += 2) {
                // AnyPS5 Pm4::IndirectRegistersValid, narrowed to indexed
                // context lists. Unsupported in-range offsets still fail.
                if (indexed && bank == cx && registers == IndexedRegisterPolicy::skip_invalid_context &&
                    (p.pairs[i] & ~0x70000000u) > 0xffffu) {
                    ++indexed->skipped_context_pairs;
                    continue;
                }
                write(bank, p.pairs[i], p.pairs[i+1]);
            }
            break;
        }
        case 0x2d: {
            // Only ordered replay binds variable-length vertex buffers.
            // The synthetic reducer's consumers rely on exactly one triangle.
            CommandEvent draw{CommandKind::draw, p.offset, w[0], current};
            const bool draw_range = policy == FramePolicy::generic
                                        ? generic_draw_range(draw.count, draw.first_vertex())
                                        : ordered_draw_range(draw.count, draw.first_vertex());
            if (!draw_range ||
                (!ordered && draw.count != 3) || w[1] != 2)
                throw Error{"unsupported_draw", p.offset};
            draw.reduced_offset = draw.offset;
            draw.reduced_count = draw.count;
            draw.reduced_state = current;
            emit(draw);
            break;
        }
        case 0x15:
            // agc_compute_dispatch may also set USE_THREAD_DIMENSIONS.
            if (w.size() != 4 || !w[0] || w[1] != 1 || w[2] != 1 ||
                (w[3] != 0x41 && w[3] != 0x61))
                throw Error{"unsupported_dispatch", p.offset};
            emit({CommandKind::dispatch, p.offset, w[0], current, w[3] == 0x61});
            break;
        default:
            if (!ordered) throw Error{"unsupported_operation", p.offset};
            if (policy == FramePolicy::generic && !sync.active() &&
                (header == 0xc0065800u || header == 0xc0064900u)) {
                ordered->emplace_back(decode_generic_standalone(p, header));
                continue;
            }
            const auto event = decode_sync(p, header, commands);
            sync.advance(event, SyncState::Mode::validate);
            ordered->emplace_back(event);
        }
    }
    sync.finish();
    state = current;
    return events;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}

Triangle decode_triangle(Submission input) try {
    if (input.words.size() > 65536) throw Error{"invalid_count", 0, 0, 0, "metadata"};
    const Memory memory(input.snapshots);
    // Synthetic registers: clear, blend, texture low/high, linear RGBA8 tag.
    std::array<Word, 5> registers{};
    std::bitset<5> written;
    std::size_t address_offset = 0;
    Triangle state{};
    enum class Stage { setup, release, done };
    auto stage = Stage::setup;
    // Validate each operation before parsing any later packet header.
    for (std::size_t cursor = 0; cursor < input.words.size();) {
        auto p = next_packet(input.words, cursor);
        const bool allowed = stage == Stage::setup ? (p.opcode == 0x76 || p.opcode == 0x2d)
                                                    : stage == Stage::release && p.opcode == 0x49;
        if (!allowed || (input.words[p.offset] & 0xff))
            throw Error{"unsupported_operation", p.offset};
        std::size_t budget = 0;
        validate(p, memory, budget);
        auto w = p.payload;
        if (p.opcode == 0x76) {
            auto index = p.first_register - 0x2c00;
            for (Word value : w.subspan(1)) {
                if (index >= registers.size() || (index == 1 && value > 1) ||
                    (index == 4 && value != 1))
                    throw Error{"unsupported_state", p.offset};
                if (index == 2 || index == 3) address_offset = p.offset;
                registers[index] = value;
                written.set(index++);
            }
        } else if (p.opcode == 0x2d) {
            if (!written.all()) throw Error{"incomplete_state", p.offset};
            if (w[0] != 3 || w[1] != 2) throw Error{"unsupported_draw", p.offset};
            state.clear_rgba = registers[0];
            state.source_over = registers[1];
            // Only the final binding is consumed. Diagnose its last address write.
            state.texture_address = pointer(std::span(registers).subspan(2));
            memory.read(state.texture_address, state.texture, address_offset);
            state.count = w[0];
            stage = Stage::release;
        } else {
            if (!w[0] || !std::ranges::all_of(w.subspan(1), [](Word v){ return v == 0; }))
                throw Error{"unsupported_fence", p.offset};
            state.fence = w[0];
            state.fence_offset = p.offset;
            stage = Stage::done;
        }
    }
    if (stage != Stage::done) throw Error{"incomplete_triangle", input.words.size()};
    return state;
} catch (Error& e) {
    if (!e.stage) e.at_word("packet", input.words);
    throw;
}
}
