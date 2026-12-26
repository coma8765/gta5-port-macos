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

void direct_calls() {
    for (unsigned k = 11; k <= 15; ++k) {
        const auto initial = seed(k);
        const auto start = initial.pc;
        auto s = initial;
        const auto stats = offset(s,{});
        compare(offset,initial,{});
        require(stats.regions == 1 && stats.blocks == s.blocks && stats.steps == s.retired,
                "nested calls escaped graph");
        if (k == 13 || k == 14) {
            const auto target = k == 13 ? 3 : (3ull<<32) | (start+17);
            require(!stats.frames && word(s,sp-48) == target && s.pc == start+90 &&
                    s.retired == 20 && s.r[4] == sp-48 && s.r[5] == sp-8,
                    "aliased return slot accepted or invalid RET consumed");
        } else {
            require(stats.frames == 5 && s.pc == start+26 && s.blocks == 25 &&
                    s.retired == (k == 15 ? 130 : 125) && s.flags == 0x46 &&
                    !s.r[1] && s.r[4] == sp && s.r[5] == initial.r[5] && s.r[7] == sp-24,
                    "direct call path inactive or wrong exit state");
            require(word(s,sp-8) == initial.r[5] && word(s,sp-48) == start+17 &&
                    word(s,sp-56) == sp-8 && word(s,sp-96) == start+(k == 12 ? 87 : 85) &&
                    word(s,sp-104) == sp-56, "popped bytes lost");
            if (k == 12) {
                const auto lane = initial.lo[2][0];
                require(s.modified == 0x102 && s.lo[1][0] == lane && s.lo[8][0] == lane &&
                        !s.lo[1][1] && !s.lo[8][1] && !std::memcmp(s.hi,initial.hi,sizeof s.hi) &&
                        word(s,sp-60,4) == lane && word(s,sp-108,4) == lane &&
                        word(s,sp-24,4) == lane, "direct scalar vector spill");
            } else {
                const auto value = k == 15 ? (initial.r[3]<<32) | 3 : 3;
                require(s.r[0] == value && s.r[2] == value && word(s,sp-112) == value &&
                        word(s,sp-24) == value, "partially overwritten spill forwarded");
            }
        }
        for (unsigned cut = 0; cut <= s.retired; ++cut) {
            compare(offset,initial,{.budget=cut});
            if (cut && cut < s.retired) {
                auto partial = initial;
                ordinary(partial,{.budget=cut});
                require(partial.retired == cut, "missing call budget split");
                compare(offset,partial,{});
                compare(offset,partial,{.budget=1});
            }
        }
        for (unsigned off = 0; off < 150; ++off) {
            compare(offset,initial,{.stop=start+off});
            compare(offset,initial,{.service=start+off});
        }
        compare(offset,seed(k,1),{});
        for (unsigned n = 1; n <= 25; ++n) compare(offset,initial,{.cancel_at=n});
        compare(offset,initial,{.mutate=true});
        for (uint64_t stack : {sp,sp+1,data+4,data+111,data+4099,data+4176,data+8192,
                               uint64_t{0},UINT64_MAX}) {
            auto trial = initial;
            trial.r[4] = stack;
            compare(offset,trial,{.protect=true});
            compare(offset,trial,{.fence=data+8});
            compare(offset,trial,{.fence=data+4100});
            for (unsigned b = 0; b <= 26; ++b) compare(offset,trial,{.budget=b});
        }
    }
    auto s = seed(13);
    s.r[0] = code+244; // Valid executable memory outside the generated graph.
    compare(offset,s,{});
    offset(s,{});
    require(s.pc == code+244 && s.r[4] == sp-40 && s.retired == 21, "changed return ignored");
    s = seed(11);
    s.r[4] = data+111;
    offset(s,{});
    require(s.pc == code+11*256+132 && s.retired == 13 && s.r[4] == data+7 &&
            s.r[5] == data+7, "failed leaf store lost its committed prefix");
    s = seed(11);
    const auto stats = offset(s,{.cancel_at=3});
    require(stats.frames == 1 && s.cancel && s.pc == code+11*256+85 && s.retired == 18 &&
            s.r[4] == sp-88 && word(s,sp-96) == s.pc, "cancel after direct leaf RET");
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
    offset_paths();
    direct_calls();
    std::printf("%u ordinary/graph comparisons\n",checks);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_graph %s\n",e.what());
    return 1;
}
