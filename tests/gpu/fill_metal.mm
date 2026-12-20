#include "fill_renderer.hpp"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address code = 0x123456780000, a = 0x234567800000, b = a + 0x100000;
using Value = std::array<Word, 4>;
constexpr Value first{0x7fc01234, 0xffffffff, 2, 3}, second{5, 6, 7, 0x80000000};

void check(bool ok) {
    if (!ok) throw std::runtime_error("fill control failed");
}

void program(SubmissionCapture& capture, Address entry, bool swap) {
    Resource header{entry + 0x1000, std::vector<uint8_t>(304)};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(header.bytes.data() + offset, &value, sizeof(value));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, entry);
    put(32, header.address + 152);
    put(64, 304u);
    put(68, 240u);
    header.bytes[92] = 2;
    put(152, Value{0x20c, Word(entry >> 8), 0x20d, Word(entry >> 40)});
    // LLVM GFX1010 tests/gpu/fill.s. Optionally exchange X and W sources.
    std::array<Word, 9> words{0xd7460001, 0x04010c08, 0x7e0c0206, 0x7e080204, 0x7e0e0207,
                              0x7e0a0205, 0xe01c2000, 0x80000401, 0xbf810000};
    if (swap) {
        words[3] = 0x7e080207;
        words[4] = 0x7e0e0204;
    }
    Resource shader{entry, std::vector<uint8_t>(240, 0xcd)};
    std::memcpy(shader.bytes.data(), words.data(), sizeof(words));
    capture.resources.push_back(std::move(header));
    capture.resources.push_back(std::move(shader));
}

void dispatch(SubmissionCapture& capture, Address entry, Address dst, Word count, Value value) {
    auto& w = capture.commands.words;
    w.insert(w.end(), {
        0xc0037600, 0x207, 64, 1, 1,
        0xc0027600, 0x20c, Word(entry >> 8), Word(entry >> 40),
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, Word(dst), Word(dst >> 32) | 0x100000, count, 0x4bfac,
        value[0], value[1], value[2], value[3],
        0xc0031500, count, 1, 1, 0x61});
}

constexpr Address alternate = code + 0x20000;
SubmissionCapture start() {
    SubmissionCapture capture{Origin::generated, 2, 1, 0x4000};
    capture.commands = {0x100000000, {0xc0001200, 0, 0xc004105c, 1, 0, 1, 0, 0}};
    program(capture, code, false);
    program(capture, alternate, true);
    return capture;
}

void draw(SubmissionCapture& capture) {
    auto& w = capture.commands.words;
    w.insert(w.end(), {0xc0012d00, 6, 2});
}

// Stop at each dispatch boundary so a later overwrite cannot hide an
// unwritten record. The first three commands match fixture(second). The
// fourth and fifth change the kernel used on each existing destination.
struct Write {
    Address entry;
    Address target;
    Word records;
    Value payload;
};

constexpr std::array writes{
    Write{code, a, 24576, first},
    Write{alternate, b, 128, first},
    Write{code, a, 24576, second},
    Write{code, b, 128, second},
    Write{alternate, a, 24576, first},
};

SubmissionCapture draw_after(std::span<const Write> sequence, bool warm) {
    auto c = start();
    for (const auto& w : sequence) {
        Value value = w.payload;
        if (warm)
            for (auto& lane : value) lane = ~lane;
        dispatch(c, w.entry, w.target, w.records, value);
    }
    draw(c);
    return c;
}

SubmissionCapture fixture(Value last) {
    auto sequence = writes;
    sequence[2].payload = last;
    auto capture = draw_after(std::span(sequence).first(3), false);
    // Later dispatches lie outside the probe. Their absence from the
    // result checks that the first draw is a real workload boundary.
    dispatch(capture, code, a, 24576, first);
    return capture;
}

// These are post-swizzle bytes, independent of FillBatch's own decoder
// and its expected() result. Check guest addresses as well as lengths.
constexpr Value swapped{3, 0xffffffff, 2, 0x7fc01234};
constexpr std::array<Value, 5> expected_a{first, first, second, second, swapped};
constexpr std::array<Value, 5> expected_b{{{}, swapped, swapped, second, second}};

