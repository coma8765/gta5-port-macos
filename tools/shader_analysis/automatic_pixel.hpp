#pragma once

#include "../../experiments/live/scoped_indexed_draw.hpp"
#include "gpu/capture_draw_inputs.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <set>

namespace pixel_draws::automatic {
using namespace ps5::gpu;
namespace registration = ps5::runtime::live_profile::indexed_detail;

// A tiled attachment alone cannot bound a draw with shader stores. Walk
// both exact programs through END, admitting only register operations,
// reads, forward branches to instruction boundaries and ordinary exports.
inline bool attachment_only(const Resource& code, bool primitive) {
    using namespace ShaderRecompiler;
    using enum RdnaOpcode;
    using F = RdnaInstructionFamily;
    if (code.bytes.empty() || code.bytes.size() % 4 || code.bytes.size() > 524288) return false;
    std::vector<Word> words(code.bytes.size()/4);
    std::memcpy(words.data(), code.bytes.data(), code.bytes.size());
    RdnaProgram program;
    DecodeRdnaProgram(words, program);
    Word next = 0;
    for (const auto& i : program.instructions) {
        if (i.programCounter != next || i.op == Unknown) return false;
        next += i.wordCount * 4;
        switch (i.op) {
        case SEndpgm: break; // forward branches can skip an earlier END
        case SCbranchScc0: case SCbranchExecz: case SCbranchVccz:
            if (i.branchTarget < next || !FindInstructionAtProgramCounter(program, i.branchTarget))
                return false;
            break;
        case SSendmsg:
            if (!primitive || i.rawWords[0] != 0xbf900009) return false; // GS_ALLOC_REQ
            break;
        case Exp:
            if (primitive ? (i.exportTarget != 12 && i.exportTarget != 20 && i.exportTarget < 32) : i.exportTarget != 0)
                return false;
            break;
        case SLoadDwordx2: case SLoadDwordx4: case SLoadDwordx8:
        case SBufferLoadDword: case SBufferLoadDwordx2: case SBufferLoadDwordx4:
        case SBufferLoadDwordx8: case SBufferLoadDwordx16:
        case BufferLoadFormatXyzw: case ImageSample: case ImageGetResinfo:
        case SInstPrefetch: case SNop: case SWaitcnt:
        case SAndB32: case SAndB64: case SAndn2B64: case SOrB32: case SOrB64:
        case SXorB64: case SNorB64: case SBfeU32: case SBfeU64: case SSubI32:
        case SCmpEqU32: case SCselectB32: case SCselectB64:
        case SLshl4AddU32: case SLshlB32: case SLshrB64:
        case SMovB32: case SMovB64: case SWqmB64: case SAndSaveexecB64: case SBrevB32:
            break;
        default:
            switch (i.family) {
            case F::VOP1: case F::VOP2: case F::VOP3: case F::VOPC: case F::VINTRP:
                break;
            default: return false;
            }
        }
    }
    return !program.instructions.empty() && program.instructions.back().op == SEndpgm;
}

// Require a complete new PS pair and control in the same draw interval.
// CX tables may precede SH tables. A second bind consumes its own control.
inline bool fresh(std::span<const Packet> packets, const CommandEvent& draw) {
    // Earlier dispatch intervals have already been checked for writes.
    if (auto launch = std::ranges::find_last(packets,0x15,&Packet::opcode); !launch.empty())
        packets = {launch.begin()+1,packets.end()};
    bool pair = false, control = false, pending = false;
    for (const auto& p : packets) {
        const bool table = p.opcode == 0x63 || p.opcode == 0x9f;
        const bool sh = p.opcode == 0x63 || p.opcode == 0x76;
        if (!table && !sh && p.opcode != 0x69) continue;
        bool wrote_control = false;
        const size_t count = table ? p.pairs.size()/2 : p.payload.size()-1;
        auto reg = [&](size_t n) { return table ? p.pairs[2*n] : p.payload[0]+n; };
        for (size_t n = 0; n < count; ++n) {
            if (!sh) {
                if (reg(n) == 0x1b6) {
                    if (wrote_control || pending || (!table && control)) return false;
                    wrote_control = true;
                    pending = table;
                    control = !table && pair;
                }
            } else if (reg(n) == 8) {
                if (++n == count || reg(n) != 9) return false;
                control = pending;
                pending = false;
                pair = true;
            } else if (reg(n) == 9) return false;
        }
    }
    const auto width = draw.get(0xa1b6);
    return pair && control && width && (*width & ~0x8000u) <= 32;
}

// Only use events from the same successful reduction as the draw reader.
// All indirect tables, headers and code live in the protected snapshots.
// A failed prefix leaves earlier proofs intact and ends further discovery.
inline std::map<size_t,Address> widths(const SubmissionCapture& capture,
                                      std::span<const OrderedEvent> events,
                                      std::span<const Packet> packets) {
    std::map<size_t,Address> result;
    if (std::ranges::none_of(events, [](const auto& item) {
            const auto* cmd = std::get_if<CommandEvent>(&item);
            return cmd && cmd->kind == CommandKind::dispatch;
        })) return result;
    std::set<std::pair<Address,bool>> checked;
    size_t launches = 0, draws = 0;
    auto protect = [&](BufferExtent dst, size_t at, bool scratch = false) {
        for (const auto* b : {&capture.commands, &capture.vertex, &capture.fragment})
            if (!scratch || b != &capture.commands)
                check_fill_input(dst, b->address, b->words.size()*4, at);
        for (const auto& r : capture.resources)
            check_fill_input(dst, r.address, r.bytes.size(), at);
    };
    try {
        for (const auto& item : events) {
            if (const auto* sync = std::get_if<SyncEvent>(&item)) {
                if (sync->kind == SyncOp::standalone_release) {
                    const auto select = sync->mask >> 29;
                    if (select > 4 || (select && !sync->address)) break;
                    if (sync->address) {
                        check_resource_range(sync->address,8);
                        protect({sync->address,0,0,8}, sync->offset);
                    }
                } else if (sync->kind == SyncOp::write_data || sync->kind == SyncOp::release_mem) {
                    // Reduction owns the in-command NOP scratch label.
                    if (sync->bytes != 4) break;
                    protect({sync->address,0,0,4}, sync->offset, true);
                }
                continue;
            }
            const auto& cmd = std::get<CommandEvent>(item);
            if (cmd.kind == CommandKind::dispatch) {
                if (++launches > max_fill_steps || cmd.dispatch_y != 1 || cmd.dispatch_z != 1) break;
                const auto fill = decode_fill_footprint(cmd);
                draw_detail::validate_fill_program(capture, fill, cmd.offset);
                protect(fill.output, cmd.offset);
                continue;
            }
            if (++draws > 128 || !cmd.is_reduced_draw() || !cmd.operands().automatic ||
                cmd.operands().predicated || cmd.operands().initiator != 2) break;
            const auto end = std::ranges::lower_bound(packets,cmd.offset,{},&Packet::offset);
            if (end == packets.end() || end->offset != cmd.offset || end->opcode != 0x2d) break;
            auto resolve = [&](bool primitive) {
                const Word slot = primitive ? 0xc8 : 8;
                registration::Bank bank{{slot,cmd.require(0x2c00+slot)}, {slot+1,cmd.require(0x2c01+slot)}};
                const auto program = registration::program(capture,bank,primitive,cmd.offset);
                if (bank.at(slot+1) > 255 || program.entry != program.code.address)
                    throw Error{"automatic_entry",cmd.offset};
                return program;
            };
            const auto pixel = resolve(false);
            if (launches && fresh({packets.begin(),end},cmd))
                result.emplace(cmd.offset,pixel.entry);
            packets = packets.subspan(end-packets.begin()+1);

            // This draw's writes matter only for subsequent draws.
            // Single primitive stage and MRT0, no depth or stencil writes.
            if (cmd.require(0xa200) || cmd.require(0xa2d5) != 0x02002000 ||
                (cmd.require(0xa08e) & ~15u) || (cmd.require(0xa08f) & ~15u) ||
                (cmd.require(0xa1c5) & ~15u)) break;
            const auto target = tiled_target(cmd,TiledFormatPolicy::compiled);
            protect({target.address,0,0,target.size},cmd.offset);
            for (bool primitive : {false,true}) {
                const auto shader = primitive ? resolve(true) : pixel;
                if (checked.emplace(shader.entry,primitive).second && !attachment_only(shader.code,primitive))
                    return result;
            }
        }
    } catch (const Error&) {
    } catch (const std::runtime_error&) {
    } catch (const std::logic_error&) {
    }
    return result;
}
}
