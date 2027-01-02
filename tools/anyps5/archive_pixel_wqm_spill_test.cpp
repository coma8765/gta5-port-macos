#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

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
