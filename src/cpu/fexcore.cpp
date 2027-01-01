#ifdef PS5_ARM_CALL_AUDIT
#include "arm_call_audit.hpp"
#endif
#include "fexcore.hpp"
#ifdef PS5_FEX_BUILD_BLOCK_PROFILE
#include <os/signpost.h>
#endif
#include "reference.hpp"
#include "fex_code.hpp"
#include "fex_profile.hpp"
#include "fex_edges.hpp"
#include "fex_byte_add.hpp"
#include "fex_invert_bridge.hpp"
#ifdef PS5_FEX_STATIC_HEADER
#include "fex_static_regions.hpp"
#endif
#ifdef PS5_ARM_NATIVE_HEADER
#include "arm_native.hpp"
#include "checked_x87.hpp"
#include "native_service_text.hpp"
#endif
#include "fex_checked_plan.hpp"
#include "fex_goal30.hpp"
#include "fex_state.hpp"
#include "fex_address.hpp"
#include "fex_fp_helper.hpp"
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#if defined(PS5_FEX_CHECKED_IR) && defined(FEXCORE_CHECKED_VEX_V1) && defined(FEXCORE_CHECKED_FRONTEND_V1) && \
    !defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_FEX_STATIC_HEADER)
#define PS5_HAS_COLD_COMPILER
#include "cold_compiler.hpp"
#include "cold_trace.hpp"
#include "cold_rebuild.hpp"
#include "cold_recipe_session.hpp"
#include "native_service_text.hpp"
#endif
#ifdef FEXCORE_N0_TRACE
#include "fex_n0.hpp"
#endif
#if defined(FEXCORE_CHECKED_VEX_V1) && !defined(FEXCORE_CHECKED_VMULSD_V1)
#error "Rebuild FEXCore with experiments/fex/build.sh in a fresh prefix for VMULSD support"
#endif
#if defined(FEXCORE_CHECKED_VEX_V1) && !defined(FEXCORE_CHECKED_VADDSS_MEM_V1)
#error "Rebuild FEXCore with experiments/fex/build.sh in a fresh prefix for memory VADDSS support"
#endif
#if defined(FEXCORE_CHECKED_VEX_V1) && !defined(FEXCORE_CHECKED_VEX_DOUBLE_V1)
#error "Rebuild FEXCore with experiments/fex/build.sh in a fresh prefix for VEX double support"
#endif
#if defined(FEXCORE_CHECKED_VEX_V1) && !defined(FEXCORE_CHECKED_VEX_FLOAT_V1)
#error "Rebuild FEXCore with experiments/fex/build.sh in a fresh prefix for VEX single arithmetic"
#endif
#include <charconv>
#include <chrono>
#include <mach/mach_time.h>
#include <algorithm>
#include <atomic>
#include <cfenv>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <utility>
#include <stdexcept>
#include <unordered_map>
#include <string_view>
#include <string>

namespace ps5::cpu {
#ifdef PS5_ARM_NATIVE_HEADER
using arm_native::Transitions;
#endif
namespace {
using namespace FEXCore;
uint64_t now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
// Keep both samples around every FEX entry, including private trap exits.
// Convert cumulative ticks only at reporting boundaries so the hot path
// need not scale a monotonic timestamp twice for each short fragment.
uint64_t ticks_to_ns(uint64_t ticks) {
    static const auto scale = [] {
        mach_timebase_info_data_t ratio{};
        if (mach_timebase_info(&ratio) != KERN_SUCCESS || !ratio.denom) std::terminate();
        return ratio;
    }();
    return static_cast<unsigned __int128>(ticks) * scale.numer / scale.denom;
}
// A generated program owns primary execution by construction. Only the
// fixture archive also serves tests of standalone checked execution.
#if defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_ARM_NATIVE_FIXTURE)
constexpr bool continuous_requested() { return true; }
#else
bool continuous_requested() {
    const char* v = std::getenv("PS5_FEX_CONTINUOUS");
    return v && std::string_view(v) == "1";
}
#endif
struct ConfigLifetime {
    inline static bool multiblock{};
    ConfigLifetime() {
        Config::Initialize();
        Config::Load();
        Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
        if (continuous_requested()) {
            const auto* multi = std::getenv("PS5_FEX_MULTIBLOCK");
            multiblock = multi && std::string_view(multi) == "1";
            Config::Set(Config::CONFIG_MULTIBLOCK, multiblock ? "1" : "0");
        }
    }
    ~ConfigLifetime() { Config::Shutdown(); }
};

struct Hooks final : HLE::SyscallHandler {
#ifdef FEXCORE_CHECKED_FRONTEND_V1
#ifdef FEXCORE_CHECKED_HOT_REGIONS_V1
    FexEdges edges;
    uint64_t CheckedHotSuccessor(uint64_t pc, uint64_t taken, uint64_t next) override {
        return edges.successor(pc, taken, next);
    }
    uint64_t* CheckedEdgeCounters(uint64_t pc, uint64_t taken, uint64_t next) override {
        return edges.counters(pc, taken, next);
    }
#endif
    FexMemory* guest{};
#ifdef FEXCORE_N0_TRACE
    std::unique_ptr<FexN0> n0;
    uint64_t* N0Trace(uint64_t pc, uint64_t size, uint64_t count, uint64_t* id) override {
        return n0 ? n0->site(*guest, pc, size, count, id) : nullptr;
    }
#endif
    HLE::CheckedRun run{};
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_METRICS_V1)
    FexCheckedPlan* collecting{};
    Core::CpuStateFrame* frame{};
    void PreCompile() override {
        if (collecting) collecting->observe_cold(run.CompiledBlocks, frame->DebugLastCompiledGuestRip);
    }
#elif defined(PS5_HAS_COLD_COMPILER) && defined(FEXCORE_CHECKED_METRICS_V1)
    std::unique_ptr<cold::CheckedRebuilds> rebuilds;
    Core::CpuStateFrame* measured_frame{};
    void PreCompile() override {
        if (rebuilds) rebuilds->sample(run.CompiledBlocks, run.CompileNS, run.EmittedBytes,
                                      measured_frame->DebugLastCompiledGuestRip);
    }
    void finish_compiles(uint64_t requested = 0) {
        if (rebuilds) {
            PreCompile();
            rebuilds->drain(requested);
        }
    }
#endif
    HLE::CheckedRun* GetCheckedRun() override { return guest ? &run : nullptr; }
    uint64_t CheckedMemoryTable() const override { return guest ? guest->checked_table() : 0; }
    const uint8_t* CheckedCodePage(uint64_t page) override {
        return guest && !(page & 4095) ? guest->text(page) : nullptr;
    }
#endif
#ifdef PS5_FEX_CHECKED_IR
#if !defined(FEXCORE_INLINE_MOVE_V2) || FEXCORE_INLINE_MOVE_V2 != 1
#error PS5_FEX_CHECKED_IR requires the FEX build with experiments/fex/runtime.patch
#endif
    // Compile-time only. A private RIP always names one immutable recipe.
    std::unordered_map<uint64_t, HLE::CheckedMove> moves;
    bool UsesInlineCheckedMoves() const override {
#ifdef FEXCORE_CHECKED_FRONTEND_V1
        if (guest) return false;
#endif
        return true;
    }
    const HLE::CheckedMove* QueryCheckedMove(uint64_t pc) override {
        auto it = moves.find(pc);
        return it == moves.end() ? nullptr : &it->second;
    }
#endif
    uint64_t base{}, length{};
    Hooks() { OSABI = HLE::SyscallOSABI::OS_GENERIC; }
    uint64_t HandleSyscall(Core::CpuStateFrame*, HLE::SyscallArguments*) override {
        std::terminate(); // Unreachable in the admitted grammar.
    }
    HLE::ExecutableRangeInfo QueryGuestExecutableRange(Core::InternalThreadState*, uint64_t address) override {
#ifdef FEXCORE_CHECKED_FRONTEND_V1
        if (guest) return {address & ~4095ULL, 4096, false};
#endif
        return {base, length, false};
    }
    std::optional<ExecutableFileSectionInfo> LookupExecutableFileSection(
            Core::InternalThreadState*, uint64_t) override { return {}; }
};

struct Fragment {
    // Points into the local emission buffer until the fragment is interned.
    uint8_t* bytes{};
    FexRegs regs{};
    uint8_t source[64]{};
    unsigned size{}, emitted{}, count{};
    unsigned wide_moves{};
    struct Access { FexOperand op; unsigned offset{}, scratch{}; bool forwarded{}; unsigned output{}; };
    std::array<Access, 4> accesses{};
    unsigned nmem{}, terminal{};
    int32_t displacement{};
    bool entered{}, precompiled{}, conditional{}, call{}, ret{};
    FexFloat fp{};
    uint16_t zero_high{};
#ifdef PS5_FEX_CHECKED_IR
    // A miss commits exactly the prefix preceding this private marker.
    struct Marker {
        HLE::CheckedMove move;
        FexRegs prefix;
        unsigned offset, guest_bytes, count, accesses, wide;
    };
    std::vector<Marker> ir;
#endif
    // Optional private chain of eight copies with a precise exit per copy.
    std::vector<uint8_t> loop;
    bool loop_entered{};
    uint8_t prefix[4 + 16]{};
    bool prefix_entered{};
};

// A positive length proves a complete instruction with no guest memory,
// segment, trap, PC-relative or control-flow operand. Never pass unchecked
// trailing bytes to FEX, including at the end of a guest page.
unsigned decode(const uint8_t* p, FexRegs& r, uint16_t* zero_high = nullptr) {
    unsigned i = 0;
    const bool word = p[0] == 0x66;
    if (word) ++i;
    const bool vex = p[0] == 0xc4 || p[0] == 0xc5;
    unsigned ext = 0, control = 0;
    if (vex) {
        if (p[0] == 0xc4) {
            if ((p[1] & 31) == 3 && (p[2] & 0x87) == 1 && p[3] == 0x21 && p[4] >= 0xc0) {
                // VINSERTPS xmm,xmm,xmm,imm8. Include the immediate in the
                // span check and the emitted stream. FEX applies the mask
                // after insertion and clears the high half of the full YMM.
                const unsigned lhs = (~p[2] >> 3) & 15;
                const unsigned rhs = (p[4] & 7) | ((~p[1] & 0x20) >> 2);
                const unsigned dst = ((p[4] >> 3) & 7) | ((~p[1] & 0x80) >> 4);
                r.vread |= ((1u << lhs) | (1u << rhs)) & ~r.vwrite;
                r.vwrite |= 1u << dst;
                return 6;
            }
            if ((p[1] & 31) != 1) return 0;
            ext = (~p[1] >> 5) & 7;
            control = p[2];
            i = 3;
        } else {
            ext = (~p[1] >> 5) & 4;
            control = p[1];
            i = 2;
        }
    } else if ((p[i] & 0xf0) == 0x40) ext = p[i++];
    const auto op = p[i++];
    if (!vex) {
        // Accumulator forms have no ModRM. AL/AX preserve the upper
        // bits through the full RAX input. REX.W uses sign-extended imm32.
        // ADC/SBB consume CF and cannot enter this flag-independent path.
        const unsigned family = op & 0xfe;
        switch (family) {
        case 0x04: case 0x0c: case 0x24: case 0x2c: // ADD, OR, AND, SUB
        case 0x34: case 0x3c: case 0xa8:           // XOR, CMP, TEST
            // Keep redundant and mixed prefixes on the reference decoder.
            if ((ext && (word || ext != 0x48)) || (!(op & 1) && (word || ext))) return 0;
            r.read |= 1u & ~r.write;
            if (family != 0x3c && family != 0xa8) r.write |= 1u;
            r.flags = true;
            r.logical = family == 0x0c || family == 0x24 || family == 0x34 || family == 0xa8;
            return i + (!(op & 1) ? 1 : word ? 2 : 4);
        default:
            if (word && ((ext & 8) || (op != 0x89 && op != 0x8b))) return 0;
        }
    }
    if (!vex && op >= 0xb8 && op <= 0xbf) {
        r.write |= 1u << ((op & 7) | ((ext & 1) << 3));
        return i + (ext & 8 ? 8 : 4);
    }
    if (!vex && !ext && op == 0x90) return i;
    const auto modrm = p[i++];
    if (modrm < 0xc0) return 0;
    const unsigned reg = 1u << (((modrm >> 3) & 7) | ((ext & 4) << 1));
    const unsigned rm = 1u << ((modrm & 7) | ((ext & 1) << 3));
    if (vex) {
        if (op == 0x57 && !(control & 7)) {
            r.vread |= (rm | (1u << ((~control >> 3) & 15))) & ~r.vwrite;
            r.vwrite |= reg;
        } else if ((control & 127) == 0x79 && op == 0x6e) {
            r.read |= rm & ~r.write;
            r.vwrite |= reg;
        } else if ((control & 127) == 0x79 && op == 0x7e) {
            r.vread |= reg & ~r.vwrite;
            r.write |= rm;
        } else {
            const unsigned dst = (op == 0x11 || op == 0x29 || op == 0x7f) ? rm : reg;
            const auto move = vex_move(op, control, true, std::countr_zero(dst));
            if (!move.width) return 0;
            if (move.width < 32) {
                // Unicorn may decode a narrow move as SSE and retain YMMH.
                // Check the original destination before any side effects.
                if (!zero_high || (r.vwrite & dst)) return 0;
                *zero_high |= dst;
                r.vread |= dst;
            }
            r.vread |= (move.store ? reg : rm) & ~r.vwrite;
            r.vwrite |= dst;
        }
    } else {
        if (op == 0x81 || op == 0x83 || op == 0xc7) {
            const auto sub = (modrm >> 3) & 7;
            if (op == 0xc7) {
                if (sub) return 0;
                r.write |= rm;
            } else {
                if (sub == 2 || sub == 3) return 0;
                r.read |= rm & ~r.write;
                if (sub != 7) r.write |= rm;
                r.flags = true;
                r.logical = sub == 1 || sub == 4 || sub == 6;
            }
            return i + (op == 0x83 ? 1 : 4);
        }
        switch (op) {
        case 0x89: case 0x8b:
            // A word move merges the low 16 bits with the old destination.
            r.read |= (word ? (reg | rm) : (op == 0x89 ? reg : rm)) & ~r.write;
            r.write |= op == 0x89 ? rm : reg;
            break;
        case 0x01: case 0x03: case 0x09: case 0x0b: case 0x21: case 0x23:
        case 0x29: case 0x2b: case 0x31: case 0x33: case 0x39: case 0x3b: case 0x85:
            r.read |= (reg | rm) & ~r.write;
            if (op < 0x39) r.write |= (op & 2) ? reg : rm;
            r.flags = true;
            r.logical = op == 0x09 || op == 0x0b || op == 0x21 || op == 0x23 ||
                        op == 0x31 || op == 0x33 || op == 0x85;
            break;
        default: return 0;
        }
    }
    return i;
}
// All admitted operations are non-faulting, write complete registers and
// have no flags input. Work backwards from an exit where every register
// and arithmetic flag is observable. Keep the original byte range for
// identity, stop checks and instruction accounting.
void optimize(Fragment& b) {
    struct Op { unsigned offset, size; FexRegs regs; };
    std::array<Op, 64> ops{};
    unsigned n = 0;
    for (unsigned i = 0; i < b.size;) {
        auto& op = ops[n++];
        op.offset = i;
        op.size = decode(b.source + i, op.regs);
        if (!op.size) throw std::logic_error("fex_plan_decode");
        if (op.regs.vwrite && op.size >= 4 && b.source[i + op.size - 2] == 0x57 && std::has_single_bit(op.regs.vread))
            op.regs.vread = 0; // VXORPS with identical sources
        i += op.size;
    }
    uint16_t live = 0xffff, vlive = 0xffff;
    bool flags = true;
    for (unsigned i = n; i--;) {
        auto& op = ops[i];
        const auto& r = op.regs;
        if (!(r.write & live) && !(r.vwrite & vlive) && !(r.flags && flags)) {
            op.size = 0;
            continue;
        }
        live = (live & ~r.write) | r.read;
        vlive = (vlive & ~r.vwrite) | r.vread;
        if (r.flags) flags = false;
    }
    b.emitted = 0;
    b.regs = {};
    for (unsigned i = 0; i < n; ++i) {
        auto& op = ops[i];
        if (!op.size) continue;
        std::memcpy(b.bytes + b.emitted, b.source + op.offset, op.size);
        b.emitted += op.size;
        const auto& r = op.regs;
        b.regs.read |= r.read & ~b.regs.write;
        b.regs.vread |= r.vread & ~b.regs.vwrite;
        b.regs.write |= r.write;
        b.regs.vwrite |= r.vwrite;
        if (r.flags) {
            b.regs.flags = true;
            b.regs.logical = r.logical;
        }
    }
}

// Preflight every slot relative to the original RSP. Only pointers are
// prepared here. FEX performs the actual loads and stores in program order,
// including a POP that reads a just-pushed value. A failed preflight falls
// back at the original PC before any changes have been made.
bool stack_op(Fragment& b, const uint8_t* p, unsigned span) {
    int delta = 0;
    FexRegs regs{};
    regs.read = regs.write = 1u << 4;
    while (b.size < span && b.nmem < b.accesses.size()) {
        const auto* q = p + b.size;
        const unsigned prefix = q[0] == 0x41;
        if (span - b.size <= prefix) break;
        const bool call = q[0] == 0xe8, ret = q[0] == 0xc3;
        const uint8_t op = q[prefix];
        if (!call && !ret && (op & 0xf0) != 0x50) break;
        // Calls use a temporary return address in R14. Dispatch restores
        // R14 after a return as well, so never alias a preceding stack op.
        if ((call || ret) && ((regs.read | regs.write) & (1u << 14))) break;
        const unsigned reg = call || ret ? 14 : (op & 7) + prefix * 8;
        if (reg == 4 || (call && span - b.size < 5)) break;
        const bool push = call || (!ret && op < 0x58);
        if (!call && !ret) {
            if (push) regs.read |= (1u << reg) & ~regs.write;
            else regs.write |= 1u << reg;
        }
        FexOperand m;
        m.reg = reg;
        m.base = 4;
        m.width = 8;
        m.store = push;
        m.displacement = delta - (push ? 8 : 0);
        delta += push ? -8 : 8;
        b.accesses[b.nmem++] = {m, b.size};
        b.size += call ? 5 : 1 + prefix;
        ++b.count;
        if (call || ret) {
            b.call = call;
            b.ret = ret;
            if (call) std::memcpy(&b.displacement, q + 1, 4);
            b.terminal = call ? 5 : 1;
            break;
        }
    }
    if (!b.count) return false;
    b.regs = regs;
    // At most four guest operands leave at least eight encodable scratch
    // registers. Exclude RSP/R12 and RBP/R13 to avoid SIB and disp32.
    unsigned free = 0xcfcf & ~(regs.read | regs.write);
    if (b.call || b.ret) free &= ~(1u << 14);
    for (unsigned i = 0; i < b.nmem; ++i) {
        auto& a = b.accesses[i];
        a.scratch = std::bit_width(free) - 1;
        free &= ~(1u << a.scratch);
        a.output = b.emitted;
        b.bytes[b.emitted++] = 0x48 | ((a.op.reg & 8) >> 1) | (a.scratch >> 3);
        b.bytes[b.emitted++] = a.op.store ? 0x89 : 0x8b;
        b.bytes[b.emitted++] = ((a.op.reg & 7) << 3) | (a.scratch & 7);
    }
    if (delta) {
        // One flag-preserving RSP adjustment for the whole sequence.
        const uint8_t lea[]{0x48, 0x8d, 0x64, 0x24, static_cast<uint8_t>(delta)};
        std::memcpy(b.bytes + b.emitted, lea, sizeof(lea));
        b.emitted += sizeof(lea);
    }
    b.bytes[b.emitted] = 0xcc;
    std::memcpy(b.source, p, b.size);
    return true;
}

bool translate(Fragment& b, const uint8_t* src, unsigned span, bool aot) {
    if (stack_op(b, src, span)) return true;
    // Padding permits decoder lookahead but never admits partial instructions.
    uint8_t input[80]{};
    std::memcpy(input, src, span);
    uint16_t reserved{};
    while (b.size < span) {
        auto p = input + b.size;
        const unsigned left = span - b.size;
        unsigned n = 0;
        if (p[0] == 0xeb || p[0] == 0xe9 || (p[0] & 0xf0) == 0x70 ||
            (p[0] == 0x0f && (p[1] & 0xf0) == 0x80)) {
            n = p[0] == 0xe9 ? 5 : p[0] == 0x0f ? 6 : 2;
            if (n > left) break;
            if (n == 2) b.displacement = static_cast<int8_t>(p[1]);
            else std::memcpy(&b.displacement, p + n - 4, 4);
            b.terminal = n;
            b.conditional = p[0] != 0xeb && p[0] != 0xe9;
            if (b.conditional) {
                // Both arms stay in private code. Their distinct trap PCs
                // select the successor without emulating condition flags.
                b.bytes[b.emitted++] = 0x70 | (p[n == 6 ? 1 : 0] & 15);
                b.bytes[b.emitted++] = 1;
                b.bytes[b.emitted++] = 0xcc;
            }
            b.size += n;
            ++b.count;
            break;
        }
        auto regs = b.regs;
        auto zero_high = b.zero_high;
        n = decode(p, regs, &zero_high);
        if (n) {
            if (n > left || ((regs.read | regs.write) & reserved)) break;
            std::memcpy(b.bytes + b.emitted, p, n);
            b.emitted += n;
            b.regs = regs;
            b.zero_high = zero_high;
        } else if (auto m = decode_operand({p, left}); m.length) {
            if (!b.count && m.legacy_scalar_load()) {
                // Reference memory FMA is unsupported. Combine an explicit
                // scalar load and its register consumer, never a guest mFMA.
                const auto fp = decode_float({p + m.length, left - m.length});
                if (fp.length && fp.rhs == m.reg && fp.dest != m.reg && fp.lhs != m.reg &&
                    m.width == (fp.fp64 ? 8u : 4u)) {
                    b.fp = fp;
                    b.size = m.length + fp.length;
                    b.count = 2;
                    b.regs.read = m.inputs;
                    b.regs.vread = fp.inputs;
                    b.regs.vwrite = (1u << fp.dest) | (1u << m.reg);
                    // The helper writes only XMM, even on a partial VMOV
                    // commit. Require YMMH to be zero before entering it.
                    b.zero_high = 1u << m.reg;
                    b.regs.vread |= b.zero_high;
                    b.accesses[b.nmem++].op = m;
                    break;
                }
            }
            if (b.nmem == b.accesses.size()) break;
            const unsigned dependencies = ((1u << m.base) | (1u << m.index)) & b.regs.write;
#ifdef PS5_FEX_CHECKED_IR
            // Only checked IR may dereference these dependent operands.
            // Emit private FWAIT markers, never the guest memory op itself.
            if (dependencies && !m.vex && (m.opcode == 0x89 || m.opcode == 0x8b) &&
                !m.relative && !((m.inputs | (1u << m.reg)) & reserved) &&
                (m.width == 4 || m.width == 8) && !b.prefix[0]) {
                if (b.ir.size() == 4) break;
                b.ir.push_back({{0, m.displacement, m.base, m.index, m.shift,
                                 uint8_t(m.reg), uint8_t(m.width), m.store},
                                b.regs, b.emitted, b.size, b.count, b.nmem, b.wide_moves});
                b.regs.read |= m.inputs & ~b.regs.write;
                if (!m.store) b.regs.write |= 1u << m.reg;
                b.bytes[b.emitted++] = 0x9b;
                b.size += m.length;
                ++b.count;
                continue;
            }
#endif
            if (dependencies) {
                if (!b.nmem) break;
                const auto& prior = b.accesses[b.nmem - 1];
                // The capture path only reads full 32/64-bit MOV results.
                if (prior.op.word_move || !FexAddress::can_forward(prior.op, prior.offset, b.size, dependencies)) break;
            }
            const unsigned bit = 1u << m.reg;
            const unsigned occupied = m.inputs | (m.vex ? 0 : bit);
            const bool guard = m.vex && !m.store && m.width < 32;
            if (guard && (b.regs.vwrite & bit)) break;
            if (occupied & reserved) break;
            // Exclude RSP/R12 (SIB) and RBP/R13 (displacement escape).
            const uint16_t free = 0xcfcf & ~(occupied | reserved | b.regs.read | b.regs.write);
            if (!free) break;
            const unsigned scratch = std::bit_width(free) - 1;
            reserved |= 1u << scratch;
            if (dependencies && !b.accesses[b.nmem - 1].op.lea) {
                // The first instruction is REX MOV reg,[scratch]. Give it
                // the captured guest value instead of a host pointer.
                b.bytes[2] |= 0xc0;
                std::memcpy(b.prefix, b.bytes, 3);
                b.prefix[3] = 0xcc;
            }
            // Keep output pointing at REX for linked scratch relocation.
            if (m.word_move) b.bytes[b.emitted++] = 0x66;
            b.accesses[b.nmem++] = {m, b.size, scratch, dependencies != 0, b.emitted};
            b.regs.read |= m.inputs & ~b.regs.write;
            if (m.vex) {
                b.wide_moves += m.width == 32;
                if (guard) {
                    b.zero_high |= bit;
                    b.regs.vread |= bit;
                }
                if (m.store) b.regs.vread |= bit & ~b.regs.vwrite;
                if (!m.store) b.regs.vwrite |= bit;
            } else if (!m.store && !m.compare) b.regs.write |= bit;
            if (m.arithmetic) {
                b.regs.flags = true;
                b.regs.logical = m.opcode == 0x0b || m.opcode == 0x23 ||
                                 m.opcode == 0x33 || m.opcode == 0x85;
            }
            // Only this compiler-created ModRM can access host data.
            // LEA moves a guest value, never a host pointer.
            if (m.legacy_scalar_load()) {
                // FEX's legacy encoding clears the rest of XMM and retains
                // YMMH, even when a later op uses the full YMM in this block.
                b.bytes[b.emitted++] = m.width == 4 ? 0xf3 : 0xf2;
                b.bytes[b.emitted++] = 0x40 | ((m.reg & 8) >> 1) | (scratch >> 3);
                b.bytes[b.emitted++] = 0x0f;
            } else if (m.vex) {
                // Canonical C4 map 0F, inverted R/X/B, no SIB or displacement.
                b.bytes[b.emitted++] = 0xc4;
                b.bytes[b.emitted++] = 0xe1 ^ ((m.reg & 8) << 4) ^ ((scratch & 8) << 2);
                b.bytes[b.emitted++] = m.vex;
            } else {
                b.bytes[b.emitted++] = 0x40 | (m.wide ? 8 : 0) |
                                       ((m.reg & 8) >> 1) | (scratch >> 3);
                if (m.extended) b.bytes[b.emitted++] = 0x0f;
            }
            b.bytes[b.emitted++] = m.lea ? 0x8b : m.opcode;
            b.bytes[b.emitted++] = (m.lea ? 0xc0 : 0) | ((m.reg & 7) << 3) | (scratch & 7);
            n = m.length;
        } else {
            if (!b.count) {
                b.fp = decode_float({p, left});
                if (!b.fp.length) {
                    FexOperand access;
                    b.fp = decode_legacy_float({p, left}, access);
                    if (b.fp.length) {
                        b.regs.read = access.inputs;
                        if (b.fp.opcode == 0x2a) b.zero_high = 1u << b.fp.dest;
                        if (access.length) b.accesses[b.nmem++].op = access;
                    }
                }
                if (b.fp.length) {
                    b.size = b.fp.length;
                    b.regs.vread = b.fp.inputs;
                    b.regs.vwrite = 1u << b.fp.dest;
                    b.count = 1;
                }
            }
            break;
        }
        b.size += n;
        ++b.count;
    }
    if (!b.count) return false;
    std::memcpy(b.source, src, b.size);
#ifdef PS5_FEX_CHECKED_IR
    // Marker RIP and prefix metadata must stay one-to-one. Neither
    // replicate the stream nor eliminate writes observable on a miss.
    if (!b.ir.empty()) {
        b.bytes[b.emitted] = 0xcc;
        return true;
    }
#endif
    if (aot && !b.zero_high && !b.nmem && !b.terminal && !b.fp.length) optimize(b);
    b.bytes[b.emitted] = 0xcc;
    bool stable = !b.zero_high && b.conditional && b.displacement == -int(b.size) && b.count > 1;
    for (unsigned i = 0; i < b.nmem; ++i) {
        const auto& m = b.accesses[i].op;
        if (((1u << m.base) | (1u << m.index)) & b.regs.write) stable = false;
    }
    if (stable) {
        // Taken Jcc skips its own private trap directly to the next copy.
        // No host dispatch between iterations. Every memory address is
        // invariant, and every exit identifies exactly how much ran.
        b.loop.resize(8 * b.emitted + 17, 0xcc);
        for (unsigned i = 0; i < 8; ++i)
            std::memcpy(b.loop.data() + i * b.emitted, b.bytes, b.emitted);
    }
    return true;
}

}

