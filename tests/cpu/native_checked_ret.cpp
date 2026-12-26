// Exercise both sides of a checked service RET, including the next dispatch.
#include "cpu/native_service_text.hpp"
#include "runtime/direct_service_calls.hpp"
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::cpu { uint64_t direct_return_reads_for_test(const Engine&); }

namespace {
using namespace ps5::cpu;
using namespace ps5::runtime;
using Clock = std::chrono::steady_clock;
constexpr auto deadline = Clock::time_point::max();
constexpr uint64_t code = 0x1700000, stub = code+128, add = code+36;
constexpr uint64_t data = code+16384, slot = data+4096, stack = data+16384;
// tests/cpu/fex_regions_aot.py IMAGE. Enter at ADD/RET, then alternate
// INT3/C3 and ADD/RET using a prefilled stack. No stack rewrites per trip.
constexpr uint8_t image[]{
    0xe8,16,0,0,0, 0x48,0x83,0xc6,4, 0x48,0x83,0xc7,4, 0x83,0xe9,1, 0x75,0xee,
    0xcc,0xcc,0xcc, 0x8b,0x16, 0xe8,3,0,0,0, 0x89,7,0xc3,
    0x83,0xfa,0,0x74,3, 1,0xd0,0xc3, 0x83,0xf0,0x55,0xc3};

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
bool same(const Registers& a, const Registers& b) {
    using Words = std::array<uint64_t,12>;
    return std::bit_cast<Words>(a) == std::bit_cast<Words>(b);
}

void trial(bool enabled, bool pending, bool fence_pages, bool bench, bool many) {
    constexpr unsigned warm = 4096, count = 65536;
    const unsigned trips = bench ? warm + count : 8;
    setenv("PS5_EXPERIMENT_ARM_CHECKED_RET",enabled ? "1" : "0",1);
    setenv("PS5_FEX_GPU_PAGES",fence_pages ? "1" : "0",1);
    auto engine = fexcore();
    enable_native_instruction_guard(*engine);
    check(native_service_text(*engine), "native fixture");
    DirectServiceCalls reads(*engine,code,code+8192);
    engine->map(code,8192,5);
    engine->write(code,image);
    engine->write(stub,std::array<uint8_t,2>{0xcc,0xc3});
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    auto put = [&](uint64_t at, uint64_t value) {
        engine->write(at,std::bit_cast<std::array<uint8_t,8>>(value));
    };
    put(slot,stub);
    std::vector<uint64_t> words;
    for (unsigned i=0; i<=trips; ++i) {
        words.push_back(stub);
        words.push_back(add);
    }
    const size_t bytes = words.size()*8;
    const size_t extent = (bytes+16383) & ~size_t{16383};
    engine->map(stack,extent,6);
    engine->write(stack,{reinterpret_cast<const uint8_t*>(words.data()),bytes});
    if (many) for (unsigned i=0; i<256; ++i)
        engine->map(stack+extent+8192*i,4096,6);
    Registers expected{.rip=add,.rsp=stack,.rax=5,.rdi=7,.r11=9,.rsi=11,.rdx=3,
                       .rcx=13,.r8=15,.r9=17,.rbp=19};
    const auto id = engine->create(expected);
    auto hits = [&] { return direct_return_reads_for_test(*engine); };
    unsigned joins = 0;
    if (pending) {
        const GpuWriteRange fence{data+8192,8};
        check(engine->defer_gpu_writes({&fence,1},[&] { ++joins; }),"defer");
    }
    auto next = [&] {
        auto trap = engine->run(id,64,deadline);
        expected.rax = uint32_t(expected.rax + expected.rdx);
        expected.rsp += 8;
        expected.rip = stub+1;
        check(trap.reason == Reason::service && trap.detail == "int3" &&
              trap.trap_pc == stub && !trap.fault_address && same(trap.state,expected) &&
              !joins, "guest continuation");
        return trap;
    };
    double xmm = 1.25;
    engine->set_double_result(id,xmm);
    auto trap = next();
    const bool direct = enabled && (!pending || fence_pages);
    Clock::time_point start{};
    for (unsigned i=0; i<trips; ++i) {
        if (bench && i == warm) {
            check(hits() == (direct ? warm : 0), "warm coverage");
            start = Clock::now();
        }
        check(service_guard::stack_word(reads,expected.rsp) == add &&
              service_guard::slot_and_stub(reads,slot,stub), "live stack and stub");
        // Alternate a scalar service with a real guest data write.
        if (i & 1) {
            check(engine->double_arg(id) == xmm, "lazy input");
            xmm = std::sin(xmm);
            engine->set_double_result(id,xmm);
        } else {
            put(data,expected.rax);
        }
        engine->set_rax(id,expected.rax);
        const auto result = engine->try_checked_service_ret(id,64,deadline,add,trap);
        expected.rip = add;
        expected.rsp += 8;
        check(result && result->reason == Reason::stopped && same(result->state,expected) &&
              !result->fault_address && !joins, "RET state");
        trap = next();
    }
    const auto duration = bench ? Clock::now()-start : Clock::duration{};
    check(hits() == (direct ? trips : 0), "coverage");
    check(engine->double_arg(id) == xmm && service_guard::stack_word(reads,data) == expected.rax-6,
          "handler effects");
    engine->finish_gpu_writes();
    check(joins == unsigned(pending), "publication count");
    if (bench) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
        std::printf("CHECKED_RET enabled=%d pending=%d many=%d trips=%u hits=%u ns=%lld checksum=%llu\n",
                    int(enabled),int(pending),int(many),count,unsigned(hits()-(direct ? warm : 0)),
                    static_cast<long long>(ns),static_cast<unsigned long long>(std::bit_cast<uint64_t>(xmm)^expected.rax));
        return;
    }

