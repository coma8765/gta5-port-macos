#include "scoped_web_models.hpp"
#include "services/scoped_guest_dialogs.hpp"
#include "services/scoped_network.hpp"
#include "services/scoped_np.hpp"
#include "services/batch3.hpp"
#include <cstdio>
#include <ctime>
#include <string>

using namespace ps5;
using namespace ps5::services;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error("batch15 test line " + std::to_string(__LINE__)); } while (false)
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> bytes{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> b) override {
        if (!p || p > bytes.size() || b.size() > bytes.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(b.data(),bytes.data()+p,b.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> b) override {
        if (!p || p > bytes.size() || b.size() > bytes.size()-p) return cpu::CopyResult::unmapped;
        if (p==4000) return cpu::CopyResult::protected_access;
        std::memcpy(bytes.data()+p,b.data(),b.size());
        return cpu::CopyResult::ok;
    }
    void set(size_t p, uint64_t v) { std::memcpy(bytes.data()+p,&v,8); }
    uint64_t get(size_t p) const { uint64_t v; std::memcpy(&v,bytes.data()+p,8); return v; }
};
std::string_view nid(unsigned id) {
    for (auto& e : Batch3::entries) if (e.symbol==id) return e.nid;
    throw std::runtime_error("missing symbol");
}
}