struct FexExecutor::Impl {
    bool scoped_ss{};
    FexMemory& memory;
    SignalDelegator signals;
    Hooks hooks;
    FexCode code;
    fextl::unique_ptr<Context::Context> ctx;
    Core::InternalThreadState* thread{};
    std::vector<std::unique_ptr<Fragment>> pool;
    std::unordered_map<std::string_view, Fragment*> intern;
    // Private code stays at one address for the lifetime of the FEX context.
    // An evicted PC slot can discard its link but must never recycle JIT bytes.
    struct Pair {
        uint8_t* bytes{};
        Fragment* tail{};
        const uint8_t* tail_text{};
        std::array<uint8_t, 8> scratch{};
        unsigned from_head{};
        uint64_t pc{};
        bool taken{}, entered{};
        const Fragment* third{};
        const uint8_t* third_text{};
        uint64_t third_pc{};
        unsigned emitted{};
        bool tail_taken{};
    };
    std::vector<std::unique_ptr<Pair>> pairs;
    uint64_t fused{}, triples{}, packed_ops{}, side_exits{}, memory_links{}, fallthrough_links{};
#ifdef PS5_FEX_CHECKED_IR
    uint64_t ir_hits{}, ir_misses{}, ir_continued{}, ir_late_miss{}, ir_linked{}, ir_tail_misses{};
#endif
    struct Slot {
        uint64_t pc{};
        Fragment* block{};
        // Positive slots only. Executable mappings are permanent, protect()
        // can only change data pages, and privileged code writes invalidate
        // every slot and link. Compare the entire live span before running.
        const uint8_t* text{};
        unsigned visits{};
        uint8_t primary_skip{}, hook_skip{};
        Slot* edges[2]{};
        Pair* pair{};
        bool known{};
        Decline decline{Decline::unsupported};
        uint8_t short_runs{}, skip{};
        uint32_t encoding{};
    };
    std::array<Slot, 131072> slots{};
    bool jump_recovery{};
    uint64_t chained{}, jumps{}, loads{}, stores{}, refused{}, branches{}, links{}, services{}, fp_insns{},
             fallback_ns{}, fallback_calls{}, fex_ticks{}, block_exits{};
    uint64_t used{}, hits{}, native{}, calls{}, total{}, dispatches{}, fallback{}, elapsed{},
             start{}, before{}, native_ns{}, cold_ticks{}, budgets{}, callbacks{}, rejected{}, short_span{};
    uint64_t refills{}, lookup_probes{}, lookup_ticks{};
    bool profile_refills{};
    bool aot{}, prepared{};
    FexProfile profile;
    FexCheckedPlan checked_plan;
    uint64_t compiled{}, precompiled_insns{};
    struct Cost { uint64_t calls{}, instructions{}, ns{}; };
    // The second half labels retained intervals with the historical probe
    // boundary. These are exclusive buckets, never extra charges to profit
    // or a claim that the skipped interval executed that particular opcode.
    static constexpr size_t reason_count = size_t(Decline::count);
    std::array<std::array<Cost, 2 * reason_count>, size_t(Policy::count)> costs{};
    size_t retained_bucket = size_t(Decline::profit); // private adapter has no guest probe
    Cost* current{};
    std::optional<uint64_t> coverage_after;
    // Only the single resident context may own deferred register banks.
    bool lazy_state{}, pending{};
#ifdef PS5_ARM_SERVICE_RESUME
    bool resume_services{}, verify_services{};
    uint64_t offered{}, resumed{}, verified{}, reused_mxcsr{};
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    bool native_service{};
    uint64_t service_rip{}, service_epoch{}, service_charges{};
#endif
    uint16_t live_vectors{}, dirty_vectors{};
    unsigned long long resumes{}, spills{};
#if defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_ARM_NATIVE_FIXTURE)
    static constexpr bool primary_execution = true;
    static constexpr bool banks = true;
#else
    bool primary_execution{}, banks{};
#endif
    bool detailed_timing{true};
#ifdef PS5_ARM_NATIVE_HEADER
    unsigned long long gpr_imports{}, gpr_exports{}, ymm_imports{}, ymm_exports{};
#endif

    bool transfer_regs(uc_engine* uc, FexRegs regs, FexExit* out) {
        if (!transfer(uc, *ctx, thread, regs, out)) return false;
#ifdef PS5_ARM_NATIVE_HEADER
        // Count registers actually copied, including RSP-only publications,
        // missing vector inputs and materialization outside dispatch.
        if (detailed_timing) {
            gpr_imports += std::popcount(regs.read);
            gpr_exports += std::popcount(regs.write);
            ymm_imports += std::popcount(regs.vread);
            ymm_exports += std::popcount(regs.vwrite);
        }
#endif
        return true;
    }

