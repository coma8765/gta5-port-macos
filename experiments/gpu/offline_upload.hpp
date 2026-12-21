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

// Decode all reachable fallthrough instructions once. This step uses only
// instruction words, register definitions and descriptor bounds. It never
// reads constant values, evaluates lanes or creates an output surface.
struct Instruction {
    enum Kind { load, less, select, bit_and, save_exec, branch, scalar_mul,
                shift_add, multiply, add_three, greater, add, byte_load, store };
    Kind kind;
    size_t pc;
    Word dst{}, x{}, y{}, z{};
};

inline std::vector<Instruction> decode(Words code, size_t constant_bytes) {
    using enum Instruction::Kind;
    std::vector<Instruction> ops;
    enum State { undefined, pending, ready };
    std::array<State, 108> s{};
    std::array<State, 16> v{};
    s[16] = s[17] = s[18] = ready;
    v[0] = v[1] = ready;
    bool scc = false, stored = false;
    std::optional<size_t> exit;
    size_t cursor = 0, pc = 0;
    auto check = [&](bool ok, const char* reason = "unsupported_upload_operand") {
        if (!ok) throw Error{reason, pc};
    };
    auto next = [&] {
        check(cursor < code.size(), "truncated_upload_instruction");
        return code[cursor++];
    };
    auto scalar = [&](Word reg) {
        check((reg >= 128 && reg <= 192) || (reg < s.size() && s[reg] == ready),
              "undefined_upload_sgpr");
    };
    auto pair = [&](Word reg) {
        if (reg == 126) return;
        check(reg <= 106 && !(reg & 1));
        scalar(reg); scalar(reg+1);
    };
    auto set = [&](Word reg, Word count, State value = ready) {
        check(!(reg % count) && reg >= 16 &&
              (reg+count <= 102 || (reg >= 106 && reg+count <= 108)));
        for (Word i = reg; i < reg+count; ++i) {
            check(s[i] != pending);
            s[i] = value;
        }
    };
    auto src = [&](Word reg) {
        if (reg < 256) return scalar(reg);
        check(reg-256 < v.size() && v[reg-256] == ready, "undefined_upload_vgpr");
    };
    auto vector = [&](Word dst, State value = ready) {
        check(dst < v.size() && v[dst] != pending);
        v[dst] = value;
    };

    while (cursor < code.size()) {
        pc = cursor;
        const Word op = next();
        const Word a = op & 255, b = (op >> 8) & 255, d = (op >> 16) & 127;
        if (op == 0xbf810000) {
            check(!exit || *exit == pc, "unsupported_upload_branch");
            check(stored, "missing_upload_store");
            return ops;
        }
        check(!stored, "unexpected_upload_tail");
        if ((op & ~31u) == 0xbfa00000) continue; // S_INST_PREFETCH
        if (op == 0xbf8cc07f) { std::ranges::replace(s, pending, ready); continue; } // LGKMCNT(0)
        if (op == 0xbf8c3f70) { std::ranges::replace(v, pending, ready); continue; } // VMCNT(0)
        const auto smem = op & ~0x1fc0u;
        if (smem == 0xf4200006 || smem == 0xf4240006 || smem == 0xf4280006) {
            // S_BUFFER_LOAD_DWORD{,X2,X4} immediate, s[12:15].
            const Word offset = next(), dst = (op >> 6) & 127;
            const Word count = 1u << ((op >> 18) & 3);
            check((offset & 0xffe00003) == 0xfa000000);
            const Word pos = offset & 0x1fffff;
            check(pos + count*4 <= constant_bytes, "upload_constant_bounds");
            set(dst, count, pending);
            ops.push_back({load, pc, dst, pos, count});
        } else if ((op >> 16) == 0xbf0a) { // S_CMP_LT_U32
            scalar(a); scalar(b);
            scc = true;
            ops.push_back({less, pc, 0, a, b});
        } else if ((op >> 23) == 0x10b && a == 126 && b == 128) { // S_CSELECT_B64 EXEC, 0
            check(scc);
            set(d, 2);
            ops.push_back({select, pc, d});
        } else if ((op >> 23) == 0x10f) { // S_AND_B64
            pair(a); pair(b); set(d, 2);
            scc = true;
            ops.push_back({bit_and, pc, d, a, b});
        } else if ((op >> 23) == 0x17d && b == 0x24) { // S_AND_SAVEEXEC_B64
            pair(a); set(d, 2);
            scc = true;
            ops.push_back({save_exec, pc, d, a});
        } else if ((op >> 16) == 0xbf88) { // S_CBRANCH_EXECZ to S_ENDPGM only
            const size_t target = cursor + (op & 65535);
            check(target < code.size() && code[target] == 0xbf810000 &&
                  (!exit || *exit == target), "unsupported_upload_branch");
            exit = target;
            ops.push_back({branch, pc});
        } else if ((op >> 23) == 0x126) { // S_MUL_I32
            scalar(a); scalar(b); set(d, 1);
            ops.push_back({scalar_mul, pc, d, a, b});
        } else if ((op >> 16) == 0xd746 || (op >> 16) == 0xd569 || (op >> 16) == 0xd76d) {
            // V_LSHL_ADD_U32, V_MUL_LO_U32, V_ADD3_U32
            const Word args = next(), x = args & 511, y = (args >> 9) & 511, z = (args >> 18) & 511;
            const auto kind = (op >> 16) == 0xd569 ? multiply :
                              (op >> 16) == 0xd746 ? shift_add : add_three;
            check(!b && !(args >> 27) && (kind != multiply || !z));
            src(x); src(y);
            if (kind != multiply) src(z);
            vector(a);
            ops.push_back({kind, pc, a, x, y, z});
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
            src(x); src(y);
            if (compare) set(dst, 2);
            else vector(dst);
            ops.push_back({compare ? greater : add, pc, dst, x, y});
        } else if (op == 0xe0002000) { // BUFFER_LOAD_FORMAT_X idxen s[8:11]
            const Word args = next(), dst = (args >> 8) & 255;
            check((args >> 16) == 0x8002);
            src(256 + (args & 255));
            vector(dst, pending);
            ops.push_back({byte_load, pc, dst, args & 255});
        } else if (op == 0xf0200f10) { // IMAGE_STORE XYZW, 3D s[0:7]
            const Word args = next(), coord = args & 255, value = args >> 8;
            check(!(args >> 16));
            for (Word i = 0; i < 3; ++i) src(256+coord+i);
            for (Word i = 0; i < 4; ++i) src(256+value+i);
            ops.push_back({store, pc, 0, coord, value});
            stored = true;
        } else throw Error{"unsupported_upload_instruction", pc};
    }
    throw Error{"missing_upload_end", cursor};
}

