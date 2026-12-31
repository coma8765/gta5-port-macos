#include "native_graph_state.hpp"
#include <algorithm>
#include "native_reference.hpp"
#include <bit>
#include <chrono>
#include <cstdio>
#include <string_view>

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

// Each runner calls Dispatcher::execute exactly once. Check the entire
// state against an independent oracle, including untouched stack bytes.
void dispatch_paths() {
    auto verify = [](const State& initial, Run cfg, const State& expected, Path graph) {
        for (Runner run : {selected, accounted, ordinary}) {
            auto result = initial;
            Path observed, path = graph;
            cfg.path = &observed;
            run(result,cfg);
            if (run == ordinary) {
                // The non-graph control links these same edges by tail call.
                path.tails += path.local;
                path.local = 0;
            }
            if (result != expected || observed != path) {
                std::fprintf(stderr, "%s dispatch expected %s, observed %s, PC +%llu, "
                             "retired %llu, blocks %llu, local %llu, tails %llu, hits %llu, misses %llu\n",
                             run == ordinary ? "ordinary" : run == selected ? "graph" : "accounted",
                             path.exit.data(),observed.exit.empty() ? "none" : observed.exit.data(),
                             result.pc-initial.pc,result.retired,result.blocks,
                             observed.local,observed.tails,observed.hits,observed.misses);
                throw std::runtime_error("incorrect native dispatch state or transfers");
            }
            ++checks;
        }
    };
    auto initial = seed(dispatch_slot);
    const auto base = initial.pc, end = base+304;
    initial.r[1] = 3;
    initial.r[6] = data+4608;
    initial.r[7] = data+320;
    initial.r[10] = base+272;

    // Seven instructions in four blocks per trip. The last branch
    // links to JMP R10, then the store and a guarded destination.
    auto done = initial;
    done.pc = end;
    done.r[1] = 0;
    done.flags = 0x47; // DEC 1 preserves carry.
    done.retired = 25;
    done.blocks = 15;
    put(done,sp-8,base+11);
    put(done,done.r[6],done.r[8]);
    put(done,done.r[7],done.r[0]);
    // One lookup finds the indirect target, the other rechecks the stop.
    verify(initial,{.stop=end},done,{"stop",12,2,2,0,1});
    verify(initial,{.service=end},done,{"service",12,2,2,0,1});

    // Each live return now needs one lookup and an extra linked jump
    // to the DEC root. A stale shortcut would still finish the loop.
    auto changed = initial;
    changed.r[6] = sp-8;
    changed.r[8] = base+288;
    auto alternate = done;
    put(alternate,initial.r[6],word(initial,initial.r[6]));
    alternate.r[6] = changed.r[6];
    alternate.r[8] = changed.r[8];
    put(alternate,sp-8,changed.r[8]);
    alternate.retired += 3;
    alternate.blocks += 3;
    verify(changed,{.stop=end},alternate,{"stop",9,5,5,0,4});

    // Executable text with no generated entry. RET consumes the word
    // and restores RSP before the lookup misses. The target is an INT3,
    // so this service exit contributes no dynamic transfer.
    changed.r[8] = base+400;
    auto unknown = changed;
    put(unknown,sp-8,changed.r[8]);
    put(unknown,changed.r[7],changed.r[1]);
    unknown.pc = changed.r[8];
    unknown.retired = 5;
    unknown.blocks = 3;
    verify(changed,{},unknown,{"unknown",2,0,0,1});

    verify(initial,{.mutate=true},initial,{"generation"});
    auto prefix = initial;
    prefix.pc = base+32;
    prefix.r[4] -= 8;
    put(prefix,sp-8,base+11);
    put(prefix,prefix.r[7],prefix.r[1]);
    prefix.retired = 3;
    prefix.blocks = 3; // Failed store was admitted but did not retire.
    verify(initial,{.protect=true},prefix,{"refused",2});
    auto cancelled = prefix;
    cancelled.cancel = 1;
    --cancelled.blocks;
    verify(initial,{.cancel_at=2},cancelled,{"cancel",2,0,1});
    put(prefix,prefix.r[6],prefix.r[8]);
    prefix.pc = base+35;
    ++prefix.retired;
    verify(initial,{.budget=4},prefix,{"budget",2});
}

Stats data_graph(State& state, Run cfg) {
    cfg.data_offsets = true;
    return accounted_frame_flow_data_offset(state,cfg);
}

Stats combined_graph(State& state, Run cfg) {
    cfg.data_offsets = true;
    return transfer_data(state,cfg);
}