    bool deadline_500x{};
    unsigned long long deadline_reads{}, deadline_skips{};
    static constexpr uint64_t dispatch_limit = 1024;
    static constexpr uint64_t deadline_interval = 500 * dispatch_limit;
    bool fp_helper = [] {
        const auto* option = std::getenv("PS5_FEX_FP_HELPER");
        return option && std::string_view(option) == "1";
    }();
    bool dirty_gprs{};
    std::unique_ptr<invert::Bridge> inversion;
#ifdef PS5_HAS_COLD_COMPILER
    std::unique_ptr<cold::Compiler> cold_owner;
    uint64_t cold_retired{};
    cold::cache::Session recipes;
#endif
#ifdef PS5_FEX_STATIC_HEADER
    std::unique_ptr<ps5::cpu::aot::Bridge> regions;
#endif
#ifdef PS5_ARM_NATIVE_HEADER
    // Every primary instance creates this dispatcher. Only a reference
    // instance in a fixture build can lack one.
    std::unique_ptr<arm_native::Dispatcher> arm;
    arm_native::Dispatcher::ImageWatch watch;
    uint64_t owner_runs{}, adapter_runs{}, fallback_requests{};
    uint64_t fex_retired{};
    uint64_t scoped_returns{}, empty_stub_returns{}, guarded_stub_returns{};
    void report_progress(const char* kind) const {
        const auto& p = arm->progress;
        std::fprintf(stderr, "ARM_CHECKED_%s requests=%llu entries=%llu native_charges=%llu "
                     "checked_retired=%llu owners=%llu missing=%llu zero=%llu steps=%llu "
                     "reentries=%llu dynamic_misses=%llu refusals=%llu services=%llu\n",
                     kind, fallback_requests, arm->entries, arm->charges, fex_retired, owner_runs,
                     p.missing, p.zero, p.steps, p.reentries, p.dynamic_misses, p.refusals, services);
    }
    unsigned long long xmm_reads{}, xmm_writes{}, xmm_misses{};
#endif
#if defined(PS5_ARM_NATIVE_HEADER) || defined(PS5_HAS_COLD_COMPILER)
    uint64_t frame_deadline_reads{}, frame_deadline_bypasses{};
#endif
    // Only the active native dispatcher accepts a clock-free request.
    // Keep the 500x summary restricted to real wide-cadence clock reads.
    bool deadline_expired(std::chrono::steady_clock::time_point limit, bool wide_poll = false) {
#ifdef PS5_HAS_COLD_COMPILER
        if (cold_owner) {
#elif defined(PS5_ARM_NATIVE_HEADER)
        if (primary_execution) {
#endif
#if defined(PS5_ARM_NATIVE_HEADER) || defined(PS5_HAS_COLD_COMPILER)
            if (limit == std::chrono::steady_clock::time_point::max()) {
                frame_deadline_bypasses += detailed_timing;
                return false;
            }
            frame_deadline_reads += detailed_timing;
        }
#endif
        if (wide_poll) ++deadline_reads;
        return std::chrono::steady_clock::now() >= limit;
    }
    bool byte_sums{};
    uint64_t sum_chunks{};
    // Advisory YMM input masks only. Even a collision or changed code can
    // only prefetch extra fresh registers. The IR guards still catch misses.
    using VectorHints = std::array<uint16_t, 4096>;
    std::unique_ptr<VectorHints> vector_hints;
    bool profit = [] {
        const auto* option = std::getenv("PS5_FEX_PROFIT");
        return option && std::string_view(option) == "1";
    }();
    uint64_t skipped_primary{}, skipped_hook{}, samples{};
    const bool profile_vex = [] {
        const auto* option = std::getenv("PS5_FEX_VEX_PROFILE");
        return option && std::string_view(option) == "1";
    }();
    uint32_t declined_key{};
    std::unordered_map<uint32_t, Cost> vex_costs, opcode_costs;
    Cost* current_vex{};

    // Diagnostic only. Never inspect a ModRM across the validated source span.
    static uint32_t vex_key(const uint8_t* src, unsigned span) {
        const unsigned n = src[0] == 0xc4 ? 3 : 2;
        if (span <= n) return 0;
        const unsigned map = n == 3 ? src[1] & 31 : 1;
        const unsigned ctrl = src[n - 1];
        const unsigned w = n == 3 && (ctrl & 128);
        const unsigned form = map == 1 && src[n] == 0x77 ? 3 :
                              span == n + 1 ? 0 : src[n + 1] >= 0xc0 ? 1 : 2;
        return (1u << 19) | (map << 14) | (src[n] << 6) | ((ctrl & 7) << 3) | (w << 2) | form;
    }

    // Only classify the instruction at the declined PC. For a high-lane
    // guard the guarded move itself can be later in that fragment.
    static constexpr uint32_t high_guard = 1u << 23, unhandled_move = 1u << 22, map_0f = 1u << 24;
    static constexpr uint32_t input_guard = 1u << 25;
    static uint32_t leading_key(const uint8_t* src, unsigned span) {
        const unsigned end = std::min(span, 15u);
        unsigned mov_map = 1;
        for (unsigned i = 0; i < end; ++i) {
            const unsigned op = src[i];
            if ((op & 0xf0) == 0x40) continue;
            switch (op) {
            case 0x64: mov_map = 5; continue;
            case 0x65: mov_map = 6; continue;
            case 0x66: if (mov_map == 1) mov_map = 7; continue;
            case 0x89: case 0x8b: return (mov_map << 8) | op;
            case 0x80: case 0x81: case 0x83: case 0xc0: case 0xc1:
            case 0xd0: case 0xd1: case 0xd2: case 0xd3:
            case 0xf6: case 0xf7: case 0xfe: case 0xff: {
                // Split group refusals by ModR/M extension and operand class.
                // Never fetch another page for telemetry or record addresses.
                if (i + 1 == end) return 0x100u | op;
                const unsigned modrm = src[i + 1];
                const unsigned form = modrm >= 0xc0 ? 1 : 2;
                return (form << 15) | (((modrm >> 3) & 7) << 12) | 0x100u | op;
            }
            case 0x26: case 0x2e: case 0x36: case 0x3e: case 0x67: case 0xf0: case 0xf2: case 0xf3: continue;
            case 0xc4: case 0xc5: return vex_key(src + i, end - i);
            case 0x0f:
                if (++i == end) return 0;
                if (src[i] == 0x38 || src[i] == 0x3a) {
                    if (i + 1 == end) return 0;
                    return (src[i] == 0x38 ? 0x300u : 0x400u) | src[i + 1];
                }
                return 0x200u | src[i];
            default: return 0x100u | op;
            }
        }
        return 0;
    }

    void report(const std::string& label) const {
        static constexpr const char* policies[]{"normal", "repeat_pc", "exit_limit"};
        static constexpr const char* reasons[]{
            "unsupported", "unsupported_vex", "unsupported_0f", "unsupported_lock", "code_fetch",
            "mutable_code", "changed_code", "cache_full", "single_step", "checkpoint", "budget", "poll",
            "memory_read", "memory_write", "memory_gpu", "memory_alignment", "fp_mode", "fp_input",
            "vex_addss", "vex_mulss", "vex_divss", "vex_fma213", "vex_move", "vex_xorps", "profit"};
        static_assert(std::size(policies) == size_t(Policy::count));
        static_assert(std::size(reasons) == size_t(Decline::count));
        std::string row;
        for (size_t i = 0; i < costs.size(); ++i) {
            for (size_t j = 0; j < costs[i].size(); ++j) {
                const auto& c = costs[i][j];
                if (!c.calls) continue;
                if (!row.empty()) row += ',';
                row += '"';
                row += policies[i];
                row += '.';
                if (j >= reason_count) row += "profit.";
                row += reasons[j % reason_count];
                row += "\":[";
                row += std::to_string(c.calls) + "," + std::to_string(c.instructions) +
                       "," + std::to_string(c.ns) + "]";
            }
        }
        std::fprintf(stderr, "FEX_FALLBACK %s {%s}\n", label.c_str(), row.c_str());
        if (!profile_vex) return;
        row.clear();
        static constexpr const char* forms[]{"partial", "reg", "mem", "none"};
        auto append = [&](uint32_t key, const Cost& cost, const char* reason) {
            char encoding[64] = "partial";
            if (key & (1u << 19))
                std::snprintf(encoding, sizeof(encoding), "m%u.op%02x.pp%u.w%u.l%u.%s",
                    (key >> 14) & 31, (key >> 6) & 255, (key >> 3) & 3,
                    (key >> 2) & 1, (key >> 5) & 1, forms[key & 3]);
            else if (key & (3u << 15))
                std::snprintf(encoding, sizeof(encoding), "op%02x.ext%u.%s",
                    key & 255, (key >> 12) & 7, forms[(key >> 15) & 3]);
            else if (key & 0xfff) {
                static constexpr const char* maps[]{"", "", "0f", "0f38", "0f3a", "64", "65", "66"};
                std::snprintf(encoding, sizeof(encoding), "op%s%02x", maps[(key >> 8) & 7], key & 255);
            }
            if (!row.empty()) row += ',';
            row += '"';
            row += policies[(key >> 20) & 3];
            row += reason;
            row += '.';
            row += encoding;
            row += "\":[" + std::to_string(cost.calls) + "," + std::to_string(cost.instructions) +
                   "," + std::to_string(cost.ns) + "]";
        };
        for (const auto& [key, cost] : vex_costs) append(key, cost, "");
        std::fprintf(stderr, "FEX_VEX %s {%s}\n", label.c_str(), row.c_str());
        row.clear();
        for (const auto& [key, cost] : opcode_costs)
            append(key, cost, key & input_guard ? ".fp_input" :
                   key & high_guard ? ".vex_move.high_guard" :
                   key & unhandled_move ? ".vex_move.unhandled" :
                   key & map_0f ? ".unsupported_0f" : ".unsupported");
        std::fprintf(stderr, "FEX_OPCODES %s {%s}\n", label.c_str(), row.c_str());
    }

    // Diagnostic encoding families only. Never use this to admit an instruction.
    static Decline vex_reason(const uint8_t* src, unsigned span) {
        const unsigned prefix = src[0] == 0xc4 ? 3 : 2;
        if (span < prefix + 2) return Decline::unsupported_vex;
        const unsigned map = prefix == 3 ? src[1] & 31 : 1;
        const unsigned control = src[prefix - 1] & 7;
        const unsigned op = src[prefix];
        if (map == 2 && control == 1 && (op & 0xf9) == 0xa9) return Decline::vex_fma213;
        if (map == 1) {
            if (control == 2 && op == 0x58) return Decline::vex_addss;
            if (control == 2 && op == 0x59) return Decline::vex_mulss;
            if (control == 2 && op == 0x5e) return Decline::vex_divss;
            if (!(control & 3) && op == 0x57) return Decline::vex_xorps;
            if (op == 0x10 || op == 0x11 || op == 0x28 || op == 0x29 ||
                op == 0x6e || op == 0x7e || op == 0x6f || op == 0x7f) return Decline::vex_move;
        }
        return Decline::unsupported_vex;
    }

    Fragment* plan(uint64_t pc, Decline& decline, Slot* slot = nullptr) {
        Fragment* block{};
        uint8_t emitted[128]{};
        Fragment b{};
        b.bytes = emitted;
        const unsigned span = std::min<uint64_t>(64, 4096 - (pc & 4095));
        auto* src = memory.lookup(pc, span, 1);
        if (!src || !memory.immutable(pc, span)) {
            decline = src ? Decline::mutable_code : Decline::code_fetch;
            return nullptr;
        }
        if (!translate(b, src, span, aot)) {
            // Classify the leading encoding only, without extra guest fetches.
            switch (*src) {
            case 0xc4: case 0xc5:
                decline = vex_reason(src, span);
                if (profile_vex && slot)
                    slot->encoding = vex_key(src, span) | (decline == Decline::vex_move ? unhandled_move : 0);
                break;
            case 0x0f:
                decline = Decline::unsupported_0f;
                if (profile_vex && slot) slot->encoding = leading_key(src, span);
                break;
            case 0xf0: decline = Decline::unsupported_lock; break;
            default:
                decline = Decline::unsupported;
                if (profile_vex && slot) slot->encoding = leading_key(src, span);
                break;
            }
            return nullptr;
        }
        auto key = [](const Fragment& f) {
            return std::string_view(reinterpret_cast<const char*>(f.source), f.size);
        };
        if (auto it = intern.find(key(b)); it != intern.end()) block = it->second;
        else {
            if (used >= 65536) { decline = Decline::cache_full; return nullptr; }
            b.bytes = code.allocate(b.emitted + 1);
            std::memcpy(b.bytes, emitted, b.emitted + 1);
            block = pool.emplace_back(std::make_unique<Fragment>(std::move(b))).get();
#ifdef PS5_FEX_CHECKED_IR
            register_moves(*block, block->bytes);
#endif
            ++used;
            intern.emplace(key(*block), block);
        }
        if (slot) slot->text = src;
        return block;
    }
    Slot& indexed(uint64_t pc) {
        return slots[(pc ^ (pc >> 16)) % slots.size()];
    }
    Slot& lookup(uint64_t pc) {
        auto& slot = indexed(pc);
        if (!slot.known || slot.pc != pc) {
            slot = {pc};
            slot.block = plan(pc, slot.decline, &slot);
            slot.known = true;
        }
        return slot;
    }
#ifdef PS5_FEX_CHECKED_IR
    // FEX queries by private RIP. Every copy needs its own recipes even
    // though the checked MOVs use the same guest registers after relocation.
    void register_moves(const Fragment& block, const uint8_t* bytes) {
        for (const auto& op : block.ir) {
            auto recipe = op.move;
            recipe.Table = memory.checked_table();
            const auto marker = reinterpret_cast<uint64_t>(bytes + op.offset);
            if (!hooks.moves.emplace(marker, recipe).second)
                throw std::logic_error("fex_ir_marker_alias");
        }
    }
#endif
    void link(Slot& slot, const Slot& next, bool taken) {
        if (!next.block || &slot == &next || pairs.size() == 4096) return;
        const auto& head = *slot.block;
        const auto& tail = *next.block;
        // A tail can use ordinary checked pointers, but cannot capture a
        // speculative MOV or depend on a register whose value isn't known.
        if (head.fp.length || head.call || head.ret || !head.loop.empty() ||
            tail.fp.length || tail.call || tail.ret || !tail.emitted || !tail.loop.empty() ||
            tail.prefix[0] || (head.regs.vwrite & tail.zero_high)) return;
        unsigned from_head = 0;
        for (unsigned i = 0; i < tail.nmem; ++i) {
            const auto& a = tail.accesses[i];
            if (!a.op.length) return; // stack operation
            const unsigned dep = ((1u << a.op.base) | (1u << a.op.index)) & head.regs.write;
            if (!dep) continue;
            // LEA produces a guest value during preflight, even when the
            // intervening branch is still unresolved. Never read host RAM here.
            if (!head.nmem || a.forwarded) return;
            const auto& last = head.accesses[head.nmem - 1];
            if (!last.op.lea || last.offset + last.op.length + head.terminal != head.size ||
                dep != (1u << last.op.reg)) return;
            from_head |= 1u << i;
        }
        // All scratch pointers are injected before either fragment runs.
        // Reallocate them as one set, excluding both fragments' guest GPRs.
        unsigned free = 0xcfcf & ~(head.regs.read | head.regs.write | tail.regs.read | tail.regs.write);
        if (unsigned(std::popcount(free)) < head.nmem + tail.nmem) return;
        // A slot edge is only a hint: collisions may already have changed
        // its tag. Require one observed edge and rederive its exact PC.
        const bool onward = next.edges[1] != nullptr;
        const Slot* third = next.edges[onward];
        const uint64_t expected = next.pc + tail.size + (onward ? tail.displacement : 0);
        if (third && !next.edges[!onward] && third->known && third->pc == expected &&
            third->block && third->visits >= 2 && (tail.conditional || onward == bool(tail.terminal))) {
            const auto& f = *third->block;
            unsigned spare = free & ~(f.regs.read | f.regs.write);
            // No speculative data reads, additional address guards or
            // internal exits in the final register-only successor.
            if (f.emitted && !f.nmem && !f.fp.length && !f.terminal && !f.zero_high &&
#ifdef PS5_FEX_CHECKED_IR
                f.ir.empty() &&
#endif
                unsigned(std::popcount(spare)) >= head.nmem + tail.nmem) free = spare;
            else third = nullptr;
        } else third = nullptr;
        auto& pair = *pairs.emplace_back(std::make_unique<Pair>());
        pair.from_head = from_head;
        pair.pc = next.pc;
        pair.tail = next.block;
        pair.tail_text = next.text;
        pair.taken = taken;
        pair.emitted = head.emitted + tail.emitted;
        if (third) {
            pair.third = third->block;
            pair.third_pc = third->pc;
            pair.third_text = third->text;
            pair.tail_taken = onward;
            pair.emitted += pair.third->emitted;
        }
        pair.bytes = code.allocate(pair.emitted + 1);
        std::memcpy(pair.bytes, head.bytes, head.emitted);
        // Jcc +1 skips the private side exit. Invert Jcc when the observed
        // hot successor was fall-through. The opposite arm still traps.
        if (head.conditional && !taken) pair.bytes[head.emitted - 3] ^= 1;
        std::memcpy(pair.bytes + head.emitted, tail.bytes, tail.emitted + 1);
        if (third) {
            auto* suffix = pair.bytes + head.emitted + tail.emitted;
            if (tail.conditional && !onward) suffix[-3] ^= 1;
            std::memcpy(suffix, pair.third->bytes, pair.third->emitted + 1);
        }
        // Only patch compiler-generated REX.B / inverted VEX.B and ModRM.rm.
        // No register encoding selected here can introduce SIB or disp32.
        auto relocate = [&](const Fragment& f, uint8_t* bytes, unsigned base) {
            for (unsigned i = 0; i < f.nmem; ++i) {
                const auto& a = f.accesses[i];
                const unsigned reg = std::bit_width(free) - 1;
                free &= ~(1u << reg);
                pair.scratch[base + i] = reg;
                auto* p = bytes + a.output;
                if (a.op.legacy_scalar_load()) p[1] = (p[1] & ~1) | (reg >> 3);
                else if (a.op.vex) p[1] = (p[1] & ~0x20) | ((~reg & 8) << 2);
                else p[0] = (p[0] & ~1) | (reg >> 3);
                auto& modrm = p[a.op.vex ? 4 : a.op.extended ? 3 : 2];
                modrm = (modrm & ~7) | (reg & 7);
            }
        };
        relocate(head, pair.bytes, 0);
        relocate(tail, pair.bytes + head.emitted, head.nmem);
#ifdef PS5_FEX_CHECKED_IR
        register_moves(head, pair.bytes);
        register_moves(tail, pair.bytes + head.emitted);
#endif
        slot.pair = &pair;
    }

    template<class Stop> void precompile(Stop stop) {
        prepared = true;
        const auto start_time = now();
        auto entries = profile.load(memory, stop);
        fenv_t saved;
        fegetenv(&saved);
        auto seed = [&](uint64_t pc) {
            Decline ignored{};
            auto* block = plan(pc, ignored);
            if (!block || block->fp.length) return;
            lookup(pc);
            if (block->precompiled) return;
            hooks.base = reinterpret_cast<uint64_t>(block->bytes);
            hooks.length = block->emitted + 1;
            ctx->CompileRIP(thread, hooks.base);
            if (!block->loop.empty()) {
                hooks.base = reinterpret_cast<uint64_t>(block->loop.data());
                hooks.length = 8 * block->emitted + 1;
                ctx->CompileRIP(thread, hooks.base);
                block->loop_entered = true;
            }
            block->entered = block->precompiled = true;
            ++compiled;
        };
        for (auto pc : entries) {
            if (stop()) break;
            seed(pc);
        }
        // Bound speculative work on the first launch. A candidate is never
        // executed unless a real dispatch reaches its exact start address.
        if (entries.empty()) memory.executable_regions([&](uint64_t base, auto bytes) {
            for (size_t i = 0; i < bytes.size() && compiled < 512; ++i) {
                if (!(i & 4095) && stop()) break;
                if (bytes[i] == 0xc4 || bytes[i] == 0xc5) seed(base + i);
            }
        });
        fesetenv(&saved);
        std::fprintf(stderr, "FEX_PRECOMPILE entries=%zu compiled=%llu ns=%llu\n",
                     entries.size(), compiled, now() - start_time);
    }
    void persist() {
        std::vector<std::pair<unsigned, uint64_t>> ranked;
        for (auto& slot : slots)
            if (slot.block && !slot.block->fp.length && slot.visits) ranked.emplace_back(slot.visits, slot.pc);
        std::sort(ranked.rbegin(), ranked.rend());
        FexProfile::Entries entries;
        for (auto [visits, pc] : ranked) entries.push_back(pc);
        profile.save(entries);
    }
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    // Older dependencies reject every VEX prefix. For a VEX-capable
    // frontend let the decoder decide which forms are safe.
    static bool guest_vex_exit(uint8_t first) {
#ifdef FEXCORE_CHECKED_VEX_V1
        return false;
#else
        return first == 0xc4 || first == 0xc5;
#endif
    }

    // Refuse only the backend transition. The untouched Unicorn context
    // still performs its original fetch, stop, budget, cancellation, service
    // and fault checks. No guest state or instruction charge is cached.
    bool retained_primary(uc_engine* uc, Run& r) {
        if (uc_reg_read(uc, UC_X86_REG_RIP, &r.pc) != UC_ERR_OK)
            throw std::runtime_error("fex_guest_rip");
        auto& slot = indexed(r.pc);
        if (!slot.known || slot.pc != r.pc || !slot.primary_skip) return false;
        --slot.primary_skip;
        retained_bucket = reason_count + size_t(slot.decline);
        ++skipped_primary;
        r.decline = Decline::profit;
        return true;
    }

    void train_guest_span(Run& r, uint64_t pc, uint64_t retired, uint64_t elapsed) {
        // Same cost model as the private adapter. Charge the additional
        // crossing for probes from live TCG. Only retry repeated exit PCs
        // when the measured span paid for the next crossing as well.
        ++samples;
        const uint64_t work = retired * 4;
        r.profitable_reentry = work > elapsed + 200;
        auto& slot = indexed(pc);
        if (!slot.known || slot.pc != pc) {
            slot = {pc};
            slot.known = true;
        }
        if (work > elapsed + (r.primary ? 0 : 200)) {
            slot.short_runs = slot.hook_skip = slot.primary_skip = 0;
            return;
        }
        // Require two short observations to avoid learning compilation
        // cost. A zero-length unsupported probe can be skipped immediately.
        if (!retired || slot.short_runs) {
            // Exponentially back off persistently short spans, but keep
            // probing periodically. A profitable sample resets both timers.
            if (slot.short_runs < 3) ++slot.short_runs;
            slot.hook_skip = 255;
            if (r.primary) {
                // The probe may have retired a prefix at this entry and
                // declined at a different PC. Keep its cause with the
                // primary timer, independent of later hook observations.
                slot.decline = r.decline;
                slot.primary_skip = !retired ? 255 : (32u << slot.short_runs) - 1;
            }
        } else ++slot.short_runs;
    }

    struct Attempt {
        uint64_t initial, entry;
        bool train{};
        unsigned retries{};
        uint64_t first_page{};
        FexFPHelper fp{};
        uint16_t* vector_hint{};
        bool resume_native{};
#ifdef PS5_ARM_NATIVE_HEADER
        uint64_t refill_budget{};
#endif
    };

    // The checked frontend uses guest RIP throughout. The engine owner
    // serializes publication of mappings, code writes, and guest execution.
    // Never dispatch a private fragment through the guest-address context.
    template<bool WideDeadline>
    Boundary continuous(uc_engine* uc, Run& r, uint32_t flags
#ifdef PS5_ARM_SERVICE_RESUME
                        , Controls* handoff = nullptr, uint32_t entry_mxcsr = 0
#endif
                        ) {
        auto& run = hooks.run;
        auto& frame = *thread->CurrentFrame;
        auto& cpu = frame.State;
        const auto initial = r.remaining;
        const auto entry = r.pc;
        Attempt attempt{initial, entry};
        auto& train = attempt.train;
        const auto start = detailed_timing ? now() : 0;
        bool imported = false;
#ifdef PS5_HAS_COLD_COMPILER
        auto* cold_scalar = r.scalar;
#endif
        // Valid only after import and only until this continuous call exits.
        uint64_t entry_gprs[16];
#ifdef FEXCORE_CHECKED_VEX_V1
        // Keep full YMM values across linked blocks, deadline polls and
        // checked refills. A fresh Unicorn handoff invalidates that residency.
        auto& fp = attempt.fp;
#ifdef PS5_ARM_NATIVE_HEADER
        auto& resume_native = attempt.resume_native;
        uint64_t guest_fs{};
        bool fp_checked = false;
        bool fp_enabled = false;
        // Before the first JIT handoff only generated ARM code needs the
        // condition codes. No compact state survives this continuous call.
        bool compact = WideDeadline && primary_execution;
        uint32_t compact_flags = flags;
#endif
        run.VectorLive = run.VectorDirty = run.VectorRequest = 0;
        auto* const vector_hint = attempt.vector_hint = vector_hints
            ? &(*vector_hints)[(entry ^ (entry >> 12)) % vector_hints->size()] : nullptr;
#endif
        fenv_t env;
        auto leave = [&](Boundary boundary) {
#ifdef PS5_HAS_COLD_COMPILER
            if (cold_owner && cold::trace_enabled()) cold_owner->trace_boundary(boundary==Boundary::service);
#endif
            if (imported) {
                fesetenv(&env);
                if (r.remaining != initial
#ifdef PS5_HAS_COLD_COMPILER
                    || (r.scalar && r.scalar->closed)
#endif
                ) {
                    FexExit out{r.pc, flags, nullptr};
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_VEX_V1)
                    out.compact = compact;
                    out.compact_flags = compact_flags;
#endif
                    FexRegs outputs{.write = 0xffff, .flags = true, .banks = banks};
                    if (dirty_gprs) {
                        // Unicorn is paused for this entire interval. A GPR
                        // restored to its entry bits needs no write either.
                        outputs.write = 0;
                        for (unsigned i = 0; i < 16; ++i)
                            if (cpu.gregs[i] != entry_gprs[i]) outputs.write |= 1u << i;
                    }
#ifdef FEXCORE_CHECKED_VEX_V1
                    outputs.vwrite = static_cast<uint16_t>(run.VectorDirty);
                    if (fp.changed) out.mxcsr = &fp.mxcsr;
#endif
                    if (lazy_state && boundary != Boundary::fallback) {
                        // The checked RET validator observes RSP, RIP and flags.
                        // Keep these and MXCSR current even during a service.
                        pending = true;
                        dirty_vectors |= outputs.vwrite;
#ifdef FEXCORE_CHECKED_VEX_V1
                        // Higher bits approve FP modes for this dispatch only.
                        live_vectors = static_cast<uint16_t>(run.VectorLive) | dirty_vectors;
#endif
                        outputs.write = 1u << 4;
                        outputs.vwrite = 0;
                    } else if (pending) {
                        outputs.write = 0xffff;
                        outputs.vwrite |= dirty_vectors;
                        pending = false;
                        dirty_vectors = live_vectors = 0;
                        ++spills;
                    }
                    if (!transfer_regs(uc, outputs, &out))
                        throw std::runtime_error("fex_guest_export");
#if defined(PS5_ARM_SERVICE_RESUME) && defined(FEXCORE_CHECKED_VEX_V1)
                    // Publish the exact compact flag export only for a wholly
                    // native service edge with the entire bank still resident.
                    if (handoff && boundary == Boundary::service && r.primary && pending &&
                        compact && resume_native && fp_enabled && live_vectors == 0xffff) {
                        *handoff = {r.pc, out.published_flags(compact_flags), fp.mxcsr};
                        ++offered;
                    }
#endif
                }
            }
            const auto elapsed = detailed_timing ? now() - start : 0;
            native_ns += elapsed;
            if (profit && train) train_guest_span(r, entry, initial - r.remaining, elapsed);
            return boundary;
        };
        auto decline = [&](Decline why) {
            r.decline = why;
            return leave(Boundary::fallback);
        };
        auto& retries = attempt.retries;
        for (;;) {
            const auto* code = r.pc ? memory.text(r.pc) : nullptr;
            if (!code) return decline(Decline::code_fetch);
            if (r.pc == r.stop || r.pc == r.service) return leave(Boundary::stop);
            if (!r.remaining) return leave(Boundary::budget);
            if (std::atomic_ref(r.cancelled).load(std::memory_order_relaxed))
                return leave(Boundary::cancelled);
            // Preserve every 1024-charge dispatch boundary, including the
            // short first slice. Packed x24 must never see the clock period.
            const uint64_t until_slice = (r.remaining - 1) & (dispatch_limit - 1);
            if (!until_slice) {
                bool due = true;
                if constexpr (WideDeadline) {
                    // Anchor to the last charge just like the reference.
                    // Refills, helper charges and Unicorn fallback cannot
                    // reset the phase. run_quantum checks expiry on entry.
                    due = (r.remaining - 1) % deadline_interval == 0;
                    if (!due) ++deadline_skips;
                }
                // Every due point is also a Unicorn poll. Hand off at the
                // unchanged RIP so Unicorn owns its pre-retirement charge.
                if (due && deadline_expired(r.deadline, WideDeadline))
                    return decline(Decline::poll);
            }
            // The engine owner invalidates the affected TLB tags before
            // publication. Absent that proof, retain the global handoff.
            if (r.gpu_pending && !memory.has_gpu_fences()) return decline(Decline::memory_gpu);
            if (*code == 0xcc) {
#ifdef PS5_HAS_COLD_COMPILER
                if (cold_owner) cold_owner->first_guest();
#endif
#if defined(PS5_ARM_SERVICE_PROBE) && defined(FEXCORE_CHECKED_VEX_V1)
                // Compact flags are abandoned before any mixed execution.
                native_service = imported && resume_native && compact && fp_enabled;
#endif
                // A service needs the guest RIP advanced even on first entry.
                if (!imported) {
                    const uint64_t next = r.pc + 1;
                    if (uc_reg_write(uc, UC_X86_REG_RIP, &next) != UC_ERR_OK)
                        throw std::runtime_error("fex_guest_service");
                }
                ++r.pc;
                --r.remaining;
                ++services;
#if defined(PS5_ARM_SERVICE_PROBE) && defined(FEXCORE_CHECKED_VEX_V1)
                if (native_service && r.primary) {
                    service_rip = r.pc;
                    service_epoch = memory.text_epoch();
                    service_charges = initial - r.remaining;
                }
#endif
                return leave(Boundary::service);
            }
            if (!imported) {
                if (profit) {
                    if (guest_vex_exit(*code)) {
                        // No guest state has been imported or charged yet.
                        // Attribute the resume to the actual rejected opcode.
                        const unsigned span = std::min<uint64_t>(15, 4096 - (r.pc & 4095));
                        const auto* bytes = code;
                        const auto why = vex_reason(bytes, span);
                        if (profile_vex) declined_key = vex_key(bytes, span) |
                            (why == Decline::vex_move ? unhandled_move : 0);
                        ++skipped_primary;
                        return decline(why);
                    }
                }
                fegetenv(&env);
                // Fetch hinted inputs alongside GPRs from this paused context.
                // Without hints, keep the existing eager bank or lazy batch policy.
                FexRegs inputs{.read = 0xffff, .banks = banks};
#ifdef FEXCORE_CHECKED_VEX_V1
                if (vector_hint) inputs.vread = *vector_hint;
                else if (banks) inputs.vread = 0xffff;
#endif
                if (pending) {
                    ++resumes;
                    inputs.vread = live_vectors;
                } else if (!transfer_regs(uc, inputs, nullptr))
                    throw std::runtime_error("fex_guest_import");
#ifdef FEXCORE_CHECKED_VEX_V1
                run.VectorLive = inputs.vread;
#endif
                static_assert(sizeof(entry_gprs) == sizeof(cpu.gregs));
                if (dirty_gprs) std::memcpy(entry_gprs, cpu.gregs, sizeof(entry_gprs));
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_VEX_V1)
                if (!compact)
#endif
                    ctx->SetFlagsFromCompactedEFLAGS(thread, flags);
                imported = true;
            }
            uint64_t limit = until_slice ? until_slice : std::min(dispatch_limit, r.remaining);
#ifdef PS5_HAS_COLD_COMPILER
            if (cold_owner && cold_owner->active() && !(flags & 0x40100)) {
                const auto available = r.deadline == std::chrono::steady_clock::time_point::max()
                    ? r.remaining : limit;
                arm_native::Bank bank{cpu.gregs, cpu.xmm.sse.data, cpu.avx_high, r.pc, available, 0,
                    ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0), 0, false};
                // Import the caller's live vectors once. This cold tier does
                // not change FP controls. A checked step ends scalar admission.
                auto* scalar = cold_scalar;
                if (scalar) {
                    const auto missing = static_cast<uint16_t>(~(run.VectorLive | run.VectorDirty));
                    if (missing && !transfer_regs(uc, {.vread = missing}, nullptr))
                        throw std::runtime_error("arm_native_vector_import");
                    run.VectorLive |= missing;
                    bank.tls = scalar->fs;
                    uint64_t fpcr{};
                    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
                    bank.fp_enabled = !fpcr && !(flags & 0x30000) &&
                        uc_reg_read(uc, UC_X86_REG_MXCSR, &bank.mxcsr) == UC_ERR_OK &&
                        (bank.mxcsr & ~63u) == 0x1f80;
                }
                const auto closed = scalar ? scalar->closed : 0;
                const auto calls = scalar ? scalar->calls.completed : 0;
                if (!recipes.inspected()) recipes.prepare(*cold_owner, memory, bank.pc);
                cold::VectorInputs vectors{static_cast<uint16_t>(run.VectorLive | run.VectorDirty)};
                const bool bridge = cold_owner->run(memory, bank, r.stop, r.service, r.cancelled, scalar, &vectors);
                const auto consumed = available + (scalar ? scalar->closed - closed : 0) - bank.left;
                if (consumed) {
                    ctx->SetFlagsFromCompactedEFLAGS(thread, bank.flags);
                    run.VectorDirty |= bank.dirty;
                    run.VectorLive |= bank.dirty;
                    r.pc = bank.pc;
                    r.remaining = r.remaining - available + bank.left;
                    const auto helpers = scalar ? scalar->calls.completed - calls : 0;
                    native += consumed - helpers;
                    services += helpers;
                    if (scalar && scalar->calls.pending_ret) return leave(Boundary::stop);
                }
                if (vectors.request) {
                    if (!transfer_regs(uc, {.vread = vectors.request}, nullptr))
                        throw std::runtime_error("cold_vector_import");
                    run.VectorLive |= vectors.request;
                    continue;
                }
                // A mapped PC outside the emitter's address domain also
                // makes no progress. Preserve C5's checked handoff there.
                if (!bridge && consumed) continue;
                // A checked instruction may change TLS, FP state or mappings.
                // Keep charged quanta visible to leave() even after admission ends.
                cold_scalar = nullptr;
                // Lend exactly one instruction. A successful refill is
                // permission to retry that same PC, never a retirement.
                const auto remaining = r.remaining;
                do {
                    const auto live = run.VectorLive;
                    const auto prior = retries;
                    if (std::atomic_ref(r.cancelled).load(std::memory_order_relaxed))
                        return leave(Boundary::cancelled);
                    if (auto why = checked_attempt(uc, r, attempt, 1, false)) return decline(*why);
                    if (r.remaining != remaining) break;
                    if (live == run.VectorLive && prior == retries) {
                        if (std::atomic_ref(r.cancelled).load(std::memory_order_relaxed))
                            return leave(Boundary::cancelled);
                        return decline(Decline::unsupported);
                    }
                } while (true);
                continue;
            }
#endif
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_VEX_V1)
            // Try linked host code before the JIT. Dynamic returns remain in
            // native dispatch. Leave the original clock and budget contract
            // intact for callers with a finite deadline.
            if (primary_execution && !retries && !(flags & 0x40100)) {
                const auto start_ticks = detailed_timing ? mach_absolute_time() : 0;
                ++arm->probes;
                uint64_t n = 0;
                if (auto b = arm->validate_generation(memory) ? arm->lookup(r.pc) : nullptr) {
                    const auto missing = static_cast<uint16_t>(~(run.VectorLive | run.VectorDirty));
                    if (missing && !transfer_regs(uc, {.vread = missing}, nullptr))
                        throw std::runtime_error("arm_native_vector_import");
                    run.VectorLive |= missing;
                    uint16_t modified = 0;
                    auto current = compact ? compact_flags :
                        ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0);
                    // Native code carries its own guest budget across direct
                    // links. Only an external expiry request limits this run.
                    constexpr auto poll_span = WideDeadline ? deadline_interval : dispatch_limit;
                    const auto until_poll = (r.remaining - 1) % poll_span;
                    const auto available = r.deadline == std::chrono::steady_clock::time_point::max()
                        ? r.remaining : std::min(r.remaining, until_poll ? until_poll : poll_span);
                    if (!fp_checked) {
                        uint64_t fpcr{};
                        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
#ifdef PS5_ARM_SERVICE_RESUME
                        // Recheck host FPCR even after a matched service.
                        if (compact && entry_mxcsr) {
                            fp.mxcsr = entry_mxcsr;
                            ++reused_mxcsr;
                        }
#endif
                        if (!fp.mxcsr && uc_reg_read(uc, UC_X86_REG_MXCSR, &fp.mxcsr) != UC_ERR_OK)
                            throw std::runtime_error("arm_native_mxcsr");
                        // FS belongs to the paused guest and is read-only for
                        // this continuous call. A thread handoff reimports it.
                        if (uc_reg_read(uc, UC_X86_REG_FS_BASE, &guest_fs) != UC_ERR_OK)
                            throw std::runtime_error("arm_native_fs");
                        fp_checked = true;
                        fp_enabled = !fpcr && (fp.mxcsr & ~63u) == 0x1f80;
                    }
                    uint32_t status = fp_enabled ? fp.mxcsr : 0;
                    arm_native::X87Bank x87(uc, arm_native::transfer_x87);
                    n = arm->execute(b, memory, cpu.gregs, cpu.xmm.sse.data, cpu.avx_high,
                                     status, modified, current,
                                     r.pc, available, r.stop, r.service, r.cancelled, scoped_ss, false, nullptr, &x87,
                                     guest_fs);
                    if (n) {
                        if (compact) compact_flags = current;
                        else ctx->SetFlagsFromCompactedEFLAGS(thread, current);
                        if (fp_enabled && status != fp.mxcsr) {
                            fp.mxcsr = status;
                            fp.changed = true;
                        }
                        run.VectorDirty |= modified;
                        native += n;
                        r.remaining -= n;
                    }
                }
                if (detailed_timing) arm->ticks += mach_absolute_time() - start_ticks;
                if (n) {
#ifdef PS5_ARM_DISPATCH_STATS
                    if (detailed_timing) arm->dispatch.record('A');
#endif
                    resume_native = true;
                    continue;
                }
            }
            // Restore the ordinary FEX representation before *any* other
            // consumer (including byte_sums). Even zero-retirement retries
            // and later ARM continuations now use the normal mixed path.
            if (compact) {
                ctx->SetFlagsFromCompactedEFLAGS(thread, compact_flags);
                compact = false;
            }
            // An unsupported operation can sit between two native blocks.
            // Give FEX one instruction to bridge that gap, including any
            // necessary refills. After progress, restore normal FEX slices
            // if there is no compiled continuation.
            if (resume_native) limit = 1;
