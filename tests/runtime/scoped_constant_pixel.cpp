#include "scoped_constant_pixel.hpp"
#include "scoped_linear_copy.hpp"
#include <limits>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void rejects(std::string_view reason, auto run) {
    try { run(); }
    catch (const gpu::Error& e) {
        if (reason == e.reason) return;
        throw;
    }
    catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::logic_error("expected rejection");
}

void copy_binding() {
    constexpr uint64_t target = 0x100020000ull, base = 0x100030000ull;
    std::array<uint32_t,14> user{
        uint32_t(target >> 8), 0xc1b00000, 0x1fc01f, 0x9000022c, 0, 0x700000, 0, 0,
        0x1000, 0x100001, 3, 0x4dfac, 0x2000, 1};
    std::array<uint32_t,8> dst{uint32_t(base >> 8), 0xc1b00000, 0x1fc01f, 0x91b0022c,
                               0, 0x700000, 0, 0};
    std::array<uint32_t,12> args{0,0,0,0,0,0,0,0,128,128,1,0xabcdef};
    std::array<uint32_t,3> grid{16,16,1};
    auto verify = [&] { validate_linear_copy(user, args, dst, grid, target, base); };
    verify();
    constexpr auto error = "invalid_scoped_linear_copy";
    rejects(error, [&] { validate_linear_copy(std::span(user).first(13), args, dst, grid, target, base); });
    for (auto* word : {&user[3], &user[12], &dst[0], &dst[3], &dst[6], &grid[0], &grid[1],
                       &grid[2], &args[0], &args[1], &args[4], &args[5], &args[8], &args[9], &args[10]}) {
        *word ^= 1;
        rejects(error, verify);
        *word ^= 1;
    }
    user[10] = 2;
    rejects("buffer_bounds", verify);
    user[10] = 3;
    user[8] = uint32_t(target - 4);
    rejects(error, verify);
    user[8] = 0x1000;
    user[12] = uint32_t(base + 65532);
    rejects(error, verify);
    user[12] = 0x2000;
    dst[0] = user[0];
    rejects(error, [&] { validate_linear_copy(user, args, dst, grid, target, target); });
}

void pixel_binding() {
    std::array<uint32_t,30> user{
        0x300, 0xc1d00000, 0x1fc01f, 0x91b0022c, 0, 0x700000, 0, 0,
        0x410, 0x03800000, 0, 0x90100fac, 0, 0x700000, 0, 0,
        0x420, 0x03800000, 0, 0x90100fac, 0, 0x700000, 0, 0,
        0x92, 0xfff000, 0x05000000, 0, 0x60000, 1};
    std::array<uint32_t,12> table{0x92,0xfff000,0x05000000,0, 0x92,0xfff000,0x05000000,0,
                                  0x70000,0x100001,1,0x4dfac};
    auto verify = [&] { validate_constant_descriptors(user, table); };
    verify();
    constexpr auto error = "unsupported_constant_pixel_binding";
    rejects(error, [&] { validate_constant_descriptors(user, std::span(table).first(11)); });
    for (auto* word : {&user[2], &user[10], &user[19], &user[28]}) {
        *word ^= 1;
        rejects(error, verify);
        *word ^= 1;
    }
    for (auto* word : {&user[24], &table[0], &table[4]}) {
        *word ^= 1;
        rejects("unsupported_compiled_sampler", verify);
        *word ^= 1;
    }
    table[10] = 2;
    rejects("buffer_bounds", verify);
}

void pixel_inputs() {
    std::array<uint8_t,65536> base{};
    std::array<uint8_t,4> white{255,255,255,255};
    std::array<uint8_t,256> padded{};
    std::ranges::copy(white, padded.begin());
    if (constant_pixel(base, white, padded, {-2.f,-0.f}) != std::array<uint8_t,4>{})
        throw std::logic_error("unexpected constant pixel");
    constexpr auto error = "unsupported_constant_pixel_inputs";
    rejects(error, [&] { constant_pixel(std::span(base).first(65535), white, padded, {}); });
    rejects(error, [&] { constant_pixel(base, white, std::span(padded).first(8), {}); });
    for (auto* byte : {&base.back(), &base[0]}) {
        *byte ^= 1;
        rejects(error, [&] { constant_pixel(base, white, padded, {}); });
        *byte ^= 1;
    }
    white[0] = 128;
    padded[0] = 127;
    if (constant_pixel(base, white, padded, {0.5004f,1.f}) != std::array<uint8_t,4>{0,0x38,0,0})
        throw std::logic_error("mask threshold or half truncation");
    padded[0] = 255;
    if (constant_pixel(base, white, padded, {0x1p-24f,2.f}) != std::array<uint8_t,4>{1,0,0,0x3c})
        throw std::logic_error("half subnormal or saturation");
    for (size_t i=0; i<base.size(); i+=4) base[i+1] = 0x38;
    if (constant_pixel(base, white, padded, {-0.25f,0.125f}) != std::array<uint8_t,4>{0,0x34,0,0x30})
        throw std::logic_error("sampled RG feedback");
    using F = std::numeric_limits<float>;
    for (float v : {F::infinity(), -F::infinity(), F::quiet_NaN()}) {
        rejects(error, [&] { constant_pixel(base, white, padded, {0.f,v}); });
        rejects(error, [&] { constant_pixel(base, white, padded, {v,0.f}); });
    }
}
}

int main() {
    copy_binding();
    pixel_binding();
    pixel_inputs();
}
