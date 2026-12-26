#include "native_graph_state.hpp"
#include <bit>
#include <cstdio>

using namespace graph_test;
namespace {
unsigned checks;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
uint64_t word(const State& s, uint64_t addr, unsigned width = 8) {
    uint64_t value = 0;
    std::memcpy(&value,s.page.data()+(addr-data),width);
    return value;
}
void put(State& s, uint64_t addr, uint64_t value) {
    std::memcpy(s.page.data()+(addr-data),&value,8);
}

State seed(unsigned k, unsigned variant = 0) {
    State s;
    s.pc = code + 256*k;
    for (unsigned i = 0; i < 16; ++i) {
        s.r[i] = 0x1122334455667788ull + 8193*i;
        s.lo[i][1] = s.r[i];
        s.hi[i][0] = ~s.r[i];
        s.hi[i][1] = s.r[i] + 0x1234;
    }
    for (size_t i = 0; i < s.page.size(); ++i) s.page[i] = i*83;
    s.r[0] = 3;
    s.r[1] = 5;
    s.r[2] = 0xffffffff12345678ull;
    s.r[3] = data+4800;
    s.r[4] = sp;
    s.r[5] = data+600;
    s.r[6] = data+320;
    s.r[7] = k ? data+4480 : 0xffffffdf;
    s.r[8] = 0x1234567887654321ull;
    s.r[9] = 7;
    s.r[10] = code+3000;
    s.lo[2][0] = 0x3f000000; // 0.5f
    s.lo[3][0] = 0x3f800000; // 1.0f
    const uint64_t next_base = variant == 35 ? 0 : variant == 5 ? code+4 :
                               variant == 6 ? sp : data+4608;
    s.lo[4][0] = std::bit_cast<uint32_t>(float(next_base));
    put(s,data+320,k == 2 ? data+4608 : 0x3fc00000); // 1.5f
    switch (variant) {
    case 0: break;
    case 1: s.cancel = 1; break;
    case 2: s.r[4] = data+4; break;
    case 3: s.r[5] = data+4; break;
    case 4: s.r[5] = data+8193; break;
    case 5: s.r[5] = UINT64_MAX; break;
    case 6: s.r[6] = data+8190; break;
    case 7: s.r[6] = code; break;
    case 8: s.r[6] = sp-8; s.r[8] = 0; break;
    case 9: s.r[6] = sp-8; s.r[8] = code+3000; break;
    case 10: s.r[6] = sp-8; s.r[8] = s.pc+11; break;
    case 11: s.r[6] = sp-8; s.r[8] = data; break;
    case 12: s.r[6] = sp-8; s.r[8] = 1ull<<47; break;
    case 13: s.r[6] = data+4088; break;
    case 14: s.r[4] = data+4096; break;
    case 15: s.r[5] = data+8; break;
    case 16: s.r[4] = 0; break;
    case 17: s.r[7] = data+4481; break;
    case 18: s.r[7] = data+8176; break;
    case 19: s.r[7] = code; break;
    case 20: s.r[7] = data+320; break;
    case 21: s.r[9] = 0; break;
    case 22: s.r[10] = 0; break;
    case 23: s.r[10] = data; break;
    case 24: s.r[10] = code+256; break;
    case 25: s.r[10] = 1ull<<47; break;
    case 26: s.mxcsr = 0x9fc0; break;
    case 27: s.lo[3][0] = 0x40a00000; break;
    case 28: s.r[0] = UINT64_MAX; break;
    case 29: s.flags = 2; break;
    case 30: put(s,data+320,0x7fc01234); break;
    case 31: put(s,data+320,0x7f800001); break;
    case 32: s.r[3] = data+2; break;
    case 33: s.r[3] = data+8192; break;
    case 34: put(s,data+320,code+4); break;
    case 35: put(s,data+320,0); break;
    case 36: s.r[6] = data+4093; break;
    case 37: s.r[7] = data+4080; break;
    case 38: s.r[6] = data+8160; break;
    case 39: s.r[4] = data+4099; break;
    default:
        if (variant < 73) s.r[5] = sp-16+(variant-40);
        else s.r[6] = sp-16+(variant-73);
    }
    return s;
}

using Runner = Stats (*)(State&,Run);
Stats compare(Runner run, const State& initial, Run cfg) {
    auto a = initial, b = initial;
    const auto expected = ordinary(a,cfg);
    const auto actual = run(b,cfg);
    if (!(a == b) || expected.path != actual.path) {
        std::fprintf(stderr,"case %u, fixture %llu, budget %llu, stop %llu, service %llu, "
                     "cancel %u, retired %llu/%llu, blocks %llu/%llu, exit %llu/%llu\n",
                     checks,(initial.pc-code)/256,cfg.budget,cfg.stop,cfg.service,cfg.cancel_at,
                     a.retired,b.retired,a.blocks,b.blocks,a.pc-code,b.pc-code);
        throw std::runtime_error("ordinary/graph mismatch");
    }
    ++checks;
    return actual;
}

void independent(Runner run, unsigned k) {
    auto s = seed(k);
    const auto start = s.pc;
    const auto stats = run(s,{});
    constexpr unsigned steps[]{68,70,75,12,7,10,65,15,14,50};
    constexpr unsigned blocks[]{25,25,20,4,4,4,20,4,4,20};
    constexpr unsigned exits[]{15,100,100,128,3000,128,109,160,128,109};
    require(s.pc == (k == 4 ? code : start)+exits[k] && s.retired == steps[k] &&
            s.blocks == blocks[k],"incorrect normal exit");
    require(stats.regions && stats.blocks == s.blocks && stats.steps == s.retired,"graph inactive");
    if (!k) {
        uint32_t a = 3, b = 0, prev = 0;
        for (int i = 5; i; --i) {
            prev = a;
            b = i%2 ? a+0x12345678u : a-0x12345678u;
            a = b+0xffffffdfu;
        }
        require(s.r[0] == a && !s.r[1] && s.r[3] == b && s.r[4] == sp &&
                word(s,sp-8) == code+11 && word(s,s.r[6]) == s.r[8] &&
                word(s,s.r[5]-8,4) == b && word(s,s.r[5]-4,4) == prev &&
                s.flags == (0x46u + unsigned(a < b)), "incorrect CALL/RET state");
    } else if (k == 1) {
        require(s.r[0] == 0x1234567a && !s.r[1] && word(s,s.r[7],4) == 0x40000000 &&
                word(s,s.r[7]+32,4) == 0x3fc00000 && s.modified == 3 &&
                s.hi[0][0] == word(s,s.r[6]+16) && !s.hi[1][0] && !s.hi[1][1],"vector result");
    } else if (k == 2) {
        require(s.r[4] == data+4800 && s.r[5] == data+4608 && word(s,data+4604,4) == 3 &&
                word(s,data+4792) == 3, "stale stack base");
    } else if (k == 9) {
        const auto initial = seed(k);
        require(s.modified == 0x106 && s.lo[8][0] == 0x3fc00000 && !s.lo[8][1] &&
                s.lo[1][0] == word(initial,s.r[6]+8) && !s.lo[1][1] &&
                !std::memcmp(s.hi[8],initial.hi[8],16) && !std::memcmp(s.hi[1],initial.hi[1],16) &&
                !s.hi[2][0] && !s.hi[2][1] && word(s,s.r[7],4) == 0x40200000 &&
                word(s,s.r[7]+8) == s.lo[1][0], "scalar loads and helper");
    } else if (k == 5) {
        require(s.r[5] == data+4608 && word(s,data+4604,4) == 0x12345678 &&
                word(s,data+596,4) == 3,"implicit RBP update");
    }
}

void exercise(Runner run) {
    {
        auto prefix = seed(10);
        prefix.hi[0][0] = 0;
        prefix.hi[0][1] = 1ull << 63;
        auto expected = prefix;
        expected.lo[8][0] = word(prefix,prefix.r[6],4);
        expected.lo[8][1] = 0;
        expected.modified = 1u << 8;
        expected.r[0] = prefix.r[2];
        expected.pc += 35;
        expected.retired = 3;
        expected.blocks = 2;
        compare(run,prefix,{});
        const auto stats = run(prefix,{});
        require(prefix == expected && stats.regions == 1 && stats.blocks == 2 && stats.steps == 3,
                "VAES refusal lost prefix state or charged the declined operation");
        // Re-enter at the failing interior PC as the engine does before
        // falling back. Charges and dirty bits are per dispatch.
        expected.retired = 0;
        expected.modified = 0;
        expected.blocks = 1;
        run(prefix,{});
        require(prefix == expected,"VAES retry advanced or changed guest state");
    }
    for (unsigned k = 0; k < 10; ++k) {
        independent(run,k);
        auto normal = seed(k);
        ordinary(normal,{});
        // A second dispatch starts at every cold interior budget cut.
        for (unsigned cut = 1; cut < normal.retired; ++cut) {
            auto partial = seed(k);
            ordinary(partial,{.budget=cut});
            require(partial.retired == cut,"missing budget split");
            compare(run,partial,{});
            compare(run,partial,{.budget=1});
        }
        for (unsigned v = 0; v < (k ? 40 : 106); ++v) {
            auto s = seed(k,v);
            for (unsigned b = 0; b < 80; ++b) compare(run,s,{.budget=b});
            compare(run,s,{.budget=UINT64_MAX});
            for (unsigned off = 0; off < 161; ++off) {
                compare(run,s,{.stop=s.pc+off});
                compare(run,s,{.service=s.pc+off});
            }
            for (unsigned n = 1; n <= 26; ++n) compare(run,s,{.cancel_at=n});
            compare(run,s,{.mutate=true});
            compare(run,s,{.protect=true});
            compare(run,s,{.fence=data+8});
            compare(run,s,{.fence=data+4100});
            compare(run,s,{}); // Protection and retirement invalidations must restore access.
            if (!k) {
                s.pc += 11;
                for (unsigned b = 0; b < 40; ++b) compare(run,s,{.budget=b});
            }
        }
    }
    auto fault = [run](unsigned k, unsigned variant, Run cfg, unsigned retired, unsigned offset) {
        auto s = seed(k,variant);
        const auto start = s.pc;
        const auto page = s.page;
        run(s,cfg);
        if (s.pc != start+offset || s.retired != retired)
            std::fprintf(stderr,"fault fixture %u variant %u retired %llu at %llu\n",k,variant,s.retired,s.pc-start);
        require(s.pc == start+offset && s.retired == retired,"wrong fault boundary");
        if (k == 1) {
            require(s.modified == (retired == 0 ? 0 : retired == 1 ? 1 : 3),"partial vector commit");
            require(s.page == page,"failed vector store changed memory");
        }
    };
    fault(1,0,{.fence=data+8},0,0);
    fault(1,0,{.fence=data+4100},8,80);
    fault(1,0,{.protect=true},8,80);
    fault(1,17,{},8,80);
    fault(1,26,{},1,4);
    fault(2,32,{},10,70);
    fault(3,21,{},6,64);
    fault(5,35,{},5,64);
    auto s = seed(9);
    s.r[6] = data+8188;
    run(s,{});
    require(s.retired == 2 && s.pc == code+9*256+32 && s.modified == 0x100,
            "narrow last-page load");
    s = seed(9,26);
    run(s,{});
    require(s.retired == 4 && s.pc == code+9*256+64 && s.modified == 0x102,
            "dirty loads before helper refusal");
    s = seed(1,27);
    run(s,{});
    require(s.r[0] == uint32_t(2u-0x12345678u),"FP compare false branch");
    s = seed(3,28);
    const auto input = word(s,s.r[7],4);
    const auto previous = s.r[3];
    run(s,{});
    require(s.r[0] == 0x12345678u/7 && s.r[1] == input && s.r[2] == (0x12345678u%7)*3 &&
            s.r[3] == ((previous & ~255ull)|1) &&
            word(s,s.r[7],4) == uint32_t(input+s.r[2]),"ADC/CMOV/DIV results");
    s = seed(0,9);
    run(s,{});
    require(s.pc == code+3000 && s.r[4] == sp && s.r[1] == 5, "changed return ignored");
    s = seed(0,8);
    run(s,{});
    require(s.pc == code+89 && s.r[4] == sp-8 && s.r[1] == 5, "invalid return committed");
    s = seed(0);
    run(s,{.cancel_at=1});
    require(s.cancel && s.retired == 3 && s.blocks == 1 && s.pc == code+64, "mid-loop cancel");
    s = seed(0);
    run(s,{.mutate=true});
    require(s == seed(0), "stale text");
}

void scalar_paths(Runner run) {
    constexpr uint64_t first = 0xaabbccdd3fc00000ull, second = 0x7654321040200000ull;
    for (bool narrow : {false, true}) for (bool redefine : {false, true}) {
        auto s = seed(11);
        s.r[1] = narrow;
        s.r[2] = redefine;
        s.r[10] = sp;
        s.lo[8][0] = ~first;
        put(s,s.r[6],first);
        put(s,s.r[3],second);
        for (bool alias : {false, true}) {
            auto initial = s;
            if (alias) initial.r[7] = initial.r[6];
            auto a = initial;
            const auto stats = run(a,{});
            const auto middle = uint32_t(alias ? second : first);
            const auto final = redefine ? second : middle;
            require(a.retired == (redefine ? 19 : 18) && a.blocks == 7 && a.pc == s.pc+224 &&
                    stats.regions == 1 && stats.blocks == a.blocks && stats.steps == a.retired &&
                    stats.groups == 1 && !stats.misses, "inactive scalar graph");
            require(word(a,a.r[7]) == (narrow ? uint32_t(second) : second) &&
                    word(a,sp-8) == middle && word(a,a.r[7]+8) == final &&
                    a.lo[8][0] == final && !a.lo[8][1] && !std::memcmp(a.hi[8],s.hi[8],16) &&
                    a.modified == 0x104 && a.lo[2][0] == (alias ? 0x40600000 : 0x40200000),
                    "wrong scalar join or FP barrier");
            for (unsigned cut = 0; cut <= a.retired; ++cut) {
                compare(run,initial,{.budget=cut});
                if (cut && cut < a.retired) {
                    auto resumed = initial;
                    run(resumed,{.budget=cut});
                    compare(run,resumed,{});
                }
            }
            for (unsigned n = 1; n <= 7; ++n) compare(run,initial,{.cancel_at=n});
        }
        for (Run cfg : {Run{.protect=true},Run{.fence=data+4100},Run{.fence=data+8},
                        Run{.stop=s.pc+96},Run{.service=s.pc+192}}) compare(run,s,cfg);
        auto refused = s;
        refused.mxcsr = 0x9fc0;
        compare(run,refused,{});
        run(refused,{});
        require(refused.pc == s.pc+128 && refused.retired == 11 &&
                refused.modified == 0x100 && refused.lo[8][0] == uint32_t(first),
                "lost scalar before declined FP helper");
        // Fail the new RSP proof after a pending load and cancel before
        // ordinary execution can overwrite it.
        auto miss = s;
        miss.r[10] = data+4;
        compare(run,miss,{});
        compare(run,miss,{.cancel_at=3});
        const auto stats = run(miss,{.cancel_at=3});
        require(stats.misses == 1 && miss.pc == s.pc+96 && miss.retired == 8 &&
                miss.lo[8][0] == (narrow ? uint32_t(second) : second), "lost scalar on proof miss");
        // A failed four- or eight-byte replacement must publish the previous
        // full-width value. A refused store must publish its actual source.
        for (bool store : {false, true}) {
            auto fault = s;
            if (store) fault.r[7] = data+8188;
            else fault.r[3] = data+8192-(narrow ? 3 : 7);
            compare(run,fault,{});
            const auto stats = run(fault,{});
            require(fault.pc == s.pc+(store ? 64 : narrow ? 12 : 32) &&
                    fault.retired == (store ? 5 : 3) && stats.steps == fault.retired &&
                    fault.modified == 0x100 && fault.page == s.page && !fault.lo[8][1] &&
                    fault.lo[8][0] == (store ? (narrow ? uint32_t(second) : second) : first),
                    "scalar fault lost committed prefix");
        }
    }
}

void fixed_reads(Runner run) {
    constexpr auto slot = data+8184;
    for (bool alias : {false,true}) for (uint64_t input : {0x1234567887654321ull,0x8877665544332211ull}) {
        auto s = seed(12);
        put(s,slot,input);
        s.r[7] = alias ? slot : data+1024;
        s.r[8] = ~input;
        // Read the old value, store through RDI, then read both halves again.
        auto expected = s;
        expected.r[0] = input;
        put(expected,s.r[7],s.r[8]);
        expected.r[2] = word(expected,slot+4,4);
        expected.lo[8][0] = word(expected,slot,4);
        expected.lo[8][1] = 0;
        expected.modified = 1u<<8;
        put(expected,s.r[6],expected.lo[8][0]);
        expected.r[9] = word(expected,data+4093);
        expected.pc += 128;
        expected.retired = 11;
        expected.blocks = 4;
        for (unsigned cut = 0; cut <= 11; ++cut) compare(run,s,{.budget=cut});
        for (unsigned n = 1; n <= 4; ++n) compare(run,s,{.cancel_at=n});
        for (Run cfg : {Run{.stop=s.pc+64},Run{.service=s.pc+32},Run{.mutate=true},
                        Run{.fence=data+8},Run{.fence=data+4100},Run{.protect=true},Run{}})
            compare(run,s,cfg);
        auto changed = s;
        run(changed,{.protect=true});
        if (alias) {
            require(changed.pc==s.pc+39 && changed.retired==3 && changed.r[0]==input &&
                    changed.page==s.page && changed.lo[8][0]==word(s,data+4088) &&
                    !changed.lo[8][1] && changed.modified==0x100,"protected store lost fixed read");
        } else {
            require(changed==expected,"mixed readable pages rejected fixed load");
        }
        changed = s;
        run(changed,{.fence=data+4100});
        require(changed.pc==s.pc+32 && changed.retired==2 && changed.r[0]==s.r[0] &&
                changed.modified==0x100 && changed.lo[8][0]==word(s,data+4088),
                "fenced fixed load lost pending scalar");
        changed = s;
        const auto stats = run(changed,{});
        require(changed==expected && stats.regions==1 && stats.steps==11 && stats.blocks==4,
                "fixed reads missed alias or permission restoration");
    }

    const auto s = seed(13);
    auto crossing = s;
    compare(run,s,{.fence=data+4100});
    run(crossing,{.fence=data+4100});
    require(crossing.pc==s.pc+32 && crossing.retired==2 && crossing.r[9]==s.r[9],
            "crossing read bypassed second-page fence");
    // Reuse the same address after rollback with a new backing and rights.
    unsigned iteration = 0;
    for (unsigned permissions : {6u,0u,5u,2u,4u,6u,6u}) {
        Run cfg{.extra_permissions=permissions,.extra_value=0xfedcba9876543200ull + ++iteration};
        if (iteration==6) cfg.fence = data+8193;
        compare(run,s,cfg);
        auto result = s;
        run(result,cfg);
        const bool readable = !cfg.fence && (permissions==4 || permissions==6);
        require(result.pc==s.pc+(readable ? 128 : 96) && result.retired==(readable ? 8 : 6) &&
                result.r[3]==(readable ? cfg.extra_value : s.r[3]) &&
                result.r[1]==word(s,data+4092,4) && result.r[9]==word(s,data+4094) &&
                result.lo[8][0]==word(s,slot) && result.modified==0x100 && result.page==s.page,
                "fixed read used a stale, executable or denied mapping");
    }
}

void offset_paths(Runner run) {
    auto s = seed(6);
    auto stats = run(s,{});
    require(stats.probes == 5 && stats.refreshes == 4 && stats.reuses == 15 &&
            stats.groups == 20 && !stats.misses && s.r[4] == sp-40 && word(s,sp-56) == 3,
            "unbalanced stack loop");
    s = seed(7);
    stats = run(s,{});
    require(stats.probes == 1 && !stats.refreshes && stats.reuses == 3 && stats.groups == 4 &&
            s.r[4] == sp-32 && word(s,sp-64) == 3, "shared offset path");
    s = seed(7);
    s.r[1] = 4;
    compare(run,s,{});
    stats = run(s,{});
    require(stats.probes == 2 && stats.refreshes == 1 && stats.reuses == 2 &&
            stats.groups == 4 && s.r[4] == sp && word(s,sp-32) == 3, "incompatible offset path");
    // The full refreshed span crosses the upper bound. Its two actual
    // stack operands fit, so ordinary dispatch must complete the program.
    s = seed(7);
    s.r[1] = 4;
    s.r[4] = data+8192;
    compare(run,s,{});
    stats = run(s,{});
    require(stats.misses == 1 && stats.blocks == 2 && stats.steps == 7 &&
            s.retired == 14 && s.r[0] == 4 && s.pc == code+7*256+160, "overwide refresh");
    for (Run cfg : {Run{.protect=true},Run{.fence=data+4100}}) {
        s = seed(8);
        compare(run,s,cfg);
        stats = run(s,cfg);
        require(stats.probes == 2 && stats.refreshes == 1 && stats.misses == 1 &&
                stats.reuses == 1 && stats.groups == 2 && stats.blocks == 2 && stats.steps == 7 &&
                s.retired == 8 && s.blocks == 3 && s.r[0] == 4 && s.pc == code+8*256+66,
                "failed refresh did not resume ordinary destination");
        cfg.cancel_at = 2;
        compare(run,seed(8),cfg);
        cfg.cancel_at = 0;
        for (unsigned b = 0; b <= 16; ++b) {
            cfg.budget = b;
            compare(run,seed(8),cfg);
        }
    }
}

void prefix_paths() {
    // The counter is injected only beside record_entry in specialized code.
    // Ensure every synthetic graph actually admits a copy on the normal path.
    for (unsigned k = 0; k < 15; ++k) {
        auto s = seed(k);
        if (k == 11) s.r[10] = sp;
        require(compare(prefix,s,{}).copies > 0,"inactive prefix fixture");
        if (k >= 10) {
            auto full = s;
            Run cfg{.extra_permissions=k == 13 ? 6u : 0u};
            ordinary(full,cfg);
            for (unsigned b = 0; b <= full.retired; ++b) {
                auto cut = cfg;
                cut.budget = b;
                compare(prefix,s,cut);
            }
            for (unsigned n = 1; n <= full.blocks; ++n) {
                auto cancel = cfg;
                cancel.cancel_at = n;
                compare(prefix,s,cancel);
            }
            for (unsigned off = 0; off < 224; ++off) {
                compare(prefix,s,{.stop=s.pc+off});
                compare(prefix,s,{.service=s.pc+off});
            }
        }
        require(!compare(prefix,s,{.stop=s.pc}).copies,"entered stopped prefix");
        require(!compare(prefix,s,{.service=s.pc}).copies,"entered service prefix");
        require(!compare(prefix,s,{.mutate=true}).copies,"entered stale prefix");
        s.cancel = 1;
        require(!compare(prefix,s,{}).copies,"entered cancelled prefix");
    }
    // The first trip through CALL/RET takes the selected odd arm. The
    // second trip falls through to canonical code at its even arm. Later
    // visits to either root must stay canonical until this graph exits.
    auto s = seed(0);
    require(compare(prefix,s,{}).copies == 7,"loop restarted selected path");
    require(compare(prefix,s,{.budget=19}).copies == 7,"exact prefix budget declined");
    require(!compare(prefix,s,{.budget=18}).copies,"short prefix budget admitted");
    for (unsigned n = 1; n <= 7; ++n)
        require(compare(prefix,s,{.cancel_at=n}).copies == n,"cancellation crossed prefix guard");
    s.r[1] = 4;
    require(compare(prefix,s,{}).copies == 2,"missed first branch divergence");
    require(compare(prefix,seed(0,8),{}).copies == 4,"invalid RET bypassed selected code");
    require(compare(prefix,seed(8),{.protect=true}).copies == 2,"refresh admitted inaccessible copy");
    auto partial = seed(10);
    partial.hi[0][0] = 0;
    partial.hi[0][1] = 1ull << 63;
    require(compare(prefix,partial,{}).copies == 2,"partial VAES refusal bypassed selected code");
}

void shared_returns() {
    const auto base = code + 14*256;
    for (bool second : {false,true}) {
        const auto natural = base + (second ? 37 : 5);
        const auto other = base + (second ? 5 : 37);
        for (auto target : std::array<uint64_t,5>{natural, other, code+3000, data, 0}) {
            auto initial = seed(14);
            initial.pc = base + (second ? 32 : 0);
            // The callee overwrites the actual guest return slot, even when
            // it chooses a different validated continuation in this graph.
            initial.r[6] = sp-8;
            initial.r[8] = target;
            for (unsigned budget = 0; budget <= 8; ++budget)
                compare(prefix,initial,{.budget=budget});
            for (unsigned n = 1; n <= 4; ++n)
                compare(prefix,initial,{.cancel_at=n});
            for (unsigned off = 0; off < 100; ++off) {
                compare(prefix,initial,{.stop=base+off});
                compare(prefix,initial,{.service=base+off});
            }
            compare(prefix,initial,{.fence=sp-8});
            const auto stats = compare(prefix,initial,{});
            require(stats.copies == (target == natural ? (second ? 3u : 4u) : 2u),
                    "RET followed unselected prefix");
            auto s = initial;
            prefix(s,{});
            require(word(s,sp-8) == target,"RET lost guest slot write");
            if (target == natural || target == other) {
                require(s.pc == base+128 && s.r[4] == sp && s.retired == 7 && s.blocks == 4 &&
                        s.r[0] == (target == base+5 ? 4u : 3u) &&
                        s.r[2] == (target == base+37 ? 0x12345677ull : initial.r[2]),
                        "incorrect shared RET continuation");
            } else if (target == code+3000) {
                require(s.pc == target && s.retired == 3 && s.r[4] == sp,
                        "unexpected executable RET target lost");
            } else {
                require(s.pc == base+67 && s.retired == 2 && s.r[4] == sp-8,
                        "invalid RET did not leave exact prefix");
            }
        }
    }
}
}

int main() try {
    exercise(selected);
    exercise(granted);
    exercise(offset);
    exercise(prefix);
    for (Runner run : {offset, prefix}) {
        offset_paths(run);
        scalar_paths(run);
        fixed_reads(run);
    }
    prefix_paths();
    shared_returns();
    std::printf("%u ordinary/graph comparisons\n",checks);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_graph %s\n",e.what());
    return 1;
}