#endif
#ifdef PS5_FEX_STATIC_HEADER
            if (regions && !retries && !r.gpu_pending && !(flags & 0x40100)) {
                const auto begin = detailed_timing ? mach_absolute_time() : 0;
                bool executed = false;
                if (const auto* region = regions->find(memory, r.pc)) {
                    auto current = ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0);
                    const auto n = regions->execute(*region, memory, cpu.gregs, current, r.pc,
                                                    limit, r.stop, r.service, r.cancelled);
                    if (n && regions->shadow) limit = n;
                    else if (n) {
                        ctx->SetFlagsFromCompactedEFLAGS(thread, current);
                        native += n;
                        r.remaining -= n;
                        executed = true;
                    }
                }
                if (detailed_timing) regions->ticks += mach_absolute_time() - begin;
                if (executed) continue;
            }
#endif
            const bool in_loop = inversion && inversion->candidate(r.pc, code);
            if (in_loop && inversion->mode != invert::Bridge::profile && !retries &&
                !r.gpu_pending && !(flags & 0x40100) && r.stop - inversion->head >= invert::width &&
                r.service - inversion->head >= invert::width) {
                auto& bridge = *inversion;
                const auto begin = detailed_timing ? mach_absolute_time() : 0;
                auto p = bridge.prepare(memory, code, r.pc, cpu.gregs, limit);
                if (p.count && bridge.mode == invert::Bridge::native) {
                    const auto result = invert::execute(p, cpu.gregs, [&] {
                        return std::atomic_ref(r.cancelled).load(std::memory_order_relaxed);
                    });
                    if (result.retired >= 2)
                        ctx->SetFlagsFromCompactedEFLAGS(thread, (flags & ~0x8d5u) | result.flags);
                    native += result.retired;
                    r.remaining -= result.retired;
                    r.pc += result.advance;
                    bridge.count(result.retired);
                    if (detailed_timing) bridge.ticks += mach_absolute_time() - begin;
                    if (result.cancelled) return leave(Boundary::cancelled);
                    continue;
                }
                if (p.count) {
                    bridge.begin(p, cpu, ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0));
                    limit = p.count * invert::steps;
                }
                if (detailed_timing) bridge.ticks += mach_absolute_time() - begin;
            }
            if (byte_sums && !retries &&
#ifdef PS5_FEX_STATIC_HEADER
                !(regions && regions->verifying()) &&
#endif
                limit >= byte_add::cost && !r.gpu_pending &&
                !(flags & 0x40100) && r.pc < (1ULL << 47)) {
                // A poll can land anywhere in the loop. Let FEX execute
                // the exact suffix before considering a complete chunk.
                for (unsigned j = 0; j < byte_add::steps; ++j) {
                    const auto back = byte_add::offset[j];
                    if ((r.pc & 4095) < back) break;
                    const auto head = r.pc - back;
                    if ((head & 4095) > 4096 - byte_add::width ||
                        r.stop - head < byte_add::width || r.service - head < byte_add::width ||
                        !byte_add::matches(code - back)) continue;
                    if (j) {
                        if (limit >= byte_add::cost + byte_add::steps - j)
                            limit = byte_add::steps - j;
                        break;
                    }
                    const auto result = byte_add::execute(memory, code, cpu.gregs, [&] {
                        return std::atomic_ref(r.cancelled).load(std::memory_order_relaxed);
                    });
                    if (result.retired >= 2)
                        ctx->SetFlagsFromCompactedEFLAGS(thread, (flags & ~0x8d5u) | result.flags);
                    native += result.retired;
                    r.remaining -= result.retired;
                    r.pc += result.advance;
                    if (result.cancelled) return leave(Boundary::cancelled);
                    if (result.retired) {
                        ++sum_chunks;
                        limit = 0;
                    }
                    break;
                }
                if (!limit) continue;
            }
            if (auto why = checked_attempt(uc, r, attempt, limit, in_loop))
                return decline(*why);
        }
    }

    // One real checked entry. A successful refill is deliberately not
    // progress. Both owners retry it with the original PC and work limit.
    std::optional<Decline> checked_attempt(uc_engine* uc, Run& r, Attempt& attempt,
                                           uint64_t limit, bool in_loop) {
        auto& run = hooks.run;
        auto& frame = *thread->CurrentFrame;
        auto& cpu = frame.State;
#ifdef FEXCORE_N0_TRACE
        if (hooks.n0) hooks.n0->reset();
#endif
        run.Remaining = limit;
        run.Stop = r.stop;
        run.Service = r.service;
        run.Cancelled = &r.cancelled;
        run.FaultWidth = run.GuardExit = run.Entered = 0;
        frame.SynchronousFaultData = {};
        cpu.rip = r.pc;
        const auto compiled = run.CompiledBlocks;
        const auto t = detailed_timing ? mach_absolute_time() : 0;
#ifdef FEXCORE_CHECKED_DIRECT_PAGE_V1
        // Mirrors borrow the read-only TLB only for this dispatch.
        // No tag survives a refill, protection change or GPU fence.
        if (run.DirectPage) run.StackPage.Tag = run.DataPage.Tag = 0;
#endif
#ifdef PS5_ARM_NATIVE_HEADER
        const bool retry = attempt.refill_budget == r.remaining;
#endif
#ifdef PS5_ARM_DISPATCH_STATS
        if (primary_execution && detailed_timing) arm->dispatch.retries += retry;
#endif
#ifdef PS5_HAS_COLD_COMPILER
        if (cold_owner) cold_owner->checked_attempt();
#endif
        ctx->ExecuteThread(thread);
        const auto ticks = detailed_timing ? mach_absolute_time() - t : 0;
        fex_ticks += ticks;
#if defined(PS5_HAS_COLD_COMPILER) && defined(FEXCORE_CHECKED_METRICS_V1)
        if (compiled != run.CompiledBlocks) hooks.finish_compiles(r.pc);
#endif
        ++calls;
        if (compiled == run.CompiledBlocks) ++hits;
        else cold_ticks += ticks;
        used = run.CompiledBlocks;
        block_exits += run.Entered;
        if (run.Entered) chained += run.Entered - 1;
        if (run.Remaining > limit) throw std::runtime_error("fex_guest_budget");
        const auto retired = limit - run.Remaining;
#ifdef PS5_HAS_COLD_COMPILER
        if (cold_owner && cold::trace_enabled()) {
            cold_retired += retired;
            cold_owner->checked_cost(r.pc,cpu.rip,retired,ticks);
        }
#endif
#ifdef PS5_ARM_DISPATCH_STATS
        if (primary_execution && detailed_timing)
            arm->dispatch.record(retry ? (retired ? 'R' : 'E') : (retired ? 'F' : 'Z'));
#endif
#ifdef FEXCORE_N0_TRACE
        if (hooks.n0) hooks.n0->record(run.Entered, retired, ticks_to_ns(ticks));
#endif
        if (retired && checked_plan.recording) checked_plan.observe(r.pc);
#ifdef PS5_ARM_NATIVE_HEADER
        if (primary_execution) {
#ifdef PS5_ARM_CHECKED_AUDIT
            if (arm->audit) {
                const auto* outcome = retired ? "retired" :
                    frame.SynchronousFaultData.TrapNo == 14 ? "memory" :
#ifdef FEXCORE_CHECKED_VEX_V1
                    run.VectorRequest ? "vector" :
#endif
                    run.GuardExit ? "guard" : "other";
                std::fprintf(stderr, "ARM_AUDIT C %llu %llu %llu %u %llu %s\n",
                             r.pc, cpu.rip, retired, unsigned(retry), r.remaining, outcome);
            }
#endif
            fex_retired += retired;
            if (arm->transitions.enabled)
                arm->transitions.add(retry ? (retired ? Transitions::retry_checked : Transitions::retry_empty)
                                           : (retired ? Transitions::checked : Transitions::empty), ticks);
#ifdef FEXCORE_CHECKED_VEX_V1
            if (retired) attempt.resume_native = false;
#endif
            if (detailed_timing) {
                arm->fallback(r.pc, retired);
                // Count the INT3/C3 shape across all sites, including refills
                // and sites below the top-N cutoff. This is not a binding proof.
                if (!retired && r.pc) {
                    const auto* op = memory.text(r.pc);
                    if (op && *op == 0xc3) {
                        const auto* prev = memory.text(r.pc - 1);
                        if (prev && *prev == 0xcc) {
                            ++empty_stub_returns;
                            guarded_stub_returns += run.GuardExit == 3;
                        }
                    }
                }
            }
        }
#endif
        native += retired;
        r.remaining -= retired;
        r.pc = cpu.rip;
        if (retired) attempt.retries = 0;

        const auto trap = frame.SynchronousFaultData.TrapNo;
#ifdef PS5_FEX_STATIC_HEADER
        if (regions && regions->verifying())
            regions->verify(memory, retired, cpu.rip, cpu.gregs,
                            ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0),
                            r.stop, r.service, trap == 14 || std::atomic_ref(r.cancelled).load());
#endif
        if (in_loop) {
            ++inversion->calls;
            inversion->fex_ticks += ticks;
            if (inversion->live.count)
                inversion->verify(cpu, ctx->ReconstructCompactedEFLAGS(thread, false, nullptr, 0),
                                  retired, trap == 14 || std::atomic_ref(r.cancelled).load());
        }
        if (trap == 14) {
            const auto addr = run.FaultAddress, size = run.FaultWidth;
            const auto access = run.FaultPermission & ~8ULL;
            const bool store = access == 6;
            const bool unaligned = run.FaultPermission & 8;
            if (!std::has_single_bit(size) || size > 32 || (!store && access != 4))
                throw std::runtime_error("fex_guest_fault");
            // The opt-in bit applies only to IR which emits a checked
            // unaligned operation. Every refill still fits one page.
            if ((addr & 4095) > 4096 - size || (!unaligned && (addr & (size - 1)))) {
                // Pointer alignment varies with guest inputs. Throttle
                // only failed probes from live TCG after two misses at
                // this entry. Never cache an address or a fault, and
                // leave primary and linked executions unconditional.
                if (profit && !r.primary && attempt.initial == r.remaining) {
                    auto& slot = indexed(attempt.entry);
                    if (slot.known && slot.pc == attempt.entry && ++slot.skip >= 2) {
                        slot.skip = 0;
                        slot.hook_skip = 7;
                    }
                }
                return Decline::memory_alignment;
            }
            // Refill only ordinary memory. Never replay a committed
            // prefix or continue after a second miss without progress.
            ++refused;
            // A checked indirect call or push can read one page and
            // write a different stack page. Never retry a stale hit.
            const uint64_t page = addr >> 12;
            if (r.gpu_pending && memory.gpu_page(addr)) return Decline::memory_gpu;
            if (!attempt.retries) attempt.first_page = page;
            if (++attempt.retries > 2 || (attempt.retries == 2 && page == attempt.first_page))
                return store ? Decline::memory_write : Decline::memory_read;
            // Count attempted host lookups, including permission and mapping failures.
            const auto lookup_start = profile_refills ? mach_absolute_time() : 0;
            const auto* mapped = store ? memory.lookup(addr, size, 6) : memory.ordinary_read(addr, size);
            if (profile_refills) {
                lookup_ticks += mach_absolute_time() - lookup_start;
                ++lookup_probes;
            }
            if (!mapped) return store ? Decline::memory_write : Decline::memory_read;
            ++refills;
#ifdef PS5_ARM_NATIVE_HEADER
            attempt.refill_budget = r.remaining;
#endif
            return {};
        }
        if (trap != 3) throw std::runtime_error("fex_guest_exit");
#ifdef FEXCORE_CHECKED_VEX_V1
        if (run.VectorRequest) {
            const auto missing = run.VectorRequest & ~(run.VectorLive | run.VectorDirty);
            if (missing == (1ULL << 17)) {
                // This instruction was refunded, including at a linked
                // successor. Retire it only within the current poll slice.
                if (fp_helper && run.Remaining && r.remaining && r.pc && r.pc != r.stop && r.pc != r.service &&
                    !std::atomic_ref(r.cancelled).load(std::memory_order_relaxed)) {
                    // The helper uses only registers or the previously
                    // checked source snapshot, never a fresh guest read.
                    if (const auto* bytes = memory.text(r.pc)) {
                        const unsigned span = std::min<uint64_t>(15, 4096 - (r.pc & 4095));
                        if (auto length = attempt.fp.retire(cpu, run, {bytes, span})) {
                            ++fp_insns;
                            --r.remaining;
                            r.pc += length;
                            attempt.retries = 0;
                            run.VectorRequest = 0;
                            return {};
                        }
                    }
                }
                // The refusing instruction may be in a linked successor.
                // Attribute the live exit RIP, never the original entry.
                if (profile_vex) {
                    const auto* bytes = memory.text(r.pc);
                    const unsigned span = std::min<uint64_t>(15, 4096 - (r.pc & 4095));
                    declined_key = bytes ? leading_key(bytes, span) : 0;
                }
                return Decline::fp_input;
            }
            // Corrected operations require sticky precision. The
            // reference delegates legacy SSE operations without writing
            // MXCSR, so those require only the common control mode.
            constexpr uint64_t sticky = 1ULL << 16, legacy = 1ULL << 18;
#ifndef FEXCORE_CHECKED_SCOPED_DIVSS_V1
            // Older dispatchers share this approval across a linked block,
            // including destructive SSE divides. Never grant it for scoped AVX.
            if (scoped_ss && (missing & legacy)) return Decline::fp_mode;
#endif
            if (missing & (sticky | legacy)) {
                uint32_t mxcsr{};
                uint64_t fpcr{};
                asm volatile("mrs %0, fpcr" : "=r"(fpcr));
#ifdef PS5_ARM_NATIVE_HEADER
                // Generated FP may have set sticky precision since the
                // last export. Keep the ordinary adapter's import policy.
                if (primary_execution && attempt.fp.changed) mxcsr = attempt.fp.mxcsr;
                else
#endif
                if (uc_reg_read(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK)
                    throw std::runtime_error("fex_guest_mxcsr");
                if (fpcr || (mxcsr & ~63u) != 0x1f80 || ((missing & sticky) && !(mxcsr & 32)))
                    return Decline::fp_mode;
                if (missing & sticky) attempt.fp.mxcsr = mxcsr;
            }
            if (!missing || (missing & ~(sticky | legacy | 0xffffULL)) ||
                !transfer_regs(uc, {.vread = static_cast<uint16_t>(missing)}, nullptr))
                throw std::runtime_error("fex_guest_vector_import");
            // Never predict MXCSR/FPCR guards or mark an unimported
            // register live. Dirty outputs already satisfy their reads.
            if (attempt.vector_hint) *attempt.vector_hint |= static_cast<uint16_t>(missing);
            run.VectorLive |= missing;
            run.VectorRequest = 0;
#ifdef PS5_ARM_NATIVE_HEADER
            attempt.refill_budget = r.remaining;
#endif
            return {};
        }
#endif
        if (!run.Remaining || (r.pc && (r.pc == r.stop || r.pc == r.service)) ||
            std::atomic_ref(r.cancelled).load(std::memory_order_relaxed)) return {};
        const auto* next = r.pc ? memory.text(r.pc) : nullptr;
        if (!next) return Decline::code_fetch;
        const unsigned span = std::min<uint64_t>(15, 4096 - (r.pc & 4095));
        if (*next == 0xcc) return {};
#ifdef FEXCORE_CHECKED_JUMP_PAGES_V1
        if (run.GuardExit == 4 && !jump_recovery) {
            // Checked FF /4 completed its single ordered RAM read and
            // refunded the jump. Commit that exact target only after
            // proving immutable guest text. Noncanonical, mutable and
            // unbacked targets retain the reference fetch/fault order.
            const auto target = run.BranchOperand;
            if (target >= 4096 && target < (1ULL << 47) && memory.text(target)) {
                run.JumpPages[(target >> 12) & 63] = target & ~4095ULL;
                ++jumps; // Host completion after the translated jump refunded its budget.
                --r.remaining;
                r.pc = target;
                attempt.retries = 0;
                return {};
            }
        }
#endif
        if (run.GuardExit == 3 || run.GuardExit == 4) {
            // A data-dependent refusal is not a decoder miss.
            if (profile_vex) declined_key = leading_key(next, span);
            return Decline::unsupported;
        }
        if (run.GuardExit) {
            ++short_span;
            if (run.GuardExit == 2)
                return Decline::checkpoint;
            return run.Remaining == r.remaining ? Decline::budget : Decline::poll;
        }
        ++rejected;
        // Only permanent decoder boundaries train the cost model.
        // Never learn from stops, short budgets, or faulting RAM.
        attempt.train = true;
        auto& hint = indexed(r.pc);
        if (!hint.known || hint.pc != r.pc) {
            hint = {r.pc};
            hint.known = true;
        }
        hint.skip = profit ? 0 : 63;
        // This exact entry reached the decoder's unsupported exit.
        // Avoid probing it from every correction callback. Never use
        // a rejection to suppress execution inside a linked FEX block.
        hint.hook_skip = 255;
        declined_key = profile_vex ? leading_key(next, span) : 0;
        if (*next == 0xc4 || *next == 0xc5) {
            const auto why = vex_reason(next, span);
            if (why == Decline::vex_move) declined_key |= unhandled_move;
            return why;
        }
        return *next == 0x0f ? Decline::unsupported_0f :
                       *next == 0xf0 ? Decline::unsupported_lock : Decline::unsupported;
    }