    // The grant may remain warm, but the actual word and C3 must stay live.
    auto ret = [&](uint64_t target) { return engine->try_checked_service_ret(id,1,deadline,target,trap); };
    auto sp = expected.rsp;
    check(!engine->try_checked_service_ret(id,0,deadline,add,trap), "budget");
    put(sp,add+1);
    check(!ret(add), "stale word");
    put(sp,code+4096);
    check(!ret(code+4096), "short executable mapping");
    put(sp,add);
    engine->write(stub+1,std::array<uint8_t,1>{0x90});
    check(!ret(add), "stale opcode");
    engine->write(stub+1,std::array<uint8_t,1>{0xc3});
    engine->protect_data(stack,extent,6);
    const GpuWriteRange fence{sp,8};
    const auto before = hits();
    check(engine->defer_gpu_writes({&fence,1},[&] { ++joins; put(sp,add+1); }),"stack fence");
    check(!ret(add) && joins == unsigned(pending) && hits() == before, "overlapping fence");
    engine->finish_gpu_writes();
    check(!ret(add) && joins == 1+unsigned(pending), "published word");
    engine->unmap_data(stack,extent);
    check(!ret(add), "stale mapping");
    engine->map(stack,extent,6);
    put(sp,add);
    engine->protect_data(stack,extent,4);
    const auto stop = ret(add);
    expected.rip = add;
    expected.rsp += 8;
    check(stop && stop->reason == Reason::stopped && same(stop->state,expected), "remapped stack");
}
}

int main(int argc, char** argv) try {
    if (argc == 4) {
        auto bit = [&](unsigned i) {
            check(std::string_view(argv[i]) == "0" || std::string_view(argv[i]) == "1", "mode");
            return *argv[i] == '1';
        };
        trial(bit(1),bit(2),true,true,bit(3));
    } else {
        check(argc == 1, "arguments");
        for (bool enabled : {false,true})
            for (bool pending : {false,true})
                for (bool pages : {false,true}) trial(enabled,pending,pages,false,false);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_checked_ret %s\n",e.what());
    return 1;
}
