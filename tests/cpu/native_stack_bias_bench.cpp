// The Window owns the permission and epoch check. The shorter-lived
// segment never survives a dispatch or a paused-owner transition.
#include "arm_native.cpp"
#include <chrono>
#include <random>
#include <numeric>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;
namespace {
constexpr uint64_t page = 4096, base = 0x1000020000, span = 4*page;
void require(bool condition) {
    if (!condition) throw std::runtime_error("stack segment mismatch");
}

struct Bias {
    uint64_t start{}, size{};
    uintptr_t bias{};
    uint8_t* get(uint64_t address, unsigned width) const {
        if (!width || width > size || address-start > size-width) return nullptr;
        // Unsigned arithmetic reconstructs the original in-allocation
        // address. The bias itself is never converted to a pointer.
        return reinterpret_cast<uint8_t*>(bias + address);
    }
};

template<bool Biased>
struct Dispatch {
    FexMemory& memory;
    WindowCache& windows;
    std::conditional_t<Biased, Bias, Machine::Grant> segment{};

    template<bool Write>
    [[gnu::noinline]] uint8_t* miss(uint64_t address, unsigned width) {
        auto& window = windows.select(address);
        auto* p = window.template access<Write>(memory,address,width);
        if (p) window.borrow_writable(memory,[&](uint64_t start, uint64_t size, uint8_t* host) {
            if constexpr (Biased) segment = {start,size,reinterpret_cast<uintptr_t>(host)-start};
            else segment = {start,size,host};
        });
        return p;
    }