void compare(Runner run, const State& initial, Run cfg) {
    auto a = initial, b = initial;
    if (run == data_graph) {
        cfg.object_study = true;
        compare(combined_graph, initial, cfg);
    }
    (run == data_graph || run == combined_graph ? checked : ordinary)(a,cfg);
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

// Attempt the store against a read-only second page, then restore access
// so the checked frontend can continue from the same instruction.
Observation denied_store(native_reference::Memory& mem, uint64_t pc, unsigned length, bool vectors) {
    using namespace native_reference;
    Observation out;
    auto* u = mem.u;
    check(uc_reg_write(u,UC_X86_REG_RIP,&pc));
    check(uc_mem_protect(u,data+4096,4096,UC_PROT_READ));
    if (vectors) {
        // The checked VEX path writes via the memory adapter. Its privileged
        // uc_mem_write would otherwise bypass Unicorn's page permissions.
        struct Protected : Memory {
            Observation& out;
            CopyResult write(uint64_t addr, std::span<const uint8_t> bytes) {
                if (probe_write(addr,bytes.size()) != CopyResult::ok) return CopyResult::unmapped;
                if (addr+bytes.size() <= data+4096) return Memory::write(addr,bytes);
                out.address = addr;
                out.width = bytes.size();
                return CopyResult::protected_access;
            }
        } denied{mem,out};
        const auto step = correct_vex(u,denied,pc,length);
        require(!step.next && step.fault == out.address && step.detail &&
                !std::strcmp(step.detail,"write_protected"),"checked vector store did not fault");
    } else {
        auto hook = +[](uc_engine*, uc_mem_type, uint64_t addr, int width, int64_t, void* context) {
            auto& observed = *static_cast<Observation*>(context);
            observed.address = addr;
            observed.width = width;
            return false;
        };
        uc_hook handle{};
        check(uc_hook_add(u,&handle,UC_HOOK_MEM_WRITE_PROT,reinterpret_cast<void*>(hook),&out,1,0));
        require(uc_emu_start(u,pc,0,0,1) == UC_ERR_WRITE_PROT,"checked integer store did not fault");
        check(uc_hook_del(u,handle));
    }
    check(uc_mem_protect(u,data+4096,4096,UC_PROT_READ | UC_PROT_WRITE));
    uint64_t fault_pc{};
    check(uc_reg_read(u,UC_X86_REG_RIP,&fault_pc));
    require(fault_pc == pc && out.width == (vectors ? 4 : 8),"invalid checked write fault");
    out.refusal = Refusal::protected_write;
    return out;
}

// Advance the checked frontend independently, then compare every cut
// against both ordinary blocks and the profile-selected handoff.
void transfer_cuts(bool vectors, bool taken) {
    using namespace native_reference;
    auto start = seed(transfer_slot + vectors);
    start.r[0] = 0xfedcba9876543210ull;
    start.flags = 0x602 | unsigned(vectors ? taken : !taken);
    if (!vectors) {
        start.r[7] = taken ? UINT64_MAX : 0x123456787fffffffull;
        start.r[6] = data+4480;
    }
    if (vectors) put(start,start.r[7]+16,0x7fc12345);
    auto ref = start;
    uc_engine* u{};
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&u));
    check(uc_mem_map(u,code,sizeof(image),UC_PROT_READ | UC_PROT_EXEC));
    check(uc_mem_write(u,code,image,sizeof(image)));
    Memory mem{u,data,ref.page.size()};
    check(uc_mem_map(u,data,mem.size,UC_PROT_READ | UC_PROT_WRITE));
    check(uc_mem_write(u,data,ref.page.data(),mem.size));
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&ref.flags));
    check(uc_reg_write(u,UC_X86_REG_MXCSR,&ref.mxcsr));
    for (unsigned x = 0; x < 16; ++x) {
        uint64_t lanes[]{ref.lo[x][0],ref.lo[x][1],ref.hi[x][0],ref.hi[x][1]};
        check(uc_reg_write(u,UC_X86_REG_YMM0+x,lanes));
        check(uc_reg_write(u,regs[x],&ref.r[x]));
    }
    auto snapshot = [&] {
        check(uc_reg_read(u,UC_X86_REG_EFLAGS,&ref.flags));
        check(uc_reg_read(u,UC_X86_REG_MXCSR,&ref.mxcsr));
        check(uc_mem_read(u,data,ref.page.data(),mem.size));
        for (unsigned x = 0; x < 16; ++x) {
            uint64_t lanes[4];
            check(uc_reg_read(u,UC_X86_REG_YMM0+x,lanes));
            check(uc_reg_read(u,regs[x],&ref.r[x]));
            if (std::memcmp(ref.lo[x],lanes,16) || std::memcmp(ref.hi[x],lanes+2,16))
                ref.modified |= 1u << x;
            std::memcpy(ref.lo[x],lanes,16);
            std::memcpy(ref.hi[x],lanes+2,16);
        }
    };
    const auto before_store = vectors ? 9u : 5u;
    auto verify = [&](Run cfg, const State& expected, Observation exit = {}) {
        exit.left = cfg.budget - expected.retired;
        for (Runner run : {ordinary,transfer,combined_graph}) {
            Observation observed;
            cfg.observe = &observed;
            auto result = start;
            const auto stats = run(result,cfg);
            if (!(result == expected) || observed != exit) {
                std::fprintf(stderr,"transfer %d vectors %d taken %d cut %llu PC %llx/%llx\n",
                             run != ordinary,vectors,taken,expected.retired,result.pc,expected.pc);
                throw std::runtime_error("transfer cut differs from checked execution");
            }
            if (run != ordinary && expected.retired >= before_store)
                require(stats.blocks >= 2 && stats.steps >= before_store,"inactive state transfer");
            ++checks;
        }
    };
    const auto steps = vectors ? 16u : 7u;
    for (;;) {
        verify({.budget=ref.retired},ref);
        if (ref.retired == (vectors ? 7 : 3)) {
            auto cancelled = ref;
            cancelled.cancel = 1;
            verify({.cancel_at=1},cancelled);
        }
        if (vectors && ref.retired == 3) {
            // Both loads from RDI committed. Refuse only the reload from RSI.
            verify({.fence=start.r[6]},ref,{.refusal=Refusal::other});
        }
        if (ref.retired == steps) break;
        const auto offset = ref.pc - code - transfer_slot*256;
        require(offset < std::size(transfer_sites) && transfer_sites[offset],"unexpected reference PC");
        const auto site = transfer_sites[offset];
        ref.blocks += site >> 7;
        if (ref.retired == before_store) {
            const auto denied = denied_store(mem,ref.pc,site & 127,vectors);
            snapshot();
            verify({.protect=true},ref,denied);
            if (!vectors) compare(transfer,start,{.fence=start.r[6]});
        }
        require(mem.execute(ref.pc,site & 127,ref.pc),"checked transfer instruction refused");
        ++ref.retired;
        snapshot();
    }
    check(uc_close(u));
    verify({},ref);
    verify({.mutate=true},start);
    compare(transfer,start,{.stop=start.pc+32});
    compare(transfer,start,{.service=start.pc+64});
}