#endif
    explicit Impl(FexMemory& m, bool ahead) : memory(m), aot(ahead) {
        static ConfigLifetime config;
#if defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_ARM_NATIVE_FIXTURE)
        if (ahead) throw std::invalid_argument("arm_native_requires_checked_jit");
        for (const auto* name : {"PS5_FEX_CONTINUOUS", "PS5_FEX_PRIMARY"}) {
            if (const auto* value = std::getenv(name); value && std::string_view(value) != "1")
                throw std::invalid_argument("arm_native_requires_checked_primary");
        }
#endif
        const auto* region_mode = std::getenv("PS5_FEX_EXPERIMENT_REGIONS");
        if (region_mode && *region_mode && std::string_view(region_mode) != "0") {
#if defined(PS5_FEX_STATIC_HEADER) && defined(FEXCORE_CHECKED_FRONTEND_V1)
            if (!continuous_requested() || ahead) throw std::invalid_argument("static_requires_checked_jit");
            regions = std::make_unique<ps5::cpu::aot::Bridge>(region_mode);
#else
            throw std::invalid_argument("static_header_unavailable");
#endif
        }
        if (continuous_requested() && !ahead) {
#ifdef FEXCORE_CHECKED_FRONTEND_V1
#ifdef FEXCORE_CHECKED_ENTRYPAIR30_V1
            const auto* short_entry = std::getenv("PS5_FEX_SHORT_ENTRY");
            const auto* pair_entry = std::getenv("PS5_FEX_PAIR_ENTRY");
            hooks.run.ShortEntry = short_entry && std::string_view(short_entry) == "1";
            hooks.run.PairEntry = pair_entry && std::string_view(pair_entry) == "1";
#endif
#ifdef FEXCORE_CHECKED_BLOCK_BUDGET_V1
            if (const char* value = std::getenv("PS5_FEX_BLOCK_BUDGET"))
                hooks.run.BlockBudget = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_REGION_POLL_V1
            if (const char* value = std::getenv("PS5_FEX_REGION_POLL"))
                hooks.run.RegionPoll = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_VALIDATED_RANGE_V1
            if (const char* value = std::getenv("PS5_FEX_VALIDATED_RANGE"))
                hooks.run.ValidatedRange = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_LAZY_FLAGS_V1
            if (const char* value = std::getenv("PS5_FEX_LAZY_FLAGS"))
                hooks.run.LazyFlags = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_REGION_REGS_V1
            if (const char* value = std::getenv("PS5_FEX_REGION_REGS"))
                hooks.run.RegionRegs = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_CHEAP_GUARDS_V1
            if (const char* value = std::getenv("PS5_FEX_CHEAP_GUARDS"))
                hooks.run.CheapGuards = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_CHEAP_MEMORY_V2
            if (const char* value = std::getenv("PS5_FEX_CHEAP_MEMORY"))
                hooks.run.CheapMemory = std::string_view(value) == "1";
#endif
#ifdef FEXCORE_CHECKED_CHEAP_ENTRY_V1
            if (const char* value = std::getenv("PS5_FEX_CHEAP_ENTRY"))
                hooks.run.CheapEntry = std::string_view(value) == "1";
#endif
            hooks.guest = &m;
#ifdef FEXCORE_CHECKED_DIVSS_V1
            const auto* divss = std::getenv("PS5_FEX_INLINE_DIVSS");
            hooks.run.InlineDivSS = fp_helper && divss && std::string_view(divss) == "1";
            if (hooks.run.InlineDivSS) std::fprintf(stderr, "FEX_INLINE_DIVSS 1\n");
#endif
#ifdef FEXCORE_CHECKED_RAM_LIVE_V1
            const auto* live = std::getenv("PS5_FEX_RAM_LIVE");
            hooks.run.RAMLive = live && std::string_view(live) == "1";
#endif
#ifdef FEXCORE_CHECKED_RAM_INLINE_V1
            const auto* ram = std::getenv("PS5_FEX_RAM_INLINE");
            hooks.run.RAMInline = ram && std::string_view(ram) == "1";
#endif
#ifdef FEXCORE_CHECKED_DIRECT_PAGE_V1
            const auto* direct = std::getenv("PS5_FEX_DIRECT_PAGE");
            hooks.run.DirectPage = direct && std::string_view(direct) == "1";
#endif
#ifdef FEXCORE_CHECKED_JUMP_PAGES_V1
            const auto* jumps = std::getenv("PS5_FEX_JUMPMEM");
            hooks.run.EnableJumpPages = jumps && std::string_view(jumps) == "1";
#endif
#ifdef FEXCORE_CHECKED_RANGE_REUSE_V1
            const auto* range = std::getenv("PS5_FEX_RANGE_REUSE");
            hooks.run.RangeReuse = range && std::string_view(range) == "1";
#endif
#ifdef FEXCORE_CHECKED_RETAIN_FLAGS_V1
            const auto* retain = std::getenv("PS5_FEX_RETAIN_FLAGS");
            hooks.run.RetainFlags = retain && std::string_view(retain) == "1";
            if (hooks.run.RetainFlags) std::fprintf(stderr, "FEX_RETAIN_FLAGS 1\n");
#endif
#if !defined(PS5_ARM_NATIVE_HEADER) || defined(PS5_ARM_NATIVE_FIXTURE)
            const auto* primary = std::getenv("PS5_FEX_PRIMARY");
            primary_execution = primary && std::string_view(primary) == "1";
#endif
#ifdef FEXCORE_N0_TRACE
            if (const char* n = std::getenv("PS5_FEX_N0"); n && std::string_view(n) == "1" && primary_execution)
                hooks.n0 = std::make_unique<FexN0>();
#endif
            const auto* sums = std::getenv("PS5_FEX_BYTE_ADD");
            const auto* training = std::getenv("PS5_FEX_TRAIN_EDGES");
            byte_sums = primary_execution && sums && std::string_view(sums) == "1" &&
                        !(training && std::string_view(training) == "1");
            if (const auto* mode = std::getenv("PS5_FEX_EXPERIMENT_INVERT");
                mode && *mode && std::string_view(mode) != "0") {
                if (!primary_execution || (training && std::string_view(training) == "1"))
                    throw std::invalid_argument("conflicting_invert_mode");
#ifdef FEXCORE_N0_TRACE
                if (hooks.n0) throw std::invalid_argument("conflicting_n0_invert_mode");
#endif
                inversion = std::make_unique<invert::Bridge>(mode);
            }
#ifdef PS5_HAS_COLD_COMPILER
            if (const auto* option = std::getenv("PS5_EXPERIMENT_ARM_COLD");
                primary_execution && option && std::string_view(option) == "1" && !inversion)
                cold_owner = std::make_unique<cold::Compiler>();
#endif
#ifdef PS5_FEX_STATIC_HEADER
            if (regions && (!primary_execution || inversion ||
                (training && std::string_view(training) == "1")))
                throw std::invalid_argument("conflicting_static_mode");
#ifdef FEXCORE_N0_TRACE
            if (regions && hooks.n0) throw std::invalid_argument("conflicting_n0_static_mode");
#endif
#endif
#ifdef PS5_ARM_NATIVE_HEADER
            if (primary_execution) {
                if (!generated_arm_available(true))
                    throw std::invalid_argument("arm_native_requires_checked_metrics");
                if (inversion || (training && std::string_view(training) == "1"))
                    throw std::invalid_argument("conflicting_arm_native_mode");
#ifdef FEXCORE_N0_TRACE
                if (hooks.n0) throw std::invalid_argument("conflicting_n0_arm_native_mode");
#endif
                arm = std::make_unique<arm_native::Dispatcher>();
                // Even an empty hint set needs a single timed image check.
                checked_plan.pending = true;
#ifdef PS5_ARM_SERVICE_RESUME
                const auto* mode = std::getenv("PS5_EXPERIMENT_ARM_SERVICE_RESUME");
                verify_services = mode && std::string_view(mode) == "verify";
#ifdef PS5_ARM_NATIVE_FIXTURE
                resume_services = verify_services || (mode && std::string_view(mode) == "1");
#else
                resume_services = true;
#endif
#endif
            }
#endif
#if !defined(PS5_ARM_NATIVE_HEADER) || defined(PS5_ARM_NATIVE_FIXTURE)
            const auto* transfer_mode = std::getenv("PS5_FEX_BANKS");
            banks = primary_execution && (!transfer_mode || std::string_view(transfer_mode) != "0");
#endif
            const auto* dirty = std::getenv("PS5_FEX_DIRTY_GPRS");
            dirty_gprs = dirty && std::string_view(dirty) == "1";
#ifdef FEXCORE_CHECKED_VEX_V1
            const auto* lazy = std::getenv("PS5_FEX_VECTOR_HINTS");
            if (lazy && std::string_view(lazy) == "1") vector_hints = std::make_unique<VectorHints>();
#endif
            if (dirty_gprs || vector_hints)
                std::fprintf(stderr, "FEX_BANK_REUSE vector_hints=%d dirty_gprs=%d\n", !!vector_hints, dirty_gprs);
            if (primary_execution) {
#ifdef PS5_ARM_NATIVE_HEADER
                // Only finite caller deadlines need the wide poll cadence.
                deadline_500x = true;
#else
                const auto* wide = std::getenv("PS5_FEX_DEADLINE_500X");
                deadline_500x = !aot && wide && std::string_view(wide) == "1";
#endif
#if !defined(FEXCORE_CHECKED_RAM_LIVE_V1) || !defined(FEXCORE_CHECKED_RAM_INLINE_V1) || \
    !defined(FEXCORE_CHECKED_VECTOR_PROOFS_V1) || !defined(FEXCORE_CHECKED_DIVSS_V1)
                const auto* preset = std::getenv("PS5_FEX_GOAL30");
                const auto* defaults = std::getenv("PS5_FEX_PRIMARY_DEFAULTS");
                if (preset && std::string_view(preset) == "1" &&
                    (!defaults || std::string_view(defaults) != "0"))
                    throw std::invalid_argument("fex_goal30_requires_integrated_prefix");
#endif
                profit = false;
                // Deadline polls and the outer engine timer are independent.
                // Never disable clocks used to train the retention policy.
                const auto* timing = std::getenv("PS5_FEX_TIMING");
                detailed_timing = !timing || std::string_view(timing) != "0";
#ifdef PS5_ARM_NATIVE_HEADER
                arm->trace_links = detailed_timing;
                const auto* profile = std::getenv("PS5_FEX_TRANSITIONS");
                arm->transitions.enabled = detailed_timing && profile && std::string_view(profile) == "1";
#endif
                if (!detailed_timing) std::fprintf(stderr, "FEX_TIMING counters_only\n");
#ifdef FEXCORE_CHECKED_PRECISE_POLLS_V1
                hooks.run.PrecisePolls = true;
#ifdef FEXCORE_CHECKED_PREFIX_POLLS_V1
                const auto* prefix = std::getenv("PS5_FEX_PREFIX_POLLS");
                if (prefix && std::string_view(prefix) == "1") {
                    hooks.run.PrecisePolls = false;
                    hooks.run.PrefixPolls = true;
#ifdef FEXCORE_CHECKED_POLL_SHARE_V1
                    const auto* share = std::getenv("PS5_FEX_POLL_SHARE");
                    hooks.run.PollShare = share && std::string_view(share) == "1";
#endif
#ifdef FEXCORE_CHECKED_VECTOR_PROOFS_V1
                    const auto* proofs = std::getenv("PS5_FEX_VECTOR_PROOFS");
                    hooks.run.VectorProofs = proofs && std::string_view(proofs) == "1";
#endif
#ifdef FEXCORE_CHECKED_ADMISSION_V1
                    const auto* admit = std::getenv("PS5_FEX_ADMIT");
                    hooks.run.Admit = admit && std::string_view(admit) == "1";
                    if (hooks.run.Admit) {
                        for (const char* name : {"PS5_FEX_ENTRY_FAST", "PS5_FEX_FASTCUT"}) {
                            const auto* value = std::getenv(name);
                            if (value && std::string_view(value) == "1")
                                throw std::invalid_argument("conflicting_fex_admission");
                        }
                        std::fprintf(stderr, "FEX_ADMIT 1\n");
                    }
#endif
#ifdef FEXCORE_CHECKED_FAST_GUARDS_V1
                    const auto* guards = std::getenv("PS5_FEX_FAST_GUARDS");
                    hooks.run.FastGuards = guards && std::string_view(guards) == "1";
                    if (hooks.run.FastGuards) std::fprintf(stderr, "FEX_FAST_GUARDS 1\n");
#endif
                    std::fprintf(stderr, "FEX_PREFIX_POLLS 1\n");
                }
#endif
#endif
            }
            const auto* refill_profile = std::getenv("PS5_FEX_PROFILE_REFILLS");
            profile_refills = detailed_timing && refill_profile && std::string_view(refill_profile) == "1";
            const auto* coverage = std::getenv("PS5_FEX_COVERAGE");
            if (coverage && std::string_view(coverage) == "1") {
                if (primary_execution) throw std::invalid_argument("conflicting_fex_execution_modes");
                uint64_t after = 0;
                if (const auto* value = std::getenv("PS5_FEX_COVERAGE_AFTER")) {
                    const auto* end = value + std::strlen(value);
                    const auto result = std::from_chars(value, end, after);
                    if (result.ec != std::errc{} || result.ptr != end)
                        throw std::invalid_argument("invalid_fex_coverage_after");
                }
                coverage_after = after;
            }
#else
            throw std::runtime_error("fex_checked_frontend_unavailable");
#endif
        }
        HostFeatures features{};
        features.SupportsAVX = true;
        ctx = Context::Context::CreateNewContext(features);
        ctx->SetSignalDelegator(&signals);
        ctx->SetSyscallHandler(&hooks);
        if (!ctx->InitCore()) throw std::runtime_error("fex_init");
        thread = ctx->CreateThread(0, 0);
        if (!thread) throw std::runtime_error("fex_thread");
        auto& frame = *thread->CurrentFrame;
#ifdef PS5_HAS_COLD_COMPILER
        if (cold_owner && cold::trace_enabled()) {
            memory.trace_mutations();
#ifdef FEXCORE_CHECKED_METRICS_V1
            hooks.rebuilds = std::make_unique<cold::CheckedRebuilds>(memory,cold_owner->checked_profile());
            hooks.measured_frame = &frame;
#endif
        }
#endif
        auto& s = frame.State;
        s.cs_idx = 0x33;
        s.segment_arrays[0] = s.private_gdt;
        s.private_gdt[6].L = 1;
        frame.Pointers.GuestSignal_SIGTRAP = frame.Pointers.ThreadStopHandlerSpillSRA;
        frame.Pointers.GuestSignal_SIGILL = frame.Pointers.ThreadStopHandlerSpillSRA;
        frame.Pointers.GuestSignal_SIGSEGV = frame.Pointers.ThreadStopHandlerSpillSRA;
    }
    ~Impl() {
#ifdef PS5_ARM_NATIVE_HEADER
        if (detailed_timing && owner_runs) report_progress("SUMMARY");
#endif
#ifdef PS5_HAS_COLD_COMPILER
        if (cold_owner) cold_owner->checked_sites(ticks_to_ns);
        recipes.finish(cold_owner, memory);
#endif
#ifdef PS5_ARM_SERVICE_RESUME
        if (resume_services)
            std::fprintf(stderr, "ARM_RESUME_CONTROLS offered=%llu resumed=%llu verified=%llu mxcsr=%llu\n",
                         offered, resumed, verified, reused_mxcsr);
#endif
        if (deadline_500x)
            std::fprintf(stderr, "FEX_DEADLINE_500X interval=%llu polls=%llu skipped=%llu\n",
                         static_cast<unsigned long long>(deadline_interval), deadline_reads, deadline_skips);
#ifdef FEXCORE_CHECKED_BLOCK_BUDGET_V1
        if (hooks.guest && hooks.run.PackedBudget())
            std::fprintf(stderr, "FEX_BLOCK_BUDGET %llu\n", hooks.run.BlockBudgetSites);
#endif
#ifdef FEXCORE_CHECKED_REGION_POLL_V1
        if (hooks.guest && hooks.run.RegionPoll)
            std::fprintf(stderr, "FEX_REGION_POLL %llu\n", hooks.run.RegionPollSites);
#endif
#ifdef FEXCORE_CHECKED_VALIDATED_RANGE_V1
        if (hooks.guest && hooks.run.ValidatedRange)
            std::fprintf(stderr, "FEX_VALIDATED_RANGE %llu\n", hooks.run.ValidatedRangeSites);
#endif
#ifdef FEXCORE_CHECKED_LAZY_FLAGS_V1
        if (hooks.guest && hooks.run.LazyFlags)
            std::fprintf(stderr, "FEX_LAZY_FLAGS %llu\n", hooks.run.LazyFlagsSites);
#endif
#ifdef FEXCORE_CHECKED_REGION_REGS_V1
        if (hooks.guest && hooks.run.RegionRegs)
            std::fprintf(stderr, "FEX_REGION_REGS %llu\n", hooks.run.RegionRegsSites);
#endif
#ifdef FEXCORE_CHECKED_CHEAP_GUARDS_V1
        if (hooks.guest && hooks.run.CheapGuards)
            std::fprintf(stderr, "FEX_CHEAP_GUARDS %llu\n", hooks.run.CheapGuardsSites);
#endif
#ifdef FEXCORE_CHECKED_CHEAP_MEMORY_V2
        if (hooks.guest && hooks.run.CheapMemory)
            std::fprintf(stderr, "FEX_CHEAP_MEMORY %llu\n", hooks.run.CheapMemorySites);
#endif
#ifdef FEXCORE_CHECKED_CHEAP_ENTRY_V1
        if (hooks.guest && hooks.run.CheapEntry)
            std::fprintf(stderr, "FEX_CHEAP_ENTRY %llu\n", hooks.run.CheapEntrySites);
#endif
        if (!detailed_timing) std::fprintf(stderr, "FEX_TIMING_SKIPPED_RUNS %llu\n", dispatches);
#ifdef PS5_FEX_STATIC_HEADER
        if (regions) std::fprintf(stderr, "FEX_STATIC_TOTAL %llu %llu %llu\n",
                                  regions->chunks, regions->charges, regions->checks);
#endif
        if (inversion) std::fprintf(stderr, "FEX_INVERT_TOTAL %llu %llu %llu\n",
                                    inversion->chunks, inversion->charges, inversion->checks);
        if (byte_sums) std::fprintf(stderr, "FEX_BYTE_ADD chunks=%llu\n", sum_chunks);
        const auto fex_ns = ticks_to_ns(fex_ticks);
        const auto cold_ns = ticks_to_ns(cold_ticks);
        if (prepared) {
            try { persist(); } catch (...) { std::fprintf(stderr, "FEX_PROFILE save_failed\n"); }
            std::fprintf(stderr, "FEX_AOT instructions=%llu\n", precompiled_insns);
        }
#ifdef FEXCORE_CHECKED_FRONTEND_V1
        try { checked_plan.save(); } catch (...) { std::fprintf(stderr, "FEX_CHECKED_PLAN save_failed\n"); }
#ifdef FEXCORE_CHECKED_RANGE_REUSE_V1
        if (hooks.guest && hooks.run.RangeReuse)
            std::fprintf(stderr, "FEX_RANGE_REUSE %llu\n", hooks.run.RangeElisions);
#endif
#ifdef FEXCORE_CHECKED_POLL_SHARE_V1
        if (hooks.guest && hooks.run.SharePollAddress())
            std::fprintf(stderr, "FEX_POLL_SHARE %llu\n", hooks.run.SharedPollSites);
#endif
#ifdef FEXCORE_CHECKED_VECTOR_PROOFS_V1
        if (hooks.guest && hooks.run.VectorProofs)
            std::fprintf(stderr, "FEX_VECTOR_PROOFS %llu %llu\n", hooks.run.VectorGuardElisions, hooks.run.VectorDirtyElisions);
#endif
#ifdef FEXCORE_CHECKED_RAM_INLINE_V1
        if (hooks.guest && hooks.run.RAMInline)
            std::fprintf(stderr, "FEX_RAM_INLINE %llu\n", hooks.run.RAMInlineSites);
#endif
#ifdef FEXCORE_CHECKED_RAM_LIVE_V1
        if (hooks.guest && hooks.run.RAMLive)
            std::fprintf(stderr, "FEX_RAM_LIVE %llu\n", hooks.run.RAMLiveSites);
#endif
#ifdef PS5_ARM_NATIVE_HEADER
        if (primary_execution && lazy_state && detailed_timing)
            std::fprintf(stderr, "ARM_SERVICE_XMM reads=%llu writes=%llu missing=%llu\n",
                         xmm_reads, xmm_writes, xmm_misses);
#endif
        if (lazy_state)
            std::fprintf(stderr, "FEX_LAZY_STATE resumes=%llu spills=%llu\n", resumes, spills);
#ifdef FEXCORE_CHECKED_RETAIN_FLAGS_V1
        if (hooks.guest && hooks.run.RetainFlags)
            std::fprintf(stderr, "FEX_SHARED_FLAG_GUARDS %llu\n", hooks.run.SharedFlagGuards);
#endif
#ifdef FEXCORE_CHECKED_DIRECT_PAGE_V1
        if (hooks.guest && hooks.run.DirectPage)
            std::fprintf(stderr, "FEX_DIRECT_PAGE stack=%llu data=%llu\n", hooks.run.StackSites, hooks.run.DataSites);
#endif
        if (hooks.guest) std::fprintf(stderr, "FEX_GUEST compiled=%llu refills=%llu\n", used, refills);
#endif
        ctx->DestroyThread(thread);
        std::fprintf(stderr, "FEX_REGIONS loads=%llu stores=%llu refused=%llu branches=%llu links=%llu "
            "services=%llu fp=%llu fallback_calls=%llu fallback_ns=%llu fex_ns=%llu blocks=%llu chained=%llu fused=%llu side_exits=%llu memory_links=%llu fallthrough_links=%llu triples=%llu packed_ops=%llu\n",
            loads, stores, refused, branches, links, services, fp_insns, fallback_calls, fallback_ns, fex_ns, block_exits, chained, fused, side_exits,
            memory_links, fallthrough_links, triples, packed_ops);
        std::fprintf(stderr, "FEX_CODE pages=%zu\n", code.pages());
#ifdef PS5_FEX_CHECKED_IR
        std::fprintf(stderr, "FEX_IR hits=%llu misses=%llu continued=%llu late_misses=%llu linked=%llu tail_misses=%llu\n",
                     ir_hits, ir_misses, ir_continued, ir_late_miss, ir_linked, ir_tail_misses);
#endif
        if (profit)
            std::fprintf(stderr, "FEX_PROFIT samples=%llu primary_skips=%llu hook_skips=%llu\n",
                         samples, skipped_primary, skipped_hook);
        report("total");
        std::fprintf(stderr, "FEX_STATS {\"native_instructions\":%llu,\"fallback_instructions\":%llu,"
            "\"fallback_calls\":%llu,\"fallback_ns\":%llu,\"dispatches\":%llu,\"native_calls\":%llu,"
            "\"native_ns\":%llu,\"cold_ns\":%llu,\"fragments\":%llu,\"hits\":%llu,\"budget_exits\":%llu,"
            "\"callbacks\":%llu,\"unsupported_or_cold\":%llu,\"boundary\":%llu}\n",
            native, total - native - fp_insns - services - jumps, fallback_calls, fallback_ns, dispatches, calls, fex_ns,
            cold_ns, used, hits, budgets, callbacks, rejected, short_span);
    }
};

FexExecutor::FexExecutor(FexMemory& mem, bool aot) : impl(std::make_unique<Impl>(mem, aot)) {}
FexExecutor::~FexExecutor() = default;
bool FexExecutor::cold_active() const {
#ifdef PS5_HAS_COLD_COMPILER
    return impl->cold_owner && impl->cold_owner->active();
#else
    return false;
#endif
}
void FexExecutor::after_reference_resume(bool invalid_instruction) {
#ifdef FEXCORE_CHECKED_JUMP_PAGES_V1
    if (!impl->hooks.run.EnableJumpPages) return;
    // A rejected instruction can leave a private exception pending until
    // the next TCG entry. Keep cross-region memory jumps on the reference
    // path until another reference entry. Never modify the exception record.
    if (invalid_instruction && !impl->jump_recovery) invalidate_jump_pages();
    impl->jump_recovery = invalid_instruction;
#else
    (void)invalid_instruction;
#endif
}

