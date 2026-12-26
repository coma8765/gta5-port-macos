#include "services/fallback_files.hpp"
#include "services/fallback_math.hpp"
#include "services/scoped_direct.hpp"
#include "services/scoped_stat.hpp"
#include <cstdio>
#include <ctime>
#include <cstring>

using namespace ps5;
namespace {
using Direct = services::ScopedDirect;
constexpr uint64_t page=Direct::page;
void check(bool pass,int line=__builtin_LINE()) {
    if (!pass) throw std::logic_error("batch13 check at "+std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,8192> data{};
    bool denied{};
    cpu::CopyResult read(uint64_t at,std::span<uint8_t> out) override {
        if (at>=data.size() || out.size()>data.size()-at) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(),data.data()+at,out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at,std::span<const uint8_t> in) override {
        if (at>=data.size() || in.size()>data.size()-at || denied) return cpu::CopyResult::protected_access;
        std::memcpy(data.data()+at,in.data(),in.size());
        return cpu::CopyResult::ok;
    }
    uint64_t value() const {
        uint64_t v;
        std::memcpy(&v,data.data()+16,8);
        return v;
    }
    void path(const std::string& s) { std::memcpy(data.data()+32,s.c_str(),s.size()+1); }
};
struct Tree final : content::Tree {
    mutable unsigned stats{};
    std::optional<content::Entry> stat(std::string_view name) const override {
        ++stats;
        if (name=="file") return content::Entry{"file",16};
        if (name=="file/x") throw std::runtime_error("not_directory");
        return {};
    }
    std::vector<content::Entry> list(std::string_view) const override { throw std::logic_error("list"); }
    content::Bytes read(std::string_view name,uint64_t offset,size_t n) const override {
        check(name=="file" && offset+n<=16);
        content::Bytes bytes(n);
        for (auto& b:bytes) b=uint8_t(offset++);
        return bytes;
    }
};

// Compare first-fit against a page bitmap after interleaved aligned
// subrange requests, split releases and failed publication attempts.
void allocations(Memory& m) {
    Direct d;
    constexpr unsigned pages=96;
    std::array<bool,pages> used{};
    uint32_t seed=42;
    auto draw=[&](unsigned bound) {
        seed=seed*1664525u+1013904223u;
        return (seed>>8)%bound;
    };
    for (unsigned n=0;n<5000;++n) {
        const auto start=draw(pages), span=1+draw(std::min(12u,pages-start));
        if (draw(3)==0) {
            check(!d.dispatch("MBuItvba6z8",m,{.rdi=start*page,.rsi=span*page}));
            std::fill_n(used.begin()+start,span,false);
        } else {
            const auto alignment=1+draw(6), stop=start+1+draw(pages-start);
            unsigned pos=start;
            while (pos+span<=stop) {
                if (!(pos%alignment) && std::none_of(used.begin()+pos,used.begin()+pos+span,[](bool v){return v;}))
                    break;
                ++pos;
            }
            m.denied=draw(10)==0;
            const auto rc=d.allocate_range(m,{.rdi=start*page,.rsi=stop*page,.rdx=span*page,
                                              .rcx=alignment*page,.r8=12,.r9=16});
            if (pos+span>stop) check(rc==0x80020023);
            else if (m.denied) check(rc==0x8002000e);
            else {
                check(!rc && m.value()==pos*page);
                std::fill_n(used.begin()+pos,span,true);
            }
            m.denied=false;
        }
        if (!(n%100)) {
            auto verify=[](auto&,auto&){};
            d.checkpoint(verify);
        }
        for (unsigned i=0;i<pages;++i) check(d.contains(i*page,page)==used[i]);
    }
    auto corrupt=[](auto& blocks,auto&) { blocks.at(0).end=0; };
    try { d.checkpoint(corrupt); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what())=="checkpoint_direct_range"); }
}
#ifdef BATCH13_TIMING
double now() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    return t.tv_sec*1e9+t.tv_nsec;
}
template<class F> void measure(const char* nid,F op) {
    const auto start=now();
    double sum=0;
    for (unsigned i=0;i<200000;++i) sum+=op(i);
    std::printf("%s %.2f %.3f\n",nid,(now()-start)/200000,sum);
}
void dense(Memory& m) {
    Direct d;
    constexpr unsigned n=Direct::max_blocks;
    const auto begin=now();
    for (unsigned i=0;i<n;++i)
        check(!d.dispatch("B+vc2AO2Zrc",m,{.rdi=page,.rcx=16}) && m.value()==i*page);
    const auto mid=now();
    for (unsigned i=n;i;--i)
        check(!d.dispatch("MBuItvba6z8",m,{.rdi=(i-1)*page,.rsi=page}));
    const auto end=now();
    std::printf("B+vc2AO2Zrc %.2f\nMBuItvba6z8 %.2f\n",(mid-begin)/n,(end-mid)/n);
}
#endif
}