// Compare link stats as well as state. A correct register result alone
// can hide a missed admission, double charge or stale stack refresh count.
void accounting_paths() {
    auto check = [](const State& s, Run cfg) {
        struct Pair { Runner control, run; };
        constexpr Pair pairs[]{{accounted_lazy_offset, transfer}, {selected, accounted}, {granted, accounted_granted},
                               {lazy_offset, accounted_lazy_offset}, {selected, flow},
                               {accounted_lazy_offset, accounted_flow_offset},
                               {accounted_frame_lazy_offset, accounted_frame_flow_offset}};
        for (const auto& [control, run] : pairs) {
            auto a = s, b = s;
            const auto expected = control(a,cfg);
            const auto actual = run(b,cfg);
            require(a == b && expected == actual, "graph edge accounting mismatch");
            ++checks;
        }
    };
    for (unsigned k = 0; k <= 29; ++k) {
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
    for (unsigned x : {0u,1u}) for (unsigned cf : {0u,1u}) {
        auto s = seed(carry_slot);
        s.flags = 0x202 | (cf ^ 1);
        s.r[2] = 1-cf; // CMP sets CF opposite the entry value.
        s.r[0] = x;
        for (unsigned cut = 1; cut < 8; ++cut) compare(run,s,{.budget=cut});
        const auto start = s.pc;
        const auto stats = run(s,{});
        const bool borrow = x || cf;
        require(stats.regions == 1 && s.retired == 8 && s.pc == start+128 &&
                s.r[0] == uint64_t(x)-1+cf && s.r[8] == (borrow ? UINT32_MAX : 0) &&
                (s.r[3]&255) == borrow && s.flags == (borrow ? 0x297 : 0x246),
                "graph carry propagation");
    }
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

void flag_flow_paths() {
    for (Runner run : {flow, accounted_flow_offset, accounted_frame_flow_offset, transfer}) {
        for (unsigned variant : {0, 1, 2, 6, 13, 16, 17, 18, 19, 20, 28, 36, 39}) {
            auto s = seed(24,variant);
            for (unsigned n = 0; n <= 75; ++n)
                compare(run,s,{.budget=n});
            for (unsigned n = 0; n <= 25; ++n)
                compare(run,s,{.budget=UINT64_MAX,.cancel_at=n});
            compare(run,s,{.protect=true});
            compare(run,s,{.fence=s.r[6]});
            compare(run,s,{.service=s.pc+96});
            compare(run,s,{.stop=s.pc+64});
        }
        // An external root at +11 starts with concrete flags. The normal
        // RET route can instead carry the deferred stack adjustment.
        auto s = seed(24);
        auto alternate = s;
        alternate.pc += 11;
        alternate.r[4] -= 8;
        for (unsigned n = 0; n <= 70; ++n) compare(run,alternate,{.budget=n});
        for (int shift = -7; shift <= 7; ++shift) {
            for (auto target : {uint64_t{0}, s.pc+11, code+3000, data, UINT64_MAX}) {
                auto changed = s;
                changed.r[7] = sp-16+shift;
                changed.r[8] = target;
                compare(run,changed,{});
                compare(run,changed,{.cancel_at=3});
            }
        }
        // A mixed tag passes through a successful load before the store
        // fails. The INC path must explicitly clear a previous tag.
        constexpr uint32_t expected_flags[]{0x97,0x46,0x06};
        for (unsigned path = 0; path < 3; ++path) {
            auto start = seed(26);
            start.r[0] = path;
            start.r[2] = path == 1 ? 0 : 1;
            auto expected = start;
            expected.r[1] += path == 2;
            expected.r[3] = word(start,start.r[6],4);
            expected.flags = expected_flags[path];
            expected.pc += 64;
            expected.blocks = path+3;
            expected.retired = 2*path+4;
            auto actual = start;
            const auto stats = run(actual,{.protect=true});
            require(actual == expected && stats.blocks == expected.blocks,
                    "mixed flags did not survive a transparent block");
            ++checks;
        }
        // The SUB has retired when the next load refuses. The AX result
        // must preserve the high 48 bits even though success clobbers EAX.
        for (auto a : {0u,1u,0x7fffu,0x8000u,0xffffu}) {
            for (auto b : {0u,1u,0x8000u,0xffffu}) {
                auto start = seed(25);
                start.r[0] = 0x123456789abc0000ull | a;
                start.r[2] = b;
                auto expected = start;
                flag_branch(expected,1);
                expected.pc = start.pc+3;
                expected.retired = 1;
                auto actual = start;
                const auto stats = run(actual,{.fence=start.r[6]});
                require(actual == expected && stats.steps == 1,"lost flags before faultable load");
                ++checks;
                for (auto value : {0u,255u}) {
                    put(start,start.r[6],value);
                    start.r[3] = 1;
                    compare(run,start,{});
                    compare(run,start,{.protect=true});
                    compare(run,start,{.cancel_at=1});
                }
            }
        }
    }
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
                for (Runner run : {ordinary,selected,offset,lazy,lazy_offset,accounted_lazy_offset,flow,accounted_flow_offset}) {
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
            for (Runner run : {lazy,lazy_offset,accounted_lazy_offset,flow,accounted_flow_offset}) {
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
                for (Runner run : {lazy,lazy_offset,accounted_lazy_offset,flow,accounted_flow_offset}) {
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
        for (Runner run : {ordinary,selected,offset,lazy,lazy_offset,accounted_lazy_offset,flow,accounted_flow_offset}) {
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

void frame_paths(Runner run) {
    auto loop = seed(0);
    const auto carried = run(loop,{});
    require(carried.probes == 2 && !carried.refreshes && !carried.misses &&
            carried.blocks == 25 && carried.steps == 68, "frame proof was not carried through the loop");

    auto s = seed(27);
    s.r[6] = sp-8;
    s.r[8] = data+4608;
    const auto initial = s;
    compare(run,initial,{});
    const auto stats = run(s,{});
    require(stats.probes == 2 && stats.refreshes == 1 && !stats.misses &&
            stats.blocks == 5 && stats.steps == 17 && s.retired == 17 &&
            s.r[4] == sp && s.r[5] == initial.r[8] && word(s,sp-8) == initial.r[8] &&
            word(s,data+4600,4) == 0x12345678 && word(s,data+592,4) == word(initial,data+592,4) &&
            s.r[0] == uint32_t(0x12345678 + initial.r[7]), "aliased frame restore");
    for (Run cfg : {Run{.protect=true},Run{.fence=data+4600}}) {
        s = initial;
        compare(run,s,cfg);
        const auto miss = run(s,cfg);
        require(miss.probes == 2 && miss.refreshes == 1 && miss.misses == 1 &&
                miss.blocks == 3 && miss.steps == 12 && s.blocks == 4 && s.retired == 12 &&
                s.pc == initial.pc+96 && s.r[4] == sp && s.r[5] == initial.r[8] &&
                word(s,data+4600,4) == word(initial,data+4600,4), "frame miss replayed prefix");
    }
    for (bool taken : {false,true}) {
        auto entry = seed(28);
        entry.r[7] = data+720;
        put(entry,entry.r[6],data+4608);
        if (taken) entry.r[0] = entry.r[2];
        for (Run cfg : {Run{.protect=true},Run{.fence=data+4600}}) {
            compare(run,entry,cfg);
            s = entry;
            const auto miss = run(s,cfg);
            require(miss.misses == 1 && miss.blocks == 1 && s.retired == 4 &&
                    s.pc == entry.pc+(taken ? 32 : 11) && s.modified == 0x100 &&
                    s.lo[8][0] == word(entry,entry.r[7],4) && cleared(s,8) &&
                    bool(s.flags & 0x40) == taken, "lost scalar or flags on frame miss");
        }
        for (unsigned b = 0; b <= 10; ++b) compare(run,entry,{.budget=b});
        for (unsigned n = 1; n <= 4; ++n) compare(run,entry,{.cancel_at=n});
    }
    // Every partial overlap of the saved word must use the actual POP.
    for (int delta = -8; delta <= 8; ++delta) {
        for (uint64_t value : std::array<uint64_t,8>{
                data+4, data+8, data+4102, data+8196, code+8, sp, 0, UINT64_MAX}) {
            s = initial;
            s.r[6] += delta;
            s.r[8] = value;
            for (unsigned b = 0; b <= 18; ++b) compare(run,s,{.budget=b});
            for (unsigned n = 0; n <= 6; ++n) compare(run,s,{.cancel_at=n});
            compare(run,s,{.protect=true});
            compare(run,s,{.fence=data+4100});
            compare(run,s,{.service=s.pc+64});
            compare(run,s,{.stop=s.pc+96});
        }
    }
}

void repeated_frame_reads() {
    constexpr Runner run = data_graph;
    auto initial = seed(frame_slot);
    initial.r[5] = data+4608;
    for (unsigned b = 0; b <= 10; ++b) compare(run,initial,{.budget=b});
    for (unsigned n = 1; n <= 4; ++n) compare(run,initial,{.cancel_at=n});
    for (Run cfg : {Run{}, Run{.protect=true}}) {
        compare(run,initial,cfg);
        auto result = initial;
        Path path;
        cfg.path = &path;
        const auto stats = run(result,cfg);
        // A read-only frame declines the speculative RW proof, but every
        // individual load is legal on the original checked path.
        require(stats.probes == 1 && stats.misses == cfg.protect && !stats.refreshes &&
                stats.groups == (cfg.protect ? 0u : 5u) && stats.reuses == (cfg.protect ? 0u : 3u) &&
                result.retired == 10 && result.pc == initial.pc+128 &&
                result.r[2] == word(initial,initial.r[5]+1016), "repeated frame checks");
#ifdef PS5_ARM_MEMORY_STATS
        // Count the speculative probe even when the ordinary checks retry.
        require(stats.bp_probes == 1 && !stats.bp_grouped &&
                stats.bp_single == (cfg.protect ? 5u : 0u), "frame admission counters");
        // The proof and the retry are internal. Count each guest edge once.
        require(path == (cfg.protect ? Path{"unknown",0,3,0,1} : Path{"unknown",3,0,0,1}),
                "frame admission transfers");
#endif
    }
    // The same guest interval now spans distinct allocations. Replace
    // only the far word between dispatches, including a revoked mapping.
    initial.r[5] = data+8192-1016;
    for (Run cfg : {Run{.extra_permissions=6,.extra_value=11}, Run{},
                    Run{.extra_permissions=4,.extra_value=22},
                    Run{.fence=data+8193,.extra_permissions=6,.extra_value=33},
                    Run{.extra_permissions=6,.extra_value=44}}) {
        compare(run,initial,cfg);
        auto result = initial;
        Path path;
        cfg.path = &path;
        const auto stats = run(result,cfg);
        const bool readable = cfg.extra_permissions && !cfg.fence;
        require(stats.probes == 1 && stats.misses == 1 && !stats.groups &&
                result.r[0] == word(initial,initial.r[5]) && result.r[1] == initial.r[5] &&
                result.r[3] == word(initial,initial.r[5]+8) &&
                result.r[2] == (readable ? cfg.extra_value : initial.r[2]) &&
                result.pc == initial.pc+(readable ? 128 : 32) && result.retired == (readable ? 10u : 4u),
                "split frame lost prefix or reused stale backing");
#ifdef PS5_ARM_MEMORY_STATS
        require(stats.bp_probes == 1 && !stats.bp_grouped && stats.bp_single == (readable ? 5u : 3u),
                "split frame recovery counters");
        require(path == (readable ? Path{"unknown",0,3,0,1} : Path{"refused",0,1}),
                "split frame recovery transfers");
#endif
    }
}

void mixed_frame_flags() {
    for (bool logic : {false, true}) {
        auto initial = seed(29);
        initial.r[1] = logic ? 0 : 1;
        put(initial, initial.r[6], data+4608);
        for (Run cfg : {Run{.protect=true}, Run{.fence=data+4600}}) {
            compare(accounted_frame_flow_offset, initial, cfg);
            auto result = initial;
            const auto stats = accounted_frame_flow_offset(result, cfg);
            // SUB produces a negative result with borrow. XOR produces zero.
            require(stats.misses == 1 && stats.blocks == 3 && stats.steps == 6 &&
                    result.pc == initial.pc+96 && result.retired == 6 && result.r[5] == data+4608 &&
                    (result.flags & 0xc1) == (logic ? 0x40 : 0x81) &&
                    word(result,data+4600,4) == word(initial,data+4600,4),
                    "frame miss lost flags from mixed predecessors");
        }
        for (unsigned b = 0; b <= 10; ++b) compare(accounted_frame_flow_offset, initial, {.budget=b});
        for (unsigned n = 1; n <= 4; ++n) compare(accounted_frame_flow_offset, initial, {.cancel_at=n});
    }
}

// Each pair reads the payload at +16 then follows the link at +8.
// The alternating chain puts its other pair in a separate allocation.
State chain(unsigned loops, bool alternate) {
    auto s = seed(30);
    s.r[1] = loops;
    put(s,s.r[6]+8,alternate ? data+8192-8 : s.r[6]);
    put(s,s.r[6]+16,11);
    return s;
}

void data_paths() {
    for (bool alternate : {false,true}) {
        auto s = chain(5,alternate);
        Run cfg{.extra_permissions=6,.extra_value=s.r[6]};
        compare(accounted_frame_flow_data_offset,s,cfg); // Runtime opt-out.
        compare(data_graph,s,cfg);
        auto result = s;
        const auto stats = data_graph(result,cfg);
        require(result.pc == s.pc+100 && result.retired == 85 && stats.blocks == 20 &&
                result.r[3] == s.r[3]+11*(alternate ? 8 : 15) &&
                result.r[6] == word(s,s.r[6]+8) && result.page == s.page, "dependent graph reads");
#ifdef PS5_ARM_MEMORY_STATS
        require(stats.accesses == 30 && stats.validations == 15 && !stats.denials &&
                stats.refills <= 2 && stats.bytes == 240 && !stats.ordinary_validations,
                "revalidated proven graph loads");
        require(stats.proven_accesses == 30 && stats.proven_validations == 15 && !stats.proven_denials &&
                stats.proven_bytes == 240, "unexpected span coverage");
#endif
        // Revoke and replace the same guest range with new rights and data.
        for (unsigned rights : {4u,0u,5u,2u,6u,4u}) {
            cfg.extra_permissions = rights;
            cfg.extra_value += 16;
            compare(data_graph,s,cfg);
            compare(data_graph,s,{.fence=data+8193,.extra_permissions=rights,.extra_value=cfg.extra_value});
        }
    }
    for (auto base : std::array<uint64_t,10>{data-8,data+4073,data+4080,data+4085,data+8168,
                                             data+8176,code,UINT64_MAX-17,UINT64_MAX,1ull<<47}) {
        for (unsigned k : {30u,31u}) {
            auto s = seed(k);
            s.r[6] = base;
            for (unsigned n = 0; n <= 17; ++n) compare(data_graph,s,{.budget=n});
            for (unsigned n = 1; n <= 4; ++n) compare(data_graph,s,{.cancel_at=n});
            for (Run cfg : {Run{}, Run{.protect=true}, Run{.fence=data+4100},
                            Run{.stop=s.pc+32}, Run{.service=s.pc+64}})
                compare(data_graph,s,cfg);
        }
    }
    for (Run cfg : {Run{.protect=true}, Run{.fence=data+4100}}) {
        for (unsigned k : {31u,33u}) {
            auto s = seed(k);
            s.r[6] = data+4080;
            auto expected = s;
            checked(expected,cfg);
            require(expected.retired == (k == 31 ? 2u : 1u) && expected.pc == s.pc+(k == 31 ? 7 : 4) &&
                    word(expected,data+4088) == s.r[0], "invalid checked store prefix");
            compare(accounted_frame_flow_data_offset,s,cfg);
            data_graph(s,cfg);
            require(s == expected, "denied second store lost committed prefix");
            // Change the first destination while paused. Resuming at the
            // refused store must leave this newer value intact.
            put(s,data+4088,~s.r[0]);
            data_graph(s,{.budget=1});
            require(s.retired == 1 && s.pc == expected.pc+4 && word(s,data+4088) == ~s.r[0] &&
                    word(s,data+4096) == expected.r[3], "retry replayed the first store");
        }
    }
    // A single host pointer must never span two guest allocations.
    auto split = seed(33);
    split.r[6] = data+8176;
    compare(data_graph,split,{.extra_permissions=6});
    data_graph(split,{.extra_permissions=6});
    require(word(split,data+8184) == split.r[0] && split.extra_word == split.r[3],
            "checked stores across adjacent allocations");
    auto alias = seed(31);
    alias.r[7] = alias.r[6]+16;
    compare(data_graph,alias,{});
    data_graph(alias,{});
    require(alias.r[3] == alias.r[8] && alias.retired == 13, "read ahead of an aliased store");
    auto suffix = seed(34);
    suffix.r[7] = data+64;
    suffix.r[6] = data+3840;
    suffix.r[2] = 240; // SIL redirects the second load to the next page.
    compare(data_graph,suffix,{});
    compare(data_graph,suffix,{.cancel_at=1});
    compare(data_graph,suffix,{.fence=data+4100});
    [[maybe_unused]] const auto retry = data_graph(suffix,{.fence=data+4100});
#ifdef PS5_ARM_MEMORY_STATS
    // One singleton store precedes the pair. On refusal the two reads
    // retry in order, and only the first one moves bytes.
    require(retry.proven_validations == 1 && retry.proven_denials == 1 && !retry.proven_accesses &&
            !retry.proven_bytes && retry.ordinary_validations == 3 && retry.ordinary_accesses == 2,
            "incorrect checked suffix coverage");
#endif
    require(suffix.retired == 5 && suffix.pc == code+34*256+16 && word(suffix,data+64) == 4 &&
            suffix.r[0] == word(suffix,data+4088) && suffix.r[2] == data+4080,
            "suffix retry replayed prefix or ignored partial write");
    for (auto target : std::array<uint64_t,5>{data+800,data+4092,data+8184,code,UINT64_MAX}) {
        for (unsigned divisor : {0u,1u,2u}) for (bool partial : {false,true}) {
            auto s = seed(32);
            s.r[1] = partial;
            s.r[2] = target & 255;
            s.r[9] = divisor;
            if (partial) s.r[6] = target & ~255ull;
            put(s,s.r[7],target);
            for (unsigned n = 0; n <= 16; ++n) compare(data_graph,s,{.budget=n});
            compare(data_graph,s,{.protect=true});
            compare(data_graph,s,{.fence=data+4100});
        }
    }
}

State objects(unsigned loops, bool alternate) {
    auto s = seed(object_slot);
    s.r[1] = loops;
    s.r[7] = alternate ? data+8192-8 : s.r[6];
    return s;
}

void object_paths() {
    for (bool alternate : {false,true}) {
        auto initial = objects(5,alternate);
        Run cfg{.extra_permissions=6};
        auto control = initial, direct = initial;
        [[maybe_unused]] auto a = combined_graph(control,cfg);
        cfg.object_study = true;
        [[maybe_unused]] auto b = combined_graph(direct,cfg);
        require(control == direct && direct.retired == 80 && direct.blocks == 30, "object chain mismatch");
#ifdef PS5_ARM_MEMORY_STATS
        require(a.ordinary_validations == 30 && b.proven_accesses == 30 &&
                b.validations == 5 && !b.ordinary_validations && !b.denials, "object revalidation");
#endif
        for (unsigned budget = 0; budget <= 80; ++budget) {
            cfg.budget = budget;
            compare(combined_graph,initial,cfg);
        }
    }
    for (auto base : std::array<uint64_t,6>{data+4080,data+4083,data+8176,data+8184,code,UINT64_MAX}) {
        auto s = objects(2,false);
        s.r[6] = s.r[7] = base;
        compare(combined_graph,s,{.object_study=true});
        compare(combined_graph,s,{.protect=true,.object_study=true});
        compare(combined_graph,s,{.fence=data+4100,.object_study=true});
        for (unsigned rights : {6u,4u,0u,6u})
            compare(combined_graph,s,{.extra_permissions=rights,.object_study=true});
    }
    auto s = objects(1,false);
    s.r[6] = data+4080;
    combined_graph(s,{.protect=true,.object_study=true});
    require(s.retired == 2 && s.pc == code+256*object_slot+32 && word(s,data+4088) == 3,
            "denied second write lost committed prefix");
}

void scalar_pairs() {
    for (unsigned root : {0,32}) for (unsigned rounding = 0; rounding < 4; ++rounding) {
        auto s = seed(scalar_slot);
        s.pc += root;
        s.mxcsr |= rounding << 13;
        put(s,s.r[3],0x7ff800007fc12345ull);
        auto complete = s;
        const auto stats = combined_graph(complete,{});
        const auto rounded = rounding == 1 || rounding == 3 ? 0x3f800000u : 0x40000000u;
        require(stats.blocks == 4 && stats.steps == 13 && complete.retired == 13 &&
                complete.modified == 0x304 && complete.lo[8][0] == 0x3fc00000 &&
                complete.lo[9][0] == word(s,s.r[3]) && !complete.lo[8][1] && !complete.lo[9][1] &&
                cleared(complete,8) && cleared(complete,9) && cleared(complete,2) &&
                complete.lo[2][0] == rounded && complete.lo[2][1] == s.lo[3][1] &&
                complete.mxcsr == (s.mxcsr | 32), "incorrect scalar pair or VEX merge");
        for (auto dest : {s.r[7],s.r[6]-8,s.r[3],data+8184}) {
            auto initial = s;
            initial.r[7] = dest;
            for (unsigned cut = 0; cut <= complete.retired; ++cut) {
                compare(combined_graph,initial,{.budget=cut});
                if (cut && cut < complete.retired && dest != data+8184) {
                    auto resumed = initial;
                    combined_graph(resumed,{.budget=cut});
                    compare(combined_graph,resumed,{});
                }
            }
            for (unsigned n = 1; n <= 5; ++n) compare(combined_graph,initial,{.cancel_at=n});
        }
        compare(combined_graph,s,{.protect=true});
        compare(combined_graph,s,{.fence=s.r[7]});
        auto miss = s;
        miss.r[4] = data+4;
        compare(combined_graph,miss,{});
        require(combined_graph(miss,{}).misses && miss.retired == 3 && miss.modified == 0x300,
                "lost pair before failed CALL proof");
        if (!root) {
            // The first 4-byte read fits. Its 8-byte replacement must fail.
            s.r[3] = data+8188;
            compare(combined_graph,s,{});
            combined_graph(s,{});
            require(s.retired == 7 && s.lo[9][0] == word(s,s.r[3],4) && cleared(s,9),
                    "failed replacement lost the previous scalar");
        }
    }
}

void benchmark_scalars() {
    constexpr unsigned loops = 2000003;
    for (unsigned mode = 0; mode < 3; ++mode) {
        auto initial = seed(scalar_slot+1+mode);
        initial.r[1] = loops;
        Run cfg{.budget=UINT64_MAX,.trace_links=false};
        auto expected = initial;
        checked(expected,cfg);
        require(expected.retired == (mode == 2 ? 25 : 21)*loops && expected.blocks == 4*loops,
                "incomplete scalar loop");
        for (unsigned round = 0; round < 2; ++round) {
            auto state = initial;
            using Clock = std::chrono::steady_clock;
            const auto start = Clock::now();
            combined_graph(state,cfg);
            const auto elapsed = std::chrono::duration<double,std::nano>(Clock::now()-start);
            require(state == expected,"scalar timing state mismatch");
            if (round) std::printf("%s %llu steps %.0f ns\n",
                mode == 0 ? "single" : mode == 1 ? "interleaved" : "barrier",
                state.retired,elapsed.count());
        }
    }
}

void benchmark_data(bool object) {
    constexpr unsigned loops = 200003;
    constexpr Runner runners[]{accounted_frame_flow_offset,accounted_frame_flow_data_offset};
    constexpr unsigned orders[][2]{{0,1},{1,0}};
    for (bool alternate : {false,true}) {
        const auto initial = object ? objects(loops,alternate) : chain(loops,alternate);
        Run cfg{.budget=UINT64_MAX,.extra_permissions=6,.extra_value=initial.r[6],.trace_links=false};
        auto expected = initial;
        checked(expected,cfg);
        require(expected.retired == (object ? 16 : 17)*loops && expected.blocks == (object ? 6 : 4)*loops,
                "incomplete reference chain");
        std::array<double,24> times[2]{};
        for (int round = -4; round < 24; ++round) {
            for (unsigned mode : orders[(round+4)%2]) {
                auto state = initial;
                cfg.data_offsets = mode != 0;
                cfg.object_study = object && mode;
                using Clock = std::chrono::steady_clock;
                const auto start = Clock::now();
                (object ? combined_graph : runners[mode])(state,cfg);
                const auto elapsed = std::chrono::duration<double,std::nano>(Clock::now()-start);
                require(state == expected, "data timing state mismatch");
                if (round >= 0) times[mode][round] = elapsed.count() / (6*loops);
            }
        }
        auto median = [](auto a) {
            std::sort(a.begin(),a.end());
            return (a[11]+a[12])/2;
        };
        auto differences = times[0];
        for (size_t i = 0; i < differences.size(); ++i) differences[i] -= times[1][i];
        const auto wins = std::count_if(differences.begin(),differences.end(),[](double x) { return x > 0; });
        std::printf("%s ns/%s, graph %.3f, spans %.3f, paired savings %.3f, wins %zu/24\n",
                    alternate ? "alternating" : "repeated", object ? "access" : "load",
                    median(times[0]), median(times[1]),
                    median(differences),size_t(wins));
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

int main(int argc, char** argv) try {
    if (argc == 2 && (std::string_view(argv[1]) == "--benchmark-scalars" ||
                      std::string_view(argv[1]) == "--benchmark-data" ||
                      std::string_view(argv[1]) == "--benchmark-objects")) {
#if defined(PS5_ARM_MEMORY_STATS) || defined(PS5_ARM_MEMORY_SAMPLE) || !defined(NDEBUG)
        throw std::runtime_error("benchmark requires Release without memory diagnostics");
#else
        if (std::string_view(argv[1]) == "--benchmark-scalars") benchmark_scalars();
        else benchmark_data(std::string_view(argv[1]) == "--benchmark-objects");
        return 0;
#endif
    }
    // Exercise the selected loop, all calls and truncated RET continuations.
    for (unsigned offset = 0; offset < 128; offset += 16) {
        for (unsigned start : {offset, offset+5}) {
            auto s = seed(dispatch_slot+2);
            s.pc += start;
            for (unsigned budget = 0; budget <= 12; ++budget) {
                compare(selected,s,{.budget=budget});
                compare(transfer,s,{.budget=budget,.cancel_at=4});
            }
        }
    }
    // Both arms of the irreducible cycle and the nested loop. Compare
    // every budget cut and cancellation against ordinary dispatch.
    for (unsigned start : {160u, 192u}) {
        for (unsigned edx : {0u, 1u}) {
            auto s = seed(dispatch_slot+2);
            s.pc += start;
            s.r[2] = edx;
            for (unsigned budget = 0; budget <= 52; ++budget)
                compare(transfer,s,{.budget=budget});
            for (unsigned n = 1; n <= 25; ++n)
                compare(transfer,s,{.cancel_at=n});
            compare(transfer,s,{.mutate=true});
        }
    }
    object_paths();
    data_paths();
    exercise(data_graph);
    exercise(accounted_frame_flow_data_offset);
    for (unsigned repeat = 0; repeat < 2; ++repeat)
        for (bool vectors : {false,true})
            for (bool taken : {false,true}) transfer_cuts(vectors,taken);
    exercise(transfer);
    exercise(selected);
    exercise(granted);
    exercise(offset);
    exercise(lazy);
    exercise(lazy_offset);
    exercise(accounted);
    exercise(accounted_granted);
    exercise(accounted_lazy_offset);
    exercise(flow);
    exercise(accounted_flow_offset);
    flag_flow_paths();
    exercise(accounted_frame_lazy_offset);
    exercise(accounted_frame_flow_offset);
    frame_paths(accounted_frame_lazy_offset);
    frame_paths(accounted_frame_flow_offset);
    frame_paths(combined_graph);
    repeated_frame_reads();
    mixed_frame_flags();
    dispatch_paths();
    accounting_paths();
    flag_paths();
    offset_paths();
    scalar_paths();
    scalar_pairs();
    fixed_reads();
    std::printf("%u ordinary/graph comparisons\n",checks);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_graph %s\n",e.what());
    return 1;
}