using Outputs = std::vector<FillEncoder::Destination>;
void verify(const Outputs& outputs, size_t count, bool warm) {
    check(outputs.size() == (count == 1 ? 1 : 2));
    bool seen_a = false, seen_b = false;
    for (const auto& output : outputs) {
        const bool large = output.address == a;
        check(large || output.address == b);
        bool& seen = large ? seen_a : seen_b;
        check(!seen);
        seen = true;
        const size_t records = large ? 24576 : 128;
        check(output.buffer.length == records * sizeof(Value));
        auto expected = (large ? expected_a : expected_b)[count - 1];
        if (warm)
            for (auto& lane : expected) lane = ~lane;
        const auto* bytes = static_cast<const uint8_t*>(output.buffer.contents);
        check(bytes != nullptr);
        for (size_t record = 0; record < records; ++record) {
            if (std::memcmp(bytes + record * sizeof(Value), expected.data(), sizeof(Value))) {
                std::cerr << "prefix=" << count << " warm=" << warm
                          << " target=" << (large ? "a" : "b") << " record=" << record << '\n';
                throw std::runtime_error("unexpected Metal fill payload");
            }
        }
    }
    check(seen_a && seen_b == (count > 1));
}

int prefixes() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto queue = [device newCommandQueue];
        check(queue != nil);
        for (size_t count = 1; count <= writes.size(); ++count) {
            // Each prefix gets its own cold buffers and pipelines, including
            // the first 24,576-record fill alone on a fresh allocation.
            FillRenderer renderer;
            Outputs prior;
            for (bool warm : {false, true}) {
                const auto bytes = encode_submission(draw_after(std::span(writes).first(count), warm));
                const FillBatch batch(decode_submission(bytes));
                check(batch.dispatches() == count);
                auto commands = [queue commandBuffer];
                check(commands != nil);
                if (warm) {
                    // Poison every byte before reusing the cached buffers.
                    // A partial dispatch must fail even at the last record.
                    auto blit = [commands blitCommandEncoder];
                    check(blit != nil);
                    for (const auto& dst : prior)
                        [blit fillBuffer:dst.buffer range:NSMakeRange(0, dst.buffer.length) value:0xa5];
                    [blit endEncoding];
                }
                Outputs current;
                if (int rc = FillEncoder::encode(renderer, commands, batch, current)) return rc;
                [commands commit];
                [commands waitUntilCompleted];
                check(commands.status == MTLCommandBufferStatusCompleted);
                verify(current, count, warm);
                const unsigned distinct = count == 1 ? 1 : 2;
                check(renderer.compilations() == distinct && renderer.allocations() == distinct);
                if (warm) {
                    for (size_t i = 0; i < current.size(); ++i)
                        check(current[i].buffer == prior[i].buffer);
                }
                prior = std::move(current);
            }
        }
        return 0;
    }
}

// Insert two draw boundaries and one empty draw interval between fills.
// The probe snapshots both destinations at each boundary with GPU blits.
SubmissionCapture interleaved(bool warm) {
    auto c = start();
    for (size_t i = 0; i < writes.size(); ++i) {
        if (i == 2 || i == 4) draw(c);
        if (i == 4) draw(c);
        auto w = writes[i];
        if (warm)
            for (auto& lane : w.payload) lane = ~lane;
        dispatch(c, w.entry, w.target, w.records, w.payload);
    }
    return c;
}

