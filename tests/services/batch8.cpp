#include "../../experiments/live/scoped_acb.hpp"
#include "../../experiments/live/scoped_flow.hpp"
#include "../../experiments/live/scoped_index.hpp"
#include "../../experiments/live/scoped_packets.hpp"
#include "services/agc_sizes.hpp"
#include <cstdio>
#include <ctime>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
constexpr uint64_t desc=64, sp=160, cursor=512, end=cursor+0x11000;
void check(bool ok,int line=__builtin_LINE()) {
    if (!ok) throw std::runtime_error("batch8 line "+std::to_string(line));
}
struct Ram final : cpu::GuestMemory {
    std::array<uint8_t,end> bytes{};
    bool protect{},wrapped{};
    cpu::CopyResult read(uint64_t p,std::span<uint8_t> out) override {
        if (out.size() && p>UINT64_MAX-(out.size()-1)) wrapped=true;
        if (p>end || out.size()>end-p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(),bytes.data()+p,out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p,std::span<const uint8_t> in) override {
        if (p>end || in.size()>end-p) return cpu::CopyResult::unmapped;
        if (protect && p==desc+16) return cpu::CopyResult::protected_access;
        std::memcpy(bytes.data()+p,in.data(),in.size());
        return cpu::CopyResult::ok;
    }
    template<class T> void put(size_t p,T v) { std::memcpy(bytes.data()+p,&v,sizeof(v)); }
    template<class T> T get(size_t p) const { T v; std::memcpy(&v,bytes.data()+p,sizeof(v)); return v; }
};
struct Engine final : cpu::Engine {
    Ram ram;
    cpu::GuestMemory& memory() override { return ram; }
    bool gpu_readable(uint64_t p,uint64_t n) const override { return p>=cursor && p<=end && n<=end-p; }
    void map(uint64_t,uint64_t,unsigned) override { check(false); }
    void write(uint64_t,std::span<const uint8_t>) override { check(false); }
    void read(uint64_t,std::span<uint8_t>) override { check(false); }
    unsigned create(cpu::Registers) override { throw std::runtime_error("unexpected_create"); }
    void set_r11(unsigned,uint64_t) override { check(false); }
    cpu::Exit run(unsigned,uint64_t,std::chrono::steady_clock::time_point,uint64_t) override {
        throw std::runtime_error("unexpected_run");
    }
    bool began_execution() const override { return false; }
    void cancel() override { check(false); }
};
}
int main(int argc,char**) {
    Engine e;
    auto& m=e.ram;
    m.put(desc,std::array<uint64_t,7>{cursor,end,cursor,end});
    const ScopedStackBounds stack{sp,sp+64};
    const auto reset=[&]{ m.put(desc+16,cursor); };
    cpu::Registers r{.rsp=sp,.rdi=desc,.rsi=1,.rdx=2,.rcx=0x123400,.r8=cursor,.r9=2};
    for (auto write : {scoped_acb_write,scoped_write_data}) {
        for (unsigned n : {1u,2u,64u,65u,0x3ffdu}) {
            reset();
            r.r9=n;
            for (unsigned i=0;i<n;++i) m.put(cursor+4*i,0xdead0000u+i);
            check(write(e,r,stack)==cursor);
            check(m.get<uint64_t>(desc+16)==cursor+16+4*n);
            check(m.get<uint32_t>(cursor)==(0xc0003700u | ((n+2)<<16)));
            check(m.get<uint32_t>(cursor+4)==(write==scoped_acb_write ? 0x04000100u : 0x44000000u));
            for (unsigned i=0;i<n;++i) check(m.get<uint32_t>(cursor+16+4*i)==0xdead0000u+i);
            reset();
            const auto prior=m.bytes;
            m.protect=true;
            try { write(e,r,stack); check(false); }
            catch (const std::runtime_error& err) { check(std::string_view(err.what())=="agc_cursor_unwritable"); }
            check(prior==m.bytes);
            m.protect=false;
        }
        r.r8=UINT64_MAX-1;
        r.r9=2;
        try { write(e,r,stack); check(false); }
        catch (const std::runtime_error& err) { check(std::string_view(err.what())=="invalid_scoped_write_payload"); }
        check(!m.wrapped);
        r.r8=cursor;
    }
    // The reserved-payload overload must keep bytes beyond the packet.
    for (size_t n:{68u,69u}) {
        reset();
        m.put(cursor+4,0xdeadbeefu);
        check(runtime::append_agc_packet(e,desc,std::array{0xc0001000u},n-1)==cursor);
        check(m.get<uint32_t>(cursor+4)==0xdeadbeefu && m.get<uint64_t>(desc+16)==cursor+4*n);
    }
    const auto query=std::ranges::find(services::agc_sizes,"C4l9fB17t8w",&services::AgcSizeImport::nid);
    check(query!=services::agc_sizes.end());
    const auto index=size_t(query-services::agc_sizes.begin());
    for (unsigned kind=0;kind<64;++kind) {
        const auto packet=scoped_event_packet({.rsi=0x100u+kind,.rdx=0x1000});
        check(services::agc_size(index,{.rdi=kind})==packet.size*4);
    }
    if (argc==1) return 0;
    auto measure=[&](unsigned id,auto call) {
        constexpr unsigned loops=200000;
        uint64_t sum{};
        const auto start=std::clock();
        for (unsigned i=0;i<loops;++i) {
            reset();
            sum+=call(i);
            sum+=m.get<uint32_t>(cursor);
        }
        const auto elapsed=std::clock()-start;
        std::printf("%u,%.2f,%llu\n",id,1e9*elapsed/CLOCKS_PER_SEC/loops,(unsigned long long)sum);
    };
    r.r8=256;
    measure(695,[&](unsigned){ return scoped_acb_write(e,r,stack); });
    measure(708,[&](unsigned){ return scoped_write_data(e,r,stack); });
    r.rcx=0; r.r9=256;
    measure(696,[&](unsigned){ return scoped_acb_wait(e,r,stack); });
    measure(726,[&](unsigned){ return scoped_wait_reg_mem(e,r,stack); });
    for (auto [id,n]:std::array<std::pair<unsigned,unsigned>,6>{{{714,0},{716,7},{717,6},{718,2},{722,4},{723,3}}})
        measure(id,[&](unsigned){ return scoped_index(e,scoped_index_nids[n],r,stack); });
    for (auto [id,n]:std::array<std::pair<unsigned,unsigned>,3>{{{705,3},{706,0},{727,4}}})
        measure(id,[&](unsigned){ return scoped_flow(e,scoped_flow_nids[n],r,stack); });
}
