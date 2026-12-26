#include "services/memory.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using namespace ps5;
using services::guest_memcpy;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
constexpr uint64_t code = 0x4000000, src = code+0x200000, dst = src+0x210000;
constexpr uint64_t aux = dst+0x200000, fence = aux+0x10000, tail = fence+0x10000;
constexpr size_t page = 4096, region = 16384, limit = 1024*1024;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
Bytes pattern(size_t n, unsigned seed) {
    Bytes bytes(n);
    for (auto& b : bytes) {
        seed = seed*1664525u + 1013904223u;
        b = uint8_t(seed >> 24);
    }
    return bytes;
}
Bytes snapshot(cpu::Engine& engine, uint64_t at, size_t n) {
    Bytes bytes(n);
    engine.read(at,bytes);
    return bytes;
}

struct Fixture {
    bool enabled;
    unsigned joins{};
    std::unique_ptr<cpu::Engine> engine = cpu::fexcore();
    cpu::GuestMemory& memory = engine->memory();
    unsigned owner;

    explicit Fixture(bool on) : enabled(on) {
        cpu::enable_native_instruction_guard(*engine);
        engine->map(code,page,5);
        engine->write(code,std::array<uint8_t,6>{0xcc,0xcc,0xcc,0xcc,0xcc,0xcc});
        for (auto at : {src,dst,fence}) {
            auto n = at == fence ? region : limit+region;
            engine->map(at,n,6);
            engine->protect_data(at,n,6);
        }
        owner = engine->create({.rip=code});
        check(!memory.direct_copy_hits(),"initial hits");
    }
    void pause(unsigned thread) {
        auto out = engine->run(thread,64,Clock::time_point::max());
        check(out.reason == cpu::Reason::service && out.detail == "int3","missing service");
    }
    void decline(uint64_t to, uint64_t from, uint64_t n) {
        auto before = memory.direct_copy_hits();
        check(!memory.try_direct_copy(to,from,n) && memory.direct_copy_hits() == before,
              "unsafe admission");
    }
    void transfer(uint64_t to, uint64_t from, size_t n, bool eligible) {
        auto expected = snapshot(*engine,from,n);
        auto before = memory.direct_copy_hits();
        check(guest_memcpy(memory,to,from,n) == to,"return value");
        check(memory.direct_copy_hits() == before + (enabled && eligible),"hit count");
        check(snapshot(*engine,to,n) == expected,"snapshot mismatch");
    }
    void reject(uint64_t to, uint64_t from, uint64_t n, std::string_view why) {
        decline(to,from,n);
        try { (void)guest_memcpy(memory,to,from,n); }
        catch (const std::runtime_error& ex) {
            check(ex.what() == why,"wrong rejection");
            return;
        }
        throw std::runtime_error("missing rejection");
    }
};

void correctness(bool enabled) {
    Fixture f(enabled);
    auto& e = *f.engine;
    auto& m = f.memory;
    e.write(src,pattern(limit+region,11));
    const auto worker = e.create({.rip=code});
    f.transfer(dst,src,32,false);
    f.pause(f.owner);
    f.transfer(dst+5,src+3,47,true);
    f.transfer(dst+page-5,src+page-1,213,true);
    f.transfer(src+64,src,64,true); // same backing, adjacent bytes
    f.transfer(dst,src,limit,true);
    f.pause(worker);
    f.transfer(dst+4,src+8,64,false);
    f.pause(f.owner);
    f.transfer(dst,src,64,true);

    auto before = snapshot(e,dst,limit+region);
    f.decline(dst,src,0);
    check(guest_memcpy(m,UINT64_MAX,0,0) == UINT64_MAX,"zero length");
    f.reject(dst,dst,1,"memcpy_overlap");
    f.reject(dst+4,dst,5,"memcpy_overlap");
    f.reject(dst,dst+4,5,"memcpy_overlap");
    f.reject(dst,src,limit+1,"memcpy_limit");
    f.reject(dst,0,8,"memcpy_read_denied");
    f.reject(0,src,8,"memcpy_write_denied");
    f.reject(dst,UINT64_MAX-3,8,"memcpy_read_denied");
    f.reject(UINT64_MAX-3,src,8,"memcpy_write_denied");
    f.reject(dst,aux,16,"memcpy_read_denied");
    f.reject(dst+limit+region-4,src,8,"memcpy_write_denied");
    check(snapshot(e,dst,before.size()) == before,"invalid copy changed bytes");
    const auto hits = m.direct_copy_hits();
    check(services::guest_memmove(m,dst+1,dst,64) == dst+1,"overlap move");
    std::memmove(before.data()+1,before.data(),64);
    check(snapshot(e,dst,before.size()) == before,"overlap snapshot");
    check(services::guest_bulk_memcpy(m,dst,src,64) == dst && m.direct_copy_hits() == hits,
          "bulk or move used shortcut");

    e.protect_data(src,region,4);
    f.transfer(dst,src,64,true);
    e.protect_data(dst+region,region,4);
    before = snapshot(e,dst+region-8,32);
    f.reject(dst+region-8,src,16,"memcpy_write_denied");
    check(snapshot(e,dst+region-8,32) == before,"partial write across protection");
    e.protect_data(dst,2*region,6);
    f.transfer(dst+region-8,src,16,true);
    // Install new backing after a failed lookup. Adjacent guest mappings
    // must never turn into a single borrowed C++ allocation.
    e.map(aux,page,6);
    e.map(aux+page,region-page,6);
    e.protect_data(aux,region,6); // coalesce checked permissions only
    e.write(aux,pattern(2*page,29));
    f.transfer(dst,aux,16,true);
    f.transfer(dst,aux+page-8,16,false);
    f.transfer(aux+page-8,src,16,false);
    e.map(aux+region,page,2);
    f.reject(dst,aux+region,32,"memcpy_read_denied");
    f.transfer(aux+region,src,32,false);
    e.map(aux+region+page,page,7);
    f.transfer(aux+region+page,src,32,false);
    f.transfer(dst,aux+region+page,32,false);
    f.transfer(dst,code,4,false);
    f.reject(code,src,4,"memcpy_write_denied");
    e.map_tail(tail,19);
    f.transfer(tail,src,19,false);
    f.transfer(dst,tail,19,false);
    before = snapshot(e,tail,19);
    f.reject(tail+1,src+100,19,"memcpy_write_denied");
    f.reject(dst,tail+1,19,"memcpy_read_denied");
    check(snapshot(e,tail,19) == before,"tail corruption");
}

