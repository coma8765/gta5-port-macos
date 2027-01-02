#pragma once
#include <ps5/gpu.hpp>
#include <array>
#include <memory>
#include <functional>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace ps5::gpu {
using Word = uint32_t;
using Address = uint64_t;
struct Error {
    const char* reason;
    std::size_t offset;
    Address address = 0;
    std::size_t bytes = 0;
    const char* stage = nullptr;
    std::optional<Word> operation{};
    std::optional<std::size_t> draw_index{};
    Address submit_pc = 0;
    Word queue_id = 0;
    std::optional<Address> word_address{};
    // A dispatch can follow the final draw. Its position is a count,
    // never the index of a subsequent (possibly nonexistent) draw.
    std::optional<std::size_t> prior_draws{};

    // Keep the faulting resource range separate from the instruction location.
    void at_word(const char* where, std::span<const Word> words);
    void locate(Address commands, Address vertex, Address fragment);
};

// Ordered observations only. Uninterpreted packet payloads are opaque.
// Payloads borrow the submission words for the duration of inspection.
struct Packet {
    std::size_t offset;
    Word opcode;
    std::span<const Word> payload;
    Address address = 0;
    std::vector<Word> pairs;
    Word first_register = 0;
};
// The public C1 probe has snapshots for UC only. Leave CX/SH opaque
// there, while normal inspection requires every referenced register pair.
// Indexed raster history verifies zero-pair SH restores against a complete
// graphics barrier itself. All other callers still require nonempty tables.
enum class RegisterTables { all, c1_uc_only, defer_empty_sh };
std::vector<Packet> inspect(Submission input, RegisterTables tables = RegisterTables::all);

// Generated draw and dispatch boundaries. The consumer decides which
// register values are required by its shader and resource layout.
enum class CommandKind { draw, dispatch };

// VGT_PRIMITIVE_TYPE values in the observed UC bank.
enum class PrimitiveTopology : Word { line_list = 2, triangle_list = 4 };

// Packet 0x64 table offset 0x24a in the UC register bank.
inline constexpr Word vertex_base_register = 0xc24a;
inline constexpr Word streamed_vertices = 24;
inline constexpr Word streamed_tail_vertices = 12;
inline constexpr Word restored_stream_first = 36;
inline constexpr Word restored_stream_count = 948;
inline constexpr Word outer_stream_first = 1104;
inline constexpr Word outer_stream_count = 144;
// Eleven contiguous slices return through the same viewport writer.
// The following flush has a different caller.
inline constexpr Word outer_stream_limit = 11;
inline constexpr Word outer_first(Word index) {
    return outer_stream_first + index * outer_stream_count;
}
inline constexpr bool typed_vertex_range(Word count, Word first) {
    return (first == 0 && (count == 6 || count == streamed_vertices)) ||
           (first == streamed_vertices && count == streamed_tail_vertices) ||
           (first == restored_stream_first && count == restored_stream_count) ||
           (count == outer_stream_count && first >= outer_stream_first &&
            (first - outer_stream_first) % outer_stream_count == 0 &&
            (first - outer_stream_first) / outer_stream_count < outer_stream_limit);
}
inline constexpr bool ordered_draw_range(Word count, Word first) {
    return (first == 0 && count == 3) || typed_vertex_range(count, first);
}
// first, capacity and count are elements. Automatic draws have no index interval.
struct DrawPacket {
    Address base{}, address{}, bytes{}, predicate{};
    Word capacity{}, first{}, count{}, width{}, instances{1}, initiator{};
    bool automatic{}, predicated{};
};

enum class DrawSupport { automatic, mixed };
struct RegisterFile;
struct CommandEvent {
    CommandKind kind;
    std::size_t offset;
    Word count; // vertices or dispatch X
    std::shared_ptr<const RegisterFile> state;
    bool thread_dimensions{}; // DISPATCH_DIRECT counts threads instead of groups.

    Word dispatch_y{1}, dispatch_z{1}; // Only unframed inspection admits non-unit Y or Z.

    CommandEvent() = default;
    CommandEvent(CommandKind k, std::size_t at, Word n, std::shared_ptr<const RegisterFile> file,
                 bool threads = false, Word y = 1, Word z = 1)
        : kind(k), offset(at), count(n), state(std::move(file)), thread_dimensions(threads),
          dispatch_y(y), dispatch_z(z) {}

    std::optional<Word> get(Word absolute) const;
    Word require(Word absolute) const;
    Word first_vertex() const { return get(vertex_base_register).value_or(0); }

    const DrawPacket& operands() const { return packet; }

    // Checks the event against its own reduction, not the identity of the input.
    bool is_reduced_draw() const {
        return kind == CommandKind::draw && !thread_dimensions && count &&
               count == packet.count && offset == reduced_offset && state == reduced_state;
    }

private:
    // Stamp the event, not the register file. Consecutive draws with no
    // register changes intentionally share one immutable register snapshot.
    friend class CommandReducer;
    DrawPacket packet{};
    std::size_t reduced_offset{};
    std::shared_ptr<const RegisterFile> reduced_state;
};

