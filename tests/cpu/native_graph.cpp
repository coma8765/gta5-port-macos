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
    constexpr unsigned steps[]{68,70,75,12,7,10,65,15,14,50,11,9,10,12};
    constexpr unsigned blocks[]{25,25,20,4,4,4,20,4,4,20,4,4,4,4};
    constexpr unsigned exits[]{15,100,100,128,3000,128,109,160,128,109,128,128,128,128};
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

void stack_flags(Runner run) {
    constexpr uint64_t sign = uint64_t{1} << 63;
    constexpr uint64_t starts[]{0, 1, 2, 15, 16, 0x80, 0xff, 0x100, UINT64_MAX,
                                sign, sign-1, sign+1, sign-0x7fffffff, UINT64_MAX-3};
    for (uint64_t start : starts) {
        for (unsigned fixture : {11,12,13}) {
            auto s = seed(fixture);
            s.r[4] = start;
            s.flags |= 0x600;
            for (unsigned b = 0; b <= 12; ++b) compare(run,s,{.budget=b});
            for (unsigned n = 1; n <= 4; ++n) compare(run,s,{.cancel_at=n});
        }
        auto s = seed(11);
        s.r[4] = start;
        const auto stats = run(s,{.budget=2});
        require(stats.regions && stats.steps == 2 && s.retired == 2, "SUB did not reach graph exit");
        const auto value = start-1;
        const unsigned flags = 2 | (start == 0) | ((std::popcount(uint8_t(value)) % 2 == 0) << 2) |
                               ((start % 16 == 0) << 4) | ((value == 0) << 6) |
                               ((value >> 63) << 7) | ((start == sign) << 11);
        require(s.flags == flags && s.r[4] == value, "deferred SUB flags");
        s = seed(11);
        s.r[4] = start;
        run(s,{});
        require(s.r[4] == start && s.r[0] == 0x1234567bu + (start == 0) &&
                uint8_t(s.r[3]) == (start == 0) && (s.flags & 1) == (start == 0),
                "branch and carry consumers");
    }
    auto s = seed(10);
    s.r[6] = sp-24;
    s.r[8] = 0;
    compare(run,s,{});
    run(s,{});
    require(s.r[4] == sp-24 && s.flags == 6 && s.retired == 8 &&
            s.pc == code+10*256+103 && !word(s,sp-24), "invalid return after ADD");
    for (unsigned mode = 0; mode < 3; ++mode) {
        s = seed(12);
        if (mode == 0) s.r[6] = data+8190;
        if (mode == 1) s.r[7] = code;
        if (mode == 2) s.mxcsr = 0;
        compare(run,s,{});
        run(s,{});
        constexpr unsigned cuts[]{2,5,8};
        constexpr unsigned offs[]{32,68,100};
        require(s.retired == cuts[mode] && s.pc == code+12*256+offs[mode], "flags fault boundary");
    }
}

void exercise(Runner run) {
    stack_flags(run);
    for (unsigned k = 0; k < 14; ++k) {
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
    std::printf("%u ordinary/graph comparisons\n",checks);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_graph %s\n",e.what());
    return 1;
}