void FexExecutor::invalidate_jump_pages() {
#ifdef FEXCORE_CHECKED_JUMP_PAGES_V1
    std::memset(impl->hooks.run.JumpPages, 0, sizeof(impl->hooks.run.JumpPages));
#endif
}

void FexExecutor::invalidate([[maybe_unused]] uint64_t address, [[maybe_unused]] uint64_t size) {
#ifdef PS5_HAS_COLD_COMPILER
    if (impl->cold_owner) impl->memory.bump_text_epoch(cold::Mutation::write, address, size);
#endif
#ifdef PS5_ARM_NATIVE_HEADER
    if (impl->primary_execution) impl->memory.bump_text_epoch();
#endif
#ifdef FEXCORE_CHECKED_HOT_REGIONS_V1
    impl->hooks.edges.invalidate();
#endif
    invalidate_jump_pages();
    // Content-interned private bytes stay valid. Both positive and negative
    // guest-PC lookups, including cached branch edges, must be discarded.
    impl->slots.fill({});
    if (impl->vector_hints) impl->vector_hints->fill(0);
    impl->checked_plan.recording = false; // Text no longer matches the training digest.
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    if (impl->hooks.guest && impl->used) {
#if defined(PS5_HAS_COLD_COMPILER) && defined(FEXCORE_CHECKED_METRICS_V1)
        if (impl->hooks.rebuilds) impl->hooks.rebuilds->clear();
#endif
        impl->ctx->ClearCodeCache(impl->thread);
    }
#endif
}

#ifdef PS5_ARM_SERVICE_PROBE
bool FexExecutor::resident_arm_service() const {
    return impl->native_service && impl->pending && impl->live_vectors == 0xffff;
}

bool FexExecutor::ServiceBank::matches_gprs(const Registers& r) const {
    // Independent check of overlay's public GPR mapping, plus resident RSP.
    // RIP and FS belong to the checked context, outside this bank.
    return gpr[0] == r.rax && gpr[1] == r.rcx && gpr[2] == r.rdx && gpr[4] == r.rsp &&
           gpr[5] == r.rbp && gpr[6] == r.rsi && gpr[7] == r.rdi && gpr[8] == r.r8 &&
           gpr[9] == r.r9 && gpr[11] == r.r11;
}

bool FexExecutor::service_bank(uint64_t rip, uint64_t epoch, ServiceBank& bank) const {
    const auto& x = *impl;
    if (!resident_arm_service() || x.service_charges <= 1 || x.service_rip != rip ||
        x.service_epoch != epoch) return false;
    const auto& state = x.thread->CurrentFrame->State;
    static_assert(sizeof(bank.gpr) == sizeof(state.gregs));
    static_assert(sizeof(bank.lo) <= sizeof(state.xmm.sse.data));
    static_assert(sizeof(bank.hi) <= sizeof(state.avx_high));
    std::memcpy(bank.gpr, state.gregs, sizeof(bank.gpr));
    std::memcpy(bank.lo, state.xmm.sse.data, sizeof(bank.lo));
    std::memcpy(bank.hi, state.avx_high, sizeof(bank.hi));
    bank.dirty = x.dirty_vectors;
    return true;
}
#endif

#ifdef PS5_ARM_WORKER_SHADOW
bool FexExecutor::worker_pending() const { return impl->pending; }

bool FexExecutor::worker_bank(uc_engine* uc, arm_native::WorkerBank& bank,
                              arm_native::WorkerShadowStats& stats) const {
    // Read only register storage. Do not use transfer() or materialize(),
    // which would mutate residency, counters and the next dispatch.
    constexpr int gpr[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                        UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                        UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                        UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    int ids[37]{UC_X86_REG_RIP, UC_X86_REG_FS_BASE, UC_X86_REG_EFLAGS,
                UC_X86_REG_MXCSR, UC_X86_REG_FPCW};
    void* values[37]{&bank.rip, &bank.fs, &bank.flags, &bank.mxcsr, &bank.fpcw};
    for (unsigned i = 0; i < 16; ++i) {
        ids[5 + i] = gpr[i];
        values[5 + i] = &bank.gpr[i];
        ids[21 + i] = UC_X86_REG_YMM0 + i;
        values[21 + i] = bank.ymm[i];
    }
    if (uc_reg_read_batch(uc, ids, values, 37) != UC_ERR_OK) return false;
    const auto& x = *impl;
    if (x.pending) {
        // Compare duplicate slots before overlaying the FEX-owned writes.
        const auto& state = x.thread->CurrentFrame->State;
        stats.check_pending(bank, state.gregs[4], x.live_vectors, x.dirty_vectors,
                            state.xmm.sse.data, state.avx_high);
        for (unsigned i = 0; i < 16; ++i) {
            if (i != 4) bank.gpr[i] = state.gregs[i];
            if (!(x.dirty_vectors & (1u << i))) continue;
            std::memcpy(bank.ymm[i], state.xmm.sse.data[i], 16);
            std::memcpy(bank.ymm[i] + 2, state.avx_high[i], 16);
        }
    }
    return true;
}
#endif

bool FexExecutor::enable_lazy_state() {
#if defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_ARM_NATIVE_FIXTURE)
    impl->lazy_state = true;
#else
    const auto* mode = std::getenv("PS5_FEX_LAZY_STATE");
    impl->lazy_state = impl->primary_execution && mode && std::string_view(mode) == "1";
#endif
    return impl->lazy_state;
}

void FexExecutor::materialize(uc_engine* uc) {
    auto& x = *impl;
    if (!x.pending) return;
    FexExit out{0, 0, nullptr, false};
    FexRegs regs{.write = 0xffff, .vwrite = x.dirty_vectors, .banks = x.banks};
#ifdef PS5_ARM_NATIVE_HEADER
    const auto start = x.arm ? x.arm->transitions.start() : 0;
#endif
    if (!x.transfer_regs(uc, regs, &out))
        throw std::runtime_error("fex_guest_spill");
#ifdef PS5_ARM_NATIVE_HEADER
    if (x.arm) x.arm->transitions.finish(regs.vwrite ? Transitions::mixed : Transitions::registers, start);
#endif
    ++x.spills;
    x.pending = false;
    x.dirty_vectors = x.live_vectors = 0;
}

bool FexExecutor::pending_preserved_gprs(PreservedGprs& out) const {
    if (!impl->pending) return false;
    const auto& g = impl->thread->CurrentFrame->State.gregs;
    out = {g[3], g[12], g[13], g[14], g[15]};
    return true;
}

void FexExecutor::overlay(Registers& regs, bool committed_ret) {
    if (!impl->pending) return;
    auto& g = impl->thread->CurrentFrame->State.gregs;
    if (committed_ret) g[4] = regs.rsp;
    regs.rax = g[0];
    regs.rcx = g[1];
    regs.rdx = g[2];
    regs.rbp = g[5];
    regs.rsi = g[6];
    regs.rdi = g[7];
    regs.r8 = g[8];
    regs.r9 = g[9];
    regs.r11 = g[11];
}

bool FexExecutor::write_pending(int reg, uint64_t value) {
    if (!impl->pending || (reg != UC_X86_REG_RAX && reg != UC_X86_REG_R11)) return false;
    impl->thread->CurrentFrame->State.gregs[reg == UC_X86_REG_RAX ? 0 : 11] = value;
    return true;
}

#ifdef PS5_ARM_NATIVE_HEADER
// CheckedEngine has matched the paused resident context. A different
// context, a fallback or a checkpoint materializes its banks first.
bool FexExecutor::read_pending_xmm(int reg, void* value) {
    auto& x = *impl;
    if (!x.primary_execution || !x.pending || (reg != UC_X86_REG_XMM0 && reg != UC_X86_REG_XMM1)) return false;
    const unsigned i = reg == UC_X86_REG_XMM1;
    if (!(x.live_vectors & (1u << i))) {
        if (x.detailed_timing) ++x.xmm_misses;
        return false;
    }
    const auto& lanes = x.thread->CurrentFrame->State.xmm.sse.data[i];
    static_assert(sizeof(lanes) == 16);
    const auto t = x.arm->transitions.start();
    std::memcpy(value, lanes, sizeof(lanes));
    x.arm->transitions.finish(Transitions::vector, t);
    if (x.detailed_timing) ++x.xmm_reads;
    return true;
}

bool FexExecutor::write_pending_xmm(int reg, const void* value) {
    auto& x = *impl;
    // A dirty bit exports both halves. Never publish a stale high half.
    if (!x.primary_execution || !x.pending || reg != UC_X86_REG_XMM0 || !(x.live_vectors & 1)) return false;
    auto& lanes = x.thread->CurrentFrame->State.xmm.sse.data[0];
    static_assert(sizeof(lanes) == 16);
    const auto t = x.arm->transitions.start();
    std::memcpy(lanes, value, sizeof(lanes));
    x.arm->transitions.finish(Transitions::vector, t);
    x.dirty_vectors |= 1;
    if (x.detailed_timing) ++x.xmm_writes;
    return true;
}
#endif

bool FexExecutor::detailed_timing() const { return impl->detailed_timing; }

bool fexcore_primary_available() {
#if defined(__APPLE__) && defined(__aarch64__) && defined(FEXCORE_CHECKED_FRONTEND_V1)
    return true;
#else
    return false;
#endif
}

bool generated_arm_available([[maybe_unused]] bool checked_plan) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_VEX_V1)
#ifndef FEXCORE_CHECKED_METRICS_V1
    if (checked_plan) return false;
#endif
    return fexcore_primary_available();
#else
    return false;
#endif
}

bool FexExecutor::primary_execution() const { return impl->primary_execution; }

bool arm_cold_available() {
#if defined(PS5_HAS_COLD_COMPILER) && !defined(PS5_FEX_REPLAY)
    return fexcore_primary_available();
#else
    return false;
#endif
}

// Called on a paused engine after its resident register bank was spilled.
// Only ordinary checked primary execution has no additional owner to restore.
bool FexExecutor::checkpoint_ready() const {
#if defined(PS5_HAS_COLD_COMPILER) && !defined(PS5_FEX_REPLAY)
    return impl->primary_execution && impl->hooks.guest && !impl->aot &&
           !impl->cold_owner && !impl->inversion && !impl->pending && !impl->jump_recovery;
#else
    return false;
#endif
}

bool FexExecutor::enable_coverage(uint64_t sequence) {
    if (!impl->coverage_after || sequence < *impl->coverage_after) return false;
    // A diagnostic sample must probe even historically unprofitable PCs.
    impl->profit = false;
#ifdef FEXCORE_CHECKED_PRECISE_POLLS_V1
    const auto* precise = std::getenv("PS5_FEX_PRECISE_POLLS");
    if (!precise || std::string_view(precise) != "0") {
        // Reservations are baked into the generated code. At delayed
        // activation discard every old link before compiling precise guards.
        if (impl->used) {
#if defined(PS5_HAS_COLD_COMPILER) && defined(FEXCORE_CHECKED_METRICS_V1)
            if (impl->hooks.rebuilds) impl->hooks.rebuilds->clear();
#endif
            impl->ctx->ClearCodeCache(impl->thread);
        }
        impl->hooks.run.PrecisePolls = true;
    }
#endif
    std::fprintf(stderr, "FEX_COVERAGE after=%llu timing=excluded\n", sequence);
    return true;
}

void FexExecutor::frame(uint64_t sequence) {
#ifdef PS5_HAS_COLD_COMPILER
    if (impl->cold_owner) {
#ifdef FEXCORE_CHECKED_METRICS_V1
        if (impl->hooks.rebuilds) {
            impl->hooks.finish_compiles();
            impl->hooks.rebuilds->report(sequence);
        }
#endif
        impl->cold_owner->report(sequence);
        if (cold::trace_enabled()) {
            std::fprintf(stderr, "ARM_CHECKED_CHARGES %llu %llu\n", sequence, impl->cold_retired);
            impl->cold_owner->checked_snapshot(sequence,ticks_to_ns,impl->detailed_timing);
        }
        if (impl->detailed_timing) {
            std::fprintf(stderr, "ARM_DUE %llu %llu %llu\n",
                         sequence, impl->frame_deadline_reads, impl->frame_deadline_bypasses);
            impl->frame_deadline_reads = impl->frame_deadline_bypasses = 0;
        }
    }
#endif
#ifdef PS5_FEX_BUILD_BLOCK_PROFILE
    static const bool profile_blocks = [] {
        const auto* path = std::getenv("PS5_FEX_BLOCK_MAP");
        return path && *path;
    }();
    if (profile_blocks) {
        static const auto log = os_log_create("org.ps5.fex", OS_LOG_CATEGORY_POINTS_OF_INTEREST);
        os_signpost_event_emit(log, OS_SIGNPOST_ID_EXCLUSIVE, "FEX frame end",
                               "sequence=%{public}llu", static_cast<unsigned long long>(sequence));
    }
#endif
    auto& x = *impl;
#ifdef FEXCORE_CHECKED_HOT_REGIONS_V1
    x.hooks.edges.frame(sequence);
#endif
#ifdef FEXCORE_N0_TRACE
    if (x.hooks.n0) x.hooks.n0->frame(sequence);
#endif
#ifdef PS5_FEX_STATIC_HEADER
    if (x.regions) x.regions->report(sequence, ticks_to_ns(x.regions->ticks));
#endif
#ifdef PS5_ARM_NATIVE_HEADER
    if (x.primary_execution) {
#ifdef PS5_ARM_CALL_AUDIT
        call_audit::boundary(sequence);
#endif
#ifdef FEXCORE_CHECKED_METRICS_V1
        if (x.hooks.collecting) {
            x.hooks.PreCompile(); // Include the last cold block before this frame.
            x.checked_plan.finish_frame(sequence, x.hooks.run.CompileNS);
        }
#endif
        auto& a = *x.arm;
        if (x.detailed_timing) {
#ifdef PS5_ARM_CHECKED_AUDIT
            if (!a.audit) {
                const auto* after = std::getenv("PS5_ARM_AUDIT_AFTER");
                a.audit = after && std::to_string(sequence) == after;
            }
            if (a.audit) std::fprintf(stderr, "ARM_AUDIT F %llu\n", sequence);
#endif
            a.report_fallbacks(sequence);
            std::fprintf(stderr, "ARM_BANKS %llu %llu %llu %llu %llu %llu %llu\n",
                         sequence, x.gpr_imports, x.gpr_exports, x.ymm_imports, x.ymm_exports,
                         x.resumes, x.spills);
            std::fprintf(stderr, "ARM_SCOPED_RET %llu %llu\n", sequence, x.scoped_returns);
            std::fprintf(stderr, "ARM_STUB_RET %llu %llu %llu\n",
                         sequence, x.empty_stub_returns, x.guarded_stub_returns);
            if (a.transitions.enabled) a.transitions.report(sequence, ticks_to_ns);
            std::fprintf(stderr, "ARM_OWNER %llu %llu %llu %llu\n",
                         sequence, x.owner_runs, x.adapter_runs, x.fallback_requests);
            std::fprintf(stderr, "ARM_DUE %llu %llu %llu\n",
                         sequence, x.frame_deadline_reads, x.frame_deadline_bypasses);
            x.frame_deadline_reads = x.frame_deadline_bypasses = 0;
        }
#ifdef PS5_ARM_MEMORY_STATS
        if (a.data_offsets && a.arena_probed) {
            x.memory.arena_activity.report(sequence);
            // Startup dispatch precedes most service allocations.
            if (sequence == 1) x.memory.probe_arena().report();
            std::fprintf(stderr, "ARM_CHECK_NS %llu %llu %llu\n", sequence,
                         a.memory_stats.validation_ns, x.memory.invalidation_ns);
        }
        x.memory.invalidation_ns = 0;
        a.report_memory(sequence);
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
        a.report_windows(sequence);
#endif
        std::fprintf(stderr, "ARM_NATIVE %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
            sequence, a.probes, a.entries, a.charges, a.blocks, a.validations, a.rejected,
            x.fex_retired, ticks_to_ns(a.ticks));
    }
#endif
    if (x.inversion) x.inversion->report(sequence, ticks_to_ns(x.inversion->ticks),
                                         ticks_to_ns(x.inversion->fex_ticks));
    x.report(std::to_string(sequence));
    if (x.profile_refills)
        std::fprintf(stderr, "FEX_LOOKUP %llu %llu %llu\n", sequence, x.lookup_probes, ticks_to_ns(x.lookup_ticks));
#ifdef FEXCORE_CHECKED_METRICS_V1
    if (x.hooks.guest) {
        const auto& run = x.hooks.run;
        std::fprintf(stderr, "FEX_COMPILE %llu %llu %llu %llu %llu\n",
                     sequence, run.CompiledBlocks, run.CompileNS, run.EmittedBytes, x.refills);
    }
#endif
    std::fprintf(stderr, "FEX_FRAME %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu"
#ifdef PS5_FEX_CHECKED_IR
        " %llu %llu %llu %llu"
#endif
        "\n",
        sequence, x.total, x.native, x.calls, x.native_ns, x.fallback, x.elapsed - x.native_ns,
        x.dispatches, x.budgets, x.callbacks, x.used, x.hits, ticks_to_ns(x.cold_ticks), x.rejected, x.short_span,
        clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), x.precompiled_insns,
        ticks_to_ns(x.fex_ticks), x.fallback_ns, x.fallback_calls, x.elapsed, x.fp_insns, x.services, x.jumps,
        x.loads, x.stores, x.branches, x.links, x.refused, x.block_exits, x.chained, x.fused, x.side_exits
#ifdef PS5_FEX_CHECKED_IR
        , x.ir_hits, x.ir_misses, x.ir_continued, x.ir_late_miss
#endif
    );
}
#ifdef PS5_ARM_NATIVE_HEADER
void FexExecutor::record_scoped_return() {
    // The host completed one control transfer. Keep it out of the
    // reference instruction remainder without adding a dispatch.
    ++impl->jumps;
#ifdef PS5_ARM_CHECKED_AUDIT
    if (impl->arm && impl->arm->audit) std::fprintf(stderr, "ARM_AUDIT S scoped\n");
#endif
    ++impl->scoped_returns;
}

arm_native::CallbackProof FexExecutor::callback(arm_native::CallbackTarget target) const {
    return impl->arm ? impl->arm->callback(impl->memory, target) : arm_native::CallbackProof{};
}

bool FexExecutor::arm_direct_memory() const {
    return impl->arm && impl->arm->direct_memory;
}

bool FexExecutor::prepare_arm_session(uint8_t& cancelled, std::chrono::steady_clock::time_point limit) {
    using Clock = std::chrono::steady_clock;
    if (!impl->primary_execution || limit == Clock::time_point::max()) return false;
    uint64_t reads{};
    const auto live = [&] {
        if (std::atomic_ref(cancelled).load()) return false;
        ++reads;
        return Clock::now() < limit;
    };
    // The dispatcher can be active without a matching program. Consume the
    // existing one-shot preparation and check the validated generation.
    const bool matched = live() && prepare(cancelled, limit, &reads) && live() &&
                         impl->arm->admit(impl->memory) && live();
    if (matched) impl->watch.observe(impl->memory);
    if (impl->detailed_timing)
        std::fprintf(stderr, "ARM_PREPARE_DUE reads=%llu matched=%d\n",
                     static_cast<unsigned long long>(reads), int(matched));
    return matched;
}
#endif

