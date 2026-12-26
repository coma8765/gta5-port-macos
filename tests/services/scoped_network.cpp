#include "services/scoped_network.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_network_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    using namespace services;
    Memory m;
    ScopedWeb web;
    ScopedNetwork net;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0, uint64_t e=0) {
        cpu::Registers r{};
        r.rdi=a; r.rsi=b; r.rdx=c; r.rcx=d; r.r8=e;
        return net.dispatch(nid, m, r, 32, web);
    };
    auto word = [&](size_t p) { uint64_t v; std::memcpy(&v, &m.data.at(p), 8); return v; };
    auto str = [&](size_t p) { return reinterpret_cast<char*>(&m.data.at(p)); };
    const auto& n = network_net_nids;
    const auto& p = network_posix_nids;
    const auto& h = network_http_nids;
    check(call(network_ctl_nids[0],1,100)==0x80412108 && !call(network_ctl_nids[1]));
    check(call(n[7],0x1234)==0x3412);
    std::strcpy(str(128),"192.0.2.1");
    check(call(n[9],2,128,256)==1 && word(256)==0x010200c0);
    check(call(n[8],2,256,384,3)==0 && word(32)==28 && !word(384));
    check(call(n[8],2,256,384,32)==384 && !std::strcmp(str(384),str(128)));
    std::strcpy(str(128),"::1");
    check(call(p[10],28,128,256)==1 && m.data[271]==1);
    check(call(n[9],28,128,8190)==0x8041010e && word(32)==14);
    check(call(n[9],99,128,256)==0x8041012f);
    check(call(n[5],512)==0 && m.data[512]==2 && m.data[517]==1);
    check(call(n[6],UINT32_MAX)==0);
    check(call(n[2],128)==0x4000 && call(n[1],0x4000,3,7)==0x80410109);
    check(!call(n[4],0x4000,512,1) && !call(n[3],0x4000) && call(n[3],0x4000)==0x80410109);
    check(call(n[13],128,2,2)==0x80410132 && word(32)==50);
    for (int i : {0,10,11,12}) check(call(n[i],99)==0x80410109);
    for (int i : {0,1,3,4,5,6,8,9,11,19,20}) check(call(p[i],99)==UINT32_MAX && word(32)==9);
    m.data[64] = 8; // select on an unavailable descriptor
    check(call(p[16], 99, 64) == UINT32_MAX && word(32) == 9 && word(64) == 8);
    for (int i : {14,15,17,18}) check(call(p[i],99)==UINT64_MAX && word(32)==9);
    check(call(p[21],2,1)==UINT32_MAX && word(32)==50);
    check(!call(p[2],4,1024) && word(1032)<1000000000 && call(p[7])==uint32_t(getpid()));
    check(call(p[13])==78 && !call(p[12],1152));
    m.data[1152]=1;
    check(call(p[12],1152)==UINT32_MAX && word(32)==78);
    check(call(h[3],1,800)==0x80431001);
    const auto& w = scoped_web_nids;
    auto setup = [&](int i, uint64_t a, uint64_t b) {
        cpu::Registers r{};
        r.rdi=a; r.rsi=b;
        return web.dispatch(w[i],m,r);
    };
    check(setup(0,128,32)==1 && setup(2,16,0)==1 && setup(4,1,1)==1 && setup(6,1,128)==2);
    check(call(h[2],2)==3 && call(h[4],3)==4 && call(h[5],3)==5);
    check(call(h[3],1,8191)==0x804311fe && !call(h[3],1,800));
    auto token = word(800);
    check(token && !call(h[10],4,token) && !call(h[11],4,1) && !call(h[14],token,512,1));
    check(!call(h[0],4) && !call(h[1],4) && !call(h[9],4,1152) && !word(1152));
    check(!call(h[7],4) && !call(h[6],3) && !call(h[8],1,token));
    check(call(h[10],5,token)==0x80431100 && !setup(5,1,0) && call(h[11],5)==0x80431001);
    std::strcpy(str(128),"https://example.org:456/path?q=1#test");
    check(!call(h[13],2048,128,3072,2000,256) && word(2000)>10 && word(2112)==456);
    check(call(h[12],4096,2000,1,2048,255)==0x80431022 && !word(4096));
    check(!call(h[12],4096,2000,256,2048,255) && !std::strcmp(str(4096),str(128)));
    check(call(h[13],2048,UINT64_MAX,3072,0,256)==0x80433060);
}
