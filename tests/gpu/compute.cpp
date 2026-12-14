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
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