struct Plan {
    std::vector<Instruction> ops;
    Address entry, target;
    Word nx, ny, nz, width, height, depth, pitch;
    Bytes constants, input, backing;
};

inline Plan prepare(const SubmissionCapture& capture, const CommandEvent& cmd) {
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
    try {
        return {decode(code, constants.data.size()), entry, target, nx, ny, nz,
                width, height, depth, pitch, constants.data, input.data, backing};
    } catch (Error& e) {
        e.at_word("compute", code);
        e.word_address = entry + 4*e.offset;
        throw;
    }
}

// One 8x8 wave. EXEC only shrinks, so every currently active lane has
// all vector definitions proven by the straight-line decoder above.
inline void execute(const Plan& plan, auto store_lane, std::vector<bool>& written,
                    Word gx, Word gy, Word gz) {
    using enum Instruction::Kind;
    using Mask = uint64_t;
    std::array<Word, 108> s{};
    std::array<std::array<Word, 64>, 16> v{};
    Mask exec = ~Mask{};
    bool scc = false;
    s[16] = gx; s[17] = gy; s[18] = gz;
    for (Word i = 0; i < 64; ++i) { v[0][i] = i % 8; v[1][i] = i / 8; }
    auto scalar = [&](Word r) { return r >= 128 ? r-128 : s[r]; };
    auto pair = [&](Word r) { return r == 126 ? exec : s[r] | (Mask(s[r+1]) << 32); };
    auto mask = [&](Word r, Mask value) { s[r] = Word(value); s[r+1] = Word(value >> 32); };
    auto src = [&](Word r, Word lane) { return r < 256 ? scalar(r) : v[r-256][lane]; };
    auto lanes = [&](auto apply) {
        for (Word i = 0; i < 64; ++i) if (exec & (Mask{1} << i)) apply(i);
    };
    for (const auto& [kind, pc, dst, x, y, z] : plan.ops) {
        auto check = [&](bool ok, const char* reason) {
            if (ok) return;
            Error error{reason, pc, 0, 0, "compute"};
            error.word_address = plan.entry + pc*4;
            throw error;
        };
        switch (kind) {
        case load: std::memcpy(s.data()+dst, plan.constants.data()+x, 4*y); break;
        case less: scc = scalar(x) < scalar(y); break;
        case select: mask(dst, scc ? exec : 0); break;
        case bit_and: {
            const auto bits = pair(x) & pair(y);
            mask(dst, bits); scc = bits != 0;
            break;
        }
        case save_exec: {
            const auto prior = exec;
            exec &= pair(x);
            mask(dst, prior); scc = exec != 0;
            break;
        }
        case branch: if (!exec) return; break;
        case scalar_mul: s[dst] = scalar(x) * scalar(y); break;
        case greater: {
            Mask bits = 0;
            lanes([&](Word i) { if (src(x,i) > src(y,i)) bits |= Mask{1} << i; });
            mask(dst, bits);
            break;
        }
        case shift_add: case multiply: case add_three: case add:
            lanes([&](Word i) {
                const auto left = src(x,i), right = src(y,i);
                if (kind == multiply) v[dst][i] = left * right;
                else if (kind == add) v[dst][i] = left + right;
                else v[dst][i] = (kind == shift_add ? left << (right & 31) : left + right) + src(z,i);
            });
            break;
        case byte_load:
            lanes([&](Word i) {
                const Word index = v[x][i];
                check(index < plan.input.size(), "upload_source_bounds");
                v[dst][i] = plan.input[index];
            });
            break;
        case store:
            lanes([&](Word i) {
                const auto col = v[x][i], row = v[x+1][i], layer = v[x+2][i];
                check(col < plan.width && row < plan.height && layer < plan.depth,
                      "upload_destination_bounds");
                const size_t pixel = (size_t(layer)*plan.height + row)*plan.pitch + col;
                check(!written[pixel], "ambiguous_upload_store");
                written[pixel] = true;
                Word rgba = 0;
                for (Word c = 0; c < 4; ++c) {
                    const auto channel = v[y+c][i];
                    check(channel <= 255, "upload_format_conversion");
                    rgba |= channel << (8*c);
                }
                store_lane(i, pixel, rgba);
            });
            break;
        }
    }
}
}

// Static preflight only. Indices, coverage, duplicate writes and integer
// conversions depend on guest data and are checked only during replay.
inline void inspect_upload(const SubmissionCapture& capture, const CommandEvent& cmd) {
    (void)upload_detail::prepare(capture, cmd);
}

Resource offline_upload_metal(const SubmissionCapture&, const CommandEvent&);

// Standalone reference for uncompressed 3D RGBA8_UINT uploads. The original
// storage is copied, including all padding and texels untouched by the shader.
inline Resource offline_upload(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const auto plan = upload_detail::prepare(capture, cmd);
    Resource result{plan.target, {plan.backing.begin(), plan.backing.end()}};
    std::vector<bool> written(plan.backing.size()/4);
    auto store_lane = [&](Word, size_t pixel, Word rgba) {
        std::memcpy(result.bytes.data()+pixel*4, &rgba, 4);
    };
    for (Word z = 0; z < plan.nz; ++z)
        for (Word y = 0; y < plan.ny; ++y)
            for (Word x = 0; x < plan.nx; ++x)
                upload_detail::execute(plan, store_lane, written, x, y, z);
    return result;
}
}
