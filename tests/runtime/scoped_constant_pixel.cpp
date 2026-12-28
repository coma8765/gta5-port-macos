#include "scoped_feedback_fragment.hpp"
#include "scoped_constant_pixel.hpp"
#include "gpu/guest_surface_write.hpp"
#include "scoped_texel.hpp"
#include "scoped_linear_copy.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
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

// Generate a different schedule with reverse scalar loads, swapped mask
// bindings, independent interpolation and add order, and full waits.
void fragment_program() {
    using W = uint32_t;
    std::vector<W> code{0xbefc031e};
    auto emit = [&](W op, W extra) { code.push_back(op); code.push_back(extra); };
    for (W slot : {2u,1u,0u})
        emit(0xf408000e | ((32+4*slot)<<6), 0xfa000000 | (slot<<4));
    code.push_back(0xbf8c0000);
    emit(0xf4240714, 0xfa000000);
    emit(0xbe9e047e, 0xbefe0a7e);
    for (W axis : {1u,0u}) {
        const W p1 = 0xc8000000 | ((4+axis)<<18) | (axis<<8);
        emit(p1,p1 | 0x10001);
    }
    for (W mask : {1u,0u})
        emit(0xf0800108, ((8+mask)<<21) | ((2+2*mask)<<16) | ((6+mask)<<8) | 4);
    emit(0xf09c0f08, 0xc00004);
    emit(0xbf8c0000, 0x7c060ef0);
    code.push_back(0xbf8c0000);
    emit(0x7c060cf9,0x068680f0);
    code.push_back(0xbf8c0000);
    for (W src : {2u,3u})
        emit(0x200000f9 | ((6-src)<<17) | (src<<9), 0x06862680);
    code.push_back(0xbf8c0000);
    emit(0x020a38f9,0x86860680);
    emit(0xd5010002,0x3a80);
    code.push_back(0x5e060704);
    for (W axis : {1u,0u})
        emit(0x060000f9 | (axis<<17) | ((axis ? 2u : 5u)<<9), 0x06062600 | axis);
    emit(0x5e000300,0xbefe041e);
    emit(0xf8001c0f,0x300);
    code.push_back(0xbf810000);
    auto run = [&] {
        const std::span bytes(reinterpret_cast<const uint8_t*>(code.data()),code.size()*sizeof(W));
        if (decode_feedback_fragment(bytes) != std::array<unsigned,2>{1,0})
            throw std::logic_error("incorrect mask order");
    };
    run();
    constexpr auto error = "unsupported_feedback_fragment";
    for (auto& op : code) {
        op ^= 1;
        rejects(error, run);
        op ^= 1;
    }
    code.insert(code.begin(), 0xbfa00001);
    code.push_back(0xdeadbeef);
    run();
    code.resize(code.size()-2);
    while (!code.empty()) {
        rejects(error, run);
        code.pop_back();
    }
    rejects(error, run);
}

