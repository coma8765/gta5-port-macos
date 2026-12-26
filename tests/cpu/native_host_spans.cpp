#include <ps5/cpu.hpp>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

#ifdef PS5_ARM_NATIVE_READ_STATS
namespace ps5::cpu {
uint64_t host_span_hits_for_test(const Engine&);
uint64_t host_span_writes_for_test(const Engine&);
}
#endif

namespace {
using namespace ps5::cpu;
using Word = std::array<uint8_t,8>;
constexpr uint64_t unit = 16384, low = 0x804000, base = low + (1ull << 32);
constexpr uint64_t mid = base + unit, end = mid + unit, tail = end + unit;
constexpr uint64_t code = 0xa00000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Lanes 0 and 2 straddle a permission boundary. A publication at lane 2
// may revoke its write grant or install another fence back at lane 0.
template<class Lane>
void masked_publication(Engine& e, unsigned owner) {
    using Lanes = std::array<Lane,4>;
    using Bytes = std::array<uint8_t,sizeof(Lanes)>;
    constexpr bool wide = sizeof(Lane) == 8;
    constexpr uint64_t pc = code+64, dst = mid-2*sizeof(Lane);
    constexpr uint8_t load = wide ? 0xfe : 0xfa;
    constexpr uint8_t program[]{
        0xc5,load,0x6f,0x0f,                  // vmovdqu mask, [rdi]
        0xc5,load,0x6f,0x57,sizeof(Lanes),    // vmovdqu data, [rdi+width]
        0xc4,0xe2,wide ? 0x75 : 0x71,wide ? 0x2f : 0x2e,0x16, // vmaskmovps/pd
        0xcc
    };
    constexpr Lanes prior{11,22,33,44};
    constexpr Lane sign = Lane{1} << (sizeof(Lane)*8-1);
    e.write(pc,program);
    e.write(base,std::bit_cast<Bytes>(Lanes{sign,sign-1,sign,0}));
    e.write(base+sizeof(Lanes),std::bit_cast<Bytes>(Lanes{1,2,sign+3,4}));
    enum class Fence { disabled, later, rearm, initial_fault };
    for (auto fence : {Fence::disabled, Fence::later, Fence::rearm, Fence::initial_fault}) {
        e.protect_data(base,2*unit,6);
        e.write(dst,std::bit_cast<Bytes>(prior));
        e.reset_thread(owner,{.rip=pc,.rdi=base,.rsi=dst});
        const bool disabled = fence==Fence::disabled;
        const bool initial = fence==Fence::initial_fault;
        if (initial) e.protect_data(mid,unit,4);
        unsigned joins = 0;
        auto revoke = [&] {
            ++joins;
            e.protect_data(mid,unit,4);
        };
        // Exercise the last byte of the enabled lane, including a high dword.
        const GpuWriteRange pending{initial ? dst : disabled ? dst+sizeof(Lane) : mid+sizeof(Lane)-1,1};
        const GpuWriteRange earlier{dst,1};
        check(e.defer_gpu_writes({&pending,1},[&] {
            if (fence!=Fence::rearm) return revoke();
            ++joins;
            check(e.defer_gpu_writes({&earlier,1},revoke),"masked rearm");
        }),"masked fence");
        const auto result = e.run(owner,8,std::chrono::steady_clock::now()+std::chrono::seconds(3));
        const unsigned expected = initial || disabled ? 0 : fence==Fence::rearm ? 2 : 1;
        check(joins==expected,"masked publication count");
        e.finish_gpu_writes();
        Bytes after{};
        e.read(dst,after);
        check(std::bit_cast<Lanes>(after)==(disabled ? Lanes{1,22,sign+3,44} : prior),"partial masked store");
        check(disabled ? result.reason==Reason::service && result.trap_pc==pc+14 :
              result.reason==Reason::fault && result.state.rip==pc+9 &&
              result.fault_address==mid && result.detail=="write_protected","masked store fault");
    }
}

// Compare fresh real FEX engines. Neither path can satisfy this fixture by
// bypassing the checked memory service interface or caching the packet bytes.
struct Result {
    std::vector<uint8_t> observed;
    uint64_t churn_hits{};
};

Result trial(bool native, bool gpu_pages, const char* setting) {
    using enum CopyResult;
    constexpr auto option = "PS5_EXPERIMENT_ARM_HOST_SPANS";
    const bool spans = setting != nullptr;
    check((spans ? setenv(option,setting,1) : unsetenv(option))==0,"span setting");
    auto e = fexcore();
    enable_native_instruction_guard(*e);
    check(arm_native_active(*e) == native,"native setting");
    auto& mem = e->memory();
    Result result;
    auto& observed = result.observed;
    auto snapshot = [&](uint64_t addr, size_t size) {
        auto offset = observed.size();
        observed.resize(offset+size);
        check(mem.read(addr,std::span(observed).subspan(offset)) == ok,"snapshot");
    };
    auto put = [&](uint64_t addr, uint64_t value) {
        check(mem.write(addr,std::bit_cast<Word>(value)) == ok,"store");
    };
    auto get = [&](uint64_t addr) {
        Word value{};
        check(mem.read(addr,value) == ok,"load");
        return std::bit_cast<uint64_t>(value);
    };
    auto denied = [&](uint64_t addr, CopyResult why) {
        constexpr Word keep{1,2,3,4,5,6,7,8};
        auto dst = keep;
        check(mem.read(addr,dst) == why && dst == keep,"partial read on denial");
        check(mem.write(addr,keep) == why && mem.fill(addr,42,8) == why,"partial grant");
    };
    auto hits = [&] { return host_span_hits_for_test(*e); };
    auto writes = [&] { return host_span_writes_for_test(*e); };
    auto store = [&](bool eligible, auto op) {
        const auto before = writes();
        op();
        check(writes()==before+unsigned(eligible && native && spans),"wrong direct store route");
    };
    auto repeat = [&](auto op) {
        op();
        auto count = hits();
        op();
        check((hits() > count) == (native && spans),"wrong permission cache activation");
    };
    // Only pages can reuse a warm mapping to answer a negative GPU query.
    auto cached_denial = [&](auto probe) {
        const auto before = hits();
        check(!probe(),"unexpected GPU permission");
        const bool cached = native && spans && std::string_view(setting)=="pages";
        check(hits()==before+unsigned(cached),"wrong GPU denial route");
    };

    e->map(base,3*unit,6);
    e->map(low,unit,4); // Same low 32 bits, different allocation and permission.
    e->map_tail(tail,11);
    e->map(code,4096,5);
    e->map(code+4096,4096,1);
    e->map(code+8192,4096,7);
    repeat([&] { store(true,[&] { put(mid,17); }); });
    repeat([&] { check(get(mid)==17,"CPU data"); });
    cached_denial([&] { return e->gpu_readable(mid,8); });
    cached_denial([&] { return e->gpu_writable(mid,8); });
    check(!e->gpu_readable(base,8) && !e->gpu_writable(mid,8),"CPU-only visible");
    check(mem.write(low,Word{}) == protected_access && get(low)==0,"truncated address");
    const GpuWriteRange cpu_only{mid,8};
    check(!e->defer_gpu_writes({&cpu_only,1},[] {}),"accepted CPU-only fence");
    // A same-flags change promotes only the middle third to GPU visibility.
    e->protect_data(mid,unit,6);
    repeat([&] { check(e->gpu_readable(mid,unit),"GPU read"); });
    repeat([&] { check(e->gpu_writable(end-8,8),"GPU write"); });
    check(!e->gpu_readable(mid-1,2) && !e->gpu_writable(end-1,2),"GPU fragment leak");
    put(mid-4,0x123456789abcdef0ull);
    e->protect_data(mid,unit,4);
    check(e->gpu_readable(mid,8),"read-only GPU mapping");
    cached_denial([&] { return e->gpu_writable(mid,8); });
    check(mem.write(mid-4,Word{}) == protected_access &&
          mem.fill(mid-4,0,8) == protected_access && get(mid-4)==0x123456789abcdef0ull,
          "denied crossing changed prefix");
    store(false,[&] { e->write(mid,std::bit_cast<Word>(uint64_t{23})); });
    check(get(mid)==23 && mem.write(mid,Word{}) == protected_access,"privileged write granted guest");
    snapshot(base,3*unit);

    // Sparse holes are GPU-readable zeroes, never CPU mappings. Start above
    // the final mapping so the sparse lookup also has no backed successor.
    {
        constexpr auto at = base+8*unit, last = at+unit-8;
        constexpr Word data{1,2,3,4,5,6,7,8};
        auto read = [&](uint64_t addr) {
            Word bytes{};
            bytes.fill(0xff);
            e->read(addr,bytes);
            return bytes;
        };
        auto reject = [&](uint64_t addr) {
            const GpuWriteRange target{addr,8};
            check(!e->gpu_writable(addr,8) && !e->defer_gpu_writes({&target,1},[] {}),
                  "unauthorized GPU write");
        };
        e->set_prt_ranges(std::array{PrtRange{at-unit,3*unit}});
        const auto cold = hits();
        check(e->gpu_readable(at,unit) && read(at)==Word{} && hits()==cold &&
              !e->gpu_readable(at+2*unit-4,8),"unbacked sparse tail");
        reject(at);
        denied(at,unmapped);

        // New backing must shadow the old sparse interval immediately.
        e->map(at,unit,6);
        put(at,17);
        check(!e->gpu_readable(at,8) && !e->gpu_readable(at-4,8),"sparse CPU-only leak");
        e->protect_data(at,unit,6);
        repeat([&] { check(e->gpu_writable(at,unit),"missing GPU write grant"); });
        e->protect_gpu_readonly(at,unit);
        reject(at);
        repeat([&] { store(true,[&] { check(mem.write(at,data)==ok,"CPU write rejected"); }); });
        check(mem.write(last,data)==ok && e->gpu_readable(at,unit),"GPU read-only grant");
        check(read(at)==data && read(last)==data,"warm sparse copy skipped backing");
        cached_denial([&] { return e->gpu_writable(at,8); });
        reject(at);

        denied(at-4,unmapped);
        denied(last+4,unmapped);
        const auto warm = hits();
        check(e->gpu_readable(at-4,unit+8) && read(at-4)==Word{0,0,0,0,1,2,3,4} &&
              read(last+4)==Word{5,6,7,8} && hits()==warm,"sparse boundary or partial CPU store");
        e->protect_data(at,unit,6);
        check(e->gpu_writable(at,unit),"same-flags GPU promotion");
        reject(last+4);
        e->unmap_data(at,unit);
        check(read(at)==Word{},"stale backing after unmap");
        reject(at);
        e->set_prt_ranges({});
        check(!e->gpu_readable(at,1),"stale sparse grant");
    }

    // Valid bytes in a hooked tail do not authorize the rest of its host page.
    store(false,[&] { put(tail+3,31); });
    denied(tail+4,unmapped);
    check(get(tail+3)==31 && !e->gpu_readable(tail,1),"tail overwrite");
    denied(code+4096,protected_access);
    store(false,[&] { put(code+8192,37); });
    check(get(code+8192)==37,"writable executable fallback");
    denied(UINT64_MAX-3,overflow);
    check(mem.read(UINT64_MAX,{})==ok && mem.write(UINT64_MAX,{})==ok &&
          mem.fill(UINT64_MAX,1,0)==ok && !e->gpu_readable(mid,0) &&
          !e->gpu_writable(UINT64_MAX-3,8),"empty or wrapped access");

    e->protect_data(base,3*unit,6);
    const GpuWriteRange range{mid,8};
    unsigned joins = 0;
    check(e->defer_gpu_writes({&range,1},[&] {
        ++joins;
        check(e->gpu_writable(base,3*unit) && get(mid)==23,"retirement before unmap");
    }),"unmap fence");
    e->unmap_data(mid,unit);
    check(joins==1 && e->gpu_writable(base,unit) && e->gpu_writable(end,unit) &&
          !e->gpu_readable(mid,1),"unmap visibility");
    denied(mid,unmapped);
    denied(mid-4,unmapped);
    e->map(mid,unit,4);
    check(get(mid)==0 && mem.write(mid,Word{})==protected_access &&
          !e->gpu_readable(mid,1),"remap kept old data or grants");
    e->protect_data(base,3*unit,6);
    store(false,[&] { put(mid-4,0xdeadbeef); });
    check(get(mid-4)==0xdeadbeef,"joined permission across allocations");

    // Growing packets repeatedly alias the earlier count and payload.
    for (unsigned words = 1; words <= 68; ++words) {
        put(base+8*words,words*31);
        put(base,words);
        snapshot(base,8*(words+1));
        check(get(base)==words && get(base+8*words)==words*31,"stale packet");
    }
    put(mid,41);
    e->write(code,std::array<uint8_t,4>{0x48,0x8b,7,0xcc}); // mov rax,[rdi]; int3
    const auto owner = e->create({.rip=code,.rdi=mid});
    const GpuWriteRange ticket{mid,8,42};
    check(e->defer_gpu_writes({&ticket,1},[&] {
        ++joins;
        check(get(mid)==41,"provisional ticket leaked");
        put(mid,43);
    }),"deferred ticket");
    auto poll = [&] {
        const auto limit = std::chrono::steady_clock::now()+std::chrono::seconds(3);
        auto result = e->run(owner,64,limit);
        check(result.reason==Reason::service,"ticket dispatch");
        return result.state.rax;
    };
    check(poll()==42 && joins==1,"guest ticket");
    store(false,[&] { put(mid+8,44); }); // Disjoint, but still on the ticket page.
    store(gpu_pages,[&] { put(end,45); });
    check(get(mid+8)==44 && get(end)==45 && joins==1,"adjacent host access drained ticket");
    check(get(mid)==43 && joins==2,"missed host ticket hazard");
    e->finish_gpu_writes();
    check(joins==2,"duplicate publication");
    store(false,[&] { e->write(code,std::array<uint8_t,6>{0xb8,51,0,0,0,0xcc}); });
    e->reset_thread(owner,{.rip=code,.rdi=mid});
    check(poll()==51 && mem.write(code,Word{})==protected_access,"stale executable translation");

    check(e->defer_gpu_writes({&range,1},[&] {
        ++joins;
        check(get(mid)==43,"host store ran before publication");
        put(mid,58);
    }),"store fence");
    put(mid+4,59);
    check(joins==3 && get(mid)==((uint64_t{59}<<32)|58),"partial store publication order");
    check(e->defer_gpu_writes({&range,1},[&] {
        ++joins;
        put(mid,61);
        e->protect_data(mid,unit,4);
    }),"fill fence");
    check(mem.fill(base,99,unit+8)==protected_access && joins==4 &&
          get(base)==68 && get(mid)==61,"fill failed to revalidate after publication");
    snapshot(base,3*unit+11);

    // Independent adjacent CPU pages and GPU records. The high bank has
    // identical low address bits but different bytes and permissions.
    constexpr unsigned count = 48, groups = 16;
    constexpr uint64_t high = 1ull<<46;
    auto cpu = [](unsigned i) { return 0x20000000ull + 4096*i; };
    auto gpu = [](unsigned i) { return 0x30000000ull + 3*unit*i; };
    for (unsigned i=0; i<count; ++i) {
        e->map(cpu(i),4096,6);
        e->map(cpu(i)+high,4096,4);
        put(cpu(i),i+1);
        e->write(cpu(i)+high,std::bit_cast<Word>(uint64_t{1000}+i));
    }
    for (unsigned i=0; i<groups; ++i) {
        const auto addr = gpu(i);
        e->map(addr,3*unit,6);
        put(addr+unit-4,0x1234567800000001ull+i);
        check(!e->gpu_readable(addr,8),"unpromoted GPU allocation");
        e->protect_data(addr,3*unit,6);
    }

    // Revisit alternating pairs, then disturb the working set. Compare
    // aggregate hits only. No assumption about table size or victim order.
    const auto start = hits();
    for (unsigned step=0; step<4*count; ++step) {
        const unsigned a = (step*7)%count, b = (a+1)%count;
        for (unsigned i : {a,b,a,b}) {
            check(get(cpu(i))==i+1 && e->gpu_writable(gpu(i%groups)+unit,8),
                  "alternating mapping mismatch");
        }
        check(get(cpu(a)+high)==1000+a && mem.write(cpu(a)+high,Word{})==protected_access &&
              !e->gpu_readable(cpu(a),8) && get(cpu(a))==a+1,"colliding tag reused");
    }
    result.churn_hits = hits()-start;
    for (unsigned i=0; i<count; i+=7) {
        const auto at = cpu(i);
        check(get(at)==i+1 && get(cpu(i+1))==i+2,"missing warm CPU grants");
        e->unmap_data(at,4096);
        denied(at,unmapped);
        e->map(at,4096,4);
        check(mem.write(at,Word{})==protected_access && get(at)==0 &&
              get(cpu(i+1))==i+2 && get(at+high)==1000+i,"stale CPU remap");
    }
    for (unsigned i=0; i<groups; ++i) {
        const auto at = gpu((i*5)%groups)+unit;
        const auto other = gpu((i*5+1)%groups)+unit;
        const auto before = get(at-4);
        check(e->gpu_writable(at,8) && e->gpu_writable(other,8),"missing warm grants");
        e->protect_data(at,unit,4);
        check(!e->gpu_writable(at,8) && e->gpu_readable(at-4,8) &&
              mem.write(at-4,Word{})==protected_access && get(at-4)==before,
              "stale split write grant");
        check(e->gpu_readable(other,8),"neighbor lost GPU access");
        e->unmap_data(at,unit);
        denied(at,unmapped);
        denied(at-4,unmapped);
        check(!e->gpu_readable(at,1) && e->gpu_writable(at-8,8) &&
              e->gpu_writable(at+unit,8),"stale GPU hole");
        e->map(at,unit,6);
        check(get(at)==0 && get(at-4)==uint32_t(before) &&
              !e->gpu_readable(at,8) && !e->gpu_readable(at-4,8),
              "old GPU grant or partial write survived remap");
        put(at,500+i);
        e->protect_data(at,unit,6);
        check(e->gpu_writable(at-4,8) && get(at)==500+i,"same-flags promotion lost data");
        snapshot(at-8,24);
    }

    if (native && spans) {
        // A previously writable packet can lose its grant during a join.
        // The guest must never fall through to the privileged store, even
        // when only the final four bytes have become read-only.
        constexpr uint64_t prior = 0x1020304050607080ull;
        constexpr Word next{1,2,3,4,5,6,7,8};
        for (auto at : {mid,mid-4}) for (bool rearm : {false,true}) {
            e->protect_data(base,3*unit,6);
            put(at,prior);
            unsigned retired = 0;
            auto revoke = [&] {
                ++retired;
                check(get(at)==prior,"guest store preceded revocation");
                e->protect_data(mid,unit,4);
            };
            check(e->defer_gpu_writes({&range,1},[&] {
                if (!rearm) return revoke();
                ++retired;
                check(e->defer_gpu_writes({&range,1},revoke),"rearm overlapping fence");
            }),"revoke fence");
            auto before = writes();
            const auto status = mem.write(at,next);
            check(status==protected_access && retired==(rearm ? 2u : 1u),
                  "guest write ignored publication revocation");
            check(writes()==before && get(at)==prior && !e->gpu_writable(mid,8),
                  "revoked write changed bytes or retained grant");
            store(false,[&] { e->write(at,next); });
            check(get(at)==std::bit_cast<uint64_t>(next) && mem.write(at,Word{})==protected_access,
                  "revocation changed privileged write semantics");
        }
        masked_publication<uint64_t>(*e,owner);
        masked_publication<uint32_t>(*e,owner);
    }

    const GpuWriteRange poisoned{base,8};
    check(e->defer_gpu_writes({&poisoned,1},[&] {
        ++joins;
        throw std::runtime_error("failed publication");
    }),"failure fence");
    auto fails = [](auto op) {
        try { op(); }
        catch (const std::runtime_error& ex) {
            if (std::string_view(ex.what())=="failed publication") return;
            throw;
        }
        throw std::runtime_error("publication failure hidden");
    };
    fails([&] { (void)get(base); });
    fails([&] { put(end,0); });
    fails([&] { (void)get(mid); });
    fails([&] { e->finish_gpu_writes(); });
    check(joins==5 && (hits()!=0)==(native && spans) && (writes()!=0)==(native && spans),
          "sticky failure or disabled hits");
    return result;
}
}

int main(int argc, char** argv) try {
    check(argc==2,"missing mode");
    const std::string_view mode = argv[1];
    check(mode=="native" || mode=="no_native" || mode=="no_pages","invalid mode");
    const bool native = mode!="no_native";
    check(!setenv("PS5_EXPERIMENT_ARM_NATIVE",native ? "1" : "0",1) &&
          !setenv("PS5_FEX_GPU_PAGES",mode=="no_pages" ? "0" : "1",1),"environment");
    const bool gpu_pages = mode!="no_pages";
    const auto reference = trial(native,gpu_pages,nullptr);
    const auto spans = trial(native,gpu_pages,"1");
    const auto pages = trial(native,gpu_pages,"pages");
    check(reference.observed==spans.observed && reference.observed==pages.observed,
          "host span byte mismatch");
    check(reference.churn_hits==0 && (native ? pages.churn_hits>spans.churn_hits :
          !pages.churn_hits && !spans.churn_hits),"missing extra page cache hits under churn");
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_host_spans: %s\n",e.what());
    return 1;
}