int groups() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto queue = [device newCommandQueue];
        FillRenderer renderer;
        for (bool warm : {false, true}) {
            const auto c = decode_submission(encode_submission(interleaved(warm)));
            const FillBatch initial(c);
            check(initial.dispatches() == 2 && initial.destinations() == 2);
            const FillBatch batch(c, FillScope::all);
            check(batch.dispatches() == 5 && batch.destinations() == 2);
            for (size_t i = 0; i < writes.size(); ++i) {
                const auto step = batch.step(i);
                const auto& write = writes[i];
                const auto draws = i < 2 ? 0 : i < 4 ? 1 : 3;
                check(step.prior_draws == draws && step.offset == 8 + i * 28 + draws * 3 + 23);
                check(c.commands.words.at(step.offset) == 0xc0031500);
                check(step.extent.address == write.target && step.extent.records == write.records);
                check(batch.extent(step.slot).address == write.target);
                auto expected = (write.target == a ? expected_a : expected_b)[i];
                if (warm)
                    for (auto& lane : expected) lane = ~lane;
                check(step.expected == expected);
            }
            auto commands = [queue commandBuffer];
            Outputs flat;
            check(FillEncoder::encode(renderer, commands, batch, flat) && flat.empty());
            FillEncoder encoder;
            if (int rc = encoder.prepare(renderer, commands, batch)) return rc;
            check(encoder.prepare(renderer, commands, batch) != 0);
            check(encoder.group(0, 3) && encoder.group(1, 1) && encoder.group(0, 0));
            id<MTLCommandBuffer> prefix = nil;
            std::array<Outputs, 3> snapshots;
            size_t first_step = 0;
            for (auto& snapshot : snapshots) {
                const size_t count = first_step == 4 ? 1 : 2;
                if (int rc = encoder.group(first_step, count)) return rc;
                auto blit = [commands blitCommandEncoder];
                check(blit != nil);
                for (const auto& dst : encoder.destinations()) {
                    auto copy = [device newBufferWithLength:dst.buffer.length options:MTLResourceStorageModeShared];
                    check(copy != nil);
                    [blit copyFromBuffer:dst.buffer sourceOffset:0 toBuffer:copy destinationOffset:0
                                   size:dst.buffer.length];
                    snapshot.push_back({dst.address, copy});
                }
                [blit endEncoding];
                first_step += count;
                if (warm && first_step == 2) {
                    auto tail = [queue commandBuffer];
                    check(!encoder.continue_on(tail));
                    prefix = commands;
                    [prefix commit];
                    check(!encoder.continue_on(nil));
                    check(!encoder.continue_on([[device newCommandQueue] commandBuffer]));
                    check(!encoder.continue_on(prefix));
                    check(encoder.continue_on(tail));
                    commands = tail;
                }
            }
            check(encoder.group(4, 1) && encoder.group(5, 1));
            [commands commit];
            [commands waitUntilCompleted];
            check(commands.status == MTLCommandBufferStatusCompleted);
            if (warm) {
                [prefix waitUntilCompleted];
                check(prefix.status == MTLCommandBufferStatusCompleted);
            }
            verify(snapshots[0], 2, warm);
            verify(snapshots[1], 4, warm);
            verify(snapshots[2], 5, warm);
            const auto stats = renderer.stats();
            check(stats.compute_pipelines == 2 && stats.buffers == 2);
            check(stats.compute_hits == (warm ? 8 : 3) && stats.buffer_hits == (warm ? 2 : 0));
        }
        return 0;
    }
}

void reject(SubmissionCapture capture, std::string_view expected, FillScope scope = FillScope::initial) {
    try {
        FillBatch batch(capture, scope);
    } catch (const Error& e) {
        if (e.reason != expected) throw;
        return;
    }
    throw std::runtime_error("accepted invalid fill batch");
}

void late() {
    auto bad = [](auto modify, std::string_view expected) {
        auto c = fixture(second);
        modify(c);
        check(FillBatch(c).dispatches() == 3); // isolated prefix remains valid
        reject(std::move(c), expected, FillScope::all);
    };
    // Only the final 28-word dispatch setup follows the draw in fixture().
    auto late_word = [](auto& c, size_t i) -> Word& {
        return c.commands.words.at(c.commands.words.size() - 28 + i);
    };
    bad([&](auto& c) { late_word(c, 6) = 0x210; }, "missing_fill_binding");
    bad([&](auto& c) { late_word(c, 7) += 0x100; }, "missing_fill_header");
    bad([&](auto& c) { late_word(c, 15) = Word(a + 16); }, "partial_fill_alias");
    bad([](auto& c) {
        auto& w = c.commands.words;
        w.insert(w.end() - 19, {0xc0012d00, 6, 2}); // draw between LO/HI and dispatch
    }, "unused_fill_binding");
    bad([](auto& c) { dispatch(c, code, alternate, 64, first); }, "fill_resource_alias");
    bad([](auto& c) { c.commands.words.back() = 0x41; }, "invalid_fill_grid");
    bad([](auto& c) {
        for (size_t i = 4; i <= max_fill_steps; ++i) dispatch(c, code, a, 24576, first);
    }, "fill_batch_limit");
    bad([](auto& c) {
        for (unsigned i = 1; i <= 16; ++i) dispatch(c, code, a + i * 0x400000, max_fill_threads, first);
    }, "fill_storage_limit");

    auto c = start();
    draw(c);
    dispatch(c, code, a, 64, first);
    reject(c, "missing_fill_dispatch");
    const FillBatch batch(c, FillScope::all);
    check(batch.dispatches() == 1 && batch.step(0).prior_draws == 1);
}