void feedback_ranges() {
    const auto producer = gpu::color_tiles(0x40000,128,256,gpu::TiledPixelFormat::rg16_float);
    if (feedback_prefix(producer,0x20000,0x20000) || feedback_prefix(producer,0x60000,0x20000) ||
        feedback_prefix(producer,0x40000,0x30000) != producer.size ||
        !feedback_grid(16,32,1) || !feedback_grid(32,16,1) ||
        feedback_grid(0,16,1) || feedback_grid(16,0,1) || feedback_grid(16,16,2) ||
        feedback_grid(2049,1,1) || feedback_grid(128,129,1))
        throw std::logic_error("incorrect feedback range or launch bounds");
    constexpr auto error = "partial_feedback_sample_range";
    rejects(error, [&] { feedback_prefix(producer,0x30000,0x20000); });
    rejects(error, [&] { feedback_prefix(producer,0x40000,0x10000); });
    rejects(error, [&] { feedback_prefix(producer,0x50000,0x20000); });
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
    auto verify = [&] { validate_linear_copy(user, args, dst, grid, target, base, 128, 128); };
    verify();
    constexpr auto error = "invalid_scoped_linear_copy";
    rejects(error, [&] { validate_linear_copy(std::span(user).first(13), args, dst, grid, target, base, 128, 128); });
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
    user[2] = dst[2] = 0x1fc03f;
    grid[0] = 32;
    args[8] = 256;
    // Two adjacent starting tiles overlap for a two-tile surface.
    rejects(error, [&] { validate_linear_copy(user, args, dst, grid, target, base, 256, 128); });
    constexpr auto wide_base = base + 65536;
    dst[0] = uint32_t(wide_base >> 8);
    auto wide = [&] { validate_linear_copy(user, args, dst, grid, target, wide_base, 256, 128); };
    wide();
    for (auto* word : {&user[2], &dst[2], &grid[0], &args[8]}) {
        *word ^= 1;
        rejects(error, wide);
        *word ^= 1;
    }
    user[2] = dst[2] = 0x1fc01f;
    grid[0] = 16;
    args[8] = 128;
    dst[0] = user[0];
    rejects(error, [&] { validate_linear_copy(user, args, dst, grid, target, target, 128, 128); });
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
    user[2] ^= 1;
    rejects("unsupported_feedback_inputs", verify);
    user[2] ^= 1;
    for (auto* word : {&user[10], &user[19], &user[28]}) {
        *word ^= 1;
        rejects(error, verify);
        *word ^= 1;
    }
    for (auto* word : {&user[24], &table[0], &table[4]}) {
        *word ^= 1;
        rejects("unsupported_compiled_sampler", verify);
        *word ^= 1;
    }
    user[2] = 0x1fc03f;
    user[8] = 0x900;
    user[9] = 0xc3800001;
    user[10] = user[2];
    user[11] = 0x91b00fac;
    user[17] |= 2;
    const auto bindings = validate_constant_descriptors(user, table);
    if (bindings.base.width != 256 || bindings.base.height != 128 ||
        bindings.masks[0].address != (1ull << 40) + 0x90000 || bindings.masks[0].bytes != 131072 ||
        bindings.masks[1].address != (2ull << 40) + 0x42000 || bindings.masks[1].bytes != 4)
        throw std::logic_error("incorrect feedback descriptors");
    user[10] = 0x1fc01f;
    const auto smaller = validate_constant_descriptors(user, table);
    if (smaller.masks[0].extent != FeedbackExtent{128,128} || smaller.masks[0].bytes != 65536 ||
        smaller.masks[1].extent != FeedbackExtent{1,1})
        throw std::logic_error("incorrect independent mask extent");
    user[10] = (1023u << 14) | 511u; // 2048x1024 exceeds the image budget.
    rejects(error, verify);
    user[10] = user[2];
    table[10] = 2;
    rejects("buffer_bounds", verify);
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

// IMAGE_SAMPLE_LZ followed by V_ADD_F32_SDWA clamp and V_CVT_PKRTZ_F16_F32.
// The selected addend must be finite. AnyPS5 7251c7a8 OperandAccess.cpp
// applyF32ResultModifiers and SpirvAluEmitterMath.cpp EmitFPSaturate32
// map NaN to +0 only with DX10_CLAMP. Evaluate the exceptional lanes after
// accounting for the add, so a NaN plus a positive bias stays NaN until clamp.
inline uint16_t feedback_channel(uint16_t bits, float bias) {
    const int exp = (bits >> 10) & 31;
    if (exp == 31) return bits == 0x7c00 ? 0x3c00 : 0;
    const int sig = (bits & 1023) + (exp ? 1024 : 0);
    const float sample = std::ldexp(float(bits & 0x8000 ? -sig : sig), std::max(1, exp) - 25);
    const float sum = sample + bias;
    if (sum <= 0) return 0;
    if (sum >= 1) return 0x3c00;
    return scoped_detail::texel_half_rtz(std::bit_cast<uint32_t>(sum));
}

std::vector<uint8_t> checked_feedback(gpu::TiledSurface surface, std::span<const uint8_t> tiled,
        std::span<const uint8_t> mask1, std::span<const uint8_t> mask2,
        std::array<float,2> addends, uint32_t ps_resource1) {
    IndexedDispatchAudit audit;
    const auto actual = feedback_pixels(surface, tiled, mask1, mask2, addends, ps_resource1, &audit);
    if (audit.shared_feedback_draws != 1 || audit.cpu_feedback_draws ||
        audit.specialized_attempts || audit.shared_flips)
        throw std::logic_error("incorrect feedback provider evidence");
    const std::array masks{mask1,mask2};
    std::vector<uint8_t> linear(surface.size);
    // The verified quad negates clip Y. Negative viewport scale then maps
    // nearest UV sample (x+0.5,y+0.5) to the same framebuffer pixel.
    for (uint32_t y = 0; y < surface.height; ++y)
        for (uint32_t x = 0; x < surface.width; ++x) {
            const auto at = gpu::guest_surface_offset(surface, x, y);
            std::array<uint16_t,2> rg{};
            std::memcpy(rg.data(), tiled.data() + at, sizeof(rg));
            for (unsigned i = 0; i < 2; ++i) {
                const auto red = masks[i][masks[i].size() == surface.size ? at : 0];
                rg[i] = feedback_channel(rg[i], red >= 128 ? addends[i] : 0.f);
            }
            std::memcpy(linear.data() + y * surface.row_bytes() + x * 4, rg.data(), sizeof(rg));
        }
    if (actual != linear) throw std::logic_error("feedback Metal result differs from CPU reference");
    std::vector<uint8_t> expected(surface.size);
    gpu::write_guest_surface(surface, linear, expected);
    if (feedback_tile(surface, actual) != expected)
        throw std::logic_error("feedback Metal tile copy differs from CPU reference");
    return actual;
}

void independent_masks() {
    // All three views occupy two tiles, with three different dimensions.
    // Fill inactive texels with a sentinel so padding cannot act as a mask.
    const auto base = gpu::color_tiles(0x100000,256,128,gpu::TiledPixelFormat::rg16_float);
    const auto first = gpu::rgba_tiles(0x120000,191,65);
    const auto second = gpu::rgba_tiles(0x140000,65,191);
    auto pattern = [](unsigned x, unsigned y) { return (x + 3*y) % 5 < 2; };
    auto mask = [&](gpu::TiledSurface view) {
        std::vector<uint8_t> bytes(view.size,255);
        for (unsigned y = 0; y < view.height; ++y)
            for (unsigned x = 0; x < view.width; ++x)
                bytes[gpu::guest_surface_offset(view,x,y)] = pattern(x,y) ? 128 : 127;
        return bytes;
    };
    const auto a = mask(first), b = mask(second);
    std::vector<uint8_t> zero(base.size);
    FeedbackDraw draw{base,zero,{a,{first.width,first.height}},{b,{second.width,second.height}},
                      {0.5f,0.25f},1u<<21};
    const auto rows = feedback_pixels(draw);
    if (rows.size() != base.size) throw std::logic_error("incomplete feedback output");
    for (unsigned y = 0; y < base.height; ++y)
        for (unsigned x = 0; x < base.width; ++x) {
            const double u = (x + 0.5) / base.width, v = (y + 0.5) / base.height;
            auto sample = [&](gpu::TiledSurface view) {
                return pattern(unsigned(u * view.width),unsigned(v * view.height));
            };
            const uint32_t expected = (sample(first) ? 0x3800u : 0u) |
                                      (sample(second) ? 0x34000000u : 0u);
            uint32_t pixel;
            std::memcpy(&pixel,rows.data() + y*base.row_bytes() + 4*x,sizeof(pixel));
            if (pixel != expected) throw std::logic_error("incorrect normalized feedback mask");
        }
    constexpr auto error = "unsupported_feedback_inputs";
    draw.first.data = std::span(a).first(a.size()-1);
    rejects(error, [&] { feedback_pixels(draw); });
    draw.first.data = a;
    for (auto extent : {FeedbackExtent{0,128}, FeedbackExtent{128,128}, FeedbackExtent{UINT32_MAX,2}}) {
        draw.first.extent = extent;
        rejects(error, [&] { feedback_pixels(draw); });
    }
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
    struct Rejected final : gpu::metal::OrderedRuns {
        explicit Rejected(Route route) : OrderedRuns(route) {}
        void append(size_t) override { throw std::runtime_error("feedback_append_failed"); }
        std::vector<uint8_t> finish() override { throw std::logic_error("unexpected feedback finish"); }
    };
    using Route = gpu::metal::OrderedRuns::Route;
    IndexedDispatchAudit audit;
    Rejected specialized(Route::specialized), failed(Route::shared);
    rejects("menu_probe_specialized_indexed", [&] { execute_feedback_run(specialized, &audit); });
    rejects("feedback_append_failed", [&] { execute_feedback_run(failed, &audit); });
    if (audit.specialized_attempts != 1 || audit.shared_feedback_draws || audit.cpu_feedback_draws)
        throw std::logic_error("incorrect rejected feedback evidence");
    const auto result = checked_feedback(surface, source, on, on, {0.5f,0.25f}, resource);
    const auto copy = feedback_tile(surface, result);
    if (result != linear || source != original || copy != tiled)
        throw std::logic_error("incorrect RG feedback or tile copy");

    // A second draw samples the copy with both biases disabled.
    if (checked_feedback(surface, copy, off, off, {1.f,1.f}, resource) != linear)
        throw std::logic_error("incorrect feedback round trip");

    // Smallest positive subnormal plus half a step truncates to one step.
    put(source, 0x14, 1, 0);
    const auto red = checked_feedback(surface, source, on, off, {0x1p-25f,0.5f}, resource);
    const auto green = checked_feedback(surface, source, off, on, {1.f,0.5004f}, resource);
    const size_t at = (128+1)*4;
    if (!std::ranges::equal(std::span(red).subspan(at,4), std::array<uint8_t,4>{1,0,0,0}) ||
        !std::ranges::equal(std::span(green).subspan(at,4), std::array<uint8_t,4>{1,0,0,0x38}))
        throw std::logic_error("incorrect independent mask selection or half truncation");

    std::array<uint8_t,256> padded{255};
    const auto saturated = checked_feedback(surface, source, on, padded, {-0.25f,2.f}, resource);
    if (!std::ranges::equal(std::span(saturated).subspan(at,4), std::array<uint8_t,4>{0,0,0,0x3c}))
        throw std::logic_error("incorrect padded mask or saturation");

    constexpr auto error = "unsupported_feedback_inputs";
    rejects(error, [&] { feedback_tile(surface, std::span(linear).first(65535)); });
    auto invalid = surface;
    invalid.address += 256;
    rejects(error, [&] { feedback_tile(invalid, linear); });
    const auto padded_surface = gpu::color_tiles(0x40000, 127, 128, surface.format);
    rejects(error, [&] { feedback_tile(padded_surface, linear); });

    // The dense operation also handles more than one tile and a different pitch.
    const auto wide = gpu::color_tiles(0x50000, 256, 128, surface.format);
    Bytes pair(wide.size);
    put(pair, 65536, 0x3400, 0x3800);
    auto rows = checked_feedback(wide, pair, off, off, {}, resource);
    if (rows[513] != 0x34 || rows[515] != 0x38 || feedback_tile(wide, rows) != pair)
        throw std::logic_error("second tile mismatch");
    Bytes red_mask(wide.size), green_mask(wide.size);
    red_mask[65536] = 128;
    green_mask[0] = 255;
    green_mask[65536] = 127;
    rows = checked_feedback(wide, pair, red_mask, green_mask, {0.5f,0.25f}, resource);
    if (rows[1] || rows[3] != 0x34 || rows[513] != 0x3a || rows[515] != 0x38 || rows[517])
        throw std::logic_error("incorrect nonuniform masks");
    rejects(error, [&] { feedback_pixels(wide, pair, source, green_mask, {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, on, std::span(padded).first(8), {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, on, on, {}, resource & ~(1u<<21)); });
    rejects(error, [&] { feedback_pixels(surface, std::span(source).first(65535), on, on, {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, std::span(on).first(3), on, {}, resource); });
    rejects(error, [&] { feedback_pixels(surface, source, on, {}, {}, resource); });
    rejects(error, [&] { feedback_pixels(gpu::rgba_tiles(0x30000,128,128), source, on, on, {}, resource); });
    // Every binary16 encoding in both channels, including signed zeros,
    // subnormals and NaN payloads. Cross both horizontal and vertical tiles.
    const auto square = gpu::color_tiles(0x80000,256,256,surface.format);
    Bytes all(square.size), a(square.size), b(square.size);
    for (uint32_t i = 0; i < 65536; ++i) {
        put(all, i*4, uint16_t(i), uint16_t(~i));
        a[i*4] = 127 + (i & 1);
        b[i*4] = 127 + ((i >> 1) & 1);
    }
    checked_feedback(square, all, off, off, {}, resource);
    checked_feedback(square, all, on, on, {0x1p-25f,-0x1p-24f}, resource);
    checked_feedback(square, all, a, b, {0.5004f,-0.125f}, resource);

    using F = std::numeric_limits<float>;
    for (float v : {F::infinity(), -F::infinity(), F::quiet_NaN()}) {
        rejects(error, [&] { feedback_pixels(surface, source, on, on, {v,0.f}, resource); });
        rejects(error, [&] { feedback_pixels(surface, source, on, on, {0.f,v}, resource); });
    }
}
}

int main() try {
    fragment_program();
    feedback_ranges();
    copy_binding();
    pixel_binding();
    registered_float_mode();
    tiled_feedback();
    independent_masks();
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "feedback_uma_unavailable") return 77;
    throw;
}
