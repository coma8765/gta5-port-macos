#include "runtime/extra_agc.hpp"
#include <algorithm>

using namespace ps5;
using namespace ps5::runtime;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("extra AGC check failed");
}

void rejects(auto f) {
    try { f(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("invalid AGC call accepted");
}
}

int main() try {
    auto engine = cpu::unicorn();
    constexpr uint64_t dcb = 0x100000, p = 0x200000, data = 0x300000, page = 16384;
    for (auto a : {dcb, p, data}) engine->map(a, page, 6);
    engine->protect_data(p, page, 6);
    auto put = [&](uint64_t addr, auto value) {
        engine->write(addr, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto get = [&]<class T>(uint64_t addr) {
        std::array<uint8_t, sizeof(T)> bytes{};
        engine->read(addr, bytes);
        return std::bit_cast<T>(bytes);
    };
    auto word = [&](unsigned i) { return get.operator()<uint32_t>(p + 4 * i); };
    auto reset = [&] { put(dcb, std::array<uint64_t, 7>{p,p+page,p,p+page,0,0,0}); };
    auto cursor = [&] { return get.operator()<uint64_t>(dcb + 16); };
    ExtraAgc extra;
    std::array<bool, extra_agc_nids.size()> seen{};
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b=0, uint64_t c=0, uint64_t d=0,
                    bool registered=true) {
        const auto pos = std::ranges::find(extra_agc_nids, nid);
        check(pos != extra_agc_nids.end());
        seen.at(pos - extra_agc_nids.begin()) = true;
        return extra.call(nid, *engine, {.rdi=a, .rsi=b, .rdx=c, .rcx=d}, registered, registered);
    };
    for (auto nid : {"eAy8eGNsCuU", "y5K5tPktiL8"}) {
        put(p, std::array{0xc0033700u, 0x1234u});
        check(!call(nid,p,0x103) && word(1)==0x06001234u);
        rejects([&] { call(nid,p,4); });
        check(word(1)==0x06001234u);
    }
    check(!call("tmy-+rBpspY",p,3) && word(1)==0x46001134);
    check(!call("EJBA4dbmvfg",p,5) && word(1)==0x46001534);
    check(!call("d4NZIlguzv0",p,0x1234567887654321ull) && word(2)==0x87654321 && word(3)==0x12345678);
    for (auto wide : {false,true}) {
        std::array<uint32_t,16> wait{0xc0027904u,0x342u,wide ? 0xc8020000u : 0xc8010000u,0,
                                    wide ? 0xc0079300u : 0xc0053c00u,0x81u};
        const auto end = wide ? 13 : 11;
        wait[end]=0xc0017904u;
        wait[end+1]=0x342;
        wait[end+2]=0xc8000000u;
        put(p,wait);
        check(!call("n485EBnIWmk",p,6) && word(5)==0x86);
        check(!call("7nOoijNPvEU",p,0xdeadbeef) && word(8)==0xdeadbeef);
        put(p+4*end,0u);
        rejects([&] { call("7nOoijNPvEU",p,0); });
        check(word(8)==0xdeadbeef);
    }
    for (auto [nid,field] : {std::pair{"Ikfdt-rIqCE",1}, {"7Wa3aeJgeVU",8}, {"rP5xLdOf26k",11}}) {
        // The _0300 exports insert the cache policy before the target.
        std::array<uint32_t,16> packet{};
        packet.fill(0xfeedface);
        packet[0]=field==1 ? 0xc0023f00u : 0xc00c3f00u;
        packet[field+2]=0xfff00000u;
        put(p,packet);
        engine->protect_gpu_readonly(p,page);
        auto unchanged = [&] {
            check(get.operator()<decltype(packet)>(p)==packet);
            check(engine->gpu_readable(p,page) && !engine->gpu_writable(p,page));
        };
        for (unsigned policy : {2u,0u,1u,3u}) {
            const uint32_t length = policy==3 ? 0xfffff : 184;
            const auto arg = field==1 ? policy : policy | 0x100u;
            check(!call(nid,p,arg,0x100000004ull,length));
            packet[field]=4;
            packet[field+1]=1;
            packet[field+2]=0xcff00000u | (policy<<28) | length;
            unchanged();
        }
        if (field==1) rejects([&] { call(nid,p,0x100,4,64); });
        rejects([&] { call(nid,p,4,4,64); });
        rejects([&] { call(nid,p,2,0,64); });
        rejects([&] { call(nid,p,2,5,64); });
        rejects([&] { call(nid,p,2,4,0x100000); });
        rejects([&] { call(nid,p+4,2,4,64); });
        put(p+page-4,packet[0]);
        rejects([&] { call(nid,p+page-4,2,4,64); });
        unchanged();
        engine->protect_data(p,page,4);
        rejects([&] { call(nid,p,2,4,64); });
        unchanged();
        engine->protect_data(p,page,6);
    }
    check(call("W0WEyog0f74",p,1)==0x8a6c000c);
    put(p,std::array{0xc0065800u,3u});
    check(!call("W0WEyog0f74",p,1) && word(1)==0x80000003);
    check(!call("s+VGAMDQ0AQ",data,p,1));
    check(get.operator()<uint64_t>(data)==p+8 && get.operator()<uint64_t>(data+8)==24);
    put(data,0x41424344u);
    for (std::string_view nid : {"N7M3+N-sBCw","8Kly1JrJUlw","BYcSvEsINWU","pxx-GoOSdw4"}) {
        reset();
        const bool set = nid=="BYcSvEsINWU" || nid=="pxx-GoOSdw4";
        check(call(nid,dcb,data,4)==p);
        check(word(0)==0xc001102c && word(1)==0x41424344 && !word(2));
        check(cursor()==p+(set ? 20 : 12));
        if (set) check(word(3)==0xc0001030 && !word(4));
    }
    for (auto nid : {"LFSPFmGc9Hg","rVOmPz2RBlg"}) {
        reset();
        put(data,std::array{1u,1u});
        check(!call(nid,dcb,1,data,2) && cursor()==p);
        put(data,std::array{0u,63u});
        check(!call(nid,dcb,1,data,2,false) && cursor()==p);
        check(call(nid,dcb,1,data,2)==p && cursor()==p+72);
        check(word(0)==0xc0101000 && word(1)==1 && word(2)==1 && word(3)==0x80000000 && !word(17));
    }
    for (auto nid : {"hEK26Wdny6s","opR1JeJZCBU"}) {
        reset();
        check(!call(nid,dcb,2,64) && cursor()==p);
        check(call(nid,dcb,2,63)==p && cursor()==p+48);
        check(word(0)==0xc00a1000 && word(2)==63 && word(3)==UINT32_MAX && word(4)==0x7fffffff);
    }
    for (auto nid : {"FneFypEDRgY","FcgdDM3MB+k"}) {
        reset();
        check(call(nid,dcb,7)==p && cursor()==p+36 && word(0)==0xc0071000 && word(1)==7 && !word(2));
    }
    reset();
    check(call("-KRzWekV120",dcb,5,2)==p && word(0)==0xc0017a00 && word(1)==0x20000243 && word(2)==0x481);
    reset();
    check(!call("GPbUp9jXQa8",dcb,1,2,0,false) && cursor()==p);
    check(call("GPbUp9jXQa8",dcb,1,2)==p && word(0)==0xc0021018 && word(1)==1 && word(2)==2 && !word(3));
    check(!call("RTpj-tIlvZc",0x100000001ull) && call("SwI6QxqwAC0",0)==1);
    check(!call("T6xuVw0KUJo",0x100000004ull) && extra.last_debug_id()==4);
    check(call("hFQ9pUxoLQ4",0,p)==0x8a6c0049);
    check(call("OQTgEXyihvA",data+1,page)==0x8a6c0002);
    check(!call("OQTgEXyihvA",data,page) && !get.operator()<uint64_t>(data));
    check(call("OQTgEXyihvA",data,page)==0x8a6c0048);
    check(call("hFQ9pUxoLQ4",512,p)==0x8a6c000b);
    check(!call("hFQ9pUxoLQ4",511,p) && get.operator()<uint64_t>(p)==data+page-32);
    check(std::ranges::all_of(seen, [](bool v){return v;}));
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