void publication(bool enabled) {
    Fixture f(enabled);
    auto& e = *f.engine;
    const auto old = pattern(32,5), replacement = pattern(32,17);
    for (auto at : {dst,src,src+64,fence}) {
        f.pause(f.owner);
        e.write(src,old);
        e.write(dst,Bytes(32,0));
        const cpu::GpuWriteRange range{at,8};
        const auto prior = f.joins;
        check(e.defer_gpu_writes({&range,1},[&] {
            ++f.joins;
            f.decline(dst+128,src+128,8); // no fast path during publication
            e.write(src,replacement);
        }),"defer");
        if (at != fence) f.decline(dst,src,32);
        check(f.joins == prior,"early publication");
        const auto hits = f.memory.direct_copy_hits();
        check(guest_memcpy(f.memory,dst,src,32) == dst,"pending copy");
        check(f.memory.direct_copy_hits() == hits + (enabled && at == fence),"pending admission");
        check(f.joins == prior + (at == src || at == dst),"publication order");
        e.finish_gpu_writes();
        // A fenced destination synchronizes only after snapshotting the
        // source. A fenced source synchronizes before the first read.
        check(f.joins == prior+1 && snapshot(e,src,32) == replacement &&
              snapshot(e,dst,32) == (at == src ? replacement : old),"snapshot order");
        f.decline(dst,src,32); // publication ended the prior permission
    }
    f.pause(f.owner);
    const cpu::GpuWriteRange ticket{src,8,99};
    check(e.defer_gpu_writes({&ticket,1},[] { throw std::runtime_error("publish_failed"); }),
          "ticket defer");
    f.decline(dst,src,8);
    f.reject(dst,src,8,"publish_failed");
    f.reject(dst+page,src+page,8,"publish_failed");
}

void nested_publication(bool enabled) {
    Fixture f(enabled);
    auto& e = *f.engine;
    f.pause(f.owner);
    const cpu::GpuWriteRange pending{fence,8};
    check(e.defer_gpu_writes({&pending,1},[&] {
        // A service reached during publication cannot re-arm the owner.
        f.pause(f.owner);
        f.decline(dst,src,8);
    }),"nested defer");
    e.finish_gpu_writes();
    f.decline(dst,src,8);
    f.pause(f.owner);
    f.transfer(dst,src,8,true);
}

void fex_remap(bool enabled) {
    Fixture f(enabled);
    auto& e = *f.engine;
    const auto worker = e.create({.rip=code});
    constexpr auto hole = aux + page;
    // Plain data permits a 4 KiB hole inside a single 16 KiB host page.
    // Prime both the read translations and the direct copy at its edges.
    e.map(aux,region,6);
    const auto original = pattern(region,43);
    e.write(aux,original);
    e.write(src,pattern(32,91));
    f.pause(f.owner);
    f.transfer(dst,hole-8,32,true);
    f.transfer(dst+64,hole+page-8,32,true);
    const auto before = snapshot(e,dst,96);
    e.unmap_data(hole,page);
    f.decline(dst,aux,32); // even intact ranges require a new pause
    check(f.memory.fill(hole-8,0x31,32) != cpu::CopyResult::ok,"bulk fill crossed hole");
    f.pause(f.owner);
    f.reject(dst,hole-8,32,"memcpy_read_denied");
    f.reject(hole-8,src,32,"memcpy_write_denied");
    f.reject(hole-8,hole+page-8,32,"memcpy_read_denied"); // both invalid
    check(snapshot(e,dst,96) == before &&
          snapshot(e,aux,page) == Bytes(original.begin(),original.begin()+page) &&
          snapshot(e,hole+page,region-2*page) == Bytes(original.begin()+2*page,original.end()),
          "hole fault modified a surviving range");
    f.transfer(dst,aux,32,true);
    f.transfer(dst+64,hole+page,32,true);

    e.map(hole,page,6);
    check(snapshot(e,hole,page) == Bytes(page),"remap exposed stale bytes");
    check(f.memory.fill(hole,0x31,32) == cpu::CopyResult::ok &&
          snapshot(e,hole,32) == Bytes(32,0x31),"bulk fill after remap");
    const auto fresh = pattern(page,53);
    e.write(hole,fresh);
    e.protect_data(aux,region,4);
    f.pause(f.owner);
    f.transfer(dst,hole,32,true);
    check(snapshot(e,dst,32) == Bytes(fresh.begin(),fresh.begin()+32),"stale source span");
    f.reject(hole,src,32,"memcpy_write_denied");
    e.protect_data(aux,region,6);
    f.transfer(hole,src,32,true);
    // Checked permissions now span all three slices. A single host pointer
    // must still stop at either edge of the replacement allocation.
    f.transfer(dst,hole-8,32,false);
    f.transfer(hole+page-8,src,32,false);
    e.reset_thread(worker,{.rip=code});
    f.decline(dst,hole,32);
    f.pause(f.owner);
    f.transfer(dst,hole,32,true);
}

