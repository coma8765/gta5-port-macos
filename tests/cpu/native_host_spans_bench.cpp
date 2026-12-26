// Synthetic owner-side memory traffic while paused at a service. This measures
// checked memory operations, excluding trap, renderer and handler arithmetic.
#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::cpu {
uint64_t host_span_hits_for_test(const Engine&);
uint64_t host_span_writes_for_test(const Engine&);
}

namespace {
using namespace ps5::cpu;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
template<size_t N> using Block = std::array<uint8_t,N>;
constexpr uint64_t code = 0x4000000, fence = code+0x10000, base = fence+0x10000;
constexpr unsigned page = 16384, banks = 8, warm = 512, iterations = 16384;
constexpr unsigned stride = 3*page;
constexpr unsigned scratch(unsigned bank) {
    // The final stack's 148-byte prefix and 32-byte payload cross mappings.
    return bank == banks-1 ? page-72 : 512;
}
enum class Mix { list, scratch, mixed };

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class T> void put(Bytes& dst, unsigned off, const T& value) {
    std::memcpy(dst.data()+off, &value, sizeof(value));
}

struct Result {
    uint64_t sum{};
    unsigned failures{};
};

template<Mix mode>
Result exercise(Engine& engine, unsigned start, unsigned end) {
    auto& memory = engine.memory();
    Result r{};
    for (unsigned i=start; i<end; ++i) {
        // Alternate bursts of locality with rotating disjoint CPU/GPU pairs.
        const unsigned bank = mode == Mix::mixed && (i & 8) ? i % banks : 0;
        const auto here = base + bank*stride;
        if constexpr (mode != Mix::scratch) {
            const auto gpu = here + 2*page;
            for (unsigned j=0; j<4; ++j) {
                const auto at = gpu + 32*j;
                Block<20> bytes{};
                r.failures |= !engine.gpu_readable(at, bytes.size());
                r.failures |= unsigned(memory.read(at, bytes));
                const auto words = std::bit_cast<std::array<uint32_t,5>>(bytes);
                const auto table = uint64_t(words[2])<<32 | words[1];
                r.failures |= !engine.gpu_readable(table, uint64_t(words[4])*8);
                r.sum += words[4];
            }
            const uint32_t count = 1 + (i*13u % 128);
            r.failures |= unsigned(memory.write(gpu + 32*(i%4) + 16, std::bit_cast<Block<4>>(count)));
        }
        if constexpr (mode != Mix::list) {
            const auto descriptor = here + scratch(bank);
            Block<56> b{};
            r.failures |= unsigned(memory.read(descriptor,b));
            r.failures |= engine.gpu_readable(descriptor,1);
            r.failures |= engine.gpu_readable(descriptor+56+1023,1);
            const auto words = std::bit_cast<std::array<uint64_t,7>>(b);
            r.sum += words[2] - words[0];
            for (unsigned j=0; j<3; ++j) {
                Block<8> arg{};
                r.failures |= unsigned(memory.read(descriptor-32+8*j,arg));
                r.sum += std::bit_cast<uint64_t>(arg);
            }
            Block<148> prior{};
            r.failures |= unsigned(memory.read(descriptor+56,prior));
            r.sum += prior.front() + prior[31];
            Block<32> payload;
            payload.fill(uint8_t(i*17+3));
            r.failures |= unsigned(memory.write(descriptor+56,payload));
            const uint64_t next = descriptor+56+4*(1+i%37);
            r.failures |= unsigned(memory.write(descriptor+16,std::bit_cast<Block<8>>(next)));
        }
    }
    return r;
}

template<Mix mode>
void trial(Engine& e, unsigned variant, bool pending, const char* name) {
    Bytes expected(stride*banks);
    for (unsigned b=0; b<banks; ++b) {
        const unsigned desc = b*stride + scratch(b), gpu = b*stride + 2*page;
        const uint64_t bottom = base+desc+56;
        put(expected,desc,std::array<uint64_t,7>{bottom,bottom+1024,bottom});
        for (unsigned j=0; j<3; ++j) put(expected,desc-32+8*j,uint64_t(17+b+j));
        for (unsigned j=0; j<4; ++j)
            put(expected,gpu+32*j,std::array<uint32_t,5>{
                0xc0039f00, uint32_t(base+gpu+1024+1024*j), 0, 0x80000000, 1});
        for (unsigned p=0; p<stride; p+=page)
            e.write(base+b*stride+p,std::span(expected).subspan(b*stride+p,page));
    }
    e.write(fence,Block<8>{});
    unsigned joins = 0;
    const GpuWriteRange range{fence,8};
    if (pending) check(e.defer_gpu_writes({&range,1},[&] {
        ++joins;
        e.write(fence,Block<8>{73});
    }),"defer failed");

    const auto pre = exercise<mode>(e,0,warm);
    check(!pre.failures && !joins,"warmup");
    const auto hits = host_span_hits_for_test(e);
    const auto stores = host_span_writes_for_test(e);
    const auto start = Clock::now();
    const auto got = exercise<mode>(e,warm,warm+iterations);
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    const auto delta = host_span_hits_for_test(e)-hits;
    const auto direct = host_span_writes_for_test(e)-stores;
    check(!got.failures && !joins && elapsed > 0,"access or early retirement");
    check((delta>0)==(variant!=0) && (hits>0)==(variant!=0),"host span activation");
    // In pages mode both CPU-only visibility queries hit the permission proof
    // except when the last bank's second query is in the untouched mapping.
    // The two crossing accesses always miss. The alternating banks' first
    // pages occupy distinct slots and have been warmed before timing.
    constexpr std::array<unsigned,3> hits_per_16 =
        mode==Mix::list ? std::array{0u,208u,208u} :
        mode==Mix::scratch ? std::array{0u,112u,144u} : std::array{0u,302u,349u};
    check(delta==hits_per_16[variant]*(iterations/16),"unexpected permission hit count");
    // The rotating stack crosses two allocations once per sixteen iterations.
    constexpr unsigned eligible = mode==Mix::list ? iterations : mode==Mix::scratch
        ? 2*iterations : 3*iterations-iterations/16;
    check(direct==(variant ? eligible : 0),"direct write count");
    e.finish_gpu_writes();
    e.finish_gpu_writes();
    Block<8> published{};
    e.read(fence,published);
    check(joins==unsigned(pending) && published==Block<8>{uint8_t(pending ? 73 : 0)},"publication");

    // Reconstruct all mutations outside both timed paths. Compare every byte,
    // including the neighbors of the cross-mapping payload and count fields.
    for (unsigned i=0; i<warm+iterations; ++i) {
        const unsigned b = mode==Mix::mixed && i%16>=8 ? i%8 : 0;
        const auto desc = b*stride+scratch(b);
        if constexpr (mode!=Mix::list) {
            std::memset(expected.data()+desc+56, uint8_t(i*17+3), 32);
            put(expected,desc+16,uint64_t(base+desc+56+4*(1+i%37)));
        }
        if constexpr (mode!=Mix::scratch)
            put(expected,b*stride+2*page+32*(i%4)+16,uint32_t(1+i*13%128));
    }
    Bytes actual(expected.size());
    for (unsigned at=0; at<expected.size(); at+=page)
        e.read(base+at,std::span(actual).subspan(at,page));
    check(actual==expected,"byte mismatch");
    std::printf("HOST_SPANS mix=%s mode=%u pending=%d warm=%u iterations=%u joins=%u "
                "hits=%llu direct=%llu checksum=%llu elapsed_ns=%lld\n",name,variant,int(pending),warm,
                iterations,joins,static_cast<unsigned long long>(delta),
                static_cast<unsigned long long>(direct),
                static_cast<unsigned long long>(got.sum),static_cast<long long>(elapsed));
}

// Warm a CPU-only permission and then change visibility and write access
// separately. A denied write must preserve the original bytes.
void permissions(Engine& e) {
    auto& mem = e.memory();
    Block<8> read{};
    const Block<8> original{21,22}, changed{44,45};
    check(mem.write(fence,original)==CopyResult::ok && mem.read(fence,read)==CopyResult::ok &&
          read==original && !e.gpu_readable(fence,8),"CPU-only preflight");
    e.protect_data(fence,page,6);
    check(e.gpu_writable(fence,8) && e.gpu_readable(fence,8),"visibility promotion");
    e.protect_data(fence,page,4);
    check(e.gpu_readable(fence,8) && !e.gpu_writable(fence,8) &&
          mem.write(fence,changed)==CopyResult::protected_access &&
          mem.read(fence,read)==CopyResult::ok && read==original,"write revocation");
    e.protect_data(fence,page,6);
    check(e.gpu_writable(fence,8) && mem.write(fence,changed)==CopyResult::ok &&
          mem.read(fence,read)==CopyResult::ok && read==changed,"permission restore");
}
}

