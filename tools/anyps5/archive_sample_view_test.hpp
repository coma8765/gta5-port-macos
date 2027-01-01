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

    // Both DIM values can reach the same decoder dimension. Change only
    // the descriptor to distinguish six array slices from one square cube.
    {
        constexpr Address address = 0x1000;
        std::array<uint8_t,6*512> storage{};
        storage[256] = 11;
        storage[4*512+4] = 22;
        storage[5*512+256+4] = 33;
        storage[5*512+4] = 44;
        std::array snapshots{Snapshot{address, storage}};
        std::array<Word,8> image{0x10, 0x43800000, 0x80004000, 0xd0000fac, 5};
        std::array<Word,4> sampler{0x92, 0, 0, 0};
        std::array<Word,2> instruction{0xf09c0f18, 0x00400000};
        std::array<float,4> args{1.75f, 1.25f, 5.f, 0.f};
        unsigned count = 3;
        bool wqm = false;
        auto read = [&] {
            return resolve_layered_texel(instruction, wqm, std::span(args).first(count),
                                         image, sampler, snapshots);
        };
        const auto array = read();
        check(array.kind == LayeredKind::array2d && array.layer == 5 && array.rgba[0] == 33);
        image[3] = 0xb0000fac;
        const auto face = read();
        check(face.kind == LayeredKind::cube && face.layer == 5 && face.rgba[0] == 44);
        args = {1.25f, 1.75f, 0.f};
        check(read().rgba[0] == 11);
        for (float index : {-1.f, 0.5f, 6.f, 7.f, 8.f, INFINITY, NAN}) {
            args[2] = index;
            reject("unsupported_layered_coordinate", read);
        }
        args = {NAN, 1.75f, 0.f};
        reject("unsupported_layered_coordinate", read);
        args[0] = 1.25f;
        image[2] = 0x80000000;
        reject("unsupported_layered_extent", read); // non-square
        image[2] = 0x80004000;
        for (Word extent : {0u, 4u, 6u, 0x10006u}) {
            image[4] = extent;
            reject("unsupported_layered_extent", read);
        }
        for (Word view : {0u, 0x90000facu, 0xa0000facu, 0xd0100facu, 0xd0010facu}) {
            image[3] = view;
            reject("unsupported_layered_binding", read);
        }
        image[3] = 0xd0000fac;
        image[4] = 0x50004;
        reject("unsupported_layered_extent", read);
        image[4] = 0x30004;
        args = {0.75f, 0.25f, 1.f, 0.f};
        instruction[0] = 0xf0900f28; // explicit LOD after the relative slice
        reject("unsupported_layered_sample", read);
        count = 4;
        sampler = {0x92, 0x00fff000, 0x05000000, 0};
        check(read().layer == 4 && read().rgba[0] == 22);
        args[2] = 2.f;
        reject("unsupported_layered_coordinate", read);
        args[2] = 1.f;
        args[3] = 1.f;
        reject("unsupported_layered_sample", read);
        args[3] = 0.f;
        instruction[0] = 0xf0800f28;
        reject("unsupported_layered_sample", read);
        count = 3;
        reject("unsupported_layered_sample", read); // implicit without whole-quad mode
        wqm = true;
        check(read().rgba[0] == 22);
        for (Word op : {0xf09c0f08u, 0xf09c0f10u, 0xf0940f28u, 0xf09c0f2au}) {
            instruction[0] = op; // 2D, volume, bias, NSA
            reject("unsupported_layered_sample", read);
        }
        instruction[0] = 0xf09c0f28;
        instruction[1] = 0x00200000; // sampler aliases the second half of T#
        reject("unsupported_layered_descriptors", read);
        instruction[1] = 24u << 16; // T# s96..103, S# s0..3
        check(read().rgba[0] == 22);
        instruction[1] = 25u << 16;
        reject("unsupported_layered_descriptors", read);
        instruction[1] = 26u << 21; // S# s104..107 straddles VCC
        reject("unsupported_layered_descriptors", read);
        instruction[1] = (25u << 21) | (252u << 8);
        check(read().rgba[0] == 22); // four results through v255
        instruction[1] += 1u << 8;
        reject("unsupported_layered_sample", read);
        instruction = {0xf09c0828, (25u << 21) | (255u << 8)};
        check(read().rgba[0] == 22); // alpha alone occupies one VGPR
        instruction[0] = 0xf09c0928;
        reject("unsupported_layered_sample", read);

        // Direct image and a sampler loaded from a user pointer into s100..103.
        instruction = {0xf09c0f28, 25u << 21};
        ScalarMemory sm(0);
        std::vector<Read> reads;
        std::string bindings;
        sm.load(reads, bindings, false, 8, 100, 4, 0);
        std::array<Word,10> users{};
        std::ranges::copy(image, users.begin());
        users[8] = 0x2000;
        std::array<uint8_t,16> state{};
        std::memcpy(state.data(), sampler.data(), state.size());
        const std::array draw{snapshots[0], Snapshot{users[8], state}};
        auto preflight = [&] {
            return preflight_layered_texel(instruction, wqm, std::span(args).first(count),
                                            sm, reads, users, draw);
        };
        try {
            preflight();
            throw std::runtime_error("accepted pending sampler load");
        } catch (const ScalarMemory::DataflowError&) {}
        sm.wait();
        check(preflight().rgba.data() == read().rgba.data());
        state[0] = 0;
        reject("unsupported_sampler", preflight);
        instruction[1] = 0x00400000;
        reject("unsupported_layered_binding", [&] {
            resolve_layered_texel(instruction, wqm, std::span(args).first(3), {}, sampler, snapshots);
        });
        sampler[2] |= 1u << 20;
        reject("unsupported_sampler", read);
        reject("unsupported_sampler", [&] {
            resolve_layered_texel(instruction, wqm, std::span(args).first(3), image, {}, snapshots);
        });
        sampler[2] = 0x05000000;
        snapshots[0].data = std::span(storage).first(5*512-1);
        reject("missing_range", read); // include final padding even for an earlier texel
    }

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