bool FexExecutor::prepare(uint8_t& cancelled, std::chrono::steady_clock::time_point limit,
                          uint64_t* startup_reads) {
    auto stop = [&] {
        if (std::atomic_ref(cancelled).load()) return true;
        // Paused, bounded preparation is outside the first guest frame.
        if (!startup_reads) return impl->deadline_expired(limit);
        ++*startup_reads;
        return std::chrono::steady_clock::now() >= limit;
    };
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    auto& x = *impl;
    if (x.hooks.guest && x.checked_plan.pending && !x.coverage_after) {
        uint64_t settings = uint64_t(ConfigLifetime::multiblock) | (x.primary_execution << 1) |
                            (x.banks << 2) | (x.profit << 3);
#ifdef FEXCORE_CHECKED_PRECISE_POLLS_V1
        settings |= x.hooks.run.PrecisePolls << 4;
#endif
#ifdef FEXCORE_CHECKED_PREFIX_POLLS_V1
        settings |= x.hooks.run.PrefixPolls << 5;
#endif
        if (const auto* bounds = std::getenv("PS5_FEX_VECTOR_BOUNDS");
            bounds && std::string_view(bounds) == "1") settings |= uint64_t{1} << 36;
#ifdef FEXCORE_CHECKED_FAST_TLB_V2
        if (x.hooks.run.RAMInline && FEXCore::HLE::FastTLBEnabled()) settings |= uint64_t{1} << 39;
#endif
#ifdef FEXCORE_CHECKED_POLL_SHARE_V1
        if (x.hooks.run.SharePollAddress()) settings |= uint64_t{1} << 40;
#endif
#ifdef PS5_FEX_STATIC_HEADER
        if (x.regions) throw std::invalid_argument("static_plan_unsupported");
#endif
#ifdef PS5_ARM_NATIVE_HEADER
        if (x.primary_execution) {
#ifdef FEXCORE_CHECKED_METRICS_V1
            settings |= uint64_t{1} << 50;
            x.checked_plan.enable_cold();
            x.hooks.collecting = &x.checked_plan;
            x.hooks.frame = x.thread->CurrentFrame;
#else
            throw std::invalid_argument("arm_native_plan_requires_fex_metrics");
#endif
        }
#endif
        if (x.inversion) throw std::invalid_argument("invert_plan_unsupported");
        if (x.byte_sums) settings |= uint64_t{1} << 35;
#ifdef FEXCORE_CHECKED_ENTRYPAIR30_V1
        if (x.hooks.run.ShortEntry) settings |= uint64_t{1} << 37;
        if (x.hooks.run.PairEntry) settings |= uint64_t{1} << 38;
#endif
#ifdef FEXCORE_CHECKED_BLOCK_BUDGET_V1
        if (x.hooks.run.PackedBudget()) settings |= uint64_t{1} << 41;
#endif
#ifdef FEXCORE_CHECKED_REGION_POLL_V1
        if (x.hooks.run.RegionPoll) settings |= uint64_t{1} << 42;
#endif
#ifdef FEXCORE_CHECKED_VALIDATED_RANGE_V1
        if (x.hooks.run.ValidatedRange) settings |= uint64_t{1} << 43;
#endif
#ifdef FEXCORE_CHECKED_LAZY_FLAGS_V1
        if (x.hooks.run.LazyFlags) settings |= uint64_t{1} << 44;
#endif
#ifdef FEXCORE_CHECKED_REGION_REGS_V1
        if (x.hooks.run.RegionRegs) settings |= uint64_t{1} << 45;
#endif
#ifdef FEXCORE_CHECKED_CHEAP_GUARDS_V1
        if (x.hooks.run.CheapGuards) settings |= uint64_t{1} << 46;
#endif
#ifdef FEXCORE_CHECKED_CHEAP_MEMORY_V2
        if (x.hooks.run.CheapMemory) settings |= uint64_t{1} << 49;
#endif
#ifdef FEXCORE_CHECKED_CHEAP_ENTRY_V1
        if (x.hooks.run.CheapEntry) settings |= uint64_t{1} << 48;
#endif
        unsigned bit = 6;
        auto add_option = [&](const char* name) {
            const auto* option = std::getenv(name);
            if (option && std::string_view(option) == "1") settings |= uint64_t{1} << bit;
            ++bit;
        };
        for (const char* name : {"PS5_FEX_FAST_GUARDS", "PS5_FEX_BUDGETREG", "PS5_FEX_RANGE_REUSE",
                                 "PS5_FEX_ALIGN_LOADS", "PS5_FEX_ALIGN_STORES", "PS5_FEX_LARGE_REGIONS",
                                 "PS5_FEX_LINK_REGIONS", "PS5_FEX_JUMPMEM", "PS5_FEX_FP_HELPER",
                                 "PS5_FEX_VECTOR_HINTS", "PS5_FEX_DIRTY_GPRS", "PS5_FEX_ADMIT",
                                 "PS5_FEX_FUSE_TEST", "PS5_FEX_RETAIN_FLAGS", "PS5_FEX_DIRECT_PAGE"})
            add_option(name);
        for (const char* name : goal30_options) add_option(name);
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_METRICS_V1)
        const auto start = now();
        const auto ns = x.hooks.run.CompileNS;
        const auto count = x.hooks.run.CompiledBlocks;
        const auto bytes = x.hooks.run.EmittedBytes;
#endif
        auto compile = [&](uint64_t pc) {
            x.ctx->CompileRIP(x.thread, pc);
            x.used = x.hooks.run.CompiledBlocks; // Include warmed code in invalidation.
        };
        bool prepared = x.checked_plan.prepare(x.memory, settings, stop, compile);
#if defined(PS5_ARM_NATIVE_HEADER) && defined(FEXCORE_CHECKED_METRICS_V1)
        if (x.primary_execution) {
            if (!x.checked_plan.recording) x.hooks.collecting = nullptr;
            // The optional private N0 tail is only a compilation hint. Match
            // the current program first, then decode live immutable memory
            // through the checked frontend. No guest instructions run here.
            const auto hints = !stop() && (startup_reads ? x.arm->admit(x.memory) :
                                           x.arm->validate_generation(x.memory))
                ? x.arm->warm_sites() : std::span<const uint64_t>{};
            // Recheck caller cancellation and timeout after validation even
            // when the program has no hints or the live image did not match.
            prepared = true;
            if (!hints.empty()) {
                size_t submitted = 0;
                const auto before = x.hooks.run.CompiledBlocks;
                if (!stop()) {
                    fenv_t saved;
                    fegetenv(&saved);
                    for (auto pc : hints) {
                        // Recorded starts have priority within the existing startup cap.
                        if (stop() || x.hooks.run.CompiledBlocks - count >= 16384) break;
                        if (pc && pc < (1ULL << 47) && x.memory.text(pc)) {
                            compile(pc);
                            ++submitted;
                        }
                    }
                    fesetenv(&saved);
                }
                std::fprintf(stderr, "ARM_OFFLINE entries=%zu submitted=%zu regions=%llu\n",
                             hints.size(), submitted, x.hooks.run.CompiledBlocks - before);
            }
            std::fprintf(stderr, "ARM_WARM regions=%llu compile_ns=%llu bytes=%llu wall_ns=%llu\n",
                         x.hooks.run.CompiledBlocks - count, x.hooks.run.CompileNS - ns,
                         x.hooks.run.EmittedBytes - bytes, now() - start);
        }
#endif
        return prepared;
    }
#endif
    if (!impl->aot || impl->prepared) return false;
    impl->precompile(stop);
    return true;
}
void FexExecutor::enable_scoped_ss() {
    impl->scoped_ss = true;
#ifdef FEXCORE_CHECKED_SCOPED_SS_V1
    impl->hooks.run.ScopedSS = true;
#endif
}
void FexExecutor::begin() {
#ifdef PS5_ARM_SERVICE_PROBE
    impl->service_charges = 0;
#endif
    impl->before = impl->fallback_calls;
#ifdef PS5_ARM_NATIVE_HEADER
    if (impl->arm) impl->arm->transitions.returning = false;
#endif
    if (impl->detailed_timing) impl->start = now();
}
void FexExecutor::end(uint64_t charged, bool budget) {
    auto& x = *impl;
#ifdef PS5_ARM_SERVICE_PROBE
    // Require this primary ARM predecessor plus INT3 to account for the
    // whole quantum, including any otherwise invisible reference fallback.
    if (budget || x.service_charges != charged || x.fallback_calls != x.before) x.service_charges = 0;
#endif
    if (x.detailed_timing) x.elapsed += now() - x.start;
    ++x.dispatches;
    x.total += charged;
    x.fallback += x.fallback_calls != x.before;
    x.budgets += budget;
}

bool FexExecutor::entry(uint64_t pc) {
    auto& x = *impl;
    ++x.callbacks;
    auto& indexed = x.indexed(pc);
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    if (x.hooks.guest) {
        if (indexed.known && indexed.pc == pc) {
            auto& cooldown = x.profit ? indexed.hook_skip : indexed.skip;
            if (cooldown) {
                --cooldown;
                if (x.profit) ++x.skipped_hook;
                return false;
            }
        }
        const auto* text = pc ? x.memory.text(pc) : nullptr;
        if (!text) return false;
        const auto first = *text;
        if (x.profit && Impl::guest_vex_exit(first)) {
            ++x.skipped_hook;
            return false;
        }
        if (!indexed.known || indexed.pc != pc) {
            indexed = {pc};
            indexed.known = true;
        }
        return first != 0xcc;
    }
#endif
    const bool cached = indexed.known && indexed.pc == pc;
    const auto* code = cached && indexed.text ? indexed.text : x.memory.lookup(pc, 1, 1);
    // Unicorn already has a checked service exit. Avoid paying for an
    // engine switch simply to recognize the same single-byte trap.
    if (!code || *code == 0xcc) return false;
    auto& slot = cached ? indexed : x.lookup(pc);
    if (!slot.block) return false;
    if (x.profit) {
        if (!slot.hook_skip) return true;
        --slot.hook_skip;
        ++x.skipped_hook;
        return false;
    }
    if (!slot.skip) return true;
    --slot.skip;
    return false;
}

void FexExecutor::observe_reentry(uint64_t pc, uint64_t instructions) {
    // Keep the first dispatch of every quantum independent of this hint.
    // Sample the whole native span, including linked blocks. After two
    // short spans, periodically retry in case the path or inputs changed.
    if (impl->profit) return;
    auto& slot = impl->indexed(pc);
    if (!slot.known || slot.pc != pc) return; // evicted during the span
    if (instructions >= 8) slot.short_runs = 0;
    else if (slot.short_runs) slot.skip = 15;
    else ++slot.short_runs;
}

void FexExecutor::select_fallback(Decline why, Policy policy) {
#ifdef PS5_ARM_DISPATCH_STATS
    if (impl->primary_execution && impl->detailed_timing) impl->arm->dispatch.record('U');
#endif
    const auto bucket = why == Decline::profit ? impl->retained_bucket : size_t(why);
    impl->current = &impl->costs[size_t(policy)][bucket];
    if (impl->profile_vex) {
        const auto key = impl->declined_key | (uint32_t(policy) << 20);
        impl->current_vex = why == Decline::unsupported_vex ? &impl->vex_costs[key] :
#ifdef FEXCORE_CHECKED_FRONTEND_V1
            why == Decline::fp_input && impl->hooks.guest ? &impl->opcode_costs[key | Impl::input_guard] :
#endif
            why == Decline::unsupported_0f ? &impl->opcode_costs[key | Impl::map_0f] :
            (why == Decline::unsupported || why == Decline::vex_move) ? &impl->opcode_costs[key] : nullptr;
    }
}

void FexExecutor::charge_invalid() {
    // An invalid instruction can bypass UC_HOOK_CODE and be charged after resume.
    ++impl->current->instructions;
    if (impl->current_vex) ++impl->current_vex->instructions;
}

uint64_t FexExecutor::reference_paths() const { return impl->fallback_calls; }

void FexExecutor::record_fallback(uint64_t instructions, uint64_t ns) {
    auto& c = *impl->current;
    ++c.calls;
    c.instructions += instructions;
    c.ns += ns;
    if (auto* v = impl->current_vex) {
        ++v->calls;
        v->instructions += instructions;
        v->ns += ns;
    }
    impl->fallback_ns += ns;
    ++impl->fallback_calls;
#ifdef PS5_ARM_NATIVE_HEADER
    if (impl->arm && impl->arm->transitions.enabled) {
        auto& profile = impl->arm->transitions;
        profile.add(Transitions::reference, ns);
        if (instructions) profile.resume();
    }
#endif
#ifdef PS5_ARM_DISPATCH_STATS
    if (impl->primary_execution && impl->detailed_timing) ++impl->arm->dispatch.reference;
#endif
}

#ifdef PS5_ARM_NATIVE_HEADER
FexExecutor::Boundary FexExecutor::run_native(uc_engine* uc, Run& r, Controls& handoff) {
#if defined(FEXCORE_CHECKED_FRONTEND_V1) && defined(FEXCORE_CHECKED_VEX_V1)
    auto& x = *impl;
    auto checked = [&] {
#ifdef PS5_ARM_SERVICE_RESUME
        return dispatch(uc, r, handoff);
#else
        return dispatch(uc, r);
#endif
    };
    // A bounded quantum was polled at entry. Its next wide poll is
    // immediately before the last charge when it fits one interval.
    // Leave that charge and larger slices to the adapter.
    const bool bounded = r.deadline != std::chrono::steady_clock::time_point::max();
    if (bounded && (!x.deadline_500x || (r.scalar && !r.scalar->calls.scoped) || r.remaining <= 1 ||
                    r.remaining > Impl::deadline_interval)) return checked();
    if (!x.arm->current(x.memory, x.watch)) return checked();
    auto& cpu = x.thread->CurrentFrame->State;
    const auto start = x.detailed_timing ? now() : 0;
    if (x.detailed_timing) ++x.owner_runs;
#ifdef PS5_ARM_DISPATCH_STATS
    if (x.detailed_timing) x.arm->dispatch.record('O');
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    x.native_service = false;
    x.service_charges = 0;
#endif
    // Only a checked RET can forward controls from a previous service.
    // All other resumptions read the real paused guest, including FS.
    auto& profile = x.arm->transitions;
    Controls controls{};
#ifdef PS5_ARM_SERVICE_RESUME
    const auto previous = std::exchange(handoff, {});
    const bool reuse = previous.pc && x.resume_services && r.primary && x.pending &&
                       x.live_vectors == 0xffff;
    if (!reuse || x.verify_services)
#endif
    {
        constexpr int ids[]{UC_X86_REG_RIP, UC_X86_REG_EFLAGS, UC_X86_REG_MXCSR, UC_X86_REG_FS_BASE};
        void* values[]{&controls.pc, &controls.flags, &controls.mxcsr, &controls.tls};
        const auto t = profile.start();
        if (uc_reg_read_batch(uc, ids, values, 4) != UC_ERR_OK)
            throw std::runtime_error("arm_guest_controls");
        if (profile.enabled) {
            // The dispatcher checks the live opcode before attributing
            // checked work. Do not fetch text early for diagnostics.
            profile.service = r.resumed_service && controls.pc == r.resumed_service;
            profile.finish(Transitions::controls, t);
        }
    }
#ifdef PS5_ARM_SERVICE_RESUME
    if (reuse) {
        if (x.verify_services) {
            if (controls.pc != previous.pc || controls.flags != previous.flags ||
                controls.mxcsr != previous.mxcsr || controls.tls != previous.tls)
                throw std::runtime_error("arm_service_resume_mismatch");
            ++x.verified;
        }
        ++x.resumed;
        ++x.reused_mxcsr;
        controls = previous;
        profile.service = false;
    }
#endif
    r.pc = controls.pc;
    if (controls.flags & 0x40100) {
        r.decline = Decline::single_step;
        return Boundary::fallback;
    }
    // On a context switch spill_resident saves dirty lanes to the
    // per-thread context. A checked step aliases the same GPR/YMM slots.
    FexRegs inputs{.read = 0xffff, .vread = 0xffff, .banks = x.banks};
    if (x.pending) {
        ++x.resumes;
        inputs.read = 0;
        inputs.vread = static_cast<uint16_t>(~x.live_vectors);
    }
    if (inputs.read || inputs.vread) {
        const auto t = profile.start();
        if (!x.transfer_regs(uc, inputs, nullptr))
            throw std::runtime_error("arm_guest_import");
        profile.finish(inputs.read ? Transitions::mixed : Transitions::vector, t);
    }
    fenv_t env;
    fegetenv(&env);
    uint64_t fpcr{};
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    arm_native::Bank bank{cpu.gregs, cpu.xmm.sse.data, cpu.avx_high, controls.pc, r.remaining - bounded,
                          controls.tls, controls.flags, controls.mxcsr,
                          !fpcr && (controls.mxcsr & ~63u) == 0x1f80};
#ifdef PS5_ARM_CHECKED_AUDIT
    if (x.arm->audit) {
#ifdef PS5_ARM_SERVICE_RESUME
        if (reuse) std::fprintf(stderr, "ARM_AUDIT S reused\n");
        else
#endif
        if (r.resumed_service && r.resumed_service == controls.pc)
            std::fprintf(stderr, "ARM_AUDIT S service\n");
    }
#endif
    const auto initial = bank.left;
    const auto before = x.arm->charges;
    struct Bridge {
        Impl& owner;
        uc_engine* uc;
        Run& r;
        uint32_t mxcsr;
        bool used{};
    } bridge{x, uc, r, controls.mxcsr};
    auto step = [](void* opaque, arm_native::Bank& b) {
        auto& [x, uc, r, entry_mxcsr, used] = *static_cast<Bridge*>(opaque);
        used = true;
        if (x.detailed_timing) {
            // Early startup may spend a long time in checked code before a
            // frame report. Log cumulative work at powers of two, without
            // sampling guest addresses or adding another timer.
            const auto requests = ++x.fallback_requests;
            if (requests >= (1ULL << 20) && !(requests & (requests - 1)))
                x.report_progress("PROGRESS");
        }
        auto& run = x.hooks.run;
        run.VectorLive = 0xffff;
        run.VectorDirty = b.dirty;
        run.VectorRequest = 0;
        const auto input = x.arm->transitions.start();
        x.ctx->SetFlagsFromCompactedEFLAGS(x.thread, b.flags);
        x.arm->transitions.finish(Transitions::flags, input);
        r.pc = b.pc;
        r.remaining = b.left;
        Impl::Attempt attempt{b.left, b.pc};
        attempt.fp = {b.mxcsr, b.mxcsr != entry_mxcsr};
        // A refill cannot spend the instruction. Keep the same work
        // limit across every checked retry and return on first progress.
        do {
            const auto live = run.VectorLive;
            const auto retries = attempt.retries;
            if (auto why = x.checked_attempt(uc, r, attempt, 1, false)) {
                r.decline = *why;
                return false;
            }
            if (std::atomic_ref(r.cancelled).load(std::memory_order_relaxed)) break;
            if (r.remaining == b.left && live == run.VectorLive && retries == attempt.retries) {
                // No refill and no retirement. The reference engine
                // observes the original faulting instruction.
                r.decline = Decline::unsupported;
                return false;
            }
        } while (r.remaining == b.left);
        b.pc = r.pc;
        b.left = r.remaining;
        const auto output = x.arm->transitions.start();
        b.flags = x.ctx->ReconstructCompactedEFLAGS(x.thread, false, nullptr, 0);
        x.arm->transitions.finish(Transitions::flags, output);
        b.dirty |= run.VectorDirty;
        b.mxcsr = attempt.fp.mxcsr;
        return true;
    };
    arm_native::ScalarRun* scalar = nullptr;
#ifdef PS5_ARM_SERVICE_RESUME
    if (r.scalar && x.deadline_500x && bank.fp_enabled && x.lazy_state && x.resume_services &&
        !x.verify_services && !x.profit && r.primary && !(bank.flags & 0x30000) &&
        r.scalar->fs == bank.tls)
        scalar = r.scalar;
#endif
    using Exit = arm_native::Exit;
    arm_native::X87Bank x87(uc, arm_native::transfer_x87);
    const auto reason = x.arm->run(bank, x.memory, r.stop, r.service, r.cancelled,
                                   r.gpu_pending, x.scoped_ss, &bridge, step, scalar, &x87);
    fesetenv(&env);
    r.pc = bank.pc;
    r.remaining = bank.left + bounded;
    x.native += x.arm->charges - before;
    if (scalar && bounded) {
        // Attribute checked C3s exactly as record_scoped_return() does.
        x.jumps += scalar->calls.completed;
        x.scoped_returns += scalar->calls.completed;
    }
    // Count every committed helper as a service. Neither a checked RET
    // nor an internal edge is a new physical ARM dispatch.
    if (scalar) x.services += scalar->calls.completed + bool(scalar->calls.pending_ret);
    const auto charged = initial + (scalar ? scalar->closed : 0) - bank.left;
    Boundary result = Boundary::fallback;
    switch (reason) {
    case Exit::stop: result = Boundary::stop; break;
    case Exit::yield: result = Boundary::budget; break;
    case Exit::cancelled: result = Boundary::cancelled; break;
    case Exit::service: ++x.services; result = Boundary::service; break;
    case Exit::fence: r.decline = Decline::memory_gpu; break;
    case Exit::fetch: r.decline = Decline::code_fetch; break;
    case Exit::invalidated: r.decline = Decline::changed_code; break;
    case Exit::unsupported: break;
    }
    if (charged) {
        FexExit out{bank.pc, controls.flags, bank.mxcsr == controls.mxcsr ? nullptr : &bank.mxcsr,
                    true, true, bank.flags};
        FexRegs publish{.write = 0xffff, .vwrite = static_cast<uint16_t>(bank.dirty | x.dirty_vectors),
                        .flags = true, .banks = x.banks};
        if (x.lazy_state && result != Boundary::fallback) {
            x.pending = true;
            x.live_vectors = 0xffff;
            x.dirty_vectors = publish.vwrite;
            publish.write = 1u << 4;
            publish.vwrite = 0;
        } else if (x.pending) {
            x.pending = false;
            x.dirty_vectors = x.live_vectors = 0;
            ++x.spills;
        }
        const auto t = profile.start();
        if (!x.transfer_regs(uc, publish, &out))
            throw std::runtime_error("arm_guest_export");
        profile.finish(publish.vwrite ? Transitions::mixed : Transitions::registers, t);
        if (result == Boundary::service && r.primary && !bridge.used && x.pending &&
            bank.fp_enabled && x.arm->charges != before) {
#ifdef PS5_ARM_SERVICE_PROBE
            x.native_service = true;
            x.service_rip = bank.pc;
            x.service_epoch = x.memory.text_epoch();
            x.service_charges = charged;
#endif
#ifdef PS5_ARM_SERVICE_RESUME
            if (x.resume_services) {
                handoff = {bank.pc, out.published_flags(bank.flags), bank.mxcsr, bank.tls};
                ++x.offered;
            }
#endif
        }
    }
    if (x.detailed_timing) x.native_ns += now() - start;
    if (bounded && result == Boundary::budget) return checked();
    return result;
#else
    throw std::logic_error("arm_native_unavailable");
#endif
}
#endif

FexExecutor::Boundary FexExecutor::dispatch(uc_engine* uc, Run& r) {
#ifdef PS5_ARM_SERVICE_RESUME
    Controls unused;
    return dispatch(uc, r, unused);
}