int main(int argc, char**) {
    using namespace runtime::live_profile;
    using R = cpu::Registers;
    Memory m;
    Batch3 batch;
    ScopedMedia media;
    ScopedNetwork net;
    ScopedWeb web;
    auto prior = [&](unsigned id, R r) {
        return batch.dispatch(nid(id),m,r,32,&media);
    };
    auto network = [&](std::string_view id, uint64_t a, uint64_t b, uint64_t c=0) {
        return net.dispatch(id,m,{.rdi=a,.rsi=b,.rdx=c},32,web);
    };
    m.set(64,1);
    CHECK(!prior(363,{.rdi=64}) && !m.get(64));
    CHECK(network("obuxdTiwkF8",1,64)==0x80412108 && !m.get(64));
    CHECK(network("obuxdTiwkF8",22,64)==0x80412106);
    CHECK(network("hLuXdjHnhiI",UINT32_MAX,0)==0);
    CHECK(network("hLuXdjHnhiI",7,64,1)==0x80410109 && m.get(32)==9);
    CHECK(network("6Oc0bLsIYe0",4000,0)==0x8041010e && m.get(32)==14);
    CHECK(!network("6Oc0bLsIYe0",64,0) && m.get(64)==0x010035535002);
    constexpr auto pton="8Kcp5d-q1Uo";
    std::memcpy(m.bytes.data()+4086,"192.0.2.1 ",10);
    CHECK(network(pton,2,4086,80)==1 && m.get(80)==0x010200c0);
    CHECK(network(network_posix_nids[10],2,4086,80)==UINT32_MAX && m.get(32)==14);
    auto parse = [&](const char* text, int family) {
        std::strcpy(reinterpret_cast<char*>(m.bytes.data()+128),text);
        return network(pton,family,128,80);
    };
    CHECK(!parse("::1 ",28) && !parse("::ffff:192.00.2.1",28));
    CHECK(!parse("192.00.2.1",2) && m.get(80)==0x010200c0);
    CHECK(parse("::ffff:192.0.2.1\t",28)==1 && m.bytes[95]==1);
    CHECK(parse("192.0.2.1",2)==1 && network(pton,2,128,0)==1);

    ScopedGuestDialogs dialogs;
    auto show = [&]{ return dialogs.dispatch("DHmwsa6S8Tc",m,{.rdi=0x100000007}); };
    CHECK(!show() && dialogs.store_icon_visible() && dialogs.store_icon_position()==7);
    ScopedGuestDialogs restored;
    auto save = [&](auto&... fields) {
        auto load = [&](auto&... outputs) { ((outputs=fields),...); };
        restored.checkpoint(load);
    };
    dialogs.checkpoint(save);
    CHECK(!dialogs.dispatch("dsqCVsNM0Zg",m,{}) && !dialogs.store_icon_visible());
    CHECK(restored.store_icon_visible() && restored.store_icon_position()==7);
    CHECK(!show());
    dialogs.reset(0xa8);
    CHECK(!dialogs.store_icon_visible() && !dialogs.store_icon_position());

    auto create = [&]{ return media.dispatch("N+mr7GjTvr8",m,{}); };
    auto submit = [&](uint64_t id) {
        return media.dispatch("KI4dHLlTNl0",m,{.rdi=id,.rsi=224,.rdx=256});
    };
    auto poll = [&](uint64_t id, uint64_t output=288) {
        return media.dispatch("gjSyfzSsDcE",m,{.rdi=id,.rsi=output});
    };
    m.set(256,99);
    auto id=create();
    CHECK(!submit(id) && poll(id)==1 && !prior(382,{.rdi=id}));
    CHECK(!poll(id) && m.get(288)==0x80550304 && m.get(256)==99);
    CHECK(!prior(380,{.rdi=id}) && poll(id)==0x80550306);
    id=create();
    CHECK(!submit(id) && poll(id)==1 && poll(id,4000)==0x80550301);
    CHECK(!poll(id) && !poll(id) && m.get(288)==0x80550006 && m.get(256)==99);

    ScopedNp np;
    CHECK(!np.load(0x115));
    CHECK(!np.dispatch("8x++mBOUeso",m,{.rdi=320}));
    CHECK(!np.dispatch("UYPxv8MIzGo",m,{.rdi=320,.rsi=384}));
    CHECK(!np.dispatch("52AlYvq+dmk",m,{.rdi=320}));
    auto method = [&](std::string_view name, uint64_t self, uint64_t arg=0) {
        const auto it=std::ranges::find(web_methods,name,&WebMethod::nid);
        CHECK(it!=web_methods.end());
        const auto pc=web_model_first+2*(it-web_methods.begin());
        return web_method(pc,web_model_module,name).invoke(name,m,{.rdi=self,.rsi=arg});
    };
    m.set(408,224);
    CHECK(method("dVCh5JiPsSY",400)==224);
    m.set(448,1); m.set(456,2);
    CHECK(!method("ANB19+6-3fg",448) && !m.get(448) && !m.get(456));
    CHECK(!method("TIdDZeVUTJ4",480) && !method("9IygJEdu7Lg",480,384));
    CHECK(m.get(488)==488 && method("9IygJEdu7Lg",480,384)==0x8055350f);
    m.set(512,1);
    CHECK(!method("Z-IQIsCmGnQ",512) && !method("KJTzMXmYY+U",512));
    CHECK(prior(489,{.rdi=448})==0x80552907 && prior(492,{.rdi=448})==0x80552907);
    CHECK(prior(494,{.rdi=448})==0x80552907 && !m.get(512));
    CHECK(method("8EuesH8mP8c",448)==0x80553508);
    CHECK(!method("egm8uuznnW4",480) && !method("E0CTYxeKBnw",448));
    CHECK(!np.dispatch("oTirsxQpqj0",m,{.rdi=384}) && !m.get(384));

    // A synthetic guest-owned response exercises getters independently of
    // signed-out requests. Never fabricate a response during dispatch.
    m.set(512,640); m.set(640,2);
    CHECK(method("KJTzMXmYY+U",512)==640 && !method("+6Xo+7GdUGM",640));
    m.bytes[688]=1;
    CHECK(method("+6Xo+7GdUGM",640)==1);
    CHECK(!method("s+xL+l2aMsg",512) && m.get(640)==1);
    try { method("s+xL+l2aMsg",512); CHECK(false); }
    catch (const std::runtime_error& e) {
        CHECK(std::string_view(e.what())=="web_owned_final_release" && m.get(640)==1);
    }

    if (argc>1) {
        auto bench = [](int index,auto call) {
            std::array<double,5> times{};
            uint64_t sum{};
            for (auto& t : times) {
                const auto start=std::clock();
                for (unsigned i=0;i<200000;++i) sum+=call(i);
                t=double(std::clock()-start)*1e9/CLOCKS_PER_SEC/200000;
            }
            std::sort(times.begin(),times.end());
            std::printf("%d,%.2f,%llu\n",index,times[2],static_cast<unsigned long long>(sum));
        };
        bench(218,[&](unsigned i){return network(pton,2,128,80+(i&1));});
        bench(100,[&](unsigned i){return network("6Oc0bLsIYe0",64+(i&1),0);});
        bench(352,[&](unsigned i){return network("obuxdTiwkF8",1+(i&1),64);});
        bench(353,[&](unsigned i){return network("hLuXdjHnhiI",7+(i&1),64,1);});
        bench(381,[&](unsigned i){return poll(id,288+(i&1));});
    }
}
