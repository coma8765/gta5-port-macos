#include "native_graph_state.hpp"
#include <bit>
#include <cstdio>

using namespace graph_test;
namespace {
unsigned checks;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
bool cleared(const State& s, unsigned reg) {
    return !s.hi[reg][0] && !s.hi[reg][1];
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
void compare(Runner run, const State& initial, Run cfg) {
    auto a = initial, b = initial;
    ordinary(a,cfg);
    run(b,cfg);
    if (!(a == b)) {
        std::fprintf(stderr,"case %u, fixture %llu, budget %llu, stop %llu, service %llu, "
                     "cancel %u, retired %llu/%llu, blocks %llu/%llu, exit %llu/%llu\n",
                     checks,(initial.pc-code)/256,cfg.budget,cfg.stop,cfg.service,cfg.cancel_at,
                     a.retired,b.retired,a.blocks,b.blocks,a.pc-code,b.pc-code);
        throw std::runtime_error("ordinary/graph mismatch");
    }
    ++checks;
}

// Compare link stats as well as state. A correct register result alone
// can hide a missed admission, double charge or stale stack refresh count.
void accounting_paths() {
    auto check = [](const State& s, Run cfg) {
        struct Pair { Runner control, run; };
        constexpr Pair pairs[]{{selected, accounted}, {granted, accounted_granted},
                               {lazy_offset, accounted_lazy_offset}};
        for (const auto& [control, run] : pairs) {
            auto a = s, b = s;
            const auto expected = control(a,cfg);
            const auto actual = run(b,cfg);
            require(a == b && expected == actual, "graph edge accounting mismatch");
            ++checks;
        }
    };
    for (unsigned k = 0; k <= 22; ++k) {
        auto s = seed(k);
        if (k == 11) s.r[10] = sp;
        for (unsigned n = 0; n <= 80; ++n) {
            check(s,{.budget=n});
            check(s,{.budget=UINT64_MAX,.cancel_at=n});
        }
        check(s,{.fence=data+8});
        check(s,{.fence=data+4100});
        check(s,{.protect=true});
        check(s,{.stop=s.pc+32});
        check(s,{.service=s.pc+64});
    }
    auto alternate = seed(0);
    alternate.pc += 11;
    for (unsigned n = 0; n <= 70; ++n) check(alternate,{.budget=n});
    // The even arm uses only 32 bytes. Its shared 40-byte grant must
    // admit an exact fit and fall back one byte below the mapping.
    for (unsigned span : {39, 40}) {
        auto s = seed(7);
        s.r[1] = 4;
        s.r[4] = data+span;
        check(s,{});
        check(s,{.cancel_at=2});
        compare(accounted_granted,s,{});
        const auto stats = accounted_granted(s,{});
        require(stats.regions == (span == 40) && s.retired == 14 && s.blocks == 4 &&
                s.pc == code+7*256+160, "shared grant admission boundary");
    }
    auto refresh = seed(7);
    refresh.r[1] = 4;
    refresh.r[4] = data+8192;
    check(refresh,{});
    check(refresh,{.cancel_at=2});
    // The short arm takes three blocks and four charges to the join.
    // The longer arm takes only two blocks but seven charges.
    for (unsigned arm = 0; arm < 2; ++arm) {
        auto s = seed(23);
        s.r[1] = arm;
        const unsigned steps = arm ? 7 : 4, blocks = arm ? 2 : 3;
        for (unsigned n = 0; n <= steps+2; ++n) check(s,{.budget=n});
        for (Runner run : {accounted, accounted_granted, accounted_lazy_offset}) {
            for (Run cfg : {Run{.budget=steps}, Run{.cancel_at=blocks},
                            Run{.budget=UINT64_MAX,.fence=s.r[6]}}) {
                compare(run,s,cfg);
                auto result = s;
                const auto stats = run(result,cfg);
                require(result.pc == s.pc+64 && result.retired == steps &&
                        result.blocks == blocks+bool(cfg.fence) && stats.regions == 1 &&
                        stats.steps == steps && stats.blocks == result.blocks,
                        "mismatched distance at diamond join");
            }
        }
    }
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
                cleared(s,8) && cleared(s,1) &&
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
        expected.hi[8][0] = expected.hi[8][1] = 0;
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
    const auto initial = s;
    run(s,{});
    require(s.retired == 2 && s.pc == code+9*256+32 && s.modified == 0x100 && cleared(s,8) &&
            !std::memcmp(s.hi[1],initial.hi[1],16),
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

void scalar_paths() {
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
            const auto stats = offset(a,{});
            const auto middle = uint32_t(alias ? second : first);
            const auto final = redefine ? second : middle;
            require(a.retired == (redefine ? 19 : 18) && a.blocks == 7 && a.pc == s.pc+224 &&
                    stats.regions == 1 && stats.blocks == a.blocks && stats.steps == a.retired &&
                    stats.groups == 1 && !stats.misses, "inactive scalar graph");
            require(word(a,a.r[7]) == (narrow ? uint32_t(second) : second) &&
                    word(a,sp-8) == middle && word(a,a.r[7]+8) == final &&
                    a.lo[8][0] == final && !a.lo[8][1] && cleared(a,8) &&
                    a.modified == 0x104 && a.lo[2][0] == (alias ? 0x40600000 : 0x40200000),
                    "wrong scalar join or FP barrier");
            for (unsigned cut = 0; cut <= a.retired; ++cut) {
                compare(offset,initial,{.budget=cut});
                if (cut && cut < a.retired) {
                    auto resumed = initial;
                    offset(resumed,{.budget=cut});
                    compare(offset,resumed,{});
                }
            }
            for (unsigned n = 1; n <= 7; ++n) compare(offset,initial,{.cancel_at=n});
        }
        for (Run cfg : {Run{.protect=true},Run{.fence=data+4100},Run{.fence=data+8},
                        Run{.stop=s.pc+96},Run{.service=s.pc+192}}) compare(offset,s,cfg);
        auto refused = s;
        refused.mxcsr = 0x9fc0;
        compare(offset,refused,{});
        offset(refused,{});
        require(refused.pc == s.pc+128 && refused.retired == 11 &&
                refused.modified == 0x100 && cleared(refused,8) && refused.lo[8][0] == uint32_t(first),
                "lost scalar before declined FP helper");
        // Fail the new RSP proof after a pending load and cancel before
        // ordinary execution can overwrite it.
        auto miss = s;
        miss.r[10] = data+4;
        compare(offset,miss,{});
        compare(offset,miss,{.cancel_at=3});
        const auto stats = offset(miss,{.cancel_at=3});
        require(stats.misses == 1 && miss.pc == s.pc+96 && miss.retired == 8 &&
                cleared(miss,8) && miss.lo[8][0] == (narrow ? uint32_t(second) : second), "lost scalar on proof miss");
        // A failed four- or eight-byte replacement must publish the previous
        // full-width value. A refused store must publish its actual source.
        for (bool store : {false, true}) {
            auto fault = s;
            if (store) fault.r[7] = data+8188;
            else fault.r[3] = data+8192-(narrow ? 3 : 7);
            compare(offset,fault,{});
            const auto stats = offset(fault,{});
            require(fault.pc == s.pc+(store ? 64 : narrow ? 12 : 32) &&
                    fault.retired == (store ? 5 : 3) && stats.steps == fault.retired &&
                    fault.modified == 0x100 && fault.page == s.page && !fault.lo[8][1] && cleared(fault,8) &&
                    fault.lo[8][0] == (store ? (narrow ? uint32_t(second) : second) : first),
                    "scalar fault lost committed prefix");
        }
    }
}

void mixed_paths(Runner run, Runner control) {
    auto check = [&](const State& initial, Run cfg = {}) {
        auto a = initial, b = initial, c = initial;
        ordinary(a,cfg);
        const auto before = control(b,cfg);
        const auto after = run(c,cfg);
        require(c == a && c == b && before == after, "mixed slot changed state or accounting");
        ++checks;
        return c;
    };
    auto cuts = [&](const State& s, unsigned steps, unsigned blocks) {
        for (unsigned n = 0; n <= steps; ++n) {
            auto partial = check(s,{.budget=n});
            if (n && n < steps) check(partial);
        }
        for (unsigned n = 1; n <= blocks; ++n) check(s,{.cancel_at=n});
        check(s,{.service=s.pc+64});
        check(s,{.stop=s.pc+32});
        check(s,{.mutate=true});
    };
    constexpr uint64_t first = 0x567889abcdef0123ull, second = 0x112233443fc00000ull;
    constexpr uint64_t last = 0x9988776640200000ull;
    for (bool narrow : {false,true}) {
        auto s = seed(24);
        s.r[0] = data+6144;
        s.r[1] = narrow;
        s.r[2] = data+1024;
        s.r[3] = data+1280;
        s.r[7] = data+512;
        put(s,s.r[6],first);
        put(s,s.r[6]+8,~first);
        put(s,s.r[3],second);
        put(s,s.r[2],last);
        put(s,s.r[2]+8,~last);
        const auto middle = narrow ? uint32_t(second) : second;
        for (bool alias : {false,true}) {
            auto initial = s;
            if (alias) initial.r[2] = initial.r[7];
            cuts(initial,16,6);
            const auto result = check(initial);
            const uint64_t lo = alias ? middle : last, hi = alias ? 0 : ~last;
            const auto dst = s.r[7];
            require(result.pc == s.pc+192 && result.blocks == 6 && result.retired == 16 &&
                    result.modified == 0x104 && cleared(result,8) && cleared(result,2) &&
                    result.lo[8][0] == lo && result.lo[8][1] == hi &&
                    word(result,dst) == middle && !word(result,dst+8) &&
                    word(result,s.r[0]) == lo && word(result,s.r[0]+8) == hi &&
                    word(result,dst+16,4) == uint32_t(lo) && word(result,dst+20) == lo &&
                    word(result,dst+28,4) == word(s,dst+28,4) &&
                    word(result,dst+32) == lo && word(result,dst+40) == hi &&
                    uint32_t(result.lo[2][0]) == (alias ? 0x40200000u : 0x40600000u),
                    "mixed-width forwarding, alias or FP barrier");
        }
        auto fault = [&](const State& input, Run cfg, unsigned steps, unsigned offset,
                         uint64_t lo, uint64_t hi) {
            auto r = check(input,cfg);
            require(r.retired == steps && r.pc == s.pc+offset && r.modified == 0x100 &&
                    cleared(r,8) && r.lo[8][0] == lo && r.lo[8][1] == hi,
                    "mixed slot lost precise fault state");
            return r;
        };
        // A denied first read must leave both poisoned banks untouched.
        auto bad = s;
        bad.r[6] = data+4089;
        require(check(bad).retired == 16,"crossing read declined");
        auto denied = check(bad,{.fence=data+4100});
        require(!denied.retired && denied.pc == s.pc && !denied.modified &&
                denied.hi[8][1] == s.hi[8][1] && denied.page == s.page,"first load clobbered state");
        bad = s;
        bad.r[3] = data+s.page.size()-(narrow ? 4 : 8);
        require(check(bad).retired == 16,"exact scalar read declined");
        ++bad.r[3];
        fault(bad,{},3,narrow ? 8 : 32,first,~first);
        // A crossing store cannot partially update the first page.
        bad = s;
        bad.r[7] = data+4089;
        require(check(bad).retired == 16,"crossing store declined");
        for (Run cfg : {Run{.protect=true},Run{.fence=data+4100}}) {
            denied = fault(bad,cfg,5,64,middle,0);
            require(denied.page == s.page,"partial vector store");
        }
        for (bool misaligned : {false,true}) {
            bad = s;
            bad.r[2] = misaligned ? s.r[2]+1 : data+s.page.size();
            denied = fault(bad,{},6,68,middle,0);
            require(word(denied,s.r[7]) == middle,"aligned replacement lost prior store");
            bad = s;
            bad.r[0] += misaligned;
            denied = fault(bad,{.protect=!misaligned},8,96,last,~last);
            require(word(denied,bad.r[0]) == word(bad,bad.r[0]),"aligned store ignored fault");
        }
        // Refuse a 4- or 8-byte store after a successful aligned store.
        bad = s;
        bad.r[7] = data+s.page.size()-16;
        fault(bad,{},9,100,last,~last);
        bad.r[7] -= 8;
        fault(bad,{},11,128,last,~last);
        bad = s;
        bad.mxcsr = 0x9fc0;
        fault(bad,{},13,160,last,~last);
    }
    auto wide = seed(25);
    cuts(wide,10,5);
    const auto result = check(wide);
    const auto dst = wide.r[7];
    require(result.retired == 10 && result.modified == 0x100 &&
            word(result,dst+32) == word(wide,wide.r[6]) && !word(result,dst+48) &&
            !word(result,dst+56) && word(result,dst+64) == word(wide,wide.r[3]) &&
            result.hi[8][0] == word(wide,wide.r[3]+16) && result.hi[8][1] == word(wide,wide.r[3]+24),
            "wide operation observed a stale vector or lost YMMH");
    wide.pc += 128;
    const auto entered = check(wide);
    require(entered.retired == 2 && !entered.modified && word(entered,dst+64) == wide.lo[8][0] &&
            word(entered,dst+72) == wide.lo[8][1],"public root reused an uninitialized slot");
}

void fixed_reads() {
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
        expected.hi[8][0] = expected.hi[8][1] = 0;
        expected.modified = 1u<<8;
        put(expected,s.r[6],expected.lo[8][0]);
        expected.r[9] = word(expected,data+4093);
        expected.pc += 128;
        expected.retired = 11;
        expected.blocks = 4;
        for (unsigned cut = 0; cut <= 11; ++cut) compare(offset,s,{.budget=cut});
        for (unsigned n = 1; n <= 4; ++n) compare(offset,s,{.cancel_at=n});
        for (Run cfg : {Run{.stop=s.pc+64},Run{.service=s.pc+32},Run{.mutate=true},
                        Run{.fence=data+8},Run{.fence=data+4100},Run{.protect=true},Run{}})
            compare(offset,s,cfg);
        auto changed = s;
        offset(changed,{.protect=true});
        if (alias) {
            require(changed.pc==s.pc+39 && changed.retired==3 && changed.r[0]==input &&
                    changed.page==s.page && changed.lo[8][0]==word(s,data+4088) &&
                    !changed.lo[8][1] && cleared(changed,8) && changed.modified==0x100,"protected store lost fixed read");
        } else {
            require(changed==expected,"mixed readable pages rejected fixed load");
        }
        changed = s;
        offset(changed,{.fence=data+4100});
        require(changed.pc==s.pc+32 && changed.retired==2 && changed.r[0]==s.r[0] &&
                changed.modified==0x100 && cleared(changed,8) && changed.lo[8][0]==word(s,data+4088),
                "fenced fixed load lost pending scalar");
        changed = s;
        const auto stats = offset(changed,{});
        require(changed==expected && stats.regions==1 && stats.steps==11 && stats.blocks==4,
                "fixed reads missed alias or permission restoration");
    }

    const auto s = seed(13);
    auto crossing = s;
    compare(offset,s,{.fence=data+4100});
    offset(crossing,{.fence=data+4100});
    require(crossing.pc==s.pc+32 && crossing.retired==2 && crossing.r[9]==s.r[9],
            "crossing read bypassed second-page fence");
    // Reuse the same address after rollback with a new backing and rights.
    unsigned iteration = 0;
    for (unsigned permissions : {6u,0u,5u,2u,4u,6u,6u}) {
        Run cfg{.extra_permissions=permissions,.extra_value=0xfedcba9876543200ull + ++iteration};
        if (iteration==6) cfg.fence = data+8193;
        compare(offset,s,cfg);
        auto result = s;
        offset(result,cfg);
        const bool readable = !cfg.fence && (permissions==4 || permissions==6);
        require(result.pc==s.pc+(readable ? 128 : 96) && result.retired==(readable ? 8 : 6) &&
                result.r[3]==(readable ? cfg.extra_value : s.r[3]) &&
                result.r[1]==word(s,data+4092,4) && result.r[9]==word(s,data+4094) &&
                result.lo[8][0]==word(s,slot) && result.modified==0x100 && cleared(result,8) && result.page==s.page,
                "fixed read used a stale, executable or denied mapping");
    }
}

// Independent oracle for FLAG_CASES. Widen signed arithmetic to detect
// overflow without sharing the generated integer helpers or conditions.
bool flag_branch(State& s, unsigned op) {
    constexpr unsigned widths[]{8,16,32,64,64,32,32,64};
    const unsigned bits = widths[op];
    const uint64_t mask = UINT64_MAX >> (64-bits), sign = 1ull << (bits-1);
    const auto a = s.r[0] & mask, b = s.r[2] & mask;
    auto sx = [sign](uint64_t x) -> __int128 {
        return (x & sign) ? __int128(x) - 2*__int128(sign) : x;
    };
    const bool sub = op < 2 || op == 7;
    const auto exact = sub ? sx(a)-sx(b) : sx(a)+sx(b);
    const auto v = op == 3 || op == 4 ? a & b : op == 5 ? a | b :
                   op == 6 ? a ^ b : uint64_t(exact) & mask;
    s.flags = (s.flags & ~0x8d5u) | (v ? 0 : 64) | (v & sign ? 128 : 0) |
              (std::popcount(uint8_t(v)) % 2 ? 0 : 4);
    if (sub || op == 2) {
        if (sub ? a < b : a > mask-b) s.flags |= 1;
        if (sub ? (a&15) < (b&15) : (a&15)+(b&15) > 15) s.flags |= 16;
        if (sx(v) != exact) s.flags |= 2048;
    }
    if (op != 0 && op != 3 && op != 7)
        s.r[0] = bits == 16 ? (s.r[0] & ~mask) | v : v;
    const bool take[]{a < b, sx(a) < sx(b), !v, sx(v) < 0,
                      v != 0, sx(v) <= 0, sx(v) >= 0, sx(a) > sx(b)};
    s.pc += take[op] ? 32 : bits == 16 || bits == 64 ? 5 : 4;
    s.retired = 2;
    s.blocks = 1;
    return take[op];
}

void flag_paths() {
    constexpr uint64_t values[]{0,1,15,127,128,255,32767,32768,0xffff,0x7fffffff,
                                0x80000000,0xffffffff,INT64_MAX,1ull<<63,UINT64_MAX};
    for (unsigned op = 0; op != 8; ++op) {
        unsigned arms = 0;
        for (auto a : values) for (auto b : values) {
            auto s = seed(14+op);
            s.r[0] = a;
            s.r[2] = b;
            s.flags = 0x602 | ((a ^ b) & 1 ? 0x8d5 : 0);
            put(s,s.r[6],s.r[3]);
            auto edge = s;
            const bool taken = flag_branch(edge,op);
            arms |= 1u << taken;
            auto verify = [&](Run cfg, const State& expected) {
                for (Runner run : {ordinary,selected,offset,lazy,lazy_offset,accounted_lazy_offset}) {
                    auto actual = s;
                    const auto stats = run(actual,cfg);
                    require(actual == expected,"flag edge differs from arithmetic oracle");
                    require(run == ordinary || stats.regions,"inactive flag graph");
                    ++checks;
                }
            };
            verify({.budget=2},edge);
            auto cancelled = edge;
            cancelled.cancel = 1;
            verify({.cancel_at=1},cancelled);
            if (!taken) {
                // Both a failed store and a failed memory CMP must recover
                // the previous flags, even after clobbering their operands.
                auto fault = edge;
                ++fault.blocks;
                verify({.protect=true},fault);
                std::memcpy(fault.page.data()+(s.r[7]-data),&edge.r[0],4);
                fault.r[0] = uint32_t(s.r[3]);
                fault.pc += 4;
                fault.retired += 2;
                verify({.fence=s.r[6]},fault);
            }
            // Compare whole paths against independent, non-graph blocks,
            // including a stale text epoch, side exit and every short cut.
            for (Runner run : {lazy,lazy_offset,accounted_lazy_offset}) {
                compare(run,s,{});
                compare(run,s,{.cancel_at=3});
                if (b == 1 || a == b) {
                    for (unsigned n = 0; n <= 45; ++n) compare(run,s,{.budget=n});
                    compare(run,s,{.stop=edge.pc});
                    compare(run,s,{.service=s.pc+64});
                    compare(run,s,{.mutate=true});
                }
            }
            if (!taken) {
                put(s,s.r[6],s.r[3]+1);
                for (Runner run : {lazy,lazy_offset,accounted_lazy_offset}) {
                    compare(run,s,{});
                    auto side = s;
                    run(side,{});
                    require(side.pc == s.r[10] && side.retired == 7,"wrong indirect flag exit");
                }
            }
        }
        require(arms == 3,"missing flag branch direction");
    }
    // Recover exactly one predecessor at the join. A stale tag on the
    // third path must not replace the already materialized INC flags.
    constexpr uint32_t join_flags[]{0x97,0x02,0x06};
    for (unsigned path = 0; path < 3; ++path) {
        auto s = seed(22);
        s.r[0] = path != 0;
        s.r[2] = 1;
        s.r[3] = path == 2 ? 0x80000000 : 1;
        auto expected = s;
        expected.pc += 64;
        expected.blocks = path+2;
        expected.retired = 2*(path+1);
        expected.r[1] += path == 2;
        expected.flags = join_flags[path];
        for (Runner run : {ordinary,selected,offset,lazy,lazy_offset,accounted_lazy_offset}) {
            auto result = s;
            const auto stats = run(result,{.fence=s.r[6]});
            require(result == expected && (run == ordinary || stats.blocks == expected.blocks),
                    "join fault recovered the wrong flags");
            ++checks;
            compare(run,s,{.cancel_at=path+1});
            for (unsigned n = 0; n <= 10; ++n) compare(run,s,{.budget=n});
        }
    }
}

void offset_paths() {
    auto s = seed(6);
    auto stats = offset(s,{});
    require(stats.probes == 5 && stats.refreshes == 4 && stats.reuses == 15 &&
            stats.groups == 20 && !stats.misses && s.r[4] == sp-40 && word(s,sp-56) == 3,
            "unbalanced stack loop");
    s = seed(7);
    stats = offset(s,{});
    require(stats.probes == 1 && !stats.refreshes && stats.reuses == 3 && stats.groups == 4 &&
            s.r[4] == sp-32 && word(s,sp-64) == 3, "shared offset path");
    s = seed(7);
    s.r[1] = 4;
    compare(offset,s,{});
    stats = offset(s,{});
    require(stats.probes == 2 && stats.refreshes == 1 && stats.reuses == 2 &&
            stats.groups == 4 && s.r[4] == sp && word(s,sp-32) == 3, "incompatible offset path");
    // The full refreshed span crosses the upper bound. Its two actual
    // stack operands fit, so ordinary dispatch must complete the program.
    s = seed(7);
    s.r[1] = 4;
    s.r[4] = data+8192;
    compare(offset,s,{});
    stats = offset(s,{});
    require(stats.misses == 1 && stats.blocks == 2 && stats.steps == 7 &&
            s.retired == 14 && s.r[0] == 4 && s.pc == code+7*256+160, "overwide refresh");
    for (Run cfg : {Run{.protect=true},Run{.fence=data+4100}}) {
        s = seed(8);
        compare(offset,s,cfg);
        stats = offset(s,cfg);
        require(stats.probes == 2 && stats.refreshes == 1 && stats.misses == 1 &&
                stats.reuses == 1 && stats.groups == 2 && stats.blocks == 2 && stats.steps == 7 &&
                s.retired == 8 && s.blocks == 3 && s.r[0] == 4 && s.pc == code+8*256+66,
                "failed refresh did not resume ordinary destination");
        cfg.cancel_at = 2;
        compare(offset,seed(8),cfg);
        cfg.cancel_at = 0;
        for (unsigned b = 0; b <= 16; ++b) {
            cfg.budget = b;
            compare(offset,seed(8),cfg);
        }
    }
}
}

int main() try {
    exercise(selected);
    exercise(granted);
    exercise(offset);
    exercise(lazy);
    exercise(lazy_offset);
    exercise(accounted);
    exercise(accounted_granted);
    exercise(accounted_lazy_offset);
    accounting_paths();
    flag_paths();
    offset_paths();
    mixed_paths(mixed_offset,offset);
    mixed_paths(accounted_mixed_lazy_offset,accounted_lazy_offset);
    scalar_paths();
    fixed_reads();
    std::printf("%u ordinary/graph comparisons\n",checks);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_graph %s\n",e.what());
    return 1;
}