FexExecutor::Boundary FexExecutor::dispatch(uc_engine* uc, Run& r, Controls& handoff) {
    const auto carried = handoff;
    handoff = {};
#endif
    auto& x = *impl;
#ifdef PS5_ARM_NATIVE_HEADER
    if (x.primary_execution && x.detailed_timing) {
        ++x.adapter_runs;
        x.arm->transitions.service = x.arm->transitions.returning = false;
    }
#endif
#ifdef PS5_ARM_DISPATCH_STATS
    if (x.primary_execution && x.detailed_timing) {
        ++x.arm->dispatch.outer;
        x.arm->dispatch.record('D');
    }
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    x.native_service = false;
    x.service_charges = 0;
#endif
    auto& frame = *x.thread->CurrentFrame;
    auto& s = frame.State;
    uint32_t flags{}, mxcsr{};
    FexRegs live{}, dirty{};
    bool have_mxcsr = false, changed_fp = false;
    constexpr int ids[]{UC_X86_REG_RIP, UC_X86_REG_EFLAGS};
    void* inputs[]{&r.pc, &flags};
#ifdef PS5_ARM_SERVICE_RESUME
    const bool reuse = carried.pc && x.resume_services && x.pending && x.live_vectors == 0xffff &&
                       x.deadline_500x && r.primary && !x.profit;
    if (reuse) {
        if (x.verify_services) {
            constexpr int check[]{UC_X86_REG_RIP, UC_X86_REG_EFLAGS, UC_X86_REG_MXCSR};
            void* values[]{&r.pc, &flags, &mxcsr};
            if (uc_reg_read_batch(uc, check, values, 3) != UC_ERR_OK ||
                r.pc != carried.pc || flags != carried.flags || mxcsr != carried.mxcsr)
                throw std::runtime_error("arm_service_resume_mismatch");
            ++x.verified;
        }
        r.pc = carried.pc;
        flags = carried.flags;
        ++x.resumed;
    } else
#endif
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    if (x.hooks.guest && x.profit && r.primary) {
        // Most measured entries are retained. Decide before reconstructing
        // lazy flags, reading code, starting timers or touching FEX state.
        if (x.retained_primary(uc, r)) return Boundary::fallback;
        if (uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK)
            throw std::runtime_error("fex_guest_flags");
    } else
#endif
    if (uc_reg_read_batch(uc, ids, inputs, 2) != UC_ERR_OK)
        throw std::runtime_error("fex_entry");
    const auto entry_budget = r.remaining;
    if (flags & 0x100) { r.decline = Decline::single_step; return Boundary::fallback; }
#ifdef FEXCORE_CHECKED_FRONTEND_V1
    if (x.hooks.guest) {
#ifdef PS5_ARM_SERVICE_RESUME
        if (x.resume_services && x.deadline_500x)
            return x.continuous<true>(uc, r, flags, &handoff, reuse ? carried.mxcsr : 0);
#endif
        if (x.deadline_500x) [[unlikely]] return x.continuous<true>(uc, r, flags);
        return x.continuous<false>(uc, r, flags);
    }
#endif
    const auto entry_pc = r.pc;
    const auto entry_calls = x.calls;
    const auto entry_fp = x.fp_insns;
    uint64_t wide_moves = 0;
    // A hint may route a whole mixed quantum to the checked reference.
    // Nothing has been charged or imported, so Unicorn checks the first
    // fetch, stop, deadline and cancellation itself from the original RIP.
    if (x.profit && r.primary) {
        auto& hint = x.indexed(entry_pc);
        if (hint.known && hint.pc == entry_pc && hint.primary_skip) {
            --hint.primary_skip;
            ++x.skipped_primary;
            r.decline = Decline::profit;
            return Boundary::fallback;
        }
    }
    const auto start = now();
    fenv_t env;
    fegetenv(&env);
    auto finish = [&](Boundary result) {
        fesetenv(&env);
        // A declined first instruction has left Unicorn untouched. Rewriting
        // even an unchanged RIP would request a translation-loop break.
        FexExit out{r.pc, flags, changed_fp ? &mxcsr : nullptr};
        if (r.remaining != entry_budget && !x.transfer_regs(uc, dirty, &out))
            throw std::runtime_error("fex_export");
        const auto elapsed = now() - start;
        x.native_ns += elapsed;
        // Short budgets, debugger stops, transient memory conditions and
        // FP inputs are not evidence of a persistently expensive region.
        const bool unsupported = r.decline == Decline::unsupported ||
            r.decline == Decline::unsupported_vex || r.decline == Decline::unsupported_0f ||
            r.decline == Decline::unsupported_lock || r.decline == Decline::vex_move;
        if (x.profit && result == Boundary::fallback && unsupported) {
            // Compare the measured span with an estimated checked TCG
            // cost, in ns. Weight wide moves and scalar helpers as likely
            // correction callbacks. Bound the per-call cost from below
            // for short timer samples, and charge an extra reentry crossing
            // when leaving a running translation to probe this span.
            auto& hint = x.indexed(entry_pc);
            if (hint.known && hint.pc == entry_pc) {
                ++x.samples;
                const auto work = 4 * (entry_budget - r.remaining) +
                                  64 * (wide_moves + x.fp_insns - entry_fp);
                const auto cost = std::max(elapsed, 40 * (x.calls - entry_calls)) +
                                  (r.primary ? 0 : 200);
                auto& skip = r.primary ? hint.primary_skip : hint.hook_skip;
                // Revisit even expensive entries as input and path change.
                skip = work > cost ? 0 : 127;
            }
        }
        return result;
    };
    auto decline = [&](Decline why) {
        r.decline = why;
        return finish(Boundary::fallback);
    };
    auto commit = [&](const FexRegs& regs) {
        if (regs.flags) {
            dirty.flags = true;
            dirty.logical = regs.logical;
        }
        live.read |= regs.write;
        live.vread |= regs.vwrite;
        dirty.write |= regs.write;
        dirty.vwrite |= regs.vwrite;
    };
    Impl::Slot* slot{};
    bool have_flags = false;
    for (;;) {
        if (!slot) slot = &x.indexed(r.pc);
        const bool cached = slot->known && slot->pc == r.pc;
        const auto* code = cached && slot->text ? slot->text : x.memory.lookup(r.pc, 1, 1);
        if (!code) return decline(Decline::code_fetch);
        if (r.pc && (r.pc == r.stop || r.pc == r.service)) return finish(Boundary::stop);
        if (!r.remaining) return finish(Boundary::budget);
        if (std::atomic_ref(r.cancelled).load(std::memory_order_relaxed))
            return finish(Boundary::cancelled);
        const uint64_t until_poll = (r.remaining - 1) & 1023;
        // As in continuous(), let the reference charge the expired poll.
        if (!until_poll && x.deadline_expired(r.deadline))
            return decline(Decline::poll);
        if (*code == 0xcc) {
            ++x.services;
            --r.remaining;
            ++r.pc;
            return finish(Boundary::service);
        }
        if (!cached) slot = &x.lookup(r.pc);
        auto* block = slot->block;
        if (!block) {
            ++x.rejected;
            x.declined_key = slot->encoding;
            return decline(slot->decline);
        }
        auto& b = *block;
        if (std::memcmp(code, b.source, b.size)) {
            slot->known = false;
            return decline(Decline::changed_code);
        }
        const bool checkpoint = (r.stop && r.stop - r.pc < b.size) ||
                                (r.service && r.service - r.pc < b.size);
        if (checkpoint || b.count > (until_poll ? until_poll : 1)) {
            ++x.short_span;
            return decline(checkpoint ? Decline::checkpoint :
                           b.count > r.remaining ? Decline::budget : Decline::poll);
        }
#ifdef PS5_FEX_CHECKED_IR
        if (!b.ir.empty() && r.gpu_pending) return decline(Decline::memory_gpu);
#endif
        FexRegs need;
        need.read = b.regs.read & ~live.read;
        need.vread = b.regs.vread & ~live.vread;
        auto* pair = slot->pair;
        if (pair) {
            const auto& tail = *pair->tail;
            const auto pc = pair->pc;
            if (b.count + tail.count > until_poll ||
#ifdef PS5_FEX_CHECKED_IR
                (r.gpu_pending && !tail.ir.empty()) ||
#endif
                (r.stop && r.stop - pc < tail.size) || (r.service && r.service - pc < tail.size) ||
                std::memcmp(pair->tail_text, tail.source, tail.size) ||
                (pair->third && (b.count + tail.count + pair->third->count > until_poll ||
                    (r.stop && r.stop - pair->third_pc < pair->third->size) ||
                    (r.service && r.service - pair->third_pc < pair->third->size) ||
                    std::memcmp(pair->third_text, pair->third->source, pair->third->size)))) {
                pair = nullptr;
            } else {
                need.read |= tail.regs.read & ~(live.read | b.regs.write);
                need.vread |= tail.regs.vread & ~(live.vread | b.regs.vwrite);
                if (pair->third) {
                    const auto& regs = pair->third->regs;
                    need.read |= regs.read & ~(live.read | b.regs.write | tail.regs.write);
                    need.vread |= regs.vread & ~(live.vread | b.regs.vwrite | tail.regs.vwrite);
                }
            }
        }
        if ((need.read || need.vread) && !x.transfer_regs(uc, need, nullptr))
            throw std::runtime_error("fex_import");
        live.read |= need.read;
        live.vread |= need.vread;
        // A compatibility SSE decode may retain YMMH. Only enter a
        // clearing VEX move when both interpretations have the same result.
        for (unsigned bits = b.zero_high; bits; bits &= bits - 1) {
            const auto& high = s.avx_high[std::countr_zero(bits)];
            if (high[0] || high[1]) {
                if (x.profile_vex) x.declined_key = Impl::high_guard | Impl::leading_key(b.source, b.size);
                return decline(Decline::vex_move);
            }
        }
        uint64_t staged_read;
        auto checked_pointer = [&](const FexOperand& op, uint64_t address,
                                   bool ordinary, Decline& failure) -> const uint8_t* {
            const auto* host = ordinary && !op.store
                ? x.memory.ordinary_read(address, op.width)
                : x.memory.lookup(address, op.width, op.store ? (ordinary ? 6 : 2) : 4);
            // Scalar TSO lowering may use LDAR/STLR, which require
            // natural alignment. Packed unaligned moves use SIMD loads/stores.
            if (!host) failure = op.store ? Decline::memory_write : Decline::memory_read;
            else if (r.gpu_pending) failure = Decline::memory_gpu;
            else if ((address & (op.width - 1)) && !(op.unaligned && op.width >= 16)) {
                // Only stage a single leading, unconditional guest read.
                // No speculative successor, later preflight failure, loop
                // replay or scalar correction can repeat the original read.
                if (!op.store && (op.width == 4 || op.width == 8) && op.length &&
                    (op.vex ? op.unaligned : op.opcode == 0x8b) &&
                    !pair && b.nmem == 1 && !b.accesses[0].offset &&
                    !b.fp.length && b.loop.empty() &&
#ifdef PS5_FEX_CHECKED_IR
                    b.ir.empty() &&
#endif
                    x.memory.read_only_data(address, op.width)) {
                    // Preserve acquire ordering without issuing a misaligned
                    // LDAR. The private FEX load sees aligned local storage.
                    if (op.width == 4)
                        asm volatile("ldr %w0, [%1]\n\tdmb ishld"
                                     : "=r"(staged_read) : "r"(host) : "memory");
                    else
                        asm volatile("ldr %0, [%1]\n\tdmb ishld"
                                     : "=r"(staged_read) : "r"(host) : "memory");
                    return reinterpret_cast<const uint8_t*>(&staged_read);
                }
                failure = Decline::memory_alignment;
            } else return host;
            return nullptr;
        };
        uint64_t values[8], saved[8];
        for (unsigned i = 0; i < b.nmem; ++i) {
            auto& a = b.accesses[i];
            const auto address = a.forwarded
                ? FexAddress::forwarded(a.op, b.accesses[i - 1].op, values[i - 1], s.gregs)
                : a.op.address(s.gregs, r.pc + a.offset);
            values[i] = address;
            if (!a.op.lea) {
                const bool capture = !i && b.prefix[0];
                Decline failure{};
                const auto* host = checked_pointer(a.op, address, capture || a.forwarded || b.fp.length, failure);
                if (!host) {
                    if (i && b.prefix[0]) {
                        // Commit just the captured MOV. A fallback at the
                        // original PC would incorrectly reread its source.
                        const auto& first = b.accesses[0];
                        const auto saved_reg = s.gregs[first.scratch];
                        s.gregs[first.scratch] = values[0];
                        x.hooks.base = s.rip = reinterpret_cast<uint64_t>(b.prefix);
                        x.hooks.length = 4;
                        frame.SynchronousFaultData = {};
                        const auto t = mach_absolute_time();
                        x.ctx->ExecuteThread(x.thread);
                        const auto ticks = mach_absolute_time() - t;
                        x.fex_ticks += ticks;
                        s.gregs[first.scratch] = saved_reg;
                        if (frame.SynchronousFaultData.TrapNo != 3 || s.rip != x.hooks.base + x.hooks.length)
                            throw std::runtime_error("fex_prefix_exit");
                        if (b.prefix_entered) ++x.hits;
                        else { b.prefix_entered = true; x.cold_ticks += ticks; }
                        ++x.calls;
                        ++x.native;
                        ++x.loads;
                        dirty.write |= 1u << first.op.reg;
                        --r.remaining;
                        r.pc += first.op.length;
                    }
                    ++x.refused;
                    return decline(failure);
                }
                values[i] = capture ? FexAddress::capture(host, a.op.wide)
                                    : reinterpret_cast<uint64_t>(host);
            }
        }
        // Speculate only on translations, never on data. A declined tail
        // simply runs the original head, preserving its exact branch and
        // effects before any fault or compatibility fallback at the tail.
        if (pair) {
            const auto& tail = *pair->tail;
            for (unsigned bits = tail.zero_high; bits; bits &= bits - 1) {
                const auto& high = s.avx_high[std::countr_zero(bits)];
                if (high[0] || high[1]) { pair = nullptr; break; }
            }
            for (unsigned i = 0; pair && i < tail.nmem; ++i) {
                const auto& a = tail.accesses[i];
                const unsigned j = b.nmem + i;
                const bool from_head = pair->from_head & (1u << i);
                const auto address = from_head
                    ? FexAddress::forwarded(a.op, b.accesses[b.nmem - 1].op, values[b.nmem - 1], s.gregs)
                    : a.forwarded
                    ? FexAddress::forwarded(a.op, tail.accesses[i - 1].op, values[j - 1], s.gregs)
                    : a.op.address(s.gregs, pair->pc + a.offset);
                values[j] = address;
                if (a.op.lea) continue;
                Decline ignored{};
                const auto* host = checked_pointer(a.op, address, from_head || a.forwarded, ignored);
                if (!host) {
                    pair = nullptr;
                    break;
                }
                values[j] = reinterpret_cast<uint64_t>(host);
            }
        }
        uint64_t return_pc{};
        bool taken = false;
        unsigned runs = 1;
        if (!b.emitted && b.terminal && !pair) {
            // A standalone relative JMP has no flags or register effects.
            ++x.jumps;
            taken = true;
        } else if (b.fp.length) {
            if (!have_mxcsr && uc_reg_read(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK)
                throw std::runtime_error("fex_mxcsr");
            have_mxcsr = true;
            if ((mxcsr & ~63u) != 0x1f80) return decline(Decline::fp_mode);
            if (b.fp.packed) {
                const auto* host = reinterpret_cast<const uint8_t*>(values[0]);
                if (!b.fp.packed_memory(s.xmm.sse.data, host, mxcsr)) return decline(Decline::fp_input);
                ++x.packed_ops;
                ++x.loads;
            } else if (b.fp.memory_binary) {
                // A direct m32 source has no temporary XMM register to retire.
                const uint64_t loaded = FexAddress::capture(reinterpret_cast<const uint8_t*>(values[0]), false);
                if (!b.fp.execute(s.xmm.sse.data, mxcsr, &loaded)) return decline(Decline::fp_input);
                ++x.loads;
            } else if (b.fp.legacy_arithmetic) {
                if (x.scoped_ss && b.fp.opcode == 0x5e) return decline(Decline::fp_input);
                const uint32_t word = b.nmem
                    ? FexAddress::capture(reinterpret_cast<const uint8_t*>(values[0]), false)
                    : s.xmm.sse.data[b.fp.rhs][0];
                if (!b.fp.legacy_scalar(s.xmm.sse.data, word)) return decline(Decline::fp_input);
                x.loads += b.nmem;
            } else if (b.fp.opcode == 0x2a) {
                const uint32_t word = b.nmem
                    ? FexAddress::capture(reinterpret_cast<const uint8_t*>(values[0]), false)
                    : s.gregs[b.fp.rhs];
                if (!b.fp.convert_i32(s.xmm.sse.data, word)) return decline(Decline::fp_input);
                x.loads += b.nmem;
            } else if (b.nmem) {
                // A register operation folded with a preceding VMOVSS/SD.
                const auto* host = reinterpret_cast<const uint8_t*>(values[0]);
                const auto loaded = FexAddress::capture(host, b.accesses[0].op.width == 8);
                const bool completed = b.fp.execute(s.xmm.sse.data, mxcsr, &loaded);
                auto& lane = s.xmm.sse.data[b.fp.rhs];
                lane[0] = loaded;
                lane[1] = 0;
                ++x.loads;
                if (!completed) {
                    // Commit the captured move once and resume at arithmetic.
                    dirty.vwrite |= 1u << b.fp.rhs;
                    ++x.fp_insns;
                    --r.remaining;
                    r.pc += b.accesses[0].op.length;
                    return decline(Decline::fp_input);
                }
            } else if (!b.fp.execute(s.xmm.sse.data, mxcsr)) return decline(Decline::fp_input);
            if (!b.fp.legacy_arithmetic) {
                std::memset(s.avx_high[b.fp.dest], 0, 16);
                changed_fp = true;
            }
            x.fp_insns += b.count;
        } else {
            const bool conditional = b.conditional || (pair && pair->tail->conditional);
            if (conditional && !have_flags && !b.regs.flags)
                x.ctx->SetFlagsFromCompactedEFLAGS(x.thread, flags);
#ifdef PS5_FEX_CHECKED_IR
            const bool previous_flags = have_flags;
#endif
            have_flags |= conditional || b.regs.flags;
            const unsigned nmem = b.nmem + (pair ? pair->tail->nmem : 0);
            auto scratch = [&](unsigned i) { return pair ? pair->scratch[i] : b.accesses[i].scratch; };
            for (unsigned i = 0; i < nmem; ++i) {
                saved[i] = s.gregs[scratch(i)];
                s.gregs[scratch(i)] = values[i];
            }
            const uint64_t saved_r14 = s.gregs[14];
            if (b.call) s.gregs[14] = r.pc + b.size;
            const bool chain = !b.loop.empty() && until_poll >= 8 * b.count;
            x.hooks.base = s.rip = reinterpret_cast<uint64_t>(pair ? pair->bytes : chain ? b.loop.data() : b.bytes);
            x.hooks.length = (pair ? pair->emitted : (chain ? 8 : 1) * b.emitted) + 1;
            frame.SynchronousFaultData = {};
            const auto t = mach_absolute_time();
            x.ctx->ExecuteThread(x.thread);
            const auto ticks = mach_absolute_time() - t;
            x.fex_ticks += ticks;
            for (unsigned i = 0; i < nmem; ++i) s.gregs[scratch(i)] = saved[i];
            if (b.ret) return_pc = s.gregs[14];
            if (b.call || b.ret) s.gregs[14] = saved_r14;
            const auto offset = s.rip - x.hooks.base;
            const bool full = offset == x.hooks.length;
            const bool head_exit = b.conditional && offset && offset < x.hooks.length &&
                                   (chain ? offset % b.emitted == 0 : offset == b.emitted);
            const bool tail_exit = pair && pair->tail->conditional && offset == b.emitted + pair->tail->emitted;
#ifdef PS5_FEX_CHECKED_IR
            if (!b.ir.empty() || (pair && !pair->tail->ir.empty())) {
                const bool miss = frame.SynchronousFaultData.TrapNo == 14;
                const Fragment::Marker* fault{};
                bool prior_hit = false;
                auto markers = [&](const Fragment& region, unsigned base, bool onward) {
                    for (const auto& op : region.ir) {
                        if (miss && base + op.offset == offset) {
                            fault = &op;
                            return;
                        }
                        prior_hit = true;
                        ++x.ir_hits;
                        ++(op.move.Store ? x.stores : x.loads);
                        x.ir_continued += onward || op.count + 1 < region.count;
                    }
                };
                const bool in_tail = pair && !head_exit && offset > b.emitted;
                markers(b, 0, in_tail);
                if (in_tail) {
                    ++x.ir_linked;
                    markers(*pair->tail, b.emitted, pair->third && full);
                }
                if (miss) {
                    if (!fault) throw std::runtime_error("fex_ir_unknown_exit");
                    // A tail miss commits the entire head exactly once.
                    // No tail effects exist past the faulting marker.
                    ++x.ir_misses;
                    x.ir_late_miss += prior_hit;
                    ++x.calls;
                    auto& entered = pair ? pair->entered : b.entered;
                    if (entered) ++x.hits;
                    else { entered = true; x.cold_ticks += ticks; }
                    auto accesses = [&](const Fragment& f, unsigned count) {
                        for (unsigned i = 0; i < count; ++i) {
                            const auto& op = f.accesses[i].op;
                            if (!op.lea) ++(op.store ? x.stores : x.loads);
                        }
                    };
                    if (in_tail) {
                        commit(b.regs);
                        accesses(b, b.nmem);
                        const unsigned jump = b.terminal && !b.conditional;
                        x.jumps += jump;
                        x.native += b.count - jump;
                        x.branches += bool(b.terminal);
                        if (x.profit) wide_moves += b.wide_moves;
                        r.remaining -= b.count;
                        r.pc = pair->pc;
                        ++x.block_exits;
                        ++x.fused;
                        ++x.chained;
                        ++x.ir_tail_misses;
                        x.memory_links += pair->tail->nmem != 0;
                        x.fallthrough_links += !b.terminal;
                    }
                    accesses(in_tail ? *pair->tail : b, fault->accesses);
                    commit(fault->prefix);
                    have_flags = previous_flags || (in_tail && b.regs.flags) || fault->prefix.flags;
                    r.remaining -= fault->count;
                    x.native += fault->count;
                    if (x.profit) wide_moves += fault->wide;
                    if (!pair && b.precompiled) x.precompiled_insns += fault->count;
                    r.pc += fault->guest_bytes;
                    ++x.block_exits;
                    ++slot->visits;
                    slot = nullptr;
                    continue;
                }
            }
#endif
            if (frame.SynchronousFaultData.TrapNo != 3 || !(full || head_exit || tail_exit))
                throw std::runtime_error("fex_unexpected_exit");
            taken = pair ? pair->taken != head_exit : b.terminal && full;
            if (chain) {
                runs = taken ? 8 : offset / b.emitted;
                x.chained += runs - 1;
            }
            for (unsigned i = 0; i < b.nmem; ++i) {
                auto& op = b.accesses[i].op;
                if (!op.lea) (op.store ? x.stores : x.loads) += runs;
            }
            const unsigned jump = b.terminal && !b.conditional && !b.call && !b.ret;
            x.jumps += jump;
            x.native += b.count * runs - jump;
            if (x.profit) wide_moves += b.wide_moves * runs;
            ++x.calls;
            auto& entered = pair ? pair->entered : chain ? b.loop_entered : b.entered;
            if (entered) ++x.hits;
            else {
                entered = true;
                x.cold_ticks += ticks;
            }
            if (!pair && b.precompiled) x.precompiled_insns += b.count * runs - jump;
            if (pair && head_exit) ++x.side_exits;
            if (pair && !head_exit) {
                const auto& tail = *pair->tail;
                commit(b.regs);
                commit(tail.regs);
                have_flags |= tail.regs.flags;
                const unsigned tail_jump = tail.terminal && !tail.conditional;
                x.jumps += tail_jump;
                x.native += tail.count - tail_jump;
                if (x.profit) wide_moves += tail.wide_moves;
                r.remaining -= b.count + tail.count;
                r.pc = pair->pc + tail.size;
                if (pair->third && full) {
                    const auto& third = *pair->third;
                    commit(third.regs);
                    have_flags |= third.regs.flags;
                    x.native += third.count;
                    if (x.profit) wide_moves += third.wide_moves;
                    r.remaining -= third.count;
                    r.pc = pair->third_pc + third.size;
                    ++x.block_exits;
                    ++x.chained;
                    ++x.triples;
                } else if (tail.terminal && (pair->third ? !pair->tail_taken : full)) {
                    r.pc += tail.displacement;
                }
                if (pair->third && tail_exit) ++x.side_exits;
                for (unsigned i = 0; i < tail.nmem; ++i) {
                    const auto& op = tail.accesses[i].op;
                    if (!op.lea) ++(op.store ? x.stores : x.loads);
                }
                x.branches += bool(b.terminal) + bool(tail.terminal);
                x.block_exits += 2;
                ++slot->visits;
                x.memory_links += tail.nmem != 0;
                x.fallthrough_links += !b.terminal;
                ++x.fused;
                ++x.chained;
                slot = nullptr;
                continue;
            }
        }
        commit(b.regs);
        r.remaining -= b.count * runs;
        r.pc += b.size;
        if (b.ret) r.pc = return_pc;
        else if (taken) r.pc += b.displacement;
        if (b.terminal) x.branches += runs;
        ++slot->visits;
        x.block_exits += runs;
        auto*& edge = slot->edges[taken];
        if (!edge || !edge->known || edge->pc != r.pc) {
            auto* next = &x.lookup(r.pc);
            if (next != slot && slot->visits == 8) x.link(*slot, *next, taken);
            if (next != slot || next->block == block) edge = next;
            slot = next;
        } else {
            ++x.links;
            if (slot->visits == 8) x.link(*slot, *edge, taken);
            slot = edge;
        }
    }
}
}
