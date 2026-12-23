#include "scoped_constant_pixel.hpp"
#include "scoped_linear_copy.hpp"
#include <limits>
#include <vector>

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

void registered_float_mode() {
    gpu::Resource header{0x100000,std::vector<uint8_t>(112)};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(header.bytes.data()+offset,&value,sizeof(value));
    };
    header.bytes[90] = 1;
    header.bytes[92] = 2;
    put(32,header.address+96);
    put(104,0xau);
    put(108,0x22c0141u);
    auto mode = [&] { return feedback_float_mode(header); };
    if (mode() != 0x22c0141u) throw std::logic_error("float mode mismatch");
    constexpr auto error = "invalid_feedback_float_mode";
    put(96,0xau);
    rejects(error,mode);
    put(96,0u);
    header.bytes[92] = 1;
    rejects(error,mode);
    header.bytes[92] = 2;
    for (auto offset : {95u,97u,100u,116u}) {
        put(32,header.address+offset);
        rejects(error,mode);
    }
    put(32,header.address+96);
    header.bytes[90] = 2;
    rejects(error,mode);
    header.bytes.resize(92);
    rejects(error,mode);
}

void tiled_feedback() {
    constexpr uint32_t resource = 0x22c0141;
    const auto surface = gpu::color_tiles(0x30000, 128, 128, gpu::TiledPixelFormat::rg16_float);
    using Bytes = std::vector<uint8_t>;
    Bytes source(surface.size);
    auto put = [](Bytes& bytes, size_t at, uint16_t r, uint16_t g) {
        bytes.at(at) = uint8_t(r);
        bytes.at(at+1) = uint8_t(r >> 8);
        bytes.at(at+2) = uint8_t(g);
        bytes.at(at+3) = uint8_t(g >> 8);
    };
    // Independent SW_64KB_R_X byte offsets for an asymmetric 128x128 tile.
    // Both masks select positive addends. NaNs survive the add and clamp
    // to zero, whereas a zero sample receives the selected addend.
    struct Sample { size_t x, y, offset; uint16_t r, g, out_r, out_g; };
    constexpr Sample samples[]{
        {  0,   0, 0x0000, 0x7e01, 0x7c00, 0x0000, 0x3c00},
        {127,   0, 0xaf8c, 0x7c00, 0xfc00, 0x3c00, 0x0000},
        {  0, 127, 0x5f70, 0xfc00, 0x3800, 0x0000, 0x3a00},
        {127, 127, 0xf0fc, 0x3400, 0xffff, 0x3a00, 0x0000},
        {  8,   8, 0x1000, 0xb400, 0xb800, 0x3400, 0x0000},
        { 64,  64, 0xcc00, 0x7c01, 0x3400, 0x0000, 0x3800},
    };
    Bytes linear(surface.size);
    for (size_t i = 0; i < surface.size; i += 4) put(linear, i, 0x3800, 0x3400);
    auto tiled = linear;
    for (const auto& s : samples) {
        put(source, s.offset, s.r, s.g);
        put(tiled, s.offset, s.out_r, s.out_g);
        put(linear, (s.y*128+s.x)*4, s.out_r, s.out_g);
    }
    const auto original = source;
    std::array<uint8_t,4> on{128,0,0,0}, off{127,255,255,255};
    const auto result = feedback_pixels(surface, source, on, on, {0.5f,0.25f}, resource);
    if (result.linear != linear || result.tiled != tiled || source != original)
        throw std::logic_error("incorrect RG feedback or tile copy");

    // Smallest positive subnormal plus half a step truncates to one step.
    put(source, 0x14, 1, 0);
    const auto red = feedback_pixels(surface, source, on, off, {0x1p-25f,0.5f}, resource);
    const auto green = feedback_pixels(surface, source, off, on, {1.f,0.5004f}, resource);
    const size_t at = (128+1)*4;
    if (!std::ranges::equal(std::span(red.linear).subspan(at,4), std::array<uint8_t,4>{1,0,0,0}) ||
        !std::ranges::equal(std::span(green.linear).subspan(at,4), std::array<uint8_t,4>{1,0,0,0x38}))
        throw std::logic_error("incorrect independent mask selection or half truncation");

    constexpr auto error = "unsupported_feedback_inputs";
    rejects(error, [&] { feedback_pixels(surface, source, on, on, {}, resource & ~(1u<<21)); });
    rejects(error, [&] { feedback_pixels(surface, std::span(source).first(65535), on, on, {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, std::span(on).first(3), on, {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, on, {}, {}, resource); });
    rejects(error, [&] { feedback_pixels(gpu::rgba_tiles(0x30000,128,128), source, on, on, {}, resource); });
    using F = std::numeric_limits<float>;
    for (float v : {F::infinity(), -F::infinity(), F::quiet_NaN()}) {
        rejects(error, [&] { feedback_pixels(surface, source, on, on, {v,0.f}, resource); });
        rejects(error, [&] { feedback_pixels(surface, source, on, on, {0.f,v}, resource); });
    }
}
}

int main() {
    copy_binding();
    pixel_binding();
    pixel_inputs();
    registered_float_mode();
    tiled_feedback();
}
