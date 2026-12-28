#include "scoped_dcc_sample.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("dcc sample assertion " + std::to_string(line));
}
void reject(std::string_view reason, auto attempt, int line = __builtin_LINE()) {
    try { attempt(); }
    catch (const gpu::Error& e) { return check(reason == e.reason,line); }
    catch (const std::runtime_error& e) { return check(reason == e.what(),line); }
    check(false,line);
}

constexpr uint64_t color = 0x2000000, keys = color + (4u << 20);
constexpr std::array<uint32_t,8> image{
    color >> 8,0xc3200000,0xffc0ff,0x91b00fac,0,0x700000,0x6b0000,keys >> 16};

void layout_tests() {
    const auto l = scoped_dcc_sample_layout(image);
    check(l.width == 1024 && l.height == 1024 && l.color.address == color &&
          l.color.bytes == 4194304 && l.keys.address == keys && l.keys.bytes == 16384);
    reject("submission_too_large",[&] {
        gpu::validate_ranges({0x10000,4},{},{},std::array{l.color,l.keys});
    });
    for (auto i : {1,2,3,4,5,6}) {
        auto bad = image;
        bad[i] ^= i == 1 ? 1u<<20 : i == 2 ? 1u<<12 : 1u;
        reject("unsupported_packed_dcc_image",[&] { scoped_dcc_sample_layout(bad); });
    }
    auto bad = image;
    bad[7] = color >> 16;
    reject("invalid_dcc_range",[&] { scoped_dcc_sample_layout(bad); });
    bad[7] = 0;
    reject("invalid_dcc_range",[&] { scoped_dcc_sample_layout(bad); });
    bad = image;
    bad[0] = 0xffffff00;
    bad[1] |= 255;
    reject("buffer_overflow",[&] { scoped_dcc_sample_layout(bad); });

    auto small = image;
    small[2] = 0;
    const auto s = scoped_dcc_sample_layout(small);
    check(s.width == 4 && s.height == 1 && s.color.bytes == 65536 && s.keys.bytes == 4096);
    std::vector<uint8_t> pixels(s.color.bytes,0x39), metadata(s.keys.bytes,0x10);
    pixels[256] = 0xfe;
    gpu::materialize_dcc_sample(s,pixels,metadata);
    check(pixels[252] == 0x39 && pixels[508] == 0xfe && pixels[509] == 0x39);
    const auto before = pixels;
    metadata.back() = 0;
    reject("mixed_dcc_keys",[&] { gpu::materialize_dcc_sample(s,pixels,metadata); });
    std::ranges::fill(metadata,0x01);
    reject("unsupported_dcc_key",[&] { gpu::materialize_dcc_sample(s,pixels,metadata); });
    reject("invalid_dcc_snapshot",[&] { gpu::materialize_dcc_sample(s,pixels,std::span(metadata).first(256)); });
    reject("invalid_dcc_snapshot",[&] { gpu::materialize_dcc_sample(s,std::span(pixels).subspan(4),metadata); });
    check(pixels == before);
    for (unsigned key : {0,0x40,0x80,0xc0}) {
        std::ranges::fill(metadata,key);
        gpu::materialize_dcc_sample(s,pixels,metadata);
        const auto value = (key & 128 ? 0x3fffffffu : 0u) | (key & 64 ? 0xc0000000u : 0u);
        for (size_t i = 0; i < pixels.size(); ++i)
            check(pixels[i] == uint8_t(value >> (8*(i%4))));
    }
}
}

int main() try {
    layout_tests();
    auto engine = cpu::unicorn();
    constexpr uint64_t slot = 0x100000, base = color-65536;
    engine->map(slot,0x4000,6);
    engine->protect_data(slot,0x4000,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(base));
    services::ScopedMap mappings;
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=keys+16384-base,.rdx=0x32,.rcx=0x10},all,all));
    gpu::SubmissionCapture capture{.origin=gpu::Origin::live,.queue_id=1,.sequence=1,
                                  .submit_pc=0x400000,.commands={base,{0xffff1000}}};
    engine->write(base,std::bit_cast<std::array<uint8_t,4>>(0xffff1000u));
    const auto encoded = gpu::encode_submission(capture);
    const std::vector<uint8_t> raw(4194304,0x42), expanded(16384,0xff), cleared(16384);
    engine->write(color,raw);
    engine->write(keys,expanded);
    ScopedDccSamples samples;
    ScopedWriteSet a(*engine,mappings,capture,base+512);
    const auto first = samples.load(image,a);
    check(std::ranges::equal(first,raw));
    reject("scoped_write_input_alias",[&] { a.stage(keys,cleared); });
    ScopedWriteSet b(*engine,mappings,capture,base+512);
    b.stage_dense_image(color,std::vector<uint8_t>(raw.size(),0xab));
    b.stage(keys,cleared);
    const auto second = samples.load(image,b);
    check(second.front() == 0 && second.back() == 0 && first.front() == 0x42);
    b.stage(keys,expanded);
    const auto third = samples.load(image,b);
    check(third.front() == 0xab && third.back() == 0xab && !second.front() && first.back() == 0x42);
    reject("dcc_sample_budget",[&] { samples.load(image,b); });
    check(encoded == gpu::encode_submission(capture));
    ScopedWriteSet c(*engine,mappings,capture,base+512);
    c.stage(keys,std::span(cleared).first(4));
    ScopedDccSamples other;
    reject("partial_scoped_image_dependency",[&] { other.load(image,c); });
    auto outside = image;
    outside[7] += 2;
    reject("invalid_scoped_image_input",[&] { other.load(outside,c); });
    return 0;
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
