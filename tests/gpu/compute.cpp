#include "compute.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void rejects(ComputeRenderer& renderer, std::span<const Word> code,
                    std::string_view reason, std::size_t offset) {
    Word data[]{0xfeedface};
    try {
        renderer.run(code, data, data);
    } catch (const Error& e) {
        if (e.stage && std::string_view(e.stage) == "compute" && e.reason == reason &&
            e.offset == offset && data[0] == 0xfeedface &&
            (offset < code.size() ? e.operation == code[offset] : !e.operation)) return;
        throw std::runtime_error("wrong diagnostic or changed output");
    }
    throw std::runtime_error("accepted malformed compute shader");
}

static int rdna_test(ComputeRenderer& renderer) {
    // One indexed load, wait, literal XOR, indexed store, end.
    Word code[]{0xe0302000, 0x80000100, 0xbf8c3f70, 0x3a0202ff,
                0xffffffff, 0xe0702000, 0x80010100, 0xbf810000};
    constexpr Word fixture[]{0x7e0002ff, 0xffffffff, 0x05000001};
    auto reject = [&](std::span<const Word> shader, std::size_t in, std::size_t out,
                      std::string_view stage) {
        const auto before = renderer.compilations();
        std::vector<Word> input(in), output(out, 42);
        try {
            renderer.run_rdna(shader, input, output);
        } catch (const Error& e) {
            if (e.stage && e.stage == stage && renderer.compilations() == before &&
                output == std::vector<Word>(out, 42)) return;
            throw std::runtime_error("RDNA rejection changed output, cache or stage");
        }
        throw std::runtime_error("unexpected RDNA acceptance");
    };
    reject(fixture, 1, 1, "compute");
    reject(code, 0, 0, "resource");
    reject(code, 1, 2, "resource");
    reject(code, 1025, 1025, "resource");

    const auto base = renderer.compilations();
    auto check = [&](Word mask, std::size_t lanes, unsigned expected) {
        code[4] = mask;
        std::vector<Word> data(lanes);
        for (Word i = 0; i < lanes; ++i) data[i] = i * 0x12345678u + lanes;
        const auto input = data;
        if (int rc = renderer.run_rdna(code, data, data)) return rc;
        if (renderer.compilations() != base + expected)
            throw std::runtime_error("wrong RDNA cache behavior");
        for (std::size_t i = 0; i < lanes; ++i)
            if (data[i] != (input[i] ^ mask)) throw std::runtime_error("wrong RDNA readback");
        return 0;
    };
    // The generated fixture with this same mask is already cached.
    if (int rc = check(0xffffffff, 1, 1)) return rc;
    if (int rc = check(0xffffffff, 65, 1)) return rc;
    reject(std::span(code).first(7), 1, 1, "compute");
    if (int rc = check(0xbadf00d, 1024, 2)) return rc;
    if (int rc = check(0xffffffff, 63, 2)) return rc;
    Word single[]{0x55555555};
    if (int rc = renderer.run(fixture, single, single)) return rc;
    if (single[0] != 0xaaaaaaaa || renderer.compilations() != base + 2)
        throw std::runtime_error("lost generated kernel");
    // The same literal with V_AND_B32 instead of V_XOR_B32 must compile
    // independently, even if all other instructions are identical.
    code[3] = 0x360202ff;
    if (int rc = renderer.run_rdna(code, single, single)) return rc;
    if (single[0] != 0xaaaaaaaa || renderer.compilations() != base + 3)
        throw std::runtime_error("ignored opcode in RDNA cache");
    code[3] = 0x3a0202ff;
    // Insert enough programs to evict the first RDNA entry.
    if (int rc = check(2, 4, 4)) return rc;
    if (int rc = check(3, 5, 5)) return rc;
    return check(0xffffffff, 32, 6);
}

int main() try {
    ComputeRenderer renderer;
    Word words[]{0x7e0002ff, 0xffffffff, 0x05000001, 0};
    auto code = std::span(words).first(3);
    rejects(renderer, {}, "truncated_shader", 0);
    rejects(renderer, code.first(1), "truncated_shader", 0);
    rejects(renderer, code.first(2), "truncated_shader", 2);
    rejects(renderer, words, "unsupported_shader", 3);
    words[0] = 0x7e0202ff;
    rejects(renderer, code, "unsupported_destination", 0);
    words[0] = 0x7e0002ff;
    words[2] = 0x05000002;
    rejects(renderer, code, "unsupported_compute_store", 2);
    words[2] = 0x05000001;
    auto bad_size = [&](std::size_t in, std::size_t out) {
        std::vector<Word> input(in), output(out, 42);
        try {
            renderer.run(code, input, output);
        } catch (const Error& e) {
            if (std::string_view(e.reason) == "invalid_compute_buffers" &&
                output == std::vector<Word>(out, 42)) return;
            throw;
        }
        throw std::runtime_error("accepted invalid buffer sizes");
    };
    bad_size(0, 0);
    bad_size(1, 2);
    bad_size(2, 1);
    bad_size(1048577, 1048577);
    if (renderer.compilations()) throw std::runtime_error("compiled invalid request");

    // Cross a threadgroup boundary and check the entire readback on each run.
    std::vector<Word> input(1025), output(input.size());
    for (Word i = 0; i < input.size(); ++i) input[i] = 0x12345678u * i;
    auto check = [&](Word mask, unsigned expected) {
        words[1] = mask;
        if (int rc = renderer.run(code, input, output)) return rc;
        if (renderer.compilations() != expected) throw std::runtime_error("wrong cache behavior");
        for (std::size_t i = 0; i < input.size(); ++i)
            if (output[i] != (input[i] ^ mask)) throw std::runtime_error("wrong readback");
        return 0;
    };
    if (int rc = check(0xffffffff, 1)) return rc;
    input[0] = 0x80000001;
    if (int rc = check(0xffffffff, 1)) return rc;
    if (int rc = check(0xdeadbeef, 2)) return rc;
    if (int rc = check(0xffffffff, 2)) return rc;
    Word single[]{0x13579bdf};
    if (int rc = renderer.run(code, single, single)) return rc;
    if (single[0] != 0xeca86420 || renderer.compilations() != 2)
        throw std::runtime_error("incorrect in-place dispatch");

    // Cache hits must still validate the complete instruction stream.
    rejects(renderer, words, "unsupported_shader", 3);
    // Rotate through more variants than the four-entry cache can retain.
    if (int rc = check(0, 3)) return rc;
    if (int rc = check(1, 4)) return rc;
    if (int rc = check(2, 5)) return rc;
    if (int rc = check(0xffffffff, 6)) return rc;
    return rdna_test(renderer);
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