void invalid() {
    auto bad = [](auto modify, std::string_view expected) {
        auto c = fixture(second);
        modify(c);
        reject(std::move(c), expected);
    };
    for (size_t i : {0, 8, 32, 64, 90, 152, 156, 164})
        bad([&](auto& c) { c.resources[0].bytes[i] ^= 1; }, "missing_fill_header");
    bad([](auto& c) { c.resources[0].bytes[92] = 1; }, "missing_fill_header");
    bad([](auto& c) {
        auto duplicate = c.resources[0];
        duplicate.address += 0x1000;
        const auto user = duplicate.address + 96, sh = duplicate.address + 152;
        std::memcpy(duplicate.bytes.data() + 8, &user, sizeof(user));
        std::memcpy(duplicate.bytes.data() + 32, &sh, sizeof(sh));
        c.resources.push_back(std::move(duplicate));
    }, "ambiguous_fill_header");
    bad([](auto& c) { c.resources[1].bytes.pop_back(); }, "invalid_fill_code");
    bad([](auto& c) { c.resources[0].bytes[16+1] ^= 1; }, "invalid_fill_code");
    bad([](auto& c) { c.commands.words[8] = 0xc003ff00; }, "unsupported_operation");
    bad([](auto& c) {
        // An indirect rebind to the same program cannot substitute for the
        // required direct run. The relocated SH list is inside the header.
        const auto address = c.resources[0].address + 152;
        c.commands.words.insert(c.commands.words.begin()+8, {
            0xc0036300, Word(address), Word(address >> 32), 0x80000000, 2});
    }, "indirect_fill_binding");
    bad([](auto& c) { c.resources[3].bytes[0] ^= 8; }, "invalid_fill_index");
    bad([](auto& c) { c.commands.words[8+28+6] = 0x210; }, "missing_fill_binding");
    bad([](auto& c) { c.commands.words[8+28+6] = 0x20d; }, "invalid_fill_binding");
    bad([](auto& c) { c.commands.words[8+28+27] = 0x41; }, "invalid_fill_grid");
    bad([](auto& c) { c.commands.words[8+28+15] = Word(a+16); }, "partial_fill_alias");
    bad([](auto& c) { c.commands.words[8+28+15] = Word(a); }, "partial_fill_alias");
    for (Address alias : {alternate, alternate+0x1000, Address{0x100000000}}) {
        auto c = start();
        dispatch(c, code, alias, 64, first);
        draw(c);
        reject(std::move(c), "fill_resource_alias");
    }
    auto empty = start();
    draw(empty);
    reject(empty, "missing_fill_dispatch");
    auto many = start();
    for (unsigned i = 0; i < 65; ++i) dispatch(many, code, a, 64, first);
    draw(many);
    reject(many, "fill_batch_limit");
    auto big = start();
    for (unsigned i = 0; i < 17; ++i)
        dispatch(big, code, a + 0x400000*i, max_fill_threads, first);
    draw(big);
    reject(big, "fill_storage_limit");
}
}

int main(int argc, char** argv) try {
    invalid();
    late();
    const auto bytes = encode_submission(fixture(second));
    if (argc == 2 && std::string_view(argv[1]) == "--fixture") {
        std::cout.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return std::cout.flush() ? 0 : 1;
    }
    if (argc != 1) return 1;
    if (int rc = prefixes()) return rc;
    if (int rc = groups()) return rc;
    FillBatch batch(decode_submission(bytes));
    check(batch.dispatches() == 3 && batch.destinations() == 2 && batch.bytes() == 16*(24576+128));
    check(batch.expected(0) == second && batch.expected(1) == Value{3, 0xffffffff, 2, 0x7fc01234});
    FillRenderer renderer;
    if (int rc = renderer.run(batch)) return rc;
    check(renderer.compilations() == 2 && renderer.allocations() == 2);
    const auto cold = renderer.completion_us();
    // Reuse both buffers and both kernels while changing the final payload.
    if (int rc = renderer.run(FillBatch(fixture({11, 12, 13, 14})))) return rc;
    check(renderer.compilations() == 2 && renderer.allocations() == 2);
    std::cout << "cold_us=" << cold << " warm_us=" << renderer.completion_us() << '\n';
    auto many = start();
    for (Word i = 0; i < 64; ++i)
        dispatch(many, i % 2 ? alternate : code, a, 64, {i, i+1, i+2, i+3});
    draw(many);
    FillBatch repeated(many);
    check(repeated.destinations() == 1 && repeated.expected(0) == Value{66,64,65,63});
    if (int rc = renderer.run(repeated)) return rc;
    check(renderer.compilations() == 2 && renderer.allocations() == 3);
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