    template<bool Write>
    uint8_t* access(uint64_t address, unsigned width) {
        auto* p = segment.get(address,width);
        if (!p) p = miss<Write>(address,width);
        assert(p == memory.check_direct(address,width,Write));
        return p;
    }
};

template<bool Biased>
void boundaries() {
    FexMemory m;
    WindowCache windows;
    auto* original = m.map(base,span,6);
    auto* next = m.map(base+span,page,6);
    const uint64_t mid = base+page;
    auto sweep = [&] {
        Dispatch<Biased> d{m,windows};
        require(!d.segment.get(base,8));
        for (uint64_t edge : {base,mid,mid+page,base+span,base+span+page,~uint64_t{0}})
            for (int offset=-16; offset<=16; ++offset)
                for (unsigned width : {0u,1u,2u,4u,8u,16u,48u,424u}) {
                    const auto addr = edge+offset;
                    require(d.template access<false>(addr,width)==m.check_direct(addr,width,false));
                    require(d.template access<true>(addr,width)==m.check_direct(addr,width,true));
                }
    };
    sweep();
    {
        Dispatch<Biased> d{m,windows};
        require(d.template access<true>(mid-1,8)==original+page-1 && d.segment.size==span);
        require(!d.template access<true>(base+span-1,2));
        require(d.template access<true>(base+span,1)==next);
    }
    m.protect(mid,page,4);
    sweep();
    {
        Dispatch<Biased> d{m,windows};
        // A rejected combined write must retry in order. The valid prefix
        // remains visible even though the following store is denied.
        require(!d.template access<true>(mid-8,16));
        auto* p=d.template access<true>(mid-8,8);
        require(p && d.segment.size==page);
        uint64_t word=0x12345678;
        std::memcpy(p,&word,8);
        require(!d.template access<true>(mid,8) && d.template access<false>(mid,8));
        require(!std::memcmp(original+page-8,&word,8));
    }
    m.protect(base,span,6);
    m.fence_gpu_pages(std::array<GpuWriteRange,1>{{{mid+7,1}}});
    sweep();
    {
        Dispatch<Biased> d{m,windows};
        require(d.template access<true>(base,8) && d.segment.size==page);
        require(!d.template access<false>(mid,1));
    }
    m.release_gpu_pages();
    sweep();
    m.unmap_data(mid,page,[]{});
    sweep();
    auto* fresh=m.map(mid,page,6);
    fresh[0]=37;
    sweep();
    {
        Dispatch<Biased> d{m,windows};
        auto* p=d.template access<true>(mid,8);
        require(p==fresh && *p==37 && !d.template access<false>(mid-1,2));
        *p=42;
        require(*fresh==42);
    }
    m.discard_unpublished(mid,page);
    sweep();
}

constexpr unsigned count=4096, steps=128*count;
template<bool Biased>
[[gnu::noinline]] uint64_t chase(Dispatch<Biased>& d, uint64_t address, unsigned n) {
    while (n--) {
        auto* p=d.template access<false>(address,8);
        if (!p) return 0;
        std::memcpy(&address,p,8);
    }
    return address;
}

// Frame addresses are independent of the previous payload. Model three
// separate stack checks, consuming both halves of the wide operand.
template<bool Biased>
[[gnu::noinline]] uint64_t frames(Dispatch<Biased>& d, const uint64_t* bases, unsigned start) {
    uint64_t sum=0;
    for (unsigned i=0;i<steps;++i) {
        const auto frame=bases[(start+i)%count];
        uint64_t a, b[2], c;
        auto* p=d.template access<false>(frame-16,8);
        if (!p) return 0;
        std::memcpy(&a,p,8);
        p=d.template access<false>(frame-288,16);
        if (!p) return 0;
        std::memcpy(b,p,16);
        p=d.template access<false>(frame-8,8);
        if (!p) return 0;
        std::memcpy(&c,p,8);
        sum+=a+b[0]+b[1]+c;
    }
    return sum;
}

enum class Pattern { Single, Alternate, Frame };
void measure(Pattern pattern) {
    const bool alternate=pattern==Pattern::Alternate;
    const bool frame=pattern==Pattern::Frame;
    FexMemory m;
    constexpr unsigned bytes=count*8;
    auto* a=m.map(base,bytes,6);
    auto* b=m.map(base+bytes,bytes,6);
    WindowCache windows;
    std::array<unsigned,count> order{};
    std::iota(order.begin(),order.end(),0);
    std::mt19937 rng(3729);
    std::shuffle(order.begin(),order.end(),rng);
    auto address=[&](unsigned j) {
        return base+8*order[j%count]+(alternate && (j&1) ? bytes : 0);
    };
    for (unsigned i=0;i<count;++i) {
        const auto dest=address(i+1);
        auto* p=(alternate && (i&1) ? b : a)+8*order[i];
        std::memcpy(p,&dest,8);
    }
    std::array<uint64_t,count> bases{};
    uint64_t checksum=0;
    if (frame) {
        std::array<unsigned,count> inverse{};
        for (unsigned i=0;i<count;++i) inverse[order[i]]=i;
        for (unsigned i=0;i<count;++i) {
            const unsigned index=36+order[i]%(count-36);
            bases[i]=base+8*index;
            for (unsigned delta : {2u,36u,35u,1u}) checksum+=address(inverse[index-delta]+1);
        }
        checksum*=steps/count;
    }
    Dispatch<false> cached{m,windows};
    Dispatch<true> biased{m,windows};
    for (unsigned round=0;round<28;++round) {
        const unsigned start=rng()%count;
        const auto initial=address(start), expected=frame ? checksum : address(start+steps+17);
        const bool reverse=round%4==1 || round%4==2;
        double times[2]{};
        for (unsigned j=0;j<2;++j) {
            const unsigned mode=j^unsigned(reverse);
            using Clock=std::chrono::steady_clock;
            const auto begin=Clock::now();
            const auto result=frame
                ? (mode ? frames(biased,bases.data(),start) : frames(cached,bases.data(),start))
                : (mode ? chase(biased,initial,steps+17) : chase(cached,initial,steps+17));
            const auto end=Clock::now();
            require(result==expected);
            times[mode]=std::chrono::duration<double,std::nano>(end-begin).count()/(frame ? 3*steps : steps+17);
        }
        if (round>=4) std::printf("%s %s %.6f %.6f\n",frame?"frame":alternate?"alternate":"same",reverse?"BA":"AB",times[0],times[1]);
    }
}
}

int main(int argc,char** argv) {
    boundaries<false>();
    boundaries<true>();
    if (argc==1) return 0;
    require(argc==2);
    const std::string_view option=argv[1];
    require(option=="--benchmark" || option=="--frames");
#ifndef NDEBUG
    throw std::runtime_error("use Release for timing");
#else
    if (option=="--frames") measure(Pattern::Frame);
    else {
        measure(Pattern::Single);
        measure(Pattern::Alternate);
    }
#endif
}