int main(int argc, char** argv) try {
    const char* env = std::getenv("PS5_EXPERIMENT_ARM_HOST_SPANS");
    const std::string_view option = env ? env : "";
    check(option=="0" || option=="1" || option=="pages","explicit mode required");
    const unsigned variant = option=="pages" ? 2 : option=="1";
    const bool reverse = argc==2 && std::string_view(argv[1])=="--reverse";
    check(argc==1 || reverse,"unknown option");
    auto engine = fexcore();
    enable_native_instruction_guard(*engine);
    check(arm_native_active(*engine) && !arm_native_service_timing(*engine),"native counters only");
    engine->map(code,4096,5);
    engine->write(code,Block<4>{0xcc,0xcc,0xcc,0xcc});
    engine->map(fence,page,6);
    permissions(*engine);
    for (unsigned b=0; b<banks; ++b) {
        const auto here = base+b*stride;
        for (unsigned p=0; p<stride; p+=page) engine->map(here+p,page,6);
        engine->protect_data(here+2*page,page,6);
    }
    const auto owner = engine->create({.rip=code});
    const auto trap = engine->run(owner,64,Clock::time_point::max());
    check(trap.reason==Reason::service && trap.detail=="int3","owner must be paused");
    for (bool pending : {reverse,!reverse}) {
        if (!reverse) trial<Mix::list>(*engine,variant,pending,"list");
        else trial<Mix::mixed>(*engine,variant,pending,"mixed");
        trial<Mix::scratch>(*engine,variant,pending,"scratch");
        if (!reverse) trial<Mix::mixed>(*engine,variant,pending,"mixed");
        else trial<Mix::list>(*engine,variant,pending,"list");
    }
} catch (const std::exception& ex) {
    std::fprintf(stderr,"host spans benchmark failed: %s\n",ex.what());
    return 1;
}
