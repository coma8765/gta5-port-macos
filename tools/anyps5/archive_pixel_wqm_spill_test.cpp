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
                if (!message.ends_with(where) && !message.contains(where + " ")) throw;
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
    regs[0xa1b3] = regs[0xa1b4] = 0x302; // position.x in v2
    for (bool varying : {false,true}) for (unsigned limit : {7u,8u}) {
        auto code = masked;
        code[17] = 0xbf048004 | (limit<<8);
        if (varying) {
            code[2] = 0x7d8a0480; // 0 != position.x under expanded EXEC
            code[19] = 0x85ea806a; // VCC = SCC ? VCC : 0
        }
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
    reject_mask(22,0xbeea0404,22); // no general mask copies in the spill interval
    reject_mask(25,0x14108,24); // original lane instead of expanded
    reject_mask(32,0x10308,31); // stale expanded lane instead of original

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
