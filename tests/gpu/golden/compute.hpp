#pragma once
#include "gpu/metal/fill_renderer.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "runtime/selected_executable.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace compute_golden {
using namespace ps5::gpu;
using Uint4 = std::array<Word, 4>;

struct Expected {
    Address address;
    std::vector<Uint4> records;
};

struct Evidence {
    std::string digest;
    Address header;
    BufferRange allocation, executable;
    CommandEvent command; // Original offset, grid and immutable register snapshot.
    FillDispatch dispatch; // Checked user data, stride and complete write range.
};

inline void require(bool valid, const char* reason) {
    if (!valid) throw std::runtime_error(reason);
}

// A case covers one isolated dispatch before the first draw. Never identify
// a program by the first resource, an instruction prefix or a later binding.
inline Evidence join(const SubmissionCapture& capture, std::string_view digest) {
    validate_submission(capture);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const Submission input{capture.commands.words, memory};
    const auto frame = CommandReducer{}.reduce_frame(input, capture.commands.address);
    std::optional<CommandEvent> active;
    for (const auto& event : frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        require(cmd != nullptr, "unsupported_order");
        if (cmd->kind == CommandKind::draw) break;
        require(!active, "multiple_dispatches");
        active = *cmd;
    }
    require(active.has_value(), "unknown_dispatch");
    const auto& cmd = *active;
    using namespace fragment_resource;
    const Binding binding{cmd.require(0x2e0c), cmd.require(0x2e0d), cmd.offset};
    require(binding.hi <= 255, "invalid_entry");
    std::optional<Allocation> allocation;
    Address header{};
    for (const auto& r : capture.resources) {
        if (auto candidate = match(r, binding, Stage::compute)) {
            require(!allocation, "duplicate_registration");
            allocation = candidate;
            header = r.address;
        }
    }
    require(allocation.has_value(), "stale_entry");
    const auto [base, size] = *allocation;
    const auto code = std::ranges::find(capture.resources, base, &Resource::address);
    require(code != capture.resources.end() && code->bytes.size() == size, "short_allocation");
    const auto actual = ps5::runtime::source_sha256(code->bytes);
    require(actual == digest, "wrong_identity");

    // Only the validated uint4 overwrite has a runner here. No data reads
    // beyond the instruction span and the command's inline user registers.
    require(cmd.require(0x2e12) == 0x402c0041, "unsupported_translation");
    const FillDispatch dispatch(cmd);
    constexpr auto bytes = fill_words * sizeof(Word);
    require(dispatch.entry() >= base && size >= bytes && dispatch.entry() - base <= size - bytes,
            "stale_entry");
    try {
        (void)dispatch.code(memory);
    } catch (const Error&) {
        throw std::runtime_error("unsupported_translation");
    }
    return {actual, header, {base, size}, {dispatch.entry(), bytes}, cmd, dispatch};
}

struct Case {
    Evidence evidence;
    FillBatch batch;
    Case(const SubmissionCapture& capture, std::string_view digest)
        : evidence(join(capture, digest)), batch(capture) {
        // FillBatch also rejects inherited bindings, aliases and bad ordering.
        require(batch.dispatches() == 1 && batch.step(0).offset == evidence.command.offset,
                "wrong_dispatch");
    }
};

inline void compare(const Expected& expected, Address address, std::span<const uint8_t> bytes) {
    require(address == expected.address, "wrong_destination");
    require(!expected.records.empty() && bytes.size() == std::span(expected.records).size_bytes(),
            "wrong_output_size");
    for (size_t i = 0; i < expected.records.size(); ++i)
        require(!std::memcmp(bytes.data() + i * sizeof(Uint4), &expected.records[i], sizeof(Uint4)),
                "wrong_output");
}

inline int run(const Case& test, const Expected& expected) {
    const auto dst = test.evidence.dispatch.destination();
    require(dst.address == expected.address, "wrong_destination");
    require(dst.records == expected.records.size(), "wrong_output_size");
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return 77;
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    FillRenderer renderer;
    std::vector<FillEncoder::Destination> outputs;
    require(commands && !FillEncoder::encode(renderer, commands, test.batch, outputs),
            "encode_failed");
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted && outputs.size() == 1,
            "execution_failed");
    const auto& output = outputs.front();
    auto data = static_cast<const uint8_t*>(output.buffer.contents);
    require(data != nullptr, "readback_failed");
    compare(expected, output.address, {data, output.buffer.length});
    return 0;
}
}
