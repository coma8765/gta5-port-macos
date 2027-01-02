#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <cmath>

using namespace archive_graphics;
using namespace ShaderRecompiler;

static auto counted_words(const RdnaProgram& program, auto check) {
    return [&program,check](unsigned word) -> const RdnaInstruction& {
        const auto* i = FindInstructionAtProgramCounter(program,4*word);
        check(i != nullptr);
        return *i;
    };
}

// Only v0 is supplied on entry. Return intermediate results too, so a
// later subtraction cannot conceal the sign of a zero or a NaN operand.
static auto retained_values(const RdnaProgram& program, float input, float scratch, auto check) {
    const auto at = counted_words(program,check);
    const auto join = at(84).branchTarget/4;
    std::array<std::optional<float>,8> v;
    v[0] = input;
    auto read = [&](const RdnaOperand& src) {
        float x;
        switch (src.kind) {
        case RdnaOperandKind::VectorRegister: x = v.at(src.reg).value(); break;
        case RdnaOperandKind::ScalarRegister:
            check(src.reg == at(97).destination.reg);
            x = scratch;
            break;
        case RdnaOperandKind::VccHi: x = std::bit_cast<float>(at(88).source0.value); break;
        case RdnaOperandKind::LiteralConstant: x = std::bit_cast<float>(src.value); break;
        case RdnaOperandKind::IntegerInlineConstant: check(!src.value); x = 0; break;
        default: throw std::runtime_error("unexpected retained operand");
        }
        if (src.absolute) x = std::abs(x);
        return src.negate ? -x : x;
    };
    for (unsigned pc = 99; pc < join;) {
        const auto& op = at(pc);
        const float x = read(op.source0), y = read(op.source1);
        auto& dst = v.at(op.destination.reg);
        switch (op.op) {
        case RdnaOpcode::VAddF32: dst = x+y; break;
        case RdnaOpcode::VSubF32: dst = x-y; break;
        case RdnaOpcode::VMaxF32: dst = std::fmax(x,y); break;
        case RdnaOpcode::VMulF32: dst = x*y; break;
        case RdnaOpcode::VMadmkF32: {
            check(op.opcodeId == 0x20);
            volatile float product = x*y; // round before adding, even with host contraction
            dst = product + read(op.source2);
            break;
        }
        default: throw std::runtime_error("unexpected retained arithmetic");
        }
        pc += op.wordCount;
    }
    return v;
}

// Execute the generated control's mask and lane effects as a wave, then
// independently project each fragment through the three emitted exits.
// Vary the two comparison ballots independently of the input coverage.
static void check_counted_waves(const RdnaProgram& program, unsigned word, auto check, auto reference) {
    const auto at = counted_words(program,check);
    const auto bound = at(32).source1.value;
    const auto lane = at(75).source1.value;
    check(lane < 64 && at(29).source1.value == lane && at(68).source1.value == lane);
    const auto join = at(84).branchTarget/4;
    check(at(97).destination.reg == at(join-1).source0.reg);
    constexpr float payload[]{7.0f,-8.0f,0.5f,0.0f};
    constexpr uint64_t all = ~uint64_t{};
    constexpr uint64_t masks[]{0,1,2,1ull<<63,0x5555555555555555ull,0xfedcba9876543210ull,all};
    bool inactive_write = false, helper_only = false, empty_bypass = false, empty_fallthrough = false;
    bool full = false, mixed = false, empty = false, helpers = false, inactive_read = false, early = false;
    for (auto coverage : masks) for (auto first : masks) for (auto second : masks) {
        uint64_t quad = 0;
        for (unsigned q = 0; q < 64; q += 4)
            if (coverage & (15ull<<q)) quad |= 15ull<<q;
        auto exec = quad, saved = quad;
        std::array<unsigned,64> spill{}, marker{}, updates{};
        spill[at(6).source1.value] = coverage >> 32;
        spill[at(9).source1.value] = coverage;
        spill[at(11).source1.value] = quad >> 32;
        spill[at(13).source1.value] = quad;
        spill[lane] = at(15).source0.value;
        for (unsigned n : {17u,19u,21u,23u})
            spill[at(n).source1.value] = std::bit_cast<unsigned>(payload[at(n).source0.reg-32]);
        while (exec) {
            const auto n = spill[at(29).source1.value];
            check(n <= bound);
            const auto vote = (n < bound ? exec : 0) | ~exec;
            exec &= vote;
            saved &= vote;
            if (!vote) { empty_bypass = true; break; }
            empty_fallthrough |= !exec;
            const auto gt = std::rotl(first,int(n)) & exec;
            for (unsigned r = 0; r < 64; ++r) if (exec & (1ull<<r))
                marker[r] = (gt & (1ull<<r)) ? at(63).source1.value : at(63).source0.value;
            exec &= ~gt;
            if (!exec) break; // nested EXECZ skips the scalar update
            inactive_write |= !(exec & (1ull<<lane));
            helper_only |= !(coverage & exec);
            spill[lane] = spill[at(68).source1.value] + at(73).source1.value;
            const auto lt = std::rotr(second,int(n)) & exec;
            for (unsigned r = 0; r < 64; ++r) if (exec & (1ull<<r)) ++updates[r];
            exec &= ~lt;
            saved &= ~lt;
            for (unsigned r = 0; r < 64; ++r) if (exec & (1ull<<r)) marker[r] = at(80).source0.value;
        }
        // Execute the local restore and CMPX as a wave. A single surviving
        // helper is sufficient to run the scalar read, regardless of the
        // activity of the lane holding its payload.
        exec = saved;
        for (unsigned r = 0; r < 64; ++r)
            if (marker[r] != at(83).source0.value) exec &= ~(1ull<<r);
        const auto source = at(97).source1.value;
        std::optional<float> scratch;
        if (exec) {
            scratch = std::bit_cast<float>(spill[source]);
            inactive_read |= !(exec & (1ull<<source));
            helpers |= !(exec & coverage);
            full |= exec == all;
            mixed |= exec != quad;
        } else empty |= quad != 0;
        unsigned last = 0;
        for (unsigned r = 0; r < 64; ++r) {
            const auto bit = 1ull<<r;
            if (!(quad & bit)) continue;
            unsigned increments = 0, tag = 0;
            bool kept = false;
            for (unsigned trip = 0; trip < bound; ++trip) {
                if (first & (1ull<<((r-trip)&63))) { tag = 9; kept = true; break; }
                ++increments;
                if (second & (1ull<<((r+trip)&63))) { tag = 3; break; }
            }
            check(updates[r] == increments && marker[r] == tag);
            check(bool(saved & bit) == kept && kept == (tag == at(83).source0.value));
            early |= kept && increments < spill[lane];
            // Give the retained suffix a range of exactly representable
            // inputs independent of the bypass and of both ballots.
            const float before = float(r + increments);
            const float input = (int((r+increments)%17)-8) / 8.0f;
            const float after = (exec & bit) ?
                retained_values(program,input,scratch.value(),check)[0].value() : before;
            check(after == (kept ? reference(input,payload[word]) : before));
            last = std::max(last,increments);
        }
        check(spill[lane] == last);
        // Both pairs reload even on the empty branch. Recover their words
        // from the actual spill lanes, including the two high halves.
        auto restore = [&](unsigned low) {
            check(at(low).destination.reg == at(low+4).source0.reg &&
                  at(low+2).destination.reg == at(low).destination.reg+1);
            return spill[at(low).source1.value] |
                   (uint64_t(spill[at(low+2).source1.value]) << 32);
        };
        check(restore(join) == quad && restore(join+5) == coverage);
    }
    check(inactive_write && helper_only && empty_bypass && empty_fallthrough);
    check(full && mixed && empty && helpers && inactive_read && early);
}