// Owned synchronization events for the two observed AGC scratch sequences.
// value is the event code or label data. mask holds cache or comparison bits.
enum class SyncOp {
    event_write, nop, write_data, release_mem, wait_begin, wait_reg_mem,
    wait_end, acquire_range, acquire_global, standalone_acquire, standalone_release
};
struct SyncEvent {
    SyncOp kind;
    std::size_t offset;
    Address address{};
    std::size_t bytes{};
    Word value{};
    Word mask{};
    Word action{}; // RELEASE_MEM event and index
    std::array<Word, 7> standalone_words{};
    Address standalone_value{};
};
using OrderedEvent = std::variant<CommandEvent, SyncEvent>;

// Recorded requests only. Neither reduction nor a valid buffer index
// establishes registration, GPU completion, or display presentation.
struct FlipRequest {
    std::size_t offset;
    Word handle, buffer, mode;
    uint64_t argument;
};
struct RenderingWaitRequest {
    std::size_t offset;
    Word handle, index;
};
inline constexpr Word no_frame_reset_packet = UINT32_MAX;
struct FrameCommands {
    Word reset_state; // no_frame_reset_packet means the submitted prefix has no explicit reset.
    FlipRequest flip;
    std::optional<RenderingWaitRequest> rendering_wait;
    std::vector<OrderedEvent> events;

    // Supply the selected slot from the current registration on every use.
    // The terminal wait shares the port but may refer to a different index.
    bool matches_flip_registration(Word handle, Word slot) const {
        return flip.handle == handle && flip.buffer == slot &&
               (!rendering_wait || rendering_wait->handle == handle);
    }
};

enum class FramePolicy { profiled, generic };
// Generic capture is still bounded before any vertex/input ownership proof.
// This is a host safety budget, not a game/profile allowlist.
inline constexpr Word generic_vertex_budget = 1u << 24;
inline constexpr bool generic_draw_range(Word count, Word first) {
    return count && count <= generic_vertex_budget && first <= UINT32_MAX - count;
}

// One instance per ordered queue. Accept only writes in the consumer's
// supported layout when a filter is supplied. Failed reductions commit nothing.
struct BufferRange;
class CommandReducer {
    friend class OfflineHistory;
    using WaitProof = std::function<void(RenderingWaitRequest, std::span<const BufferRange>)>;
    using FlipProof = std::function<BufferRange(FlipRequest)>;
    struct SetupProof {
        std::function<void(std::size_t, std::span<const OrderedEvent>)> packet;
        std::function<bool(const CommandEvent&)> launch;
        // Only the adjacent history proof can supply unclaimed owners
        // after an indexed launch. Also restrict the closing releases.
        std::function<bool(Snapshot)> call_input;
    };

    bool (*allowed)(Word);
    std::shared_ptr<const RegisterFile> state;
    std::vector<CommandEvent> reduce_impl(Submission, Address, std::vector<OrderedEvent>*,
                                          FrameCommands* frame = nullptr,
                                          FramePolicy policy = FramePolicy::profiled,
                                          DrawSupport support = DrawSupport::automatic,
                                          const std::function<void(std::span<const Word>)>& depth = {},
                                          const WaitProof& wait = {},
                                          const FlipProof& flip = {},
                                          const SetupProof& setup = {});
public:
    explicit CommandReducer(bool (*filter)(Word) = nullptr) : allowed(filter) {}
    std::vector<CommandEvent> reduce(Submission input);
    // Mixed reduction records predicate dependencies without sampling memory.
    // Automatic-only execution consumers retain their existing range checks.
    std::vector<OrderedEvent> reduce_ordered(Submission input, Address commands,
                                             DrawSupport support = DrawSupport::automatic);
    // Inspect an unframed mixed submission with the same standalone packet
    // checks as a generic frame. No flip, execution or completion is implied.
    std::vector<OrderedEvent> reduce_generic_ordered(Submission input, Address commands);
    // Consume the checked flip prefix and reduce the body from unknown
    // registers. Generic frames may omit the reset packet. Actual retained
    // state remains a separate responsibility of the execution consumer.
    // Packet offsets refer to the complete submission.
    FrameCommands reduce_frame(Submission input, Address commands,
                               FramePolicy policy = FramePolicy::profiled);
    // Immutable state for consumers validating a separate compute grid packet.
    std::shared_ptr<const RegisterFile> register_state() const { return state; }
    void reset() { state.reset(); }
};

struct Move {
    Word vdst;
    Word literal;
};
Move literal_move(std::span<const Word> code);

// Synthetic fragment ABI: one V_MOV_B32 sets v0 to an RGB gain in [0, 1].
float fragment_gain(std::span<const Word> code);

// Original test protocol. No PS5 descriptors or synchronization semantics implied.
struct Triangle {
    Word clear_rgba;
    std::array<uint8_t, 16> texture; // 2x2, linear RGBA8
    bool source_over;
    Word count;
    Word fence;
    Address texture_address;
    std::size_t fence_offset; // release packet header, in words
};
Triangle decode_triangle(Submission input);
}
