#pragma once
#include "archive_sample_view.hpp"
#include <string_view>

namespace archive_graphics {
// Generated descriptor checks for the offline analyzer. No device, pipeline
// or draw is needed to verify the ranges that the uploader will consume.
inline void check_pixel_bindings() {
    using namespace ps5::gpu;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("incorrect archive pixel binding");
    };
    auto reject = [&](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid archive pixel binding");
    };

    // 2x2x2 with a different RGBA8 texel at (1,1) in each padded plane.
    constexpr Address base = 0x120000001000;
    std::array<uint8_t,1024> bytes{};
    bytes[256+4] = 0xff;
    bytes[512+256+5] = 0xff;
    std::array memory{Snapshot{base, bytes}};
    std::array<Word,15> user{0x10, 0x43800012, 0x80004000, 0xa0000fac, 1, 0, 0, 0,
                             0x92, 0x00fff000, 0x05000000, 0, 0, 0, 0x3f400000};
    MetalStage ps;
    ps.samples.push_back({{-1,0}, {-1,8}, true});
    auto prefix = [&] { return pixel_user_prefix(ps, 15u << 1, user, 0); };
    auto sample = [&] { return resolve_sample(ps.samples.front(), ps.reads, {}, user, memory); };
    for (unsigned count : {4,14,15}) {
        ps.user_words = count;
        check(prefix().size() == count && prefix().data() == user.data());
        const auto view = sample();
        check(view.image.address == base && view.image.width == 2 && view.image.height == 2 &&
              view.depth == 2 && view.image.row_bytes == 256 && view.slice_bytes() == 512 &&
              view.image.bytes.size() == bytes.size());
        const auto texel = view.image.row_bytes + 4;
        check(view.image.bytes[texel] == 0xff && view.image.bytes[texel+1] == 0 &&
              view.image.bytes[view.slice_bytes()+texel] == 0 &&
              view.image.bytes[view.slice_bytes()+texel+1] == 0xff);
    }
    for (unsigned count : {14,15})
        reject("unsupported_pixel_inputs", [&] {
            pixel_user_prefix(ps, count << 1, std::span(user).first(14), 0);
        });
    ps.m0 = 14;
    reject("unsupported_pixel_inputs", prefix);
    ps.m0 = 15;
    ps.reads.push_back({2,0,4,true,-1,0,0});
    reject("invalid_pixel_user_slot", prefix);
    ps.user_slot = 31;
    reject("invalid_pixel_user_slot", prefix);
    ps.user_slot = 1;
    check(prefix().back() == 0x3f400000);
    ps.buffers.push_back({{-1,0},4,0,1,2});
    reject("invalid_pixel_user_slot", prefix);
    ps.user_slot = 2;
    reject("invalid_pixel_user_slot", prefix);
    ps.user_slot = 3;
    check(prefix().size() == ps.user_words);

    auto invalid = [&](unsigned word, Word value, std::string_view reason) {
        const auto saved = user[word];
        user[word] = value;
        reject(reason, sample);
        user[word] = saved;
    };
    invalid(1, 0x43c00012, "unsupported_volume_binding"); // wrong format
    invalid(2, 0x80004200, "unsupported_volume_extent"); // width > 2048
    invalid(2, 0x82000000, "unsupported_volume_extent"); // height > 2048
    invalid(3, 0xd0000fac, "unsupported_volume_binding"); // array
    invalid(3, 0xa0100fac, "unsupported_volume_binding"); // tiled
    invalid(3, 0xa0010fac, "unsupported_volume_binding"); // multiple mips
    invalid(3, 0x90000fac, "unsupported_volume_binding"); // 2D cannot stand in for 3D
    invalid(4, 1u << 16, "unsupported_volume_extent"); // BASE_ARRAY
    invalid(5, 1, "unsupported_volume_binding"); // UAV array pitch
    invalid(8, 0x12, "unsupported_volume_sampler"); // wrap Z, clamp XY
    invalid(4, 2048, "unsupported_volume_extent");
    invalid(4, UINT32_MAX, "unsupported_volume_extent");
    invalid(4, 2, "missing_range");
    invalid(10, 0x06000000, "unsupported_volume_sampler"); // linear Z
    reject("invalid_graphics_descriptor", [&] {
        resolve_sample(ps.samples[0], {}, {}, std::span(user).first(11), memory);
    });
    user[0] = UINT32_MAX;
    invalid(1, 0x438000ff, "buffer_overflow"); // last 256 bytes of the 48-bit address space
    user[0] = 0x10;
    user[9] = 0;
    user[10] = 0x01000000;
    check(sample().depth == 2);
    invalid(10, 0, "unsupported_volume_sampler"); // no Z filtering
    memory[0].data = std::span(bytes).first(1023);
    reject("missing_range", sample);
    const Snapshot split[]{{base, std::span(bytes).first(512)}, {base+512, std::span(bytes).last(512)}};
    reject("missing_range", [&] { resolve_sample(ps.samples[0], {}, {}, user, split); });
    memory[0].data = bytes;
    const Snapshot overlap[]{memory.front(), split[1]};
    reject("overlapping_snapshot", [&] { resolve_sample(ps.samples[0], {}, {}, user, overlap); });

    // A single Z plane is still a volume. Width 65 crosses the row boundary.
    user[1] = 0x03800012;
    user[2] = 0x80004010;
    user[4] = 0;
    const auto wide = sample();
    check(wide.depth == 1 && wide.image.width == 65 && wide.image.row_bytes == 512 &&
          wide.slice_bytes() == 1024);
    user[1] = 0x43800012;
    user[2] = 0x80004000;
    ps.samples[0].volume = false;
    user[10] = 0;
    reject("unsupported_image", sample);
    user[3] = 0x90000fac;
    user[4] = 63; // explicit 2D pitch minus one
    check(sample().image.bytes.size() == 512);
    // A load has no sampler. Its descriptor must never be dereferenced.
    ps.samples[0].load = true;
    ps.samples[0].sampler = {};
    check(sample().image.bytes.size() == 512);
    ps.samples[0].volume = true;
    reject("unsupported_volume_binding", sample); // 2D metadata cannot supply a volume
    user[3] = 0xa0000fac;
    user[4] = 1;
    const auto volume_load = sample();
    check(volume_load.depth == 2 && volume_load.image.bytes.size() == 2*volume_load.slice_bytes());
    check(volume_load.image.bytes[volume_load.image.row_bytes+4] == 0xff);
    check(volume_load.image.bytes[volume_load.slice_bytes()+volume_load.image.row_bytes+5] == 0xff);
    user[4] = 2;
    reject("missing_range",sample);
}
}