void unicorn_remap() {
    // The ordinary Unicorn snapshot path must also observe the new bytes
    // even when the guest address is identical.
    auto e = cpu::unicorn();
    e->map(dst,page,6);
    for (auto seed : {3u,11u}) {
        e->map(src,page,6);
        const auto b = pattern(32,seed);
        e->write(src,b);
        check(guest_memcpy(e->memory(),dst,src,b.size()) == dst &&
              snapshot(*e,dst,b.size()) == b && !e->memory().direct_copy_hits(),"remap");
        e->unmap_data(src,page);
    }
}

void benchmark(bool enabled, bool pending) {
    Fixture f(enabled);
    auto& e = *f.engine;
    const auto input = pattern(limit+region,991);
    Bytes expected(input.size(),0x5a);
    e.write(src,input);
    e.write(dst,expected);
    f.pause(f.owner);
    if (pending) {
        const cpu::GpuWriteRange range{fence,8};
        check(e.defer_gpu_writes({&range,1},[&] { ++f.joins; }),"benchmark defer");
    }
    // Synthetic distribution, no claim about any application's copy mix.
    constexpr unsigned sizes[]{4,8,12,16,24,32,48,64,80,96,128,192,256,512,1024,4096};
    constexpr unsigned warm = 4096, calls = 131072;
    auto schedule = [&](unsigned i, auto copy) {
        copy((i*1237u) % limit,(i*3389u) % limit,sizes[i % std::size(sizes)]);
    };
    auto run = [&](unsigned to, unsigned from, unsigned n) {
        check(guest_memcpy(f.memory,dst+to,src+from,n) == dst+to,"benchmark return");
    };
    for (unsigned i=0; i<warm; ++i) schedule(i,run);
    const auto base = f.memory.direct_copy_hits();
    check(base == (enabled ? warm : 0) && !f.joins,"benchmark warmup");
    const auto start = Clock::now();
    for (unsigned i=warm; i<warm+calls; ++i) schedule(i,run);
    const auto elapsed = Clock::now()-start;
    const auto hits = f.memory.direct_copy_hits()-base;
    check(hits == (enabled ? calls : 0) && !f.joins,"benchmark activation");
    e.finish_gpu_writes();
    uint64_t bytes = 0;
    for (unsigned i=0; i<warm+calls; ++i) {
        schedule(i,[&](unsigned to, unsigned from, unsigned n) {
            std::memcpy(expected.data()+to,input.data()+from,n);
            if (i >= warm) bytes += n;
        });
    }
    check(f.joins == unsigned(pending) && snapshot(e,dst,expected.size()) == expected &&
          snapshot(e,src,input.size()) == input,"benchmark bytes or publication");
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    std::printf("ARM_COPY_BENCH enabled=%d pending=%d calls=%u bytes=%llu hits=%llu elapsed_ns=%lld ns_per_call=%.3f\n",
                int(enabled),int(pending),calls,static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(hits),static_cast<long long>(ns),double(ns)/calls);
}
}

int main(int argc, char** argv) try {
    const char* mode = std::getenv("PS5_EXPERIMENT_ARM_DIRECT_COPY");
    const bool enabled = mode && std::string_view(mode) == "1";
    check(argc <= 2 && mode && (enabled || std::string_view(mode) == "0"),"explicit mode required");
    std::string_view option = argc > 1 ? argv[1] : "";
    if (option == "--bench" || option == "--bench-pending") benchmark(enabled,option == "--bench-pending");
    else {
        check(option == (enabled ? "" : "--off"),"mode mismatch");
        correctness(enabled);
        publication(enabled);
        nested_publication(enabled);
        fex_remap(enabled);
        unicorn_remap();
    }
} catch (const std::exception& ex) {
    std::fprintf(stderr,"native_direct_copy %s\n",ex.what());
    return 1;
}
