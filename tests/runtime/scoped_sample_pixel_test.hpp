#pragma once

#include "scoped_sample_pixel.hpp"
#include "scoped_sample_binding.hpp"
#include <bit>
#include <string_view>
#include <utility>

namespace {
// Synthetic gfx1010 Wave64 program. Read T# at byte 64, replace the
// table descriptor in s[8:11] with S# and reuse VCC to save EXEC.
constexpr auto sample_pixel_program() {
    return std::array<uint32_t,29>{
        0xbfa00001,0xbefc0305,0x8f6a8404,
        0xf4080200,0xfa000000,0xf40c0301,0xfa000040,
        0xbf8cc07f,0xf4280204,0xd4000000,0xbeea047e,0xbefe0a7e,
        0xc8080400,0xc80c0500,0xc8100300,
        0xc8090401,0xc80d0501,0xc8110301,
        0xbf8cc07f,0xf0800f09,0x00430802,0xbefe046a,0xbf8c3f70,
        0x10161704,0x5e001308,0x5e02170a,0xf8001c0f,0x100,0xbf810000};
}

void test_sample_binding() {
    using W = uint32_t;
    std::array<W,5> user{0x1000,0,0x2000,0,2};
    std::array<W,4> buffer{0x3000,0,48,0};
    const std::array<W,4> sampler{1,2,3,4};
    const std::array<W,8> image{9,8,7,6,5,4,3,2};
    std::vector<uint8_t> scratch;
    bool short_read=false;
    auto read = [&](uint64_t at,size_t size) -> std::span<const uint8_t> {
        check((at==0x1000 && size==16) || (at==0x3020 && size==16) || (at==0x2040 && size==32));
        scratch.resize(size);
        const auto data = at==0x1000 ? buffer.data() : at==0x3020 ? sampler.data() : image.data();
        std::memcpy(scratch.data(),data,size);
        return std::span(scratch).first(size-short_read);
    };
    auto run = [&] { return scoped_detail::read_sample_binding(user,64,read); };
    const auto binding = run();
    check(binding.sampler==sampler && binding.image==image);
    auto reject = [&](W& field,W value) {
        const auto saved=field;
        field=value;
        bool failed=false;
        try { run(); }
        catch (const std::runtime_error& e) {
            failed=std::string_view(e.what())=="unsupported_scoped_sample_binding";
        }
        field=saved;
        check(failed);
    };
    reject(buffer[2],47); // sampler straddles the end of the table
    reject(buffer[1],0x80000000); // swizzled addressing
    reject(user[4],0x10000002); // shifted offset would wrap
    reject(user[3],0x10000);
    reject(user[0],0x1002);
    buffer[0]=0xffffffe0;
    buffer[1]=0xffff;
    user[4]=0;
    reject(buffer[2],48); // selected element fits, declared extent crosses 48 bits
    buffer={0x3000,0,48,0};
    short_read=true;
    reject(user[4],2);
}

void test_scoped_sample_pixel() {
    test_sample_binding();
    using W = uint32_t;
    const auto code = sample_pixel_program();
    auto validate = [](const auto& words) {
        const auto bytes = std::bit_cast<std::array<uint8_t,sizeof(words)>>(words);
        return scoped_detail::validate_sample_pixel(bytes);
    };
    check(validate(code) == 64);

    // T# first. Reuse s4:s5 after indexing and setting M0, overwrite
    // the UV inputs at the sample, reverse the MUL and pack in place.
    auto other = code;
    other[3] = 0xf40c0401;
    other[5] = 0xf4080100;
    other[6] = 0xfa000000;
    other[8] = 0xf4280202;
    for (unsigned i : {12,13,15,16}) other[i] += 4u << 18;
    other[20] = 0x00440606;
    other[23] = 0x10120909;
    other[24] = 0x5e0c0f06;
    other[25] = 0x5e101308;
    other[27] = 0x806;
    check(validate(other) == 0);
    auto invalid = [&](const auto& words) {
        try { validate(words); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_scoped_sample_pixel");
            return;
        }
        throw std::runtime_error("invalid_sample_pixel_accepted");
    };
    for (unsigned i : {1,2}) {
        std::swap(other[i],other[7]); // s5 or s4 already overwritten
        invalid(other);
        std::swap(other[i],other[7]);
    }
    auto reject = [&](unsigned at,W word) {
        auto bad = code;
        bad[at] = word;
        invalid(bad);
    };
    reject(2,0x8f6a8304); // wrong stride
    reject(3,0xf4080000); // destroys the image pointer
    reject(4,0xfa000004);
    reject(5,0xf40c2301); // SMEM modifier
    reject(6,0xfa000002);
    reject(6,0xfafffffc);
    reject(8,0xf4280304); // S# overwrites T#
    reject(9,0xd4000004);
    reject(9,0x08000000); // unscaled s4
    reject(10,0xbf800000); // missing EXEC save
    reject(11,0xbf800000);
    reject(12,0xc8000400); // clobber barycentric x
    reject(16,0xc80d0401); // mismatched interpolation phases
    reject(17,0xbf800000); // incomplete alpha
    reject(19,0xf0800f08); // unadjusted sample
    reject(19,0xf0801f09); // unnormalized
    reject(20,0x00440802); // wrong T#
    reject(20,0x00630802); // wrong S#
    reject(20,0x00430402); // overwrite alpha
    reject(20,0x0043ff02); // destination overflow
    reject(21,0xbf800000); // missing EXEC restore
    reject(23,0x10161504); // multiply sampled blue
    reject(24,0x5e021308); // clobber packed RG
    reject(26,0xf800180f); // unpacked export
    reject(28,0xbf800000);
}
}