int main() {
    using Code = std::vector<uint32_t>;
    constexpr uint64_t entry = 0x1000;
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},
        {0x2c08,entry>>8},{0x2c09,0}};
    auto get = [&](unsigned n) -> std::optional<uint32_t> {
        if (regs.contains(n)) return regs.at(n);
        return {};
    };
    auto check = [](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw std::runtime_error("WQM spill control failed at line " + std::to_string(at.line()));
    };
    // Preserve s4:5 across WQM. Store high then low into v8 lanes 1,0.
    // Reload low then high to s2:3 and restore expanded then original EXEC.
    const Code good{
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0x7e000280,
        0xd7600002,0x10108,0xd7600003,0x10308,
        0xbf800000,0xbefe0402,0xbefe0404,0xf800180f,0,0xbf810000};
    struct Control {
        bool stale{}, missing{};
        unsigned stop = ~0u; // first rejected word, when specified
    };
    auto translate = [&](Code code, unsigned width, Control control = {}) {
        regs[0xa1b6] = width == 32 ? 0x8000 : 0;
        RdnaProgram program;
        try { program = RdnaInstructionDecoder{}.Decode(code); }
        catch (const std::invalid_argument&) {
            if (control.stop != ~0u) throw;
            return std::string{}; // unsupported modifiers
        }
        const ps5::gpu::Snapshot allocation[]{{entry,
            {reinterpret_cast<const uint8_t*>(code.data()),code.size()*sizeof(uint32_t)}}};
        auto request = draw_pixel_request(get,{});
        if (!width) regs.erase(0xa1b6);
        request.resources(get,allocation);
        request.base = entry;
        if (control.stale) code[3] ^= 512;
        if (control.missing) request.memory = {};
        check(pixel_lane_width(request,program) == (control.stale || control.missing ? 0 : width));
        try { return pixel_msl(program,request).source; }
        catch (const std::runtime_error& e) {
            if (control.stop != ~0u) {
                const auto where = "at byte " + std::to_string(4*control.stop);
                const std::string_view message = e.what();
                if (!message.ends_with(where) && !message.contains(where + " "))
                    throw std::runtime_error("expected " + where + ", got " + e.what());
            }
            return std::string{};
        }
    };
    const auto source = translate(good,64);
    check(!source.empty());
    check(translate(good,64,{.stale=true}).empty());
    for (unsigned width : {0u,32u,64u}) {
        // Removing a redundant snapshot must produce the same shader,
        // including when there is no proof of the hardware width.
        auto control = good;
        std::fill(control.begin()+2,control.begin()+6,0xbf800000);
        std::fill(control.begin()+7,control.begin()+13,0xbf800000);
        check(translate(control,width) == source);
        check(translate(good,width).empty() == (width != 64));
        auto reject = [&](size_t index, uint32_t word,
                          std::source_location at = std::source_location::current()) {
            auto code = good;
            code[index] = word;
            check(translate(code,width).empty(),at);
        };
        reject(3,0x1027e); // low first
        reject(5,0x1007f); // duplicate high
        reject(5,0x1027e); // same lane
        reject(4,0xd7610009);
        reject(2,0xd7610108); // ABS
        reject(5,0x2001007e); // NEG
        reject(6,0x7e100280); // overwrite v8
        reject(6,0xbf820000); // branch
        reject(8,0x10308); // high first
        reject(10,0x10508); // unrelated lane
        reject(10,0x10309); // unrelated VGPR
        reject(9,0xd7600005); // unrelated SGPR
        reject(9,0xd7600103); // modified reload
        reject(11,0xbe820380); // low clobber
        reject(11,0xbe830380); // high clobber
        reject(11,0xbe850380); // outer high clobber
        reject(11,0x7e000203); // opaque high as scalar
        reject(12,0xbefe0404); // outer first
        reject(13,0xbf800000); // missing outer restore
        auto code = good;
        code.erase(code.begin()+4,code.begin()+6); // missing low store
        check(translate(code,width).empty());
        code = good;
        code.erase(code.begin()+9,code.begin()+11);
        check(translate(code,width).empty());
        code = good;
        code.insert(code.begin()+7,{0xd7610008,0x10280});
        check(translate(code,width).empty());
    }
    auto wide = good;
    wide[3] += 32 << 9;
    wide[10] += 32 << 9;
    check(translate(wide,64) == source);
    auto nested = good;
    nested.insert(nested.begin()+2,0xbe86047e);
    nested.insert(nested.begin()+8,0xbefe0406);
    check(!translate(nested,64).empty());
    nested.insert(nested.begin()+7,0xbf880001); // nonempty EXECZ to local restore
    check(!translate(nested,64).empty());
    nested[7] = 0xbf880002; // bypass the restore
    check(translate(nested,64).empty());

    // Both snapshots occupy v8. Evict the outer s4:5 with a complete
    // scalar load, then reconstruct it in s6:7 after the expanded restore.
    Code both{
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x10405,0xd7610008,0x10604,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0xf4280100,0xfa000000,0xbf8cc07f,0x7e000280,
        0xd7600002,0x10108,0xd7600003,0x10308,0xbefe0402,
        0xd7600007,0x10508,0xd7600006,0x10708,0xbefe0406,
        0xf800180f,0,0xbf810000};
    check(!translate(both,64).empty());
    both[7] = 0x1047f; // collision with outer high
    check(translate(both,64).empty());
    both[7] = 0x1027f;
    both[17] = 0x10508; // outer high cannot complete expanded pair
    check(translate(both,64).empty());

    // Spill the original s4:5 around a local copy in s10:11. A separate
    // scalar lane can now replace s4. Restore the local copy, reload WQM
    // into s4:5, then recover the original mask in s6:7.
    const Code reuse{
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x10405,0xbe8a047e,0xd7610008,0x10604,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0xd7610008,0x10887,0xbf880003,
        0xd7600004,0x10908,0x7e000204,0xbefe040a,
        0xd7600004,0x10108,0xd7600005,0x10308,0xbf800000,0xbefe0404,
        0xd7600006,0x10708,0xd7600007,0x10508,0xbf800000,0xbefe0406,
        0xf800180f,0,0xbf810000};
    // An independent straight-line export of the same literal at the
    // same PC needs neither width evidence nor any mask operations.
    Code literal(16,0xbf800000);
    literal.insert(literal.end(),{0x7e000287,0xf800180f,0,0xbf810000});
    const auto expected = translate(literal,0);
    check(!expected.empty());
    check(translate(reuse,64) == expected);
    check(translate(reuse,32).empty());
    check(translate(reuse,0).empty());
    check(translate(reuse,64,{.stale=true}).empty());
    auto reject_reuse = [&](size_t index, uint32_t word,
                            std::source_location at = std::source_location::current()) {
        auto code = reuse;
        code.at(index) = word;
        check(translate(code,64).empty(),at);
    };
    reject_reuse(3,0x10407);  // unrelated high word
    reject_reuse(6,0x10605);  // missing original low
    reject_reuse(6,0x10404);  // original high lane clobbered
    reject_reuse(10,0x1007f); // missing expanded low
    reject_reuse(12,0x10687); // scalar overwrites original low
    reject_reuse(12,0x10287); // scalar overwrites expanded high
    reject_reuse(13,0xbf880004); // EXECZ skips local restore
    reject_reuse(13,0xbe8c2480); // masked control
    reject_reuse(14,0xd7600005); // high SGPR first
    reject_reuse(15,0x10b08); // undefined scalar lane
    reject_reuse(15,0x10708); // original low as scalar
    reject_reuse(16,0x7e000205); // stale high SGPR as scalar
    reject_reuse(16,0x7e100204); // whole VGPR clobber
    reject_reuse(19,0x10708); // original before expanded
    reject_reuse(21,0x10508); // mixed pair
    reject_reuse(22,0xbe840380);
    reject_reuse(22,0xbe850380);
    reject_reuse(23,0xbf800000); // missing expanded restore
    reject_reuse(25,0x10508); // original high first
    reject_reuse(26,0xd7600009); // noncontiguous destination
    reject_reuse(27,0x10308); // stale expanded high
    reject_reuse(28,0xbe860380);
    reject_reuse(28,0xbe870380);
    reject_reuse(29,0xbefe0404); // expanded pair reused as original
    reject_reuse(29,0xbf800000); // missing original restore

    // Removing a complete spill or either half cannot free s4. Preserve
    // the PC of the local branch and its restore in every variant.
    for (auto [start,count] : {std::pair{2,5},{7,4},{5,2},{9,2},{20,2},{26,2}}) {
        auto code = reuse;
        std::fill_n(code.begin()+start,count,0xbf800000);
        check(translate(code,64).empty());
    }
    // A pending write to either word must drain before the pair reload.
    for (unsigned reg : {4u,5u,6u,7u}) {
        auto code = reuse;
        const auto first = reg < 6 ? 18 : 24;
        code.insert(code.begin()+first,{0xf4200000u | (reg<<6),0xfa000000});
        code.insert(code.begin()+first+6,0xbf8cc07f);
        check(translate(code,64).empty());
        std::rotate(code.begin()+first+2,code.begin()+first+6,code.begin()+first+7);
        check(!translate(code,64).empty());
    }

    // Save original EXEC in lanes 33:32 and expanded EXEC in 1:0.
    // Reload 7 into s4, compare, then reuse s4:5 for VCC | ~EXEC.
    // Clobber VCC before consuming the result after all three restores.
    constexpr uint32_t nop = 0xbf800000, select = 0x85ea807e, orn = 0x8b847e6a;
    const Code masked{
        0xbe84047e,0xbefe0a7e,nop,
        0xd7610008,0x14205,0xbe8a047e,0xd7610008,0x14004,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0xd7610008,0x10887,0xbf880008,
        0xd7600004,0x10908,0xbf048804,nop,select,nop,orn,0xbeea0380,
        0xbefe040a,
        0xd7600002,0x10108,0xd7600003,0x10308,0xbefe0402,
        0xd7600006,0x14108,0xd7600007,0x14308,0xbefe0406,
        0xd5010000,0x100000 | (129<<9) | 128,0xf800180f,0,0xbf810000};
    auto transfer = [](Code code) {
        code[22] = 0xbeea0404; // VCC = s4:5, immediately after OR-NOT
        code[35] = (106u<<18) | (129<<9) | 128; // select on VCC after both reloads
        return code;
    };
    auto intersect = [](Code code) {
        code[14]++; // EXECZ still targets the local restore
        code.insert(code.begin()+23,0x878a040a); // s10:11 &= s4:5
        code[36] = (10u<<18) | (129<<9) | 128; // select on the intersection
        return code;
    };
    // Narrow EXEC with the same pair. Use v0's pre-branch value on
    // inactive lanes and subtract from 4.0 on surviving lanes.
    constexpr uint32_t narrow = 0x87fe047e, initial = 0x7e0002f2;
    constexpr uint32_t subtract = 0x080000ff, four = 0x40800000;
    auto guarded = [&](Code code) {
        code[14] += 4;
        code[18] = initial;
        code[35] = code[36] = nop; // export the merged value
        code.insert(code.begin()+24,{narrow,0xbf860002,subtract,four});
        return code;
    };
    // Two different low-word literals, one fixed-lane reload into s4,
    // and overlapping VGPR definitions. Only v0 is live on the bypass.
    constexpr uint32_t low = 0xbeea03ff, half = 0x3f000000, two = 0x40000000;
    const Code scratch{
        low,half,0xd7600004,0x10908,             // 28: VCC_LO, s4 = v8[4]
        0x10020100,0xd5410001,257u | (256u<<9) | (256u<<18),
        0x7e026701,0x060202ff,four,              // 35: root and add
        0x060002f9,0x2686066a,                  // 38: v0 = half + abs(v1)
        low,two,0x20000300,0x1e0000ff,four,
        0x060200f9,0x3686066a,                  // 45: v1 = two - abs(v0)
        0x20020280,0x40000101,half,0x08000300,0x1e000300};
    // Read each definition repeatedly. Alternate in-place arithmetic
    // with a temporary defined only on the fallthrough.
    constexpr uint32_t add_abs = 0x2686066a, sub_abs = 0x3686066a;
    const Code repeated{
        low,half,0xd7600004,0x10908,
        0x060000f9,add_abs,                     // 32: v0 = half + abs(v0)
        0x060200f9,sub_abs,                     // 34: v1 = half - abs(v0)
        low,two,
        0x060002f9,sub_abs,                     // 38: v0 = two - abs(v1)
        0x060000f9,add_abs};                    // 40: v0 = two + abs(v0)
    auto extend = [](Code arm, const Code& body) {
        arm[14] += body.size();
        arm[25] += body.size();
        arm.insert(arm.begin()+28,body.begin(),body.end());
        return arm;
    };
    // Read the first and last words of a retired s32:47 load. The
    // reverse subtraction overwrites its vector input before the MAC.
    const Code load{0xf4300800,0xfa000000,0xbf8cc07f};
    const Code accumulate{
        low,half,0xd7600004,0x10908,
        0x060200f9,add_abs,             // v1 = half + abs(v0)
        0x08080220,0x0a08082f,         // v4 = s32 - v1, then v4 -= s47
        0x3e000901,low,two,            // v0 += v1 * v4, replace VCC_LO
        0x060000f9,sub_abs};           // v0 = two - abs(v0)
    auto with_load = [&](Code code) {
        code.insert(code.begin(),load.begin(),load.end());
        return code;
    };
    // Leave the x16 read outstanding across VCCZ. Wait inside the arm
    // before the first payload use and again after both restores.
    constexpr uint32_t drain = 0xbf8cc07f;
    auto conditional_wait = [&](Code branch) {
        auto body = accumulate;
        body.insert(body.begin()+6,drain);
        auto code = with_load(extend(branch,body));
        code[2] = nop;
        code[56] = drain;
        return code;
    };
    // Spill a retired x4 from s32:35, then reuse those SGPRs for a
    // pending x16. The first lane read precedes the guarded wait. Each
    // subsequent read replaces s4 after its previous subtraction.
    constexpr unsigned lanes[]{5,31,35,63};
    auto lane_chain = [&](Code branch) {
        auto read = [&](unsigned n) { return 0x10108u | (lanes[n]<<9); };
        branch[26] |= 1u<<17; // v1 is local to the arm, v0 reaches it from before VCCZ
        branch[39] = drain;
        branch[40] = 0x08000020; // s32 - joined v0
        auto code = extend(branch,{
            low,half,0xd7600004,read(0),0x060202f9,add_abs,drain,
            0x08060220,0x08000004,              // v3 = s32 - v1, v0 = s4 - v0
            0xd7600004,read(1),0x08020204,      // v1 = s4 - v1
            0xd7600004,read(2),0x08060604,      // v3 = s4 - v3
            0xd7600004,read(3),0x0a000004,      // v0 = v0 - s4
            0x3e000701});                       // v0 += v1 * v3
        code.insert(code.begin()+14,{load[0],load[1],nop});
        for (unsigned n = 0; n < 4; ++n)
            code.insert(code.begin()+14+2*n,{0xd7610008,0x10000u | (lanes[n]<<9) | (32+n)});
        code.insert(code.begin(),{0xf4280800,0xfa000040,drain});
        return code;
    };
    // After the final MAC, select 3 on false and 9 on true. Narrow
    // EXEC to the 3s, accumulate, increment another fixed-lane word
    // and replace the VCC literal with a second ordered comparison.
    auto comparison = [&](Code code, uint32_t threshold) {
        const Code tail{
            0x7c0800ff,threshold,               // 61: threshold > v0
            0x020312f9,0x86860683,             // 63: v1 = VCC ? 9 : 3
            0x7da40283,0xbf880008,             // 65: EXEC &= 3 == v1
            0x06000700,0xd7600004,0x14708,     // 67: v0 += v3, s4 = v8[35]
            0x3e000700,low,two,                // 70: v0 += v0 * v3
            0x81048104,0x7c02006a};            // 73: s4++, VCC = 2.0 < v0
        code[28] += tail.size();
        code[39] += tail.size();
        code[49] = 0x08060620; // s32 - position.y gives independent per-lane comparison inputs
        code.insert(code.begin()+61,tail.begin(),tail.end());
        return code;
    };
    regs[0xa1b3] = regs[0xa1b4] = 0x302; // position.x in v2
    auto predicate = [&](bool varying, unsigned limit) {
        auto code = masked;
        code[17] = 0xbf048004 | (limit<<8);
        if (varying) {
            code[2] = 0x7d8a0480; // 0 != position.x under expanded EXEC
            code[19] = 0x85ea806a; // VCC = SCC ? VCC : 0
        }
        return code;
    };
    for (bool varying : {false,true}) for (unsigned limit : {7u,8u}) {
        auto code = predicate(varying,limit);
        // On every represented lane the expected bit is the scalar test
        // gated by the optional position test. Select directly into s4:5
        // without any spills, EXEC changes, OR-NOT or width evidence.
        Code direct(34,nop);
        direct[2] = code[2];
        direct[17] = 0xbf048087 | (limit<<8);
        direct[19] = varying ? 0x8584806a : 0x8584807e;
        direct.insert(direct.end(),code.begin()+34,code.end());
        const auto reference = translate(direct,0);
        check(!reference.empty() && translate(code,64) == reference);
        check(translate(transfer(code),64) == reference);
        // Independently intersect the direct select with entry EXEC.
        // No saved copy, OR-NOT, VCC transfer or filtered restore.
        direct.insert(direct.begin()+23,0x878a047e);
        direct[36] = (10u<<18) | (129<<9) | 128;
        const auto active = translate(direct,0);
        check(!active.empty() && translate(intersect(transfer(code)),64) == active);

        // Independent straight-line SAVEEXEC on the direct predicate.
        // No lane storage, whole-quad mode, EXECZ or VCCZ. The generated
        // lane result must agree for both scalar outcomes and mixed masks.
        direct[18] = initial;
        direct[24] = 0xbe8c240a; // save EXEC in s12:13 and apply s10:11
        direct[26] = subtract;
        direct[27] = four;
        direct[28] = 0xbefe040c;
        direct[35] = direct[36] = nop;
        const auto merged = translate(direct,0);
        check(merged.contains("join112_0 = p92 ? r104 : r72;"));
        auto branch = guarded(intersect(transfer(code)));
        check(translate(branch,64) == merged);
        // Give the independent SAVEEXEC control two unconditional scalar
        // constants. The arithmetic needs no VCC writes, reload or branch.
        auto reference_code = direct;
        reference_code[3] = 0xbe8e03ff;
        reference_code[4] = half;
        reference_code[5] = 0xbe8f03ff;
        reference_code[6] = two;
        // Under independent SAVEEXEC, make the accumulator an explicit
        // third MAD source. The extra word and NOP replace the second
        // literal write, keeping every emitted definition at the same PC.
        for (unsigned x : {0u,1u,4u}) for (unsigned y : {0u,1u,4u}) {
            auto body = accumulate;
            body[8] = 0x3e000100u | x | (y<<9);
            Code straight{nop,nop,nop,nop,0x060200f9,0x2686060e,
                          0x08080220,0x0a08082f,0xd5410000,
                          (256u+x) | ((256u+y)<<9) | (256u<<18),nop,
                          0x060000f9,0x3686060f};
            auto independent = reference_code;
            independent.insert(independent.begin()+28,straight.begin(),straight.end());
            const auto result = translate(with_load(independent),0);
            check(result.contains("as_type<float>(b0[0]) - as_type<float>(r140)"));
            check(result.contains("as_type<float>(r148) - as_type<float>(b0[15])"));
            check(result.contains(" + as_type<float>(r116)"));
            check(result.contains("as_type<float>(1073741824u) + -abs(as_type<float>(r156))"));
            check(result.contains("join176_0 = p104 ? r168 : r84;"));
            check(translate(with_load(extend(branch,body)),64) == result);
        }
        // The reference retires the read unconditionally before SAVEEXEC.
        // Compare every word, including a consumer after reconvergence.
        // The two paths must produce the same lane select even when an
        // empty EXEC falls through because VCC has inactive bits set.
        for (unsigned n = 0; n < 16; ++n) {
            const auto sub = 0x08080220u+n, reverse = 0x0a08082fu-n;
            auto waited = conditional_wait(branch);
            waited[38] = sub;
            waited[39] = reverse;
            waited[57] = 0x08000020u+n;
            Code straight{nop,nop,nop,nop,0x060200f9,0x2686060e,nop,
                          sub,reverse,0xd5410000,257u | (260u<<9) | (256u<<18),
                          nop,0x060000f9,0x3686060f};
            auto independent = reference_code;
            independent.insert(independent.begin()+37,4,nop); // align the post-restore consumer
            independent.insert(independent.begin()+28,straight.begin(),straight.end());
            independent = with_load(independent);
            independent.at(57) = waited.at(57);
            const auto result = translate(independent,0);
            check(result.contains("join180_0 = p104 ? r172 : r84;"));
            check(result.contains("b0[" + std::to_string(n) + "]) - as_type<float>(join180_0)"));
            check(translate(waited,64) == result);
        }
        // Keep the x4 in s16:19 and retire both loads unconditionally.
        // SAVEEXEC supplies the lane predicate without spills or wave
        // branches. Compare both operand orders and the post-join read.
        {
            auto independent = reference_code;
            independent[26] |= 1u<<17;
            independent.insert(independent.begin()+37,4,nop);
            independent[40] = 0x08000020;
            independent.insert(independent.begin()+28,{
                nop,nop,nop,nop,0x060202f9,0x2686060e,nop,
                0x08060220,0x08000010,nop,nop,0x08020211,nop,nop,0x08060612,
                nop,nop,0x0a000013,0x3e000701});
            independent.insert(independent.begin()+14,8,nop);
            independent.insert(independent.begin()+22,load.begin(),load.end());
            independent.insert(independent.begin(),{0xf4280400,0xfa000040,drain});
            const auto result = translate(independent,0);
            check(result.contains("as_type<float>(b0[16]) - as_type<float>(r128)"));
            check(result.contains("as_type<float>(b0[17]) - as_type<float>(r184)"));
            check(result.contains("as_type<float>(b0[18]) - as_type<float>(r196)"));
            check(result.contains("as_type<float>(r200) - as_type<float>(b0[19])"));
            check(result.contains("join244_0 = p148 ? r240 : r128;"));
            check(result.contains("as_type<float>(b0[0]) - as_type<float>(join244_0)"));
            check(translate(lane_chain(branch),64) == result);

            // The reference uses ordinary SGPRs, a VOP3 select and
            // SAVEEXEC on the complement of GT. In particular unordered
            // lanes must survive, unlike an ordered <= comparison.
            for (uint32_t threshold : {0u,0x80000000u,0x3e800000u,0x7fc00001u,0xff800001u}) {
                auto reference = independent;
                reference[17] = 0xbe8803ff; // unconditional threshold in s8
                reference[18] = threshold;
                reference[39] = 0xbf880023;
                reference[49] = 0x08060620;
                reference.insert(reference.begin()+61,{
                    0x7c080008,nop,0xd5010001,(106u<<18) | (137u<<9) | 131,
                    0xbe94376a,0xbf880008, // save s20:21 and mask off GT
                    0x06000700,0xbe840312,nop,0x3e000700,nop,nop,
                    0x81048104,0x7c02000f}); // direct reads from s18 and s15
                auto expected = translate(reference,0);
                check(expected.contains("p244 = rdna_compare(" + std::to_string(threshold) + "u, r240, 4u);"));
                check(expected.contains("r252 = (p244) ? 9u : 3u;"));
                check(expected.contains("join300_0_260 = !p244 ? r280 : r240;"));
                check(expected.contains("join300_0 = p148 ? join300_0_260 : r128;"));
                check(expected.contains("s292 = b0[18] + 1u;"));
                check(expected.contains("p296 = rdna_compare(1073741824u, r280, 1u);"));
                // Identify exactly the additional equality and substitute
                // its independent predicate before comparing all outputs.
                auto actual = translate(comparison(lane_chain(branch),threshold),64);
                const std::string eq = "    bool p260 = 3u == r252;\n";
                check(actual.contains(eq) && actual.contains("join300_0_260 = p260 ?"));
                actual.erase(actual.find(eq),eq.size());
                actual.replace(actual.find("p260 ?"),4,"!p244");
                check(actual == expected);
            }
        }
        // Independent reads from s14 and s15 under SAVEEXEC. Vary the
        // number of uses without changing the control flow or the join.
        for (unsigned extra : {0u,1u,9u}) {
            auto body = repeated;
            Code straight{nop,nop,nop,nop,0x060000f9,0x2686060e,0x060200f9,0x3686060e,
                          nop,nop,0x060002f9,0x3686060f,0x060000f9,0x2686060f};
            for (unsigned n = 0; n < extra; ++n) {
                body.insert(body.end(),{0x060000f9,sub_abs});
                straight.insert(straight.end(),{0x060000f9,0x3686060f});
            }
            auto independent = reference_code;
            independent.insert(independent.begin()+28,straight.begin(),straight.end());
            const auto result = translate(independent,0);
            check(result.contains("as_type<float>(1056964608u) + abs(as_type<float>(r104))"));
            check(result.contains("as_type<float>(1056964608u) + -abs(as_type<float>(r128))"));
            check(result.contains("as_type<float>(1073741824u) + -abs(as_type<float>(r136))"));
            check(result.contains("as_type<float>(1073741824u) + abs(as_type<float>(r152))"));
            const auto join = 168 + 8*extra;
            check(result.contains("join" + std::to_string(join) + "_0 = p92 ? r" +
                                  std::to_string(join-8) + " : r72;"));
            auto guarded_reads = extend(branch,body);
            check(translate(guarded_reads,64) == result);

            // At limit 7 the intersection is empty. VCCZ can still
            // fall through on inactive bits or skip both literal writes.
            // Neither word is usable after the three restores.
            const unsigned after = join/4 + 11;
            for (unsigned reg : {4u,5u,106u,107u}) {
                guarded_reads[after] = 0x7e000200u | reg;
                check(translate(guarded_reads,64,{.stop=after}).empty());
            }
        }
        reference_code.insert(reference_code.begin()+28,scratch.begin(),scratch.end());
        std::fill_n(reference_code.begin()+28,4,nop);
        reference_code[40] = reference_code[41] = nop;
        reference_code[39] = 0x2686060e; // s14
        reference_code[46] = 0x3686060f; // s15
        const auto arithmetic = translate(reference_code,0);
        check(arithmetic.contains("as_type<float>(1056964608u) + abs(as_type<float>(r144))"));
        check(arithmetic.contains("as_type<float>(1073741824u) + -abs(as_type<float>(r172))"));
        check(arithmetic.contains("join208_0 = p92 ? r204 : r72;"));
        check(translate(extend(branch,scratch),64) == arithmetic);

        // VCC and the OR-NOT pair retain the selected bit after both
        // restores. Neither half of either pair was scratch for the join.
        direct.insert(direct.begin()+35,4,nop); // align the final select
        direct[39] = branch[39] = 0xd5010000;
        direct[40] = (4u<<18) | (129<<9) | 128;
        const auto selected = translate(direct,0);
        check(!selected.empty());
        for (unsigned pair : {4u,106u}) {
            branch[40] = (pair<<18) | (129<<9) | 128;
            check(translate(branch,64) == selected);
        }
    }
    check(translate(masked,0,{.stop=3}).empty());
    check(translate(masked,32,{.stop=3}).empty());
    check(translate(masked,64,{.stale=true,.stop=3}).empty());
    check(translate(masked,64,{.missing=true,.stop=3}).empty());
    auto changed = masked;
    changed[18] = 0xbe840380; // changing the input after compare preserves SCC
    check(translate(changed,64) == translate(masked,64));
    auto reject_mask = [&](unsigned index, uint32_t word, unsigned stop,
                           std::source_location at = std::source_location::current()) {
        auto code = masked;
        code.at(index) = word;
        check(translate(code,64,{.stop=stop}).empty(),at);
    };
    reject_mask(19,nop,21); // no VCC definition
    reject_mask(20,0xbeea0380,21); // low VCC clobber
    reject_mask(20,0xbeeb0380,21); // high VCC clobber
    reject_mask(21,0x8b846a7e,21); // reversed polarity
    reject_mask(21,0x8b847e6b,21); // VCC high alone
    reject_mask(21,0x8b847f6a,21); // EXEC high alone
    reject_mask(21,0x8b857e6a,21); // unaligned destination
    reject_mask(21,0x8b8a7e6a,21); // local EXEC copy
    reject_mask(21,0x8bea7e6a,21); // VCC destination
    reject_mask(21,0x8bfe7e6a,21); // EXEC destination
    reject_mask(22,0xbe840380,34); // low result clobber
    reject_mask(22,0xbe850380,34); // high result clobber
    reject_mask(22,select,22); // cannot reuse pre-OR SCC
    reject_mask(22,0xbf820000,22); // changed control flow
    reject_mask(22,0xbe8c0404,22); // no general scalar pair copies
    reject_mask(22,0xbeeb0404,22); // VCC high destination
    reject_mask(22,0xbeea0405,22); // high word of the result
    reject_mask(22,0xbeea040a,22); // opaque local EXEC copy
    reject_mask(22,0xbeea046a,22); // VCC itself
    reject_mask(22,0xbeea047e,22); // EXEC
    reject_mask(22,0xbeea0480,22); // inline zero
    reject_mask(25,0x14108,24); // original lane instead of expanded
    reject_mask(32,0x10308,31); // stale expanded lane instead of original

    const auto copied = transfer(masked);
    check(translate(copied,0,{.stop=3}).empty());
    check(translate(copied,32,{.stop=3}).empty());
    check(translate(copied,64,{.stale=true,.stop=3}).empty());
    check(translate(copied,64,{.missing=true,.stop=3}).empty());
    changed = copied;
    changed[35] = masked[35]; // copying to VCC also preserves the source pair
    check(translate(changed,64) == translate(masked,64));
    changed = copied;
    changed[21] = 0x8584807e; // a select into the same pair is not OR-NOT
    check(translate(changed,64,{.stop=22}).empty());
    changed = copied;
    changed[18] = 0x858c807e; // valid but independently owned s12:13
    changed[22] = 0xbeea040c;
    check(translate(changed,64,{.stop=22}).empty());
    changed[21] = 0x8b8c7e6a; // now the OR-NOT actually owns s12:13
    check(!translate(changed,64).empty());
    for (unsigned reg : {4u,5u,106u,107u}) {
        auto code = copied;
        code[14]++; // keep EXECZ targeting the local restore
        code.insert(code.begin()+22,0xbe800380u | (reg<<16));
        check(translate(code,64,{.stop=23}).empty());
        std::swap(code[22],code[23]); // after the copy only VCC matters
        if (reg < 106) check(!translate(code,64).empty());
        else check(translate(code,64,{.stop=35}).empty());
    }
    for (auto [word,stop] : {std::pair{23u,14u},{28u,29u},{33u,36u}}) {
        auto code = copied;
        code[word] = nop; // missing local, expanded or original restore
        check(translate(code,64,{.stop=stop}).empty());
    }
    for (uint32_t op : {select,0xbf860001u,0xbf840001u}) {
        auto code = copied;
        code[14]++;
        code.insert(code.begin()+23,op); // no SCC or VCCZ proof
        check(translate(code,64,{.stop=23}).empty());
    }

    const auto filtered = intersect(copied);
    changed = filtered;
    changed[5] = 0xbee4047e; // move the local copy to the last legal pair
    changed[23] = 0x87e40464;
    changed[24] = 0xbefe0464;
    changed[36] = (100u<<18) | (129<<9) | 128;
    check(translate(changed,64) == translate(filtered,64));
    auto reject_filtered = [&](unsigned word, uint32_t op, unsigned stop,
                               std::source_location at = std::source_location::current()) {
        auto code = filtered;
        code.at(word) = op;
        check(translate(code,64,{.stop=stop}).empty(),at);
    };
    reject_filtered(22,nop,23);        // missing VCC transfer
    reject_filtered(23,0x878a0a04,23); // exchanged operands
    reject_filtered(23,0x878a050a,23); // high word of OR-NOT
    reject_filtered(23,0x878a040b,23); // high word of the local copy
    reject_filtered(23,0x878a6a0a,23); // VCC in place of the pair
    reject_filtered(23,0x8784040a,23); // overwrite the OR-NOT pair
    reject_filtered(23,0x878b040a,23); // odd destination
    reject_filtered(23,0x87ea040a,23); // overwrite VCC
    reject_filtered(23,0x87fe040a,23); // overwrite EXEC
    reject_filtered(24,nop,14);        // missing EXECZ target
    reject_filtered(26,0x14108,25);    // original before expanded
    reject_filtered(28,0x14308,27);    // mismatched high word
    reject_filtered(29,0xbefe0406,29); // wrong expanded restore
    reject_filtered(34,0xbefe0402,34); // wrong outer restore
    changed = filtered;
    changed[5] = changed[14] = nop; // neither local copy nor EXECZ
    check(translate(changed,64,{.stop=23}).empty());
    changed = filtered;
    changed[14]++;
    changed.insert(changed.begin()+24,narrow);
    auto immediate = filtered;
    immediate.insert(immediate.begin()+35,nop); // align the final select
    check(translate(changed,64) == translate(immediate,64));
    for (unsigned reg : {4u,5u,106u,107u,10u,11u}) {
        auto code = filtered;
        code[14]++;
        code.insert(code.begin()+23,0xbe800380u | (reg<<16));
        // Either local word is protected at the write. Losing the
        // reaching transfer instead rejects the intersection itself.
        check(translate(code,64,{.stop=(reg & ~1u) == 10 ? 23u : 24u}).empty());
    }
    for (unsigned reg : {4u,5u,10u,11u}) {
        auto code = filtered;
        const bool local = reg >= 10;
        if (!local) code[14] += 3;
        const unsigned load = local ? 3 : 20;
        code.insert(code.begin()+load,{0xf4200000u | (reg<<6),0xfa000000,nop});
        check(translate(code,64,{.stop=local ? 8u : 24u}).empty());
        code[load+2] = 0xbf8cc07f; // drain before the local copy or OR-NOT
        check(!translate(code,64).empty());
    }
    for (unsigned word : {24u,25u,27u,29u}) {
        auto code = filtered;
        if (word == 24) code[14]++;
        code.insert(code.begin()+word,0x7e000280); // cannot observe narrowed EXEC
        check(translate(code,64,{.stop=word}).empty());
    }
    for (uint32_t op : {select,0xbf860001u,0xbf840001u}) {
        auto code = filtered;
        code.insert(code.begin()+35,op); // no surviving SCC or VCCZ decision
        check(translate(code,64,{.stop=35}).empty());
    }

    const auto arm = guarded(filtered);
    check(translate(arm,0,{.stop=3}).empty());
    check(translate(arm,32,{.stop=3}).empty());
    check(translate(arm,64,{.stale=true,.stop=3}).empty());
    check(translate(arm,64,{.missing=true,.stop=3}).empty());
    // Put every save below lane 32. The direct EXEC spill itself still
    // requires a verified wave64 binding.
    changed = arm;
    changed[4] = 0x10405;
    changed[7] = 0x10604;
    changed[35] = 0x10708;
    changed[37] = 0x10508;
    check(translate(changed,64) == translate(arm,64));
    check(translate(changed,0,{.stop=8}).empty());
    check(translate(changed,32,{.stop=8}).empty());
    check(translate(changed,64,{.stale=true,.stop=8}).empty());
    changed = arm;
    changed[18] = nop;
    changed.insert(changed.begin(),initial); // v0 predates helper expansion
    check(translate(changed,64,{.stop=25}).empty());
    changed = arm;
    changed[26] |= 1u<<17; // v1 has no definition on the bypass
    changed[42] = 0x01010101;
    check(translate(changed,64,{.stop=41}).empty());
    // A dead literal changes only the PC of the vector join.
    changed = extend(arm,{low,half});
    check(translate(changed,64).contains("join120_0 = p92 ? r104 : r72;"));
    changed[41] = 0xd5010000;
    changed[42] = (4u<<18) | (129<<9) | 128;
    check(!translate(changed,64).empty()); // OR-NOT pair still intact without the reload
    changed[42] = (106u<<18) | (129<<9) | 128;
    check(translate(changed,64,{.stop=41}).empty());

    const auto local = extend(arm,scratch);
    check(translate(local,0,{.stop=3}).empty());
    check(translate(local,32,{.stop=3}).empty());
    check(translate(local,64,{.stale=true,.stop=3}).empty());
    check(translate(local,64,{.missing=true,.stop=3}).empty());
    changed = local;
    changed.insert(changed.begin()+14,{0xd7610008,0x14c82}); // distinct scalar in lane 38
    changed[33] = 0x14d08;
    check(!translate(changed,64).empty());
    auto reject_local = [&](unsigned word, uint32_t op, unsigned stop,
                            std::source_location at = std::source_location::current()) {
        auto code = local;
        code.at(word) = op;
        check(translate(code,64,{.stop=stop}).empty(),at);
    };
    reject_local(7,0x14204,3);      // collide with original high
    reject_local(11,0x1027e,10);    // collide with expanded high
    reject_local(25,0xbf87001a,25); // inverted branch
    reject_local(25,0xbf86001b,25); // bypass local restore
    for (unsigned r : {4u,5u,10u,11u,107u}) {
        reject_local(28,0xbe8003ffu | (r<<16),28);
        reject_local(40,0xbe8003ffu | (r<<16),40);
    }
    for (unsigned r : {5u,10u,11u,106u,107u}) reject_local(30,0xd7600000u | r,30);
    for (unsigned lane : {0u,1u,32u,33u,63u}) // both masks or no scalar definition
        reject_local(31,0x10108 | (lane<<9),30);
    reject_local(31,0x10909,30);    // different VGPR
    reject_local(32,0x10100100,32); // overwrite spill VGPR
    reject_local(32,0x10020108,32); // mixed VGPR as vector
    reject_local(32,0x10020004,32); // conditional lane value as scalar
    reject_local(39,0x2686066b,38); // stale VCC_HI
    reject_local(46,0x36860604,45); // s4 in place of the literal
    reject_local(46,0x3686266a,45); // unproved clamp
    reject_local(52,0xbefe0402,14); // wrong local target
    reject_local(54,0x14108,53);    // original before expanded
    reject_local(57,0xbefe0406,57); // outer before expanded
    reject_local(62,0xbefe0402,62); // missing original restore
    reject_local(38,low,38); // clobber before the first use
    changed = local;
    std::copy_n(local.begin()+30,2,changed.begin()+40); // repeated transfer to s4
    check(translate(changed,64,{.stop=40}).empty());
    auto separated = scratch;
    separated.insert(separated.end(),{0x060200f9,sub_abs});
    check(translate(extend(arm,separated),64).contains(
        "as_type<float>(1073741824u) + -abs(as_type<float>(r204))"));

    const auto reads = extend(arm,repeated);
    auto reject_read = [&](unsigned word, uint32_t op, unsigned stop,
                           std::source_location at = std::source_location::current()) {
        auto code = reads;
        code.at(word) = op;
        check(translate(code,64,{.stop=stop}).empty(),at);
    };
    for (unsigned use : {34u,40u}) {
        const auto modifier = reads[use+1];
        // Independently change each DWORD selector to a half or a byte.
        for (unsigned shift : {8u,16u,24u})
            for (unsigned delta : {2u,6u})
                reject_read(use+1,modifier ^ (delta<<shift),use);
        for (unsigned bit : {13u,14u,20u,21u,29u}) // clamp, scale, scalar NEG/ABS, missing vector ABS
            reject_read(use+1,modifier ^ (1u<<bit),use);
        reject_read(use+1,modifier+1,use); // opaque VCC_HI
        reject_read(use+1,(modifier & ~255u) | 4u,use); // conditional lane reload in s4
        reject_read(use,0x061000f9,use); // overwrite both spills in v8
        reject_read(use,0x060010f9,use); // read v8 as a whole vector
    }
    reject_read(36,0xbeeb03ff,36); // a high write cannot replace the low definition
    reject_read(36,0xbeea0404,36); // clobber both VCC words
    reject_read(36,0xbeea0304,36); // conditional scalar in place of the literal
    reject_read(36,0xbf860005,36); // no vote on either literal
    reject_read(36,drain,36); // no reaching load
    reject_read(36,0x3e00006a,36); // no scalar VCC factor
    reject_read(38,low,38); // earlier reads cannot authorize clobbering the new definition
    reject_read(42,0xbefe0402,14); // skip the filtered restore
    reject_read(47,0xbefe0406,47); // original before expanded
    reject_read(52,0xbefe0402,52); // stale expanded pair
    reject_read(53,0x7e000301,53); // v1 has no value on the bypass
    reject_read(53,0xbf860001,53); // the join restores neither VCC mask
    reject_read(53,select,53);     // no SCC survives either

    const auto mac = with_load(extend(arm,accumulate));
    check(translate(mac,0,{.stop=6}).empty());
    check(translate(mac,32,{.stop=6}).empty());
    check(translate(mac,64,{.stale=true,.stop=6}).empty());
    check(translate(mac,64,{.missing=true,.stop=6}).empty());
    auto chain = accumulate;
    chain.insert(chain.begin()+9,64,0x3e000900); // v0 += v0 * v4
    check(translate(with_load(extend(arm,chain)),64).contains(
        "r412 = as_type<uint>(as_type<float>(r408) * as_type<float>(r152) + as_type<float>(r408))"));
    auto reject_mac = [&](unsigned word, uint32_t op, unsigned stop,
                          std::source_location at = std::source_location::current()) {
        // The same proof is required with empty EXEC and a mixed lane mask.
        for (unsigned limit : {7u,8u}) {
            auto branch = guarded(intersect(transfer(predicate(true,limit))));
            auto code = with_load(extend(branch,accumulate));
            code.at(word) = op;
            check(translate(code,64,{.stop=stop}).empty(),at);
        }
    };
    // Missing definitions and the mixed spill VGPR are invalid in each
    // of the three operand positions, even if the other two are valid.
    for (unsigned r : {5u,8u}) {
        reject_mac(39,0x3e000901u | (r<<17),39);
        reject_mac(39,0x3e000900u | r,39);
        reject_mac(39,0x3e000101u | (r<<9),39);
    }
    reject_mac(39,0x3e000820,39); // even a ready scalar is not a vector factor
    reject_mac(39,0x56000901,39); // fused encoding
    reject_mac(39,drain,39); // the load already retired
    for (auto [first,second] : {std::pair{0x3e0008f9u,0x06060601u}, // SDWA
                                {0x3e0008fau,0xff080001u},         // quad permutation
                                {0xd51f8000u,0x00020901u}}) {      // VOP3 clamp
        auto code = mac;
        code[40] = first;
        code[41] = second;
        check(translate(code,64,{.stop=40}).empty());
    }
    changed = mac;
    changed[40] = 0x3e0008f9;
    changed[41] = 0x06060401; // partial destination may fail during decode
    check(translate(changed,64).empty());
    changed = mac;
    changed[0] = 0xf4201a40; // s105 is the last general scalar word
    changed[37] = 0x08080269;
    changed[38] = 0x0a080869;
    check(!translate(changed,64).empty());
    reject_mac(2,0xbf8cc17f,37); // lgkmcnt(1) leaves the load pending
    changed = mac;
    changed[2] = nop;
    changed[37] = 0x0808020c; // independent s12, s47 is still pending
    check(translate(changed,64,{.stop=38}).empty());
    // Issue a vector read into v5 after WQM expansion. Whether used as a
    // factor or the accumulator, it must retire before entering the arm.
    for (uint32_t op : {0x3e000905u,0x3e000b01u,0x3e0a0901u}) {
        auto code = mac;
        code[39] = op;
        code.insert(code.begin()+5,{0x7e180281,0x7e1a0281,0xf0000108,0x0004050c,0xbf8c3f71});
        check(translate(code,64,{.stop=33}).empty());
        code[9] = 0xbf8c3f70;
        check(!translate(code,64).empty());
    }
    for (unsigned r : {4u,5u,10u,11u,48u,106u,107u}) {
        reject_mac(37,0x08080200u | r,37);
        reject_mac(38,0x0a080800u | r,38);
    }
    reject_mac(28,mac[28]+1,28); // bypass local restore
    reject_mac(46,0x14108,45);   // original before expanded
    reject_mac(54,0xbefe0402,54); // stale expanded pair
    reject_mac(55,0x7e000301,55); // arm-only factor on the bypass
    reject_mac(55,0x7e00026a,55); // no surviving VCC literal

    const auto waited = conditional_wait(arm);
    check(translate(waited,0,{.stop=6}).empty());
    check(translate(waited,32,{.stop=6}).empty());
    check(translate(waited,64,{.stale=true,.stop=6}).empty());
    check(translate(waited,64,{.missing=true,.stop=6}).empty());
    // Vary the load destination and offset independently of the spills.
    for (unsigned base : {20u,32u,88u}) {
        auto code = waited;
        code[0] = 0xf4300000u | (base<<6);
        code[1] += 16;
        code[38] = 0x08080200u | base;
        code[39] = 0x0a080800u | (base+15);
        const auto result = translate(code,64);
        check(result.contains("b0[4]") && result.contains("b0[19]"));
    }
    auto reject_wait = [&](unsigned word, uint32_t op, unsigned stop,
                           std::source_location at = std::source_location::current()) {
        for (unsigned limit : {7u,8u}) {
            auto code = conditional_wait(guarded(intersect(transfer(predicate(true,limit)))));
            code.at(word) = op;
            check(translate(code,64,{.stop=stop}).empty(),at);
        }
    };
    // Both the arm and the common drain need the precise SOPP encoding.
    // Exercise every field, including the split VM count and reserved bit.
    for (unsigned at : {37u,56u}) {
        for (unsigned bit = 0; bit < 16; ++bit) reject_wait(at,drain ^ (1u<<bit),at);
        reject_wait(at,0xbbfdc07f,at); // SOPK also decodes as SWaitcnt
    }
    reject_wait(0,0xf42c0800,37); // a short load
    reject_wait(0,0xf4100800,37); // a raw load
    reject_wait(2,drain,37); // no outstanding read
    reject_wait(28,waited[28]-1,28); // bypass lands inside the arm
    reject_wait(28,waited[28]+1,28); // bypass skips the restore
    reject_wait(34,0x10108,33); // expanded mask instead of the scalar spill
    reject_wait(37,waited[38],37); // read before the drain
    reject_wait(38,drain,38); // no second pending read
    changed = waited;
    changed[38] = 0x08080204; // the fixed lane supplies 7 after the guarded wait
    check(translate(changed,64).contains("as_type<float>(7u) - as_type<float>(r140)"));
    reject_wait(38,0x08080205,38); // the untouched high word is still opaque
    reject_wait(40,0x3e100901,40); // clobber the spill VGPR
    reject_wait(41,0xbeeb03ff,41); // replace VCC high
    reject_wait(45,0xbefe0402,17); // wrong local restore
    reject_wait(46,0xd7600020,46); // expanded reload would overwrite pending s32
    reject_wait(47,0x14108,46); // original lane before expanded
    reject_wait(55,0xbefe0402,55); // stale expanded pair
    reject_wait(56,nop,58); // no common drain before export
    for (unsigned r : {32u,39u,47u}) {
        reject_wait(56,0x7e000200u | r,56); // bypass RAW
        reject_wait(56,0xbe800380u | (r<<16),56); // bypass WAW
    }
    for (unsigned r : {4u,5u,106u,107u}) reject_wait(57,0x7e000200u | r,57);
    reject_wait(57,0x7e000301,57); // an arm-only vector cannot escape
    reject_wait(57,select,57); // no SCC proof after reconvergence
    changed = waited;
    changed[33] = drain;
    changed[34] = nop;
    check(translate(changed,64,{.stop=33}).empty()); // missing scalar transfer
    changed = waited;
    std::rotate(changed.begin()+35,changed.begin()+37,changed.begin()+38);
    check(!translate(changed,64).empty()); // the wait preserves the VCC literal
    changed[36] = low;
    changed[37] = two;
    check(translate(changed,64,{.stop=36}).empty()); // waiting did not consume it
    changed = waited;
    changed.insert(changed.begin()+56,0xbe8c240a);
    changed[58] = 0xbefe040c;
    check(translate(changed,64,{.stop=57}).empty()); // a second guard cannot prove a common drain
    changed = waited;
    changed.insert(changed.begin()+56,{0xf4200c06,0xfa000020}); // s48 from intact s12:15
    check(translate(changed,64,{.stop=58}).empty()); // different pending set after restore
    // Neither an additional load nor two adjacent x8 reads can stand
    // in for the single x16 transaction, even with the same first word.
    for (bool split : {false,true}) {
        auto code = waited;
        if (split) code[0] = 0xf42c0800;
        code.insert(code.begin()+2,{split ? 0xf42c0a00u : 0xf4200c00u,0xfa000020});
        check(translate(code,64,{.stop=39}).empty());
    }
    changed = waited;
    changed.insert(changed.begin()+5,{0x7e180281,0x7e1a0281,0xf0000108,0x0004050c,0xbf8c3f71});
    check(translate(changed,64,{.stop=33}).empty()); // VM still outstanding at VCCZ
    changed[9] = 0xbf8c3f70;
    check(!translate(changed,64).empty());

    for (unsigned limit : {7u,8u}) { // empty EXEC or a varying subset of the whole quad
        const auto code = lane_chain(guarded(intersect(transfer(predicate(true,limit)))));
        check(translate(code,0,{.stop=6}).empty());
        check(translate(code,32,{.stop=6}).empty());
        check(translate(code,64,{.stale=true,.stop=6}).empty());
        check(translate(code,64,{.missing=true,.stop=6}).empty());
        // Select another intact lane and use its value twice. Neither
        // the old SGPR contents nor the first read may change the second.
        changed = code;
        changed[45] = code[58];
        changed[49] = 0x08060204;
        const auto twice = translate(changed,64);
        check(twice.contains("as_type<float>(b0[19]) - as_type<float>(r184)"));
        check(twice.contains("as_type<float>(b0[19]) - as_type<float>(r128)"));
        auto reject = [&](unsigned word, uint32_t op, unsigned stop,
                          std::source_location at = std::source_location::current()) {
            auto bad = code;
            bad.at(word) = op;
            check(translate(bad,64,{.stop=stop}).empty(),at);
        };
        reject(2,nop,17); // x4 still pending at the first store
        reject(39,code[39]-1,39); // VCCZ lands inside the arm
        reject(39,code[39]+1,39); // bypass skips the local restore
        reject(48,code[50],48); // first consumption before the guarded wait
        reject(48,drain | 0x100,48);
        reject(49,drain,49);
        for (unsigned at : {44u,51u,54u,57u}) {
            for (unsigned lane : {0u,1u,32u,33u,34u,64u}) // saved pairs, missing lane, out of range
                reject(at+1,0x10108u | (lane<<9),at);
            reject(at+1,0x908,at);        // dynamic selector
            reject(at+1,code[at+1]+1,at); // wrong VGPR
            reject(at,0xd7600005,at);     // high word instead of the checked low word
            reject(at,0xd760000a,at);     // local restore pair
            reject(at,0xbe8403ff,at);     // arbitrary scalar replacement
        }
        for (unsigned at : {50u,53u,56u}) {
            reject(at,0x08000020,at+1); // using a stable SGPR cannot authorize the next reload
            reject(at,0x08000005,at);   // stale high word
            reject(at,0x0800006a,at);   // VCC literal in place of the lane value
            reject(at,0x08000c04,at);   // undefined v6
            reject(at,0x08001004,at);   // mixed spill VGPR as vector source
            reject(at,0x08100004,at);   // write over both saved pairs
        }
        reject(59,0x0a000c04,59); // missing reverse-subtraction input
        reject(59,0x0a000005,59); // stale scalar on the reverse path
        reject(63,0x14108,62);    // wrong snapshot at expanded reload
        reject(71,0xbefe0402,71); // missing original restore
        reject(72,nop,73);        // bypass still owes the common wait
        reject(73,0x08000004,73); // the last reload cannot survive the join
        reject(73,0x08000220,73); // neither can an arm-only vector

        const auto compared = comparison(code,half);
        check(translate(compared,0,{.stop=6}).empty());
        check(translate(compared,32,{.stop=6}).empty());
        check(translate(compared,64,{.missing=true,.stop=6}).empty());
        check(translate(compared,64,{.stale=true,.stop=6}).empty());
        auto alias = compared;
        alias[61] = 0x7c0802ff; // v1 is replaced by the select, after comparison
        check(translate(alias,64).contains("p244 = rdna_compare(1056964608u, r212, 4u);"));
        auto reject_cmp = [&](unsigned word, uint32_t op, unsigned stop,
                              std::source_location at = std::source_location::current()) {
            auto bad = compared;
            bad.at(word) = op;
            check(translate(bad,64,{.stop=stop}).empty(),at);
        };
        reject_cmp(48,nop,48);        // no guarded drain
        reject_cmp(59,0x08000020,61); // last conditional reload unused
        reject_cmp(61,0x7c0200ff,61); // reversed relation
        reject_cmp(61,0x7c0c00ff,61); // inclusive
        reject_cmp(61,0x7c2800ff,61); // CMPX changes EXEC
        reject_cmp(61,0x7c08006a,61); // old scalar literal
        reject_cmp(61,0x7c080100,61); // vector in place of the literal
        for (unsigned r : {2u,6u,8u}) { // unmodified position, undefined, mixed spill
            reject_cmp(61,0x7c0800ff | (r<<9),61);
            reject_cmp(74,0x7c02006a | (r<<9),74);
        }
        auto modified = compared;
        modified[61] = 0x7c0800f9;
        modified[62] = 0x06160000; // SDWA NEG
        check(translate(modified,64,{.stop=61}).empty());
        modified[61] = 0x7c0800fa;
        modified[62] = 0xff080000; // cross-lane DPP
        check(translate(modified,64).empty());
        modified = compared;
        modified[28] += 2;
        modified[39] += 2;
        modified.insert(modified.begin()+61,{low,two});
        check(translate(modified,64,{.stop=63}).empty()); // unread VCC_LO
        for (unsigned at : {63u,65u}) {
            reject_cmp(at,low,at);
            reject_cmp(at,0xbeeb03ff,at);
            // No wave vote or SCC. Pad the two-word select on replacement.
            for (uint32_t op : {0xbf860001u,select}) {
                modified = compared;
                modified[at] = op;
                if (at == 63) modified[64] = nop;
                check(translate(modified,64,{.stop=at}).empty());
            }
        }
        for (unsigned bit : {9u,13u,14u,17u,20u,21u,25u,28u,29u})
            reject_cmp(64,compared[64] ^ (1u<<bit),63);
        reject_cmp(63,0x021112f9,63); // write over both spills
        reject_cmp(64,0x86860689,63); // identical arms
        reject_cmp(65,0x7da40289,65); // opposite result
        reject_cmp(65,0x7da40083,65); // different VGPR
        reject_cmp(65,0x06020301,65); // clobber the selected value
        reject_cmp(66,0xbf890008,66); // EXECNZ
        reject_cmp(66,0xbf880007,66);
        reject_cmp(66,0xbf880009,66);
        reject_cmp(67,0x06000706,67); // missing addend
        reject_cmp(67,0x06100700,67); // overwrite both saved pairs
        reject_cmp(68,0xd760000a,68); // overwrite local restore
        for (unsigned lane : {0u,1u,32u,33u,34u})
            reject_cmp(69,0x10108u | (lane<<9),68);
        reject_cmp(70,0x56000700,70); // fused MAC
        reject_cmp(70,0x3e0c0700,70); // missing accumulator
        reject_cmp(71,0xbeeb03ff,71); // high word
        reject_cmp(73,0x81048105,73); // stale high source
        reject_cmp(73,0x810a8104,73); // local copy
        reject_cmp(73,0x81048204,73); // wrong increment
        reject_cmp(74,0x7c02006b,74); // VCC_HI is opaque
        reject_cmp(74,0x7c02026a,74); // not written by the inner arm
        reject_cmp(74,0xbf840001,74); // no scalar control flow
        reject_cmp(75,0xbefe0402,28); // wrong local restore
        reject_cmp(77,0x14108,76);    // original before expanded
        reject_cmp(85,0xbefe0402,85); // stale expanded pair
        reject_cmp(86,0x7e000220,86); // bypass still owes the wait
        reject_cmp(86,0xbea00380,86);
        for (unsigned r : {4u,5u,106u,107u}) reject_cmp(87,0x7e000200u | r,87);
        reject_cmp(87,select,87);     // overflow SCC did not survive
        reject_cmp(87,0xbf860001,87);
        reject_cmp(87,0x7e000301,87); // select destination missing on bypass
        modified = compared;
        modified[28] += 2;
        modified[39] += 2;
        modified[66] += 2;
        modified.insert(modified.begin()+75,{0xd7610008,0x14604});
        check(translate(modified,64,{.stop=75}).empty()); // conditional lane write
    }

    // Unlike the unbounded conditional store above, this loop starts at
    // zero, reads the same lane twice per trip and has a unique latch.
    // Only the lanes selecting 9 may execute the suffix before both
    // mask pairs are recovered. v0 is carried across all three exits.
    auto counted = [&](unsigned limit, unsigned lane) {
        auto code = comparison(lane_chain(guarded(intersect(transfer(predicate(false,limit))))),half);
        code[5] = initial;
        code[16] = 0x10080u | (lane<<9);
        code[30] = code[69] = 0x10108u | (lane<<9);
        code[31] = 0x7e0e02f2; // reset v7 before testing the bound
        code[32] = 0xbf048004u | (limit<<8);
        code[33] = nop;
        code[34] = select;
        code[49] = 0x08060420; // s32 - position.x
        for (unsigned word : {28u,39u,66u}) code[word] += 7;
        code.insert(code.begin()+75,{
            0xd7610008,0x10004u | (lane<<9),   // 75: v8[lane] = s4
            0x8afe6a7e,0x8a8a6a0a,            // 77: remove VCC from EXEC and s10:11
            0xbf880002,0x7e020280,0xbf82ffca}); // 79: exit or clear v1 and repeat
        code.insert(code.begin()+83,{
            0x7da40289,0xbf88000c,              // 83: retain 9s, skip to first reload
            0x060000f2,low,two,0xbeeb03ff,half,
            0x060000f9,add_abs,subtract,four,subtract,two,0x08000020});
        return code;
    };
    const auto cycle = counted(3,4);
    const auto loop_source = translate(cycle,64);
    check(loop_source.contains("uint spill112 = 0u;"));
    check(loop_source.contains("uint spill112v0 = r20;"));
    check(loop_source.contains("p128 = as_type<int>(spill112) < as_type<int>(3u);"));
    check(loop_source.contains("p136 = p128 ? true : false;"));
    check(loop_source.contains("p148 = true && p136;"));
    check(loop_source.contains("if (!p148) {\n        spill112v7 = r124;\n            break;"));
    check(loop_source.contains("r252 = (p244) ? 9u : 3u;"));
    check(loop_source.contains("p260 = 3u == r252;"));
    check(loop_source.contains("if (!p260) {\n        spill112v0 = r240;"));
    check(loop_source.contains("spill112Kept = true;\n            break;"));
    check(loop_source.contains("s292 = spill112 + 1u;"));
    check(loop_source.contains("if (p296) {\n        spill112v0 = r280;"));
    check(loop_source.contains("spill112v7 = r124;\n        spill112 = s292;\n    }"));
    check(loop_source.contains("join388_0 = spill112Kept ? r384 : spill112v0;"));
    check(loop_source.contains("as_type<float>(b0[0]) - as_type<float>(join388_0)"));
    for (unsigned lane : {4u,30u,34u,62u}) check(translate(counted(3,lane),64) == loop_source);
    auto highest = counted(3,63);
    check(translate(highest,64,{.stop=29}).empty()); // fourth payload word replaced the seed
    highest[24] -= 1u<<9;
    highest[58] -= 1u<<9;
    check(translate(highest,64) == loop_source);
    // The scratch SGPR and its original x4 source have both been reused.
    // Each retained read must still select the word spilled before the x16.
    auto retained = [&](Code code, unsigned word, const Code& math = {}) {
        Code tail{0xd7600004,0x10108u | (lanes[word]<<9)};
        tail.insert(tail.end(),math.begin(),math.end());
        tail.push_back(0x08000004); // v0 = s4 - v0
        code[84] += tail.size();
        code.insert(code.begin()+97,tail.begin(),tail.end());
        return code;
    };
    for (unsigned bound : {1u,3u,64u}) for (unsigned word = 0; word < 4; ++word) {
        const auto generated = retained(counted(bound,62),word);
        const auto result = translate(generated,64);
        check(result.contains("as_type<int>(spill112) < as_type<int>(" + std::to_string(bound) + "u)"));
        check(result.contains("r396 = as_type<uint>(as_type<float>(b0[" + std::to_string(16+word) +
                              "]) - as_type<float>(r384))"));
        check(result.contains("join400_0 = spill112Kept ? r396 : spill112v0;"));
        check_counted_waves(RdnaInstructionDecoder{}.Decode(generated),word,check,
                            [](float input, float scalar) { return scalar-input; });
    }
    check(translate(cycle,32,{.stop=6}).empty() && translate(cycle,0,{.stop=6}).empty());
    check(translate(cycle,64,{.missing=true,.stop=6}).empty());
    check(translate(cycle,64,{.stale=true,.stop=6}).empty());
    auto reject_cycle = [&](unsigned word, uint32_t value, unsigned stop,
                            std::source_location at = std::source_location::current()) {
        auto bad = cycle;
        bad.at(word) = value;
        check(translate(bad,64,{.stop=stop}).empty(),at);
    };
    reject_cycle(16,0x10881,29); // nonzero seed
    reject_cycle(30,0x10d08,29); // absent seed
    reject_cycle(32,0xbf048004,29); // zero bound could skip the first drain
    reject_cycle(32,0xbf048305,29); // compare stale high SGPR
    reject_cycle(34,0x85ea7e80,29); // reversed scalar vote
    reject_cycle(39,cycle[39]+1,39);
    reject_cycle(45,cycle[30],44); // expose counter to an unrelated subtraction
    reject_cycle(48,nop,48);
    reject_cycle(66,cycle[66]+1,66);
    reject_cycle(69,0x14708,68); // a different, valid scalar lane
    reject_cycle(73,0x81048105,73);
    reject_cycle(74,nop,74);
    reject_cycle(75,0xd7610009,75);
    for (unsigned lane : {0u,1u,32u,33u,5u,6u,64u})
        reject_cycle(76,0x10004u | (lane<<9),75); // protected, live, absent or out of range
    for (unsigned src : {5u,10u,106u,107u,126u,127u})
        reject_cycle(76,0x10800u | src,75);
    reject_cycle(76,0x804,75); // dynamic selector
    reject_cycle(77,0x8afe7e6a,77); // reversed ANDN2
    reject_cycle(78,0x8a846a04,78); // scratch pair instead of local EXEC
    reject_cycle(79,0xbf880001,28);
    reject_cycle(80,0x7e000280,80); // clear an accumulator
    reject_cycle(81,cycle[81]+1,75); // no checked latch for this header
    reject_cycle(82,0xbefe0404,28);
    reject_cycle(83,0x7da40283,83); // wrong side of the split
    reject_cycle(84,cycle[84]-1,84);
    reject_cycle(85,0x061002f2,85); // full write to the spill VGPR
    reject_cycle(88,low,88);
    reject_cycle(91,sub_abs ^ (1u<<20),90);
    reject_cycle(96,0x08000004,96); // loop-local scalar after restore
    reject_cycle(98,0x14108,84); // wrong pair at EXECZ target
    reject_cycle(100,0x14308,99);
    reject_cycle(105,0x10308,104);
    for (unsigned r : {4u,5u,10u,11u,106u,107u}) reject_cycle(108,0x7e000200u | r,108);
    reject_cycle(108,select,108); // no SCC survives
    auto after_loop = cycle;
    after_loop.insert(after_loop.begin()+108,{0xd7600004,0x10908});
    check(translate(after_loop,64,{.stop=108}).empty()); // no wave counter after the join
    after_loop[109] = 0x10b08;
    check(!translate(after_loop,64).empty()); // independent lane survives the same write
    // Overlapping destinations, a separate high VCC literal and a scalar
    // consumer delayed until after all the lane-local arithmetic.
    const Code math{
        0x10020100,0xd5410001,257u | (256u<<9) | (256u<<18), // 99: multiply, MAD
        0x7e026701,0x060202ff,four,                          // 102: sqrt, literal add
        0x20000300,0x1e0000ff,four,                          // 105: max, min
        0x060200f9,0x3686066b,                               // 108: VCC_HI - abs(v0)
        0x20020280,0x40000101,half,                          // 110: clamp low, MADMK
        0x08000300,0x1e000300};                              // 113: subtract, min
    const auto suffix = retained(cycle,2,math);
    const auto result = translate(suffix,64);
    check(result.contains("r400 = as_type<uint>(as_type<float>(r396) * as_type<float>(r384) + as_type<float>(r384))"));
    check(result.contains("r408 = as_type<uint>(sqrt(as_type<float>(r400)))"));
    check(result.contains("r432 = as_type<uint>(as_type<float>(1056964608u) + -abs(as_type<float>(r424)))"));
    check(result.contains("r444 = as_type<uint>(as_type<float>(r440) * as_type<float>(1056964608u) + as_type<float>(r424))"));
    check(result.contains("r460 = as_type<uint>(as_type<float>(b0[18]) - as_type<float>(r456))"));
    check(result.contains("join464_0 = spill112Kept ? r460 : spill112v0;"));
    check(result.contains("join464_1 = spill112Kept ? r440 : spill112v1;"));
    check(result.contains("as_type<float>(b0[0]) - as_type<float>(join464_0)"));
    // Exchange two complete lane assignments, including their earlier
    // reads. The generated source depends on payload identity alone.
    auto swapped = suffix;
    for (unsigned n : {18u,22u,45u,55u,98u}) swapped[n] ^= (lanes[0]^lanes[2])<<9;
    check(translate(swapped,64) == result);
    for (unsigned width : {0u,32u}) check(translate(suffix,width,{.stop=6}).empty());
    check(translate(suffix,64,{.missing=true,.stop=6}).empty());
    check(translate(suffix,64,{.stale=true,.stop=6}).empty());
    // The unconditional expanded reload may reuse the conditional SGPR.
    // Both words must be reconstructed on either edge.
    auto reuse_scratch = suffix;
    reuse_scratch[116] = 0xd7600004;
    reuse_scratch[118] = 0xd7600005;
    reuse_scratch[120] = 0xbefe0404;
    check(translate(reuse_scratch,64) == result);
    auto reject_retained = [&](unsigned word, uint32_t value, unsigned stop,
                               std::source_location at = std::source_location::current()) {
        auto bad = suffix;
        bad.at(word) = value;
        check(translate(bad,64,{.stop=stop}).empty(),at);
    };
    reject_retained(55,suffix[45],97); // stored but never established in the filtered arm
    reject_retained(84,cycle[84],84);  // branch to the conditional read
    reject_retained(84,suffix[84]+2,84); // skip expanded low
    reject_retained(88,low,88); // high VCC literal absent
    for (unsigned reg : {5u,10u,11u,32u,106u,107u})
        reject_retained(97,0xd7600000u | reg,97);
    for (unsigned lane : {0u,1u,32u,33u,4u,6u,64u})
        reject_retained(98,0x10108u | (lane<<9),97); // masks, counter, absent, out of range
    reject_retained(98,0x908,97); // dynamic lane
    reject_retained(98,suffix[98]+1,97); // wrong VGPR
    for (uint32_t op : {0xd7600004u,0xd7610008u,low,0xbeeb03ffu}) {
        auto bad = suffix;
        bad[84] += 2;
        bad.insert(bad.begin()+99,{op,op == 0xd7610008u ? 0x14604u : suffix[45]});
        check(translate(bad,64,{.stop=99}).empty()); // replace payload or either literal
    }
    for (unsigned bit : {9u,13u,14u,17u,20u,25u,28u,29u})
        reject_retained(109,suffix[109] ^ (1u<<bit),108);
    reject_retained(99,0x10100100,99); // overwrite all spill lanes
    reject_retained(99,0x10020108,99); // mixed spill VGPR as a vector
    reject_retained(99,0x10020106,99); // absent factor
    reject_retained(101,suffix[101] | (1u<<29),100); // negated MAD
    reject_retained(103,0x060c0cff,103); // v6 cannot supply its own first definition
    auto unused = suffix;
    unused[103] = 0x060c02ff; // v6 = 4 + v1, never read
    const auto dead = translate(unused,64);
    check(dead.contains("r412 = as_type<uint>(as_type<float>(1082130432u) + as_type<float>(r408))"));
    check(!dead.contains("join464_6"));
    reject_retained(109,0x36860604,108); // reload in place of VCC_HI
    reject_retained(115,0x08000005,115); // no scalar high word
    reject_retained(117,0x14108,84);    // original before expanded
    reject_retained(119,0x14308,118);   // cross-pair high word
    reject_retained(120,0xbefe0404,120); // scratch instead of the expanded pair
    reject_retained(124,0x10308,123);   // expanded instead of original high
    reject_retained(125,0xbefe0402,125); // wrong original restore
    for (unsigned r : {4u,5u,106u,107u}) reject_retained(127,0x7e000200u | r,127);
    reject_retained(127,select,127); // no SCC or wave counter after the join
    for (unsigned bit : {8u,15u}) {
        auto modified = suffix;
        modified[97] ^= 1u<<bit;
        check(translate(modified,64).empty());
    }

    // Neither v6 nor v5 exists on the EXECZ edge. Consume both under
    // the same retained mask, with only v0 live after reconvergence.
    const Code temporaries{
        0x060c00ff,half,             // 99: v6 = 0.5 + v0
        0x060c0cf9,0x3686066b,      // 101: v6 = VCC_HI - abs(v6)
        0x200c0c80,0x100c0d06,      // 103: clamp low and square in place
        0x400a0106,two,             // 105: v5 = v6 * 2 + v0
        0x08000b00};                // 107: v0 -= v5
    for (unsigned bound : {1u,3u,64u}) for (unsigned word = 0; word < 4; ++word) {
        const auto code = retained(counted(bound,62),word,temporaries);
        const auto text = translate(code,64);
        check(text.contains("r396 = as_type<uint>(as_type<float>(1056964608u) + as_type<float>(r384))"));
        check(text.contains("r404 = as_type<uint>(as_type<float>(1056964608u) + -abs(as_type<float>(r396)))"));
        check(text.contains("r412 = as_type<uint>(fmax(as_type<float>(0u), as_type<float>(r404)))"));
        check(text.contains("r416 = as_type<uint>(as_type<float>(r412) * as_type<float>(r412))"));
        check(text.contains("r420 = as_type<uint>(as_type<float>(r416) * as_type<float>(1073741824u) + as_type<float>(r384))"));
        check(text.contains("r428 = as_type<uint>(as_type<float>(r384) - as_type<float>(r420))"));
        check(text.contains("r432 = as_type<uint>(as_type<float>(b0[" + std::to_string(16+word) +
                            "]) - as_type<float>(r428))"));
        check(text.contains("join436_0 = spill112Kept ? r432 : spill112v0;"));
        check(!text.contains("join436_5") && !text.contains("join436_6"));
        check_counted_waves(RdnaInstructionDecoder{}.Decode(code),word,check,[](float input, float scalar) {
            const float weight = std::max(0.0f,0.5f-std::abs(input+0.5f));
            return scalar+2*weight*weight;
        });
    }
    const auto temps = retained(cycle,2,temporaries);
    for (unsigned width : {0u,32u}) check(translate(temps,width,{.stop=6}).empty());
    check(translate(temps,64,{.missing=true,.stop=6}).empty());
    check(translate(temps,64,{.stale=true,.stop=6}).empty());
    auto reject_temp = [&](unsigned word, uint32_t value, unsigned stop,
                           std::source_location at = std::source_location::current()) {
        auto bad = temps;
        bad.at(word) = value;
        check(translate(bad,64,{.stop=stop}).empty(),at);
    };
    reject_temp(99,0x060c0aff,99); // read v5 before MADMK
    reject_temp(99,0x060c0eff,99); // loop-carried source, no retained write
    reject_temp(99,0x060c10ff,99); // both EXEC pairs occupy v8
    reject_temp(99,0x061000ff,99); // clobber both pairs
    reject_temp(99,0x3e0c0100,99); // MAC needs the old accumulator
    reject_temp(99,0x080c00ff,99); // different literal operation
    reject_temp(101,0x060c0af9,101); // read an absent value during redefinition
    reject_temp(102,0x3686266b,101); // clamp
    reject_temp(103,0xbf880005,103); // bypass a definition inside the arm
    reject_temp(104,0xbefe040a,104); // restore EXEC before the consumer
    reject_temp(105,0x580a0106,105); // fused form
    auto same_source = temps;
    same_source[105] = 0x400a0100; // both operands use the retained v0
    check(translate(same_source,64).contains(
        "r420 = as_type<uint>(as_type<float>(r384) * as_type<float>(1073741824u) + as_type<float>(r384))"));
    reject_temp(105,0x400a0105,105); // undefined factor aliases destination
    reject_temp(105,0x400a0b06,105); // undefined addend aliases destination
    reject_temp(105,0x400a1106,105); // spill as addend
    reject_temp(105,0x40100106,105); // spill as result
    reject_temp(110,0x14108,84);     // EXECZ targets the wrong low word
    reject_temp(112,0x14308,111);    // crossed high words
    reject_temp(113,0xbefe0404,113); // reload scratch used as expanded mask
    reject_temp(118,0xbefe0402,118); // expanded pair used as original mask
    for (auto [op,modifier] : {std::pair{0x060c00fau,0xff080000u}, // DPP
                               {0x060c00f9u,0x06060600u},         // SDWA
                               {0x060c00f9u,0x06061400u}}) {      // partial destination
        auto bad = temps;
        bad[99] = op;
        bad[100] = modifier;
        check(translate(bad,64).empty());
    }
    // A scalar payload outside the mask VGPR still owns its lane.
    auto extra = temps;
    extra.insert(extra.begin()+25,{0xd7610009,0x10c80});
    check(!translate(extra,64).empty());
    extra[25] = 0xd7610006;
    check(translate(extra,64,{.stop=101}).empty());
    extra[25] = 0xd7610005;
    check(translate(extra,64,{.stop=107}).empty());
    // An outstanding vector load cannot be mistaken for an empty slot.
    auto pending = temps;
    pending.insert(pending.begin()+5,{0x7e180281,0x7e1a0281,0xf0000108,0x0004050c,0xbf8c3f71});
    check(translate(pending,64,{.stop=34}).empty());
    pending[9] = 0xbf8c3f70;
    check(translate(pending,64).contains("join456_5 = spill132Kept ? r440 : "));
    pending[8] = 0x0004060c; // v6 now has a bypass value instead
    const auto ready = translate(pending,64);
    check(ready.contains("join456_6 = spill132Kept ? r436 : ") && !ready.contains("join456_5"));
    check(ready.contains("r440 = as_type<uint>(as_type<float>(r436) * as_type<float>(1073741824u) + as_type<float>(r404))"));
    for (unsigned r : {5u,6u}) {
        const auto move = 0x7e000300u | r;
        auto bad = temps;
        bad.insert(bad.begin()+114,move); // after expanded restore
        check(translate(bad,64,{.stop=114}).empty());
        reject_temp(120,move,120);         // after original restore
        auto replaced = temps;
        replaced.insert(replaced.begin()+120,{initial | (r<<17),move});
        check(translate(replaced,64).contains("r484 = r480;")); // unconditional replacement
    }

    // Both v0 and v1 have loop values on the bypass. Read their latest
    // retained definitions into a fresh v5, then consume it before EXECZ
    // rejoins. At input zero, fusion would leave a nonzero residual.
    const Code versioned{
        0x060200ff,0xbf800000, // 99: v1 = -1 + v0
        0x060000ff,0x3f800001, // 101: v0 = (1 + 2^-23) + v0
        0x400a0300,0x3f7ffffe, // 103: v5 = v0 * (1 - 2^-23) + v1
        0x06000aff,0};         // 105: v0 = 0 + v5
    const auto versions = retained(cycle,3,versioned);
    const auto formula = "r412 = as_type<uint>(as_type<float>(r404) * as_type<float>(1065353214u) + as_type<float>(r396))";
    const auto text = translate(versions,64);
    check(text.contains("#pragma clang fp contract(off)") && text.contains(formula));
    check(text.contains("r420 = as_type<uint>(as_type<float>(0u) + as_type<float>(r412))"));
    check(text.contains("join432_0 = spill112Kept ? r428 : spill112v0;"));
    check(text.contains("join432_1 = spill112Kept ? r396 : spill112v1;"));
    check(!text.contains("join432_5"));
    bool distinguished = false;
    check_counted_waves(RdnaInstructionDecoder{}.Decode(versions),3,check,[&](float input, float scalar) {
        constexpr float delta = 0x1p-23f;
        const float factor = (1+delta)+input, addend = input-1;
        const float product = float(double(factor)*(1-delta));
        const float rounded = product+addend;
        if (input == 0) {
            check(rounded == 0 && std::fma(factor,1-delta,addend) == -0x1p-46f);
            distinguished = true;
        }
        return scalar-rounded;
    });
    check(distinguished);
    for (unsigned dst : {0u,1u}) {
        auto alias = versions;
        alias[103] = 0x40000300u | (dst<<17);
        alias[105] = 0x060000ffu | (dst<<9);
        const auto overlap = translate(alias,64);
        check(overlap.contains(formula));
        check(overlap.contains("r420 = as_type<uint>(as_type<float>(0u) + as_type<float>(r412))"));
    }
    auto reject_version = [&](unsigned word, uint32_t value, unsigned stop,
                              std::source_location at = std::source_location::current()) {
        auto bad = versions;
        bad.at(word) = value;
        check(translate(bad,64,{.stop=stop}).empty(),at);
    };
    reject_version(48,nop,48);             // guarded load never retired
    reject_version(84,versions[84]-1,84);  // EXECZ targets the last use
    reject_version(99,0x060000ff,103);     // v1 has only its old definition
    reject_version(103,0x400a0307,103);    // unchanged loop factor
    reject_version(103,0x400a0f00,103);    // unchanged loop addend
    reject_version(103,0x400a0305,103);    // missing factor aliases v5
    reject_version(103,0x400a0b00,103);    // missing addend aliases v5
    reject_version(103,0x400a0308,103);    // spilled masks as factor
    reject_version(103,0x400a1100,103);    // spilled masks as addend
    reject_version(103,0x40100300,103);    // clobber the mask VGPR
    reject_version(103,0x580a0300,103);    // fused encoding
    reject_version(103,0x400a0204,103);    // scalar reload as factor
    for (unsigned writer : {99u,101u}) {
        auto bad = versions;
        bad[writer] = (bad[writer] & ~255u) | 249u;
        bad[writer+1] = 0x3686146b; // partial SDWA destination
        check(translate(bad,64,{.stop=writer}).empty());

        // Move just this definition to v7. Even a fresh operand must
        // not conflict with a separately tracked scalar in that VGPR.
        auto conflict = versions;
        conflict[writer] = 0x060e00ff;
        conflict[103] = writer == 99 ? 0x400a0f00 : 0x400a0307;
        check(translate(conflict,64).contains(formula));
        conflict.insert(conflict.begin()+25,{0xd7610007,0x10c80});
        check(translate(conflict,64,{.stop=105}).empty());
    }
    auto early_restore = versions;
    early_restore[105] = 0xbefe040a;
    early_restore[106] = nop;
    check(translate(early_restore,64,{.stop=105}).empty());
    reject_version(110,0xd7600005,110);    // mismatched high half
    reject_version(112,0xbefe0406,112);    // wrong expanded restore
    reject_version(117,0xbefe0402,117);    // wrong original restore
    for (unsigned use : {113u,118u}) {
        auto leak = versions;
        leak.insert(leak.begin()+use,0x7e000305); // v5 after either restore
        check(translate(leak,64,{.stop=use}).empty());
    }

    // Both inputs have older loop values. Neither the maximum nor the
    // difference exists on the bypass. Consume both before reconvergence.
    const auto maximum = retained(cycle,2,{
        0x060200ff,half,       // 99: v1 = 0.5 + v0
        0x060000ff,0xbf000000, // 101: v0 = -0.5 + v0
        0x200a0101,            // 103: v5 = max(v1,v0)
        0x080c0105,            // 104: v6 = v5 - v0
        0x08000306});          // 105: v0 = v6 - v1
    const auto peak = "r412 = as_type<uint>(fmax(as_type<float>(r396), as_type<float>(r404)))";
    const auto difference = "r416 = as_type<uint>(as_type<float>(r412) - as_type<float>(r404))";
    for (bool reverse : {false,true}) {
        auto code = maximum;
        if (reverse) std::swap(code[100],code[102]);
        const auto source = translate(code,64);
        check(source.contains(peak) && source.contains(difference));
        check(source.contains("r420 = as_type<uint>(as_type<float>(r416) - as_type<float>(r396))"));
        check(source.contains("join428_0 = spill112Kept ? r424 : spill112v0;") &&
              source.contains("join428_1 = spill112Kept ? r396 : spill112v1;") &&
              !source.contains("join428_5") && !source.contains("join428_6"));
        check_counted_waves(RdnaInstructionDecoder{}.Decode(code),2,check,[](float input, float scalar) {
            // With these exact operands, max(x,y) - y - x = -min(x,y).
            return scalar + (input-0.5f);
        });
    }
    // Adding -0 preserves each zero sign. Check the two intermediate
    // results directly, including a subtraction halfway between floats.
    constexpr uint32_t neg_zero = 0x80000000, nan = 0x7fc01234, inf = 0x7f800000;
    struct Pair { uint32_t x, y, maximum, difference; };
    for (auto [x,y,m,s] : {Pair{0,neg_zero,0,0}, Pair{neg_zero,0,0,0},
                           Pair{neg_zero,neg_zero,neg_zero,0}, Pair{nan,two,two,0},
                           Pair{half,nan,half,nan}, Pair{nan,nan+1,nan,nan},
                           Pair{inf,half,inf,inf}, Pair{half,inf,inf,nan},
                           Pair{0x3f800000,0xb3800000,0x3f800000,0x3f800000}}) {
        auto code = maximum;
        code[100] = x;
        code[102] = y;
        const auto source = translate(code,64);
        check(source.contains(peak) && source.contains(difference));
        const auto values = retained_values(RdnaInstructionDecoder{}.Decode(code),-0.0f,0.5f,check);
        for (auto [r,expected] : {std::pair{5u,m},std::pair{6u,s}}) {
            const float value = values[r].value();
            check(expected == nan ? std::isnan(value) : std::bit_cast<uint32_t>(value) == expected);
        }
    }
    for (unsigned dst : {0u,1u}) {
        auto alias = maximum;
        alias[103] = 0x20000101u | (dst<<17);
        alias[104] = 0x080c0100u | dst;
        const auto source = translate(alias,64);
        check(source.contains(peak) && source.contains(dst ? difference :
              "r416 = as_type<uint>(as_type<float>(r412) - as_type<float>(r412))"));
        if (dst) check(source.contains("join428_1 = spill112Kept ? r412 : spill112v1;"));
    }
    auto same = maximum;
    same[103] = 0x200a0100;
    check(translate(same,64).contains("r412 = as_type<uint>(fmax(as_type<float>(r404), as_type<float>(r404)))"));
    auto reject_max = [&](unsigned word, uint32_t value, unsigned stop,
                          std::source_location at = std::source_location::current()) {
        auto bad = maximum;
        bad.at(word) = value;
        check(translate(bad,64,{.stop=stop}).empty(),at);
    };
    reject_max(99,0x060000ff,103);  // only the loop version of v1 survives
    reject_max(103,0x200a0080,103); // inline zero
    reject_max(103,0x200a0004,103); // scratch SGPR
    reject_max(103,0x1e0a0101,103); // minimum
    reject_max(104,0x0a0c0105,104); // reverse subtraction
    for (unsigned writer : {99u,101u}) {
        // A valid new source can still overlap a scalar spill outside
        // the mask VGPR. Check each side independently.
        auto overlap = maximum;
        overlap[writer] = 0x060e00ff;
        overlap[103] = writer == 99 ? 0x200a0107 : 0x200a0f01;
        check(translate(overlap,64).contains(peak));
        overlap.insert(overlap.begin()+25,{0xd7610007,0x10c80});
        check(translate(overlap,64,{.stop=105}).empty());
    }
    for (unsigned n : {103u,104u}) {
        const unsigned dst = n == 103 ? 5 : 6;
        // Missing self-alias, stale loop value, mask spill or absent VGPR.
        for (unsigned r : {dst,7u,8u,9u}) {
            reject_max(n,(maximum[n] & ~255u) | r,n);
            reject_max(n,maximum[n] | (r<<9),n);
        }
        reject_max(n,(maximum[n] & ~(255u<<17)) | (8u<<17),n);
        auto conflict = maximum;
        conflict.insert(conflict.begin()+25,{0xd7610000u | dst,0x10c80});
        check(translate(conflict,64,{.stop=n+2}).empty());
        for (auto [ext,flags] : {std::pair{249u,0x06060600u}, {249u,0x06061400u},
                                 {249u,0x06062600u}, {250u,0xff080000u}}) {
            auto bad = maximum;
            bad[n] = (bad[n] & ~511u) | ext;
            bad[n+1] = flags | (maximum[n] & 255u);
            check(translate(bad,64,{.stop=n}).empty());
        }
    }
    reject_max(84,maximum[84]-1,84); // skip to a consumer
    reject_max(104,0xbefe040a,104);  // restore between MAX and SUB
    reject_max(105,0xbefe0404,105);  // restore before the last use
    reject_max(110,0x14308,109);     // crossed high words
    reject_max(111,0xbefe0404,111);
    reject_max(116,0xbefe0402,116);
    for (unsigned use : {112u,117u}) for (unsigned r : {5u,6u}) {
        auto leak = maximum;
        leak.insert(leak.begin()+use,0x7e000300u | r);
        check(translate(leak,64,{.stop=use}).empty());
    }

    // Empty EXEC can still fall through when ~W supplies inactive bits.
    // At the join neither the old pair nor the replacement low word is
    // available on both paths. The independent local predicate survives.
    for (unsigned r : {4u,5u,106u,107u})
        reject_local(63,0x7e000200u | r,63);
    reject_local(63,select,63); // no SCC proof
    reject_local(63,0xbf860001,63);
    changed = local;
    changed[63] = 0xd5010000;
    for (unsigned r : {4u,106u,10u}) {
        changed[64] = (r<<18) | (129<<9) | 128;
        if (r == 10) check(translate(changed,64).contains("(p92) ? 1u : 0u"));
        else check(translate(changed,64,{.stop=63}).empty());
    }
    // A pending scalar word must drain before either pair is established.
    for (unsigned r : {4u,5u,106u,107u}) for (auto code : {local,reads}) {
        const unsigned at = r < 106 ? 19 : 3;
        if (r < 106) code[14] += 3;
        code.insert(code.begin()+at,{0xf4200000u | (r<<6),0xfa000000,nop});
        check(translate(code,64,{.stop=r < 106 ? 24u : 22u}).empty());
        code[at+2] = 0xbf8cc07f;
        check(!translate(code,64).empty());
    }
    changed = local;
    changed[14] += 2;
    changed.insert(changed.begin()+20,{0xf4200300,0xfa000000}); // unrelated pending s12
    check(translate(changed,64,{.stop=67}).empty());
    changed[65] = 0xbf8cc07f; // only the unconditional wait retires it
    check(!translate(changed,64).empty());

    auto reject_arm = [&](unsigned word, uint32_t op, unsigned stop,
                          std::source_location at = std::source_location::current()) {
        auto code = arm;
        code.at(word) = op;
        check(translate(code,64,{.stop=stop}).empty(),at);
    };
    reject_arm(14,nop,25);        // no independent restore target
    reject_arm(23,nop,24);        // no filtered local copy
    reject_arm(24,0x87fe7e04,24); // swapped operands
    reject_arm(24,0x87fe047f,24); // EXEC high alone
    reject_arm(24,0x87fe057e,24); // high source word
    reject_arm(24,0x87fe0a7e,24); // local copy instead of the OR-NOT pair
    reject_arm(24,0x87fe6a7e,24); // VCC instead of its source
    reject_arm(24,0x8afe047e,24); // complemented predicate
    reject_arm(24,0x87ea047e,24); // VCC destination
    reject_arm(25,narrow,25);     // repeated intersection
    reject_arm(25,0xbf870002,25); // opposite branch
    reject_arm(25,0xbf860003,25); // bypass local restore
    reject_arm(25,0xbf860000,25); // enter the guarded write
    reject_arm(25,0xbf86fffe,25); // return to the intersection
    reject_arm(26,0x081000ff,26); // overwrite spill VGPR
    reject_arm(26,0x080010ff,26); // read spill VGPR
    changed = arm;
    changed[26] = 0xbf8cc07f; // ambiguous wait
    changed[27] = nop;
    check(translate(changed,64,{.stop=26}).empty());
    reject_arm(28,0xbefe0402,14); // expanded before local
    reject_arm(30,0x14108,29);    // original lane before expanded
    reject_arm(32,0x14308,31);    // mixed high word
    reject_arm(33,0xbefe0406,33); // original restore too early
    reject_arm(37,0x10308,36);    // stale expanded lane
    reject_arm(38,0xbefe0402,38); // missing original restore
    reject_arm(39,select,39);     // SCC cannot escape
    reject_arm(39,0xbf860001,39); // VCC is not a wave vote

    // Neither half may be replaced between mask consumers or on the
    // uncertain fallthrough, even if the local result is already live.
    for (unsigned reg : {4u,5u,10u,11u,106u,107u}) {
        for (unsigned word : {24u,25u,28u}) {
            auto code = arm;
            code[14]++;
            if (word == 28) code[25]++;
            code.insert(code.begin()+word,0xbe800380u | (reg<<16));
            check(translate(code,64,{.stop=word}).empty());
        }
    }
    // An unrelated outstanding scalar read may cross the guard with
    // no wait, but each affected word must drain before its first write.
    changed = arm;
    changed[14] += 2;
    changed[39] = 0xbf8cc07f;
    changed.insert(changed.begin()+20,{0xf4200300,0xfa000000}); // s12
    check(!translate(changed,64).empty());
    changed[41] = nop;
    check(translate(changed,64,{.stop=43}).empty());
    for (auto [reg,stop] : {std::pair{2u,32u},{3u,34u},{4u,24u},{5u,24u},
                            {6u,37u},{7u,39u},{10u,8u},{11u,8u}}) {
        auto code = arm;
        const bool local = reg >= 10;
        const unsigned load = local ? 3 : 20;
        if (!local) code[14] += 3;
        code.insert(code.begin()+load,{0xf4200000u | (reg<<6),0xfa000000,nop});
        check(translate(code,64,{.stop=stop}).empty());
        code[load+2] = 0xbf8cc07f;
        check(!translate(code,64).empty());
    }

    // A valid VCC and a free destination alone are insufficient. Exercise
    // a single snapshot, a reassembled pair and the original-only suffix.
    auto single = good;
    single.insert(single.begin()+7,{0xbf048887,select,0x8b8c7e6a});
    check(translate(single,64,{.stop=9}).empty());
    for (unsigned word : {28u,29u}) {
        auto code = masked;
        code[22] = nop; // retain VCC
        code.insert(code.begin()+word,0x8b8c7e6a); // s12:13
        check(translate(code,64,{.stop=word}).empty());
    }
    // A pending write to either destination word must retire before OR-NOT.
    for (unsigned reg : {4u,5u}) {
        auto code = masked;
        code[14] += 2; // keep EXECZ targeting the local restore
        code.insert(code.begin()+20,{0xf4200000u | (reg<<6),0xfa000000});
        code[24] = 0xbf8cc07f;
        check(translate(code,64,{.stop=23}).empty());
        std::swap(code[22],code[24]);
        check(!translate(code,64).empty());
    }
}
