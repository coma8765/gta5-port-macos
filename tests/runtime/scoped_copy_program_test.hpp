#pragma once

#include "scoped_image_copy.hpp"

namespace {
inline std::vector<uint32_t> generated_copy_program(bool array, uint32_t base) {
    using Word = uint32_t;
    const Word xy = base/2, input = xy+2, output = xy+4, data = xy+8;
    const Word sizes = base, origins = base+4, target = base+12;
    std::vector<Word> code;
    auto emit = [&](Word w) { code.push_back(w); };
    auto global = [&](Word axis) {
        emit(0xd7460000 | (xy+axis));
        emit((14+axis) | (131u << 9) | ((256+axis) << 18));
    };
    global(base == 32);
    global(base != 32);
    emit(0xf4280004 | (sizes << 6));
    emit(0xfa000020);
    emit(0xbf8c0000);
    emit(0xbf0a0010 | ((sizes+2) << 8));
    emit(0x8598807e); // s[24:25] = Z in range ? EXEC : 0
    emit(0x7d880000 | (xy << 9) | sizes);
    emit(0x7d8800f9 | ((xy+1) << 9));
    emit(0x06869a00 | (sizes+1)); // Y mask in s[26:27]
    emit(0x879c186a); // X & Z
    emit(0x87ea1c1a); // Y & (X & Z)
    emit(0xbeea246a);
    const auto branch = code.size();
    emit(0xbf880000);
    emit(0xf42c0004 | (origins << 6));
    emit(0xfa000000);
    emit(0xbf8cc07f);
    auto add = [&](Word dest, Word axis, Word offset) {
        emit(0x4a000000 | ((dest+axis) << 17) | ((xy+axis) << 9) | (origins+offset+axis));
    };
    for (Word axis : {1u,0u}) {
        add(output, axis, 0);
        add(input, axis, 4);
    }
    if (array) {
        emit(0x4a0000f9 | ((output+2) << 17) | ((origins+2) << 9));
        emit(0x86860610);
    }
    if (base == 48) emit(0xbf800003);
    emit(0xf40c0006 | (target << 6));
    emit(0xfa000000);
    emit(0xf0000f08);
    emit(input | (data << 8));
    emit(0xbf8c0070);
    emit(array ? 0xf0200f28 : 0xf0200f08);
    emit(output | (data << 8) | (target << 14));
    code[branch] |= Word(code.size()-branch-1);
    emit(0xbf810000);
    return code;
}

void verify_copy_program(auto check, auto reject) {
    using namespace ps5;
    using namespace ps5::runtime::live_profile;
    using Word = uint32_t;
    using Program = services::Shader::Program;
    // Assemble synthetic kernels with independent scalar/vector allocation,
    // reordered coordinate arithmetic and optional instruction padding.
    for (bool array : {false,true}) for (Word base : {32u,48u}) {
        auto code = generated_copy_program(array, base);
        const auto branch = size_t(std::ranges::find_if(code, [](auto w) {
            return (w >> 16) == 0xbf88;
        }) - code.begin());
        auto prove = [](std::span<const Word> words) {
            return scoped_copy_is_array({reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()}, 256);
        };
        check(prove(code) == array);
        for (size_t i = 0; i < code.size(); ++i) {
            reject([&] { prove(std::span(code).first(i)); });
            auto bad = code;
            bad[i] = 0xe01c2000; // unmodelled buffer write
            reject([&] { prove(bad); });
        }
        const size_t end = code.size()-1;
        auto mutate = [&](size_t index, Word bits) {
            auto bad = code;
            bad[index] ^= bits;
            reject([&] { prove(bad); });
        };
        mutate(4, 2); // different uniform buffer
        mutate(5, 4); // offset
        mutate(10, 1u << 9); // compare wrong axis
        mutate(13, 2); // omit a predicate
        mutate(branch, 1);
        mutate(branch+4, 4); // wrong origin
        mutate(end-7, 1); // different destination pointer
        mutate(end-4, 1u << 16); // source descriptor
        mutate(end-3, 1); // insufficient wait
        mutate(end-1, 1u << 8); // shifted pixel tuple
        mutate(end-1, 1u << 16); // partial destination descriptor
        code.push_back(123); // unreachable metadata
        check(prove(code) == array);

        gpu::SubmissionCapture capture{gpu::Origin::generated, 1, 1, 0x100, {0x1000, {}}, {}, {}, {}};
        auto& words = capture.commands.words;
        words = {0xc0027600,0x20c,0x40,0, 0xc0027600,0x212,9,0xb9c, 0xc0037600,0x207,8,8,1,
                 0xc00e7600,0x240, 0x1000,0xc0b00000,(31u << 14) | 7u,0x90900204,0,0,0,0,
                 0x2000,0x100000,3,0x4dfac,0x3000,0};
        const std::array offsets{words.size()};
        words.insert(words.end(), {0xc0031500,2,3,1,0x41});
        auto& resource = capture.resources.emplace_back();
        resource.address = 0x4000;
        resource.bytes.resize(code.size()*4);
        std::memcpy(resource.bytes.data(),code.data(),resource.bytes.size());
        std::optional<Program> registration = Program{{0x5000,0x4000,0},{128,resource.bytes.size()}};
        auto decode = [&](bool standalone) {
            return decode_scoped_copy(capture, offsets, offsets.front(), standalone, [&](auto pair) {
                check(pair == services::Shader::ProgramPair{0x20c,0x40,0x20d,0});
                return registration;
            });
        };
        for (bool standalone : {false,true}) {
            const auto result = decode(standalone);
            check(result.array == array && result.constants == 0x2000 && result.destination == 0x3000 &&
                  result.grid == std::array<Word,3>{2,3,1});
        }
        words[10] = 4; // local X size, independent of DISPATCH_DIRECT
        try { decode(true); check(false); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "invalid_scoped_copy_state" && e.offset == offsets.front());
        }
        words[10] = 8;
        if (array) {
            const auto shader = decode(true);
            auto dst = shader.source;
            dst[0] = 0x2000;
            dst[3] |= 4u << 28;
            dst[4] = (1u << 16) | 3; // view starts at physical slice one
            // 2x3 groups of 8x8 lanes cover 16x24 positions. The kernel
            // predicates keep only 11x19 texels in the middle view layer.
            std::array<Word,12> c{3,4,1,0,5,6,0,0,11,19,1};
            check(validate_image_copy_dispatch(shader, c, dst) == 1);
            const auto op = plan_image_copy(shader, c, dst);
            const auto pitch = op.target.slice_pitch;
            std::vector<uint8_t> src(op.source.slice_pitch,0xab), storage(4*pitch,0xcd);
            const auto physical = op.target.address + op.layer*pitch - (uint64_t(dst[0]) << 8);
            check(physical == 2*pitch);
            apply_image_copy(op, src, std::span(storage).subspan(physical,pitch));
            check(std::ranges::count(storage,0xab) == 11*19*2);
            for (auto slice : {0,1,3})
                check(std::ranges::count(std::span(storage).subspan(slice*pitch,pitch),0xcd) ==
                      static_cast<std::ptrdiff_t>(pitch));
            for (Word y = 0; y < 32; ++y)
                for (Word x = 0; x < 32; ++x) {
                    const bool active = x >= 3 && x < 14 && y >= 4 && y < 23;
                    check(storage[physical+op.target.offset(x,y)] == (active ? 0xab : 0xcd));
                }
            // Compression metadata and additional mip levels change storage
            // requirements even though they leave the dispatch shape intact.
            for (auto field : {5,6}) {
                auto unsupported = dst;
                unsupported[field] = field == 5 ? 1u << 4 : 1u << 21;
                check(validate_image_copy_dispatch(shader, c, unsupported) == 1);
                reject([&] { plan_image_copy(shader, c, unsupported); });
                auto too_wide = c;
                too_wide[8] = 17;
                reject([&] { validate_image_copy_dispatch(shader, too_wide, unsupported); });
            }
        }
        // A second dispatch inherits SH registers. The planner supplies both
        // offsets, so neither launch can be silently skipped.
        const std::array both{offsets[0], words.size()};
        words.insert(words.end(), {0xc0031500,5,6,1,0x41});
        const auto second = decode_scoped_copy(capture, both, both.back(), true,
                                               [&](auto) { return registration; });
        check(second.grid == std::array<Word,3>{5,6,1} && second.array == array);
        reject([&] { decode(true); });
        words.resize(both.back());
        words[6] = 0;
        reject([&] { decode(true); });
        words[6] = 9;
        registration->sizes.code -= 4;
        reject([&] { decode(true); });
        registration.reset();
        reject([&] { decode(false); });
    }
}
}
