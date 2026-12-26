#include "services/scoped_ajm.hpp"
#include "services/scoped_media.hpp"
#include "services/scoped_audio.hpp"
#include "services/scoped_ampr.hpp"
#include <cstdio>
#include <ctime>

using namespace ps5;
namespace {
void check(bool value,int line=__builtin_LINE()) {
    if (!value) throw std::logic_error("batch9 test at "+std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,32768> data{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t p,std::span<uint8_t> out) override {
        if (p>data.size() || out.size()>data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(),data.data()+p,out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p,std::span<const uint8_t> in) override {
        if (p==denied || p>data.size() || in.size()>data.size()-p) return cpu::CopyResult::protected_access;
        std::memcpy(data.data()+p,in.data(),in.size());
        return cpu::CopyResult::ok;
    }
    void set(size_t p,auto v) { std::memcpy(data.data()+p,&v,sizeof(v)); }
    template<class T=uint64_t> T get(size_t p) {
        T v; std::memcpy(&v,data.data()+p,sizeof(T)); return v;
    }
};
#ifdef BATCH9_TIMING
template<class F> void measure(const char* nid,F operation) {
    auto now=[] { timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t); return t.tv_sec*1e9+t.tv_nsec; };
    const auto start=now();
    uint64_t sum=0;
    for (unsigned i=0;i<200000;++i) sum+=operation();
    std::printf("%s %.2f ns checksum %llu\n",nid,(now()-start)/200000,(unsigned long long)sum);
}
#endif
}

int main() {
    using namespace services;
    Memory m;
    ScopedAjm ajm;
    ScopedMedia media;
    auto ctx=[&](std::string_view nid,cpu::Registers r){return ajm.dispatch(nid,m,r);};
    auto job=[&](std::string_view nid,cpu::Registers r){
        return media.dispatch(nid,m,r,false,ajm.valid_context(uint32_t(r.rdi)),false);
    };
    constexpr uint32_t invalid=0x80930005, full=0x80930007, bad=0x80930002;
    check(ctx("Q3dyFuwGn64",{.rdi=1})==bad);
    check(!ctx("dl+4eHSzUu4",{.rsi=16}) && m.get<uint32_t>(16)==1);
    check(!ctx("Q3dyFuwGn64",{.rdi=1,.rsi=5}));
    check(!ctx("Wi7DtlLV+KI",{.rdi=1,.rsi=5}));
    check(!ctx("Q3dyFuwGn64",{.rdi=1,.rsi=8}));
    check(job("AxoDrINp4J8",{.rdi=1,.rcx=24})==full && !m.get<uint32_t>(24));
    check(job("RbLbuKv8zho",{.rdi=1,.rsi=1})==0x80930003);

    constexpr uint64_t info=64, buf=512;
    auto init=[&](uint64_t n) { check(!ctx("MmpF1XsQiHw",{.rdi=buf,.rsi=n,.rdx=info})); };
    init(224);
    m.set(112,uint64_t{0x11223344});
    check(!job("ezM2OhNxzck",{.rdi=info,.rsi=4,.rdx=112,.rcx=3,.r8=180}));
    check(m.get(info+8)==40 && m.get<uint32_t>(buf)==0x03000001 &&
          m.get<uint32_t>(buf+4)==4 && m.get(buf+16)==180 &&
          m.get<uint32_t>(buf+24)==8 && m.get(buf+32)==0x223344);
    check(!job("uJ3m8INuikg",{.rdi=info,.rsi=4,.rdx=190}));
    check(m.get(info+8)==72 && m.get<uint32_t>(buf+40)==2 && m.get(buf+56)==190);
    cpu::Registers run{.rsp=200,.rdi=info,.rsi=4,.rdx=2000,.rcx=32,.r8=3000,.r9=48};
    m.set(208,uint64_t{4000});
    check(!job("39WxhR-ePew",run));
    check(m.get(info+8)==136 && m.get<uint32_t>(buf+72)==0x10104 &&
          m.get(buf+80)==(1ull<<47) && m.get(buf+88)==4000 && m.get<uint32_t>(buf+96)==24 &&
          m.get(buf+104)==2000 && m.get(buf+128)==48);
    m.set(256,std::array<uint64_t,6>{800,4,804,5,1200,30});
    cpu::Registers split{.rsp=200,.rdi=info,.rsi=4,.rdx=256,.rcx=2,.r8=288,.r9=1};
    check(!job("SJ3i0DXP8vg",split));
    check(m.get(info+8)==216 && m.get<uint32_t>(buf+136)==0x10204 &&
          m.get(buf+168)==800 && m.get(buf+208)==30);
    const auto saved=m.data;
    check(job("39WxhR-ePew",run)==full && saved==m.data);
    check(job("5tOfnaClcqM",{.rdi=1,.rsi=info,.rdx=19,.r8=160})==0x8093000e);
    check(job("5tOfnaClcqM",{.rdi=1,.rsi=info,.rdx=20,.r8=160})==full && saved==m.data);
    check(job("-qLsfDAywIY",{.rdi=1,.rsi=1})==0x80930004);
    init(512);
    const auto before=m.data;
    m.denied=info+8;
    check(job("39WxhR-ePew",run)==invalid && before==m.data);
    m.denied=0; split.rcx=256;
    check(job("SJ3i0DXP8vg",split)==invalid && before==m.data);
    split.rcx=2; split.rdx=UINT64_MAX;
    check(job("SJ3i0DXP8vg",split)==invalid && before==m.data);
    run.rsp=UINT64_MAX;
    check(job("39WxhR-ePew",run)==invalid && before==m.data);
    m.set(info,info+16);
    check(job("uJ3m8INuikg",{.rdi=info})==invalid && !m.get(info+8));
    check(!ctx("MHur6qCsUus",{.rdi=1}) && !ajm.valid_context(1));
    check(ctx("Wi7DtlLV+KI",{.rdi=1})==bad && job("-qLsfDAywIY",{.rdi=1})==bad);
    check(job("AxoDrINp4J8",{.rdi=1,.rcx=24})==bad);
    for (unsigned i=0;i<64;++i) check(!ctx("dl+4eHSzUu4",{.rsi=16}));
    check(ctx("dl+4eHSzUu4",{.rsi=16})==full && m.get<uint32_t>(16)==65);
    check(!ctx("MHur6qCsUus",{.rdi=2}));
    check(!ctx("dl+4eHSzUu4",{.rsi=16}) && m.get<uint32_t>(16)==66);

    auto ampr=[&](std::string_view id,cpu::Registers r){return scoped_ampr(id,m,r);};
    check(!ampr("8aI7R7WaOlc",{.rdi=info}));
    check(!ampr("N-FSPA4S3nI",{.rdi=info,.rsi=buf,.rdx=512}));
    check(ampr("mQ16-QdKv7k",{.rdi=info,.r8=4096,.r9=4})==0x8002000e);
    check(!ampr("GnxKOHEawhk",{.rdi=info}));
    ScopedAudio audio;
    auto sound=[&](std::string_view id,cpu::Registers r){return audio.dispatch(id,m,r);};
    auto open=[&](unsigned frames){return sound("ekNvsT22rsY",{.rcx=frames,.r8=48000,.r9=1});};
    const auto h=open(256), big=open(4096);
    check(h==1 && big==2);
    check(sound("QOQtbeDqsT4",{.rdi=h,.rsi=31744})==256);
    check(sound("QOQtbeDqsT4",{.rdi=h,.rsi=31745})==0x80260004);
    check(sound("QOQtbeDqsT4",{.rdi=big,.rsi=16384})==4096);
    check(sound("QOQtbeDqsT4",{.rdi=big,.rsi=16385})==0x80260004);
    m.set(400,uint32_t{32769});
    check(sound("b+uAV89IlxE",{.rdi=h,.rsi=1,.rdx=400})==0x80260009);
    check(sound("b+uAV89IlxE",{.rdi=h,.rsi=2,.rdx=UINT64_MAX})==0x80260004);
#ifdef BATCH9_TIMING
    measure("QOQtbeDqsT4",[&]{return sound("QOQtbeDqsT4",{.rdi=h,.rsi=100});});
    measure("GnxKOHEawhk",[&]{return ampr("GnxKOHEawhk",{.rdi=info});});
    measure("MmpF1XsQiHw",[&]{return ctx("MmpF1XsQiHw",{.rdi=buf,.rsi=512,.rdx=info});});
    run.rsp=200;
    measure("39WxhR-ePew",[&]{m.set(info+8,uint64_t{});return job("39WxhR-ePew",run);});
#endif
}