int main() {
    Memory m;
    allocations(m);
    Tree source;
    services::FallbackFiles files(source);
    services::ScopedStat stat(source,files.metadata);
    auto open=[&]{ return files.dispatch("1G3lF1Gg1k8",m,{.rdi=32}); };
    auto both=[&](const std::string& path,uint32_t error) {
        m.path(path);
        check(open()==error && stat.stat(m,32,2048)==error);
    };
    both("",0x80020002);
    both("/app0/"+std::string(256,'x'),0x8002003f);
    both("/app0/"+std::string(1018,'x'),0x8002003f);
    check(!source.stats);
    both("/app0/file/x",0x80020014);
    both("/app0/"+std::string(255,'x'),0x80020002);
    m.path("/app0/file");
    const auto fd=open();
    check(fd==3 && !stat.stat(m,32,2048));
    check(!files.dispatch("kBwCPsYX-m4",m,{.rdi=fd,.rsi=2176}));
    check(!std::memcmp(m.data.data()+2048,m.data.data()+2176,120));
    auto read=[&](std::string_view nid,uint64_t offset=0) {
        return files.dispatch(nid,m,{.rdi=fd,.rsi=4096,.rdx=8,.rcx=offset});
    };
    m.denied=true;
    check(read("Cg4srZ6TKbU")==0xffffffff8002000eull);
    m.denied=false;
    check(read("+r3rMFwItV4",12)==4 && m.data[4096]==12);
    check(read("Cg4srZ6TKbU")==8 && m.data[4096]==0);
    check(files.dispatch("oib76F-12fk",m,{.rdi=fd,.rdx=1})==8);
    check(!files.dispatch("UK2Tl2DWUns",m,{.rdi=fd}));
    check(read("Cg4srZ6TKbU")==0xffffffff80020009ull);
    using namespace services;
    check(guest_float_math(FloatMathOp::ldexp,8.f,0,0xfffffffeu)==2.f);
    check(guest_fmodf(-5.5f,2.f)==-1.5f);
    check(fallback_math("lhpd6Wk6ccs",100.f)==2.f);
    check(std::signbit(fallback_math("ZE6RNL+eLbk",-0.f)));
    check(std::signbit(guest_sinf(-0.f)));
#ifdef BATCH13_TIMING
    dense(m);
    const auto token=open();
    measure("+r3rMFwItV4",[&](unsigned i){return files.dispatch("+r3rMFwItV4",m,
        {.rdi=token,.rsi=4096,.rdx=8,.rcx=i%9});});
    measure("kBwCPsYX-m4",[&](unsigned){return files.dispatch("kBwCPsYX-m4",m,{.rdi=token,.rsi=2048});});
    measure("eV9wAD2riIA",[&](unsigned){return stat.stat(m,32,2048);});
    measure("88Vv-AzHVj8",[](unsigned i){return guest_fmodf(float(i%83)*.25f,2.5f);});
    measure("Q4rRL34CEeE",[](unsigned i){return guest_sinf(float(i%83)*.25f);});
    measure("lhpd6Wk6ccs",[](unsigned i){return fallback_math("lhpd6Wk6ccs",float(i%83+1));});
#endif
}
