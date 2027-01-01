#include "services/scoped_network.hpp"
#include "checkpoint/archive.hpp"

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
        if (p == 7000) return cpu::CopyResult::protected_access;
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
    auto restore = [&] {
        char path[] = "net-state-XXXXXX";
        const auto fd = mkstemp(path);
        check(fd >= 0 && !close(fd) && !unlink(path));
        auto state = [&](auto& ar) { ar(net); };
        checkpoint::Archive{}.save(path, {}, state);
        net = {};
        checkpoint::Archive{}.load(path, {}, state);
        check(!unlink(path));
    };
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
    const auto& [getopt, accept, connect, name, listen, stats] = scoped_net_extra_nids;
    for (auto nid : {getopt, accept, connect, name, listen})
        check(call(nid,1,128,256)==0x80410109 && word(32)==9);
    check(call(accept,1,0,UINT64_MAX)==0x80410109);
    for (auto ptr : std::array<uint64_t,4>{0,7000,8189,UINT64_MAX})
        check(call(accept,1,128,ptr)==0x8041010e && word(32)==14);
    for (int i : {0,10,11,12}) check(call(n[i],99)==0x80410109);
    for (int i : {0,1,3,4,5,6,8,9,11,19,20}) check(call(p[i],99)==UINT32_MAX && word(32)==9);
    m.data[64] = 8; // select on an unavailable descriptor
    check(call(p[16], 99, 64) == UINT32_MAX && word(32) == 9 && word(64) == 8);
    for (int i : {14,15,17,18}) check(call(p[i],99)==UINT64_MAX && word(32)==9);
    check(call(p[21],2,1)==UINT32_MAX && word(32)==50);
    check(!call(p[2],4,1024) && word(1032)<1000000000 && call(p[7])==uint32_t(getpid()));
    check(!call(p[2],15,1024) && word(1032)<1000000000);
    const auto sec = word(1024), ns = word(1032);
    check(call(p[2],3,1024)==UINT32_MAX && word(32)==22 && word(1024)==sec && word(1032)==ns);
    check(call(p[2],15,8190)==UINT32_MAX && word(32)==14);
    check(call(p[2],15,0)==UINT32_MAX && word(32)==14);
    check(call(p[13])==78 && !call(p[12],1152));
    m.data[1152]=1;
    check(call(p[12],1152)==UINT32_MAX && word(32)==78);
    check(call(h[3],1,800)==0x80431001);
    for (auto nid : scoped_http_response_nids) check(call(nid,4)==0x80431001);
    const auto& w = scoped_web_nids;
    auto setup = [&](int i, uint64_t a, uint64_t b) {
        cpu::Registers r{};
        r.rdi=a; r.rsi=b;
        return web.dispatch(w[i],m,r);
    };
    check(setup(0,128,32)==1 && setup(2,16,0)==1 && setup(4,1,1)==1 && setup(6,1,128)==2);
    check(call(stats,2)==0x80410109 && call(stats,1)==0x80410116);
    std::fill(m.data.end()-25, m.data.end(), 0xa5);
    check(call(stats,1,8169)==0x8041010e && m.data.back()==0xa5);
    check(!call(stats,1,8168) && m.data[8167]==0xa5 && word(8168)==32 && !word(8176) && !word(8184));
    check(setup(0,128,8192)==2 && !call(stats,2,8168) && word(8168)==8192);
    check(!setup(1,2,0) && call(stats,2,8168)==0x80410109 && word(8168)==8192);
    check(call(h[2],2)==3 && call(h[4],3)==4 && call(h[5],3)==5);
    check(call(h[3],1,8191)==0x804311fe && !call(h[3],1,800));
    auto token = word(800);
    check(token && !call(h[10],4,token) && !call(h[11],4,1) && !call(h[14],token,512,1));
    check(!call(h[0],4) && !call(h[1],4) && !call(h[9],4,1152) && !word(1152));
    {
        const auto& [send, status, read, headers, length] = scoped_http_response_nids;
        constexpr uint32_t invalid = 0x804311fe, disconnected = 0x80431063, aborted = 0x80431080;
        constexpr uint64_t first = 1280, second = 1288, storage = 6400;
        std::fill_n(m.data.begin()+first, 16, 0x5a);
        const auto before = m.data;
        for (auto nid : scoped_http_response_nids) {
            for (auto id : {0,1,2,3,99}) check(call(nid,id,first,second)==0x80431100);
            check(call(nid,4,first,second)==aborted);
            if (nid != send) check(call(nid,5,first,second)==0x80431025);
        }
        check(call(send,5,0,1)==invalid && call(send,5,UINT64_MAX,2)==invalid);
        check(call(send,5,8191,2)==invalid && call(send,5,128,UINT64_MAX)==invalid);
        check(call(send,5,4094,4)==disconnected && !call(h[0],5));
        for (auto nid : scoped_http_response_nids) check(call(nid,5,first,second)==disconnected);
        check(m.data == before);

        const auto id = call(h[4],3);
        check(id == 6 && !net.supply_http_response(m,5,200,storage,"late"));
        check(!net.supply_http_response(m,id,206,8191,"bad") &&
              net.supply_http_response(m,id,200,storage,"abcdef"));
        check(call(status,id,first)==0x80431025 && !call(send,id));
        const auto supplied = m.data;
        for (auto ptr : std::array<uint64_t,4>{0,7000,8190,UINT64_MAX}) {
            check(call(read,id,ptr,3)==invalid && call(status,id,ptr)==invalid);
            for (auto nid : {headers,length})
                check(call(nid,id,ptr,second)==invalid && call(nid,id,first,ptr)==invalid);
        }
        for (auto nid : {headers,length}) check(call(nid,id,first,first+2)==invalid);
        check(call(headers,id,storage-4,second)==invalid && call(headers,id,first,storage+5)==invalid);
        check(call(headers,id,first,storage+std::strlen(str(storage)))==invalid);
        check(m.data == supplied && !call(status,id,first) && word(first)==0x5a5a5a5a000000c8);
        check(!call(headers,id,first,second) && word(first)==storage && word(second)==std::strlen(str(storage))+1);
        check(std::string_view(str(storage))=="HTTP/1.1 200 \r\nContent-Length: 6\r\n\r\n");
        check(!call(read,id,0,0) && call(read,id,first,2)==2 && !std::memcmp(str(first),"ab",2));
        restore();
        check(!call(send,id) && !call(length,id,first,second) && !uint32_t(word(first)) && word(second)==6);
        check(call(read,id,first,7)==4 && !std::memcmp(str(first),"cdef",4));
        check(!call(read,id,first,1) && !call(read,id,first,1) && !std::memcmp(str(first),"cdef",4));
        check(!call(h[7],id) && call(read,id,first,1)==0x80431100);
    }
    check(!call(h[7],4) && !call(h[6],3) && !call(h[8],1,token));
    check(call(h[10],5,token)==0x80431100 && !setup(5,1,0) && call(h[11],5)==0x80431001);
    for (auto nid : scoped_http_response_nids) check(call(nid,5)==0x80431001);
    std::strcpy(str(128),"https://example.org:456/path?q=1#test");
    check(!call(h[13],2048,128,3072,2000,256) && word(2000)>10 && word(2112)==456);
    check(call(h[12],4096,2000,1,2048,255)==0x80431022 && !word(4096));
    check(!call(h[12],4096,2000,256,2048,255) && !std::strcmp(str(4096),str(128)));
    check(call(h[13],2048,UINT64_MAX,3072,0,256)==0x80433060);

    // Async lookup failures complete immediately, once per registered poll.
    const auto& [create, destroy, forward, records, status, reverse, abort] = scoped_resolver_nids;
    auto resolve = [&](std::string_view nid, cpu::Registers r) {
        return net.resolver.dispatch(nid, m, r, 32);
    };
    std::strcpy(str(128),"test.invalid");
    const auto id = resolve(create, {});
    const auto a = call(n[2],128), b = call(n[2],128);
    constexpr uint64_t event=512, out=560, data=0xaabbccddeeff1122;
    auto registration = [&](uint32_t mask) {
        const std::array<uint64_t,3> fields{(9ull<<32)|mask, 99, data};
        std::memcpy(&m.data[event], fields.data(), sizeof(fields));
    };
    registration(1);
    check(call(n[1],a,2,id,event)==0x80410102);
    check(call(n[1],a,1,id,8184)==0x80410116); // mask is zero
    m.data[8184]=1;
    check(call(n[1],a,1,id,8184)==0x8041010e); // truncated event
    check(!call(n[1],a,1,id,event) && call(n[1],a,1,id,event)==0x80410130);
    registration(2);
    check(!call(n[1],b,1,id,event));
    check(resolve(forward, {.rdi=id,.rsi=128,.rdx=256})==0x804101e1);
    check(!call(n[4],a,out,1)); // synchronous lookup publishes no readiness
    const cpu::Registers async{.rdi=id,.rsi=128,.rdx=256,.r9=1};
    check(!resolve(forward,async) && word(32)==2);
    check(!resolve(status,{.rdi=id,.rsi=640}) && word(640)==0x804101e1);
    check(call(n[4],a,8170,1)==0x8041010e);
    check(call(n[4],a,out,1)==1 && word(out)==0x10001 && word(out+8)==id && word(out+16)==data);
    check(!call(n[4],a,out,1) && !call(n[4],b,out,1));
    registration(1);
    check(!call(n[1],b,2,id,event) && call(n[4],b,out,1)==1 && !call(n[4],b,out,1));
    check(!resolve(abort,{.rdi=id,.rsi=1}) && !resolve(forward,async));
    check(!resolve(status,{.rdi=id,.rsi=640}) && word(640)==0x80410104);
    restore();
    check(call(n[4],a,out,1)==1 && word(out)==0x10011); // interrupted lookup adds HUP
    check(!call(n[1],b,3,id) && call(n[1],b,3,id)==0x80410102 && !call(n[4],b,out,1));
    check(!resolve(forward,async) && !resolve(forward,async)); // coalesce unread results
    check(call(n[4],a,out,1)==1 && word(out)==0x10001 && !call(n[4],a,out,1));
    // A short output fits only the first record. The second registration
    // must still be ready, without duplicating the first one on retry.
    const auto second = resolve(create, {});
    check(second > id && !call(n[1],a,1,second,event));
    auto another = async;
    another.rdi = second;
    check(!resolve(forward,another) && !resolve(forward,async));
    check(call(n[4],a,8168,2)==1 && word(8176)==id);
    check(call(n[4],a,out,2)==1 && word(out+8)==second && !call(n[4],a,out,2));
    check(!resolve(destroy,{.rdi=second}));
    check(!resolve(forward,async) && !resolve(destroy,{.rdi=id}) && resolve(create,{})==id);
    check(!resolve(forward,async) && !call(n[4],a,out,1)); // no stale registration on reuse
    check(!call(n[1],a,1,id,event) && !call(n[3],a) && call(n[4],a,out,1)==0x80410109);
    check(!call(n[3],b) && !resolve(destroy,{.rdi=id}));
}
