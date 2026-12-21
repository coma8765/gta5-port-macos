#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include <cstring>

namespace ps5::gpu {
namespace upload_detail {
using Words = std::span<const Word>;
using Bytes = std::span<const uint8_t>;

inline std::vector<Word> program(const SubmissionCapture& capture, const CommandEvent& cmd,
                                 std::span<const Snapshot> memory, fragment_resource::Binding binding) {
    using namespace fragment_resource;
    const Address entry = binding.entry();
    if (binding.hi > 255 || !entry) throw Error{"invalid_upload_entry", cmd.offset};
    std::optional<Allocation> allocation;
    for (const auto& r : capture.resources) {
        if (auto match = fragment_resource::match(r, binding, Stage::compute, true, true)) {
            if (allocation) throw Error{"ambiguous_upload_header", cmd.offset};
            allocation = match;
        }
    }
    if (!allocation) throw Error{"missing_upload_header", cmd.offset};
    auto bytes = resource_range(allocation->address, allocation->size, memory);
    if (entry < allocation->address || entry - allocation->address >= bytes.size())
        throw Error{"invalid_upload_entry", cmd.offset};
    bytes = bytes.subspan(entry - allocation->address);
    std::vector<Word> code(bytes.size()/4);
    std::memcpy(code.data(), bytes.data(), code.size()*4);
    return code;
}

struct Image {
    Word width, height, depth, pitch;
    Resource result;
    std::vector<bool> written;
};

// Restricted GFX10 integer compute interpreter. One 8x8 wave per group.
// EXEC may only shrink. Scalar loads and vector loads need their matching
// wait before use. A branch may only leave the wave at S_ENDPGM.
inline void execute(Words code, Bytes constants, Bytes bytes, Image& image,
                    Word gx, Word gy, Word gz) {
    using Mask = uint64_t;
    using Lanes = std::array<Word, 64>;
    std::array<std::optional<Word>, 128> s{};
    std::array<Lanes, 16> v{};
    std::array<bool, 16> defined{}, pending{};
    std::array<bool, 128> loading{};
    Mask exec = ~Mask{};
    std::optional<bool> scc;
    bool stored = false;
    size_t cursor = 0, pc = 0;
    s[16] = gx; s[17] = gy; s[18] = gz;
    defined[0] = defined[1] = true;
    for (Word i = 0; i < 64; ++i) { v[0][i] = i % 8; v[1][i] = i / 8; }

    auto check = [&](bool ok, const char* reason = "unsupported_upload_operand") {
        if (!ok) throw Error{reason, pc};
    };
    auto next = [&] {
        check(cursor < code.size(), "truncated_upload_instruction");
        return code[cursor++];
    };
    auto writable = [](Word reg) {
        return (reg >= 16 && reg <= 101) || reg == 106 || reg == 107;
    };
    auto scalar = [&](Word reg) -> Word {
        if (reg >= 128 && reg <= 192) return reg - 128;
        check(reg < s.size() && s[reg].has_value() && !loading[reg], "undefined_upload_sgpr");
        return *s[reg];
    };
    auto pair = [&](Word reg) -> Mask {
        if (reg == 126) return exec;
        check(reg <= 106 && !(reg & 1));
        return scalar(reg) | (Mask(scalar(reg+1)) << 32);
    };
    auto mask = [&](Word reg, Mask bits) {
        check(writable(reg) && !(reg & 1) && !loading[reg] && !loading[reg+1]);
        s[reg] = Word(bits); s[reg+1] = Word(bits >> 32);
    };
    auto src = [&](Word reg, Word lane) -> Word {
        if (reg < 256) return scalar(reg);
        reg -= 256;
        check(reg < v.size() && defined[reg] && !pending[reg], "undefined_upload_vgpr");
        return v[reg][lane];
    };
    auto lanes = [&](auto apply) {
        for (Word i = 0; i < 64; ++i) if (exec & (Mask{1} << i)) apply(i);
    };
    auto vector = [&](Word dst, auto value) {
        check(dst < v.size() && !pending[dst]);
        lanes([&](Word i) { v[dst][i] = value(i); });
        defined[dst] = true;
    };
    while (cursor < code.size()) {
        pc = cursor;
        const Word op = next();
        const Word a = op & 255, b = (op >> 8) & 255, d = (op >> 16) & 127;
        if (op == 0xbf810000) {
            check(stored || !exec, "missing_upload_store");
            return;
        }
        check(!stored, "unexpected_upload_tail");
        if ((op & ~31u) == 0xbfa00000) continue; // S_INST_PREFETCH
        if (op == 0xbf8cc07f) { loading.fill(false); continue; } // LGKMCNT(0)
        if (op == 0xbf8c3f70) { pending.fill(false); continue; } // VMCNT(0)
        const auto smem = op & ~0x1fc0u;
        if (smem == 0xf4200006 || smem == 0xf4240006 || smem == 0xf4280006) {
            // S_BUFFER_LOAD_DWORD{,X2,X4} with immediate offset, s[12:15].
            const Word offset = next(), dst = (op >> 6) & 127;
            const Word count = 1u << ((op >> 18) & 3);
            check((offset & 0xffe00003) == 0xfa000000 && writable(dst) && writable(dst+count-1) &&
                  !(dst % count));
            const Word pos = offset & 0x1fffff;
            check(pos + count*4 <= constants.size(), "upload_constant_bounds");
            for (Word k = 0; k < count; ++k) {
                Word value;
                std::memcpy(&value, constants.data()+pos+k*4, 4);
                check(!loading[dst+k]);
                s[dst+k] = value;
                loading[dst+k] = true;
            }
        } else if ((op >> 16) == 0xbf0a) { // S_CMP_LT_U32
            scc = scalar(a) < scalar(b);
        } else if ((op >> 23) == 0x10b && a == 126 && b == 128) { // S_CSELECT_B64 EXEC, 0
            check(scc.has_value());
            mask(d, *scc ? exec : 0);
        } else if ((op >> 23) == 0x10f) { // S_AND_B64
            auto bits = pair(a) & pair(b);
            mask(d, bits); scc = bits != 0;
        } else if ((op >> 23) == 0x17d && b == 0x24) { // S_AND_SAVEEXEC_B64
            const auto prior = exec;
            exec &= pair(a);
            mask(d, prior); scc = exec != 0;
        } else if ((op >> 16) == 0xbf88) { // S_CBRANCH_EXECZ
            const size_t target = cursor + (op & 65535);
            check(target < code.size() && code[target] == 0xbf810000, "unsupported_upload_branch");
            if (!exec) cursor = target;
        } else if ((op >> 23) == 0x126) { // S_MUL_I32
            check(writable(d) && !loading[d]);
            s[d] = scalar(a) * scalar(b);
        } else if ((op >> 16) == 0xd746 || (op >> 16) == 0xd569 || (op >> 16) == 0xd76d) {
            // V_LSHL_ADD_U32, V_MUL_LO_U32, V_ADD3_U32
            const Word args = next(), x = args & 511, y = (args >> 9) & 511, z = (args >> 18) & 511;
            check(!b && !(args >> 27) && ((op >> 16) != 0xd569 || !z));
            vector(a, [&](Word i) {
                const auto left = src(x,i), right = src(y,i);
                if ((op >> 16) == 0xd569) return left * right;
                return ((op >> 16) == 0xd746 ? left << (right & 31) : left + right) + src(z,i);
            });
        } else if ((op >> 17) == (0x7d880000 >> 17) || (op >> 25) == 0x25) {
            // V_CMP_GT_U32 / V_ADD_NC_U32. Allow only whole-DWORD SDWA.
            const bool compare = (op >> 25) != 0x25;
            Word x = op & 511, y = 256 + ((op >> 9) & 255);
            Word dst = compare ? 106 : ((op >> 17) & 255);
            if (x == 249) {
                const auto ext = next();
                if (compare) {
                    check((ext & 0xffff8000) == 0x06868000);
                    dst = (ext >> 8) & 127;
                } else {
                    check((ext & ~255u) == 0x86860600);
                    y -= 256;
                }
                x = ext & 255;
            }
            if (compare) {
                Mask bits = 0;
                lanes([&](Word i) { if (src(x,i) > src(y,i)) bits |= Mask{1} << i; });
                mask(dst, bits);
            } else vector(dst, [&](Word i) { return src(x,i) + src(y,i); });
        } else if (op == 0xe0002000) { // BUFFER_LOAD_FORMAT_X idxen s[8:11]
            const Word args = next(), dst = (args >> 8) & 255;
            check((args >> 16) == 0x8002);
            vector(dst, [&](Word i) {
                const Word index = src(256 + (args & 255),i);
                check(index < bytes.size(), "upload_source_bounds");
                return bytes[index];
            });
            pending[dst] = true;
        } else if (op == 0xf0200f10) { // IMAGE_STORE XYZW, 3D s[0:7]
            const Word args = next(), coord = 256 + (args & 255), value = 256 + (args >> 8);
            check(!(args >> 16));
            lanes([&](Word i) {
                const auto x = src(coord,i), y = src(coord+1,i), z = src(coord+2,i);
                check(x < image.width && y < image.height && z < image.depth, "upload_destination_bounds");
                const size_t pixel = (size_t(z)*image.height + y)*image.pitch + x;
                check(!image.written[pixel], "ambiguous_upload_store");
                image.written[pixel] = true;
                for (Word c = 0; c < 4; ++c) {
                    const auto channel = src(value+c,i);
                    check(channel <= 255, "upload_format_conversion");
                    image.result.bytes[pixel*4+c] = uint8_t(channel);
                }
            });
            stored = true;
        } else throw Error{"unsupported_upload_instruction", pc};
    }
    throw Error{"missing_upload_end", cursor};
}
}

// Standalone reference for uncompressed 3D RGBA8_UINT uploads. The original
// storage is copied, including all padding and texels untouched by the shader.
inline Resource offline_upload(const SubmissionCapture& capture, const CommandEvent& cmd) {
    using namespace upload_detail;
    const std::span<const Word> words = capture.commands.words;
    if (cmd.kind != CommandKind::dispatch || cmd.thread_dimensions || !cmd.state ||
        cmd.offset > words.size() || words.size()-cmd.offset < 5)
        throw Error{"invalid_upload_grid", cmd.offset};
    const auto dispatch = words.subspan(cmd.offset, 5);
    const Word nx = dispatch[1], ny = dispatch[2], nz = dispatch[3];
    if (dispatch[0] != 0xc0031500 || dispatch[4] != 0x41 || nx != cmd.count ||
        !nx || !ny || !nz || nx > 4096 || ny > 4096 || nz > 4096 || Address(nx)*ny*nz > 4096)
        throw Error{"invalid_upload_grid", cmd.offset};
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (cmd.get(reg).value_or(0)) throw Error{"invalid_upload_grid", cmd.offset};
    if (cmd.require(0x2e07) != 8 || cmd.require(0x2e08) != 8 || cmd.require(0x2e09) != 1 ||
        cmd.require(0x2e12) != 0x402c00c1 || cmd.require(0x2e13) != 0xba0)
        throw Error{"unsupported_upload_layout", cmd.offset};
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const fragment_resource::Binding binding{cmd.require(0x2e0c), cmd.require(0x2e0d), cmd.offset};
    const Address entry = binding.entry();
    const auto code = upload_detail::program(capture, cmd, memory, binding);
    auto buffer = [&](Word slot, Word stride, Word format) {
        const auto hi = cmd.require(slot+1), count = cmd.require(slot+2);
        const Address address = cmd.require(slot) | (Address(hi & 65535) << 32);
        if (!address || (stride == 16 && address % 4) || hi >> 16 != stride ||
            cmd.require(slot+3) != format || !count)
            throw Error{"unsupported_upload_buffer", cmd.offset};
        return Snapshot{address, resource_range(address, Address(count)*stride, memory)};
    };
    const auto input = buffer(0x2e48, 1, 0x5004);
    const auto constants = buffer(0x2e4c, 16, 0x4dfac);
    const auto hi = cmd.require(0x2e41), dims = cmd.require(0x2e42), control = cmd.require(0x2e43);
    const Address target = (Address(cmd.require(0x2e40)) << 8) | (Address(hi & 255) << 40);
    const Word width = 1 + ((hi >> 30) | ((dims & 4095) << 2)), height = 1 + (dims >> 14);
    const Word depth = cmd.require(0x2e44) + 1;
    const bool tiled = control == 0xa1b00fac;
    if (!target || (hi & ~0xc00000ffu) != (60u << 20) || dims & ~0x0fffcfffu ||
        !depth || depth > 8192 || cmd.require(0x2e45) != 0x700000 ||
        cmd.require(0x2e46) || cmd.require(0x2e47) ||
        (tiled ? (width != 1 || height != 1 || depth != 1 || target % 65536) : control != 0xa0000fac))
        throw Error{"unsupported_upload_image", cmd.offset};
    // AnyPS5 TextureTiling.cpp ComputeThickLayout aligns linear rows to
    // 256 bytes. SW_64KB_R_X is qualified only at aligned origin (0,0,0).
    const Word pitch = (width+63) & ~63u;
    const size_t extent = tiled ? 65536 : size_t(pitch)*height*depth*4;
    if (extent > (128u << 20)) throw Error{"upload_image_limit", cmd.offset};
    const auto backing = resource_range(target, extent, memory);
    for (const auto& view : {input, constants})
        if (target < view.address + view.data.size() && view.address < target + extent)
            throw Error{"aliased_upload_input", cmd.offset};
    Image image{width, height, depth, pitch, {target, {backing.begin(), backing.end()}},
                std::vector<bool>(extent/4)};
    try {
        for (Word z = 0; z < nz; ++z)
            for (Word y = 0; y < ny; ++y)
                for (Word x = 0; x < nx; ++x)
                    execute(code, constants.data, input.data, image, x, y, z);
    } catch (Error& e) {
        e.at_word("compute", code);
        e.word_address = entry + 4*e.offset;
        throw;
    }
    return std::move(image.result);
}
}
