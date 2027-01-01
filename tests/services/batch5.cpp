#include "services/batch5.hpp"
#include <cstdio>
#include <ctime>
#include <string>

using namespace ps5;
using namespace ps5::services;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error("batch5 test line " + std::to_string(__LINE__)); } while (false)
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,8192> bytes{};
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
    for (auto& e : Batch5::entries) if (e.symbol==id) return e.nid;
    throw std::runtime_error("missing symbol");
}
}

namespace {
struct Tree final : content::Tree {
    std::optional<content::Entry> stat(std::string_view) const override { return {}; }
    std::vector<content::Entry> list(std::string_view) const override { return {}; }
    content::Bytes read(std::string_view,uint64_t,size_t) const override {
        throw std::runtime_error("unexpected_tree_read");
    }
};
}
int main(int argc,char**) {
    static_assert(std::size(Batch5::entries)==46);
    Batch5 batch;
    Memory m;
    Tree tree;
    ScopedPlayGo playgo(tree);
    constexpr std::array<uint32_t,4> params{0x80000000, UINT32_MAX, 0xfffffffe, 17};
    ScopedAppContent app(params);
    ScopedPad pad;
    ExtraSave save;
    using R=cpu::Registers;
    constexpr uint32_t user=ScopedUser::initial_user;
    auto call=[&](unsigned id,R r={}) {
        return batch.dispatch(nid(id),m,r,playgo,app,pad,save);
    };
    auto stop=[&](unsigned id,R r,std::string_view reason) {
        const auto snapshot=m.bytes;
        try { call(id,r); }
        catch (const std::runtime_error& e) { CHECK(e.what()==reason && snapshot==m.bytes); return; }
        CHECK(false);
    };
    for (auto& e:Batch5::entries) {
        CHECK(batch.accepts(e.module,e.library,e.nid));
        CHECK(!batch.accepts(e.library,e.library,e.nid));
        CHECK(!batch.accepts(e.module,"wrong",e.nid));
        CHECK(!batch.accepts(e.module,e.library,"nid:"+std::string(e.nid)));
    }
    stop(63,{},"playgo_module_not_loaded");
    CHECK(!playgo.load(131));
    CHECK(call(63)==0x80b20009 && !call(63,{.rdi=1,.rcx=8}) && m.get(8)==1000);
    CHECK(call(63,{.rdi=1,.rsi=32,.rdx=1001,.rcx=8})==0x80b2000b);
    CHECK(!call(63,{.rdi=1,.rsi=32,.rdx=4,.rcx=8}) && m.get(32)==0x0003000200010000 && m.get(8)==4);
    m.set(32,UINT64_MAX);
    CHECK(call(63,{.rdi=1,.rsi=32,.rdx=4,.rcx=4000})==0x80b2000a && m.get(32)==UINT64_MAX);
    CHECK(call(68,{.rdi=1,.rsi=32,.rdx=1})==0x80b2000c);
    m.set(32,1<<16);
    CHECK(call(68,{.rdi=1,.rsi=32,.rdx=1})==0x80b20010);
    m.set(32,(3<<16)+999);
    CHECK(!call(68,{.rdi=1,.rsi=32,.rdx=2}));
    CHECK(call(68,{.rdi=1,.rsi=UINT64_MAX,.rdx=1})==0x80b2000a);

    stop(71,{},"app_content_module_not_loaded");
    stop(76,{},"app_content_module_not_loaded");
    stop(257,{.rdi=1,.rsi=272},"app_content_module_not_loaded");
    CHECK(!app.load(180) && call(71)==0x80d90001);
    CHECK(call(76)==0x80d90001);
    CHECK(call(257,{.rdi=1,.rsi=272})==0x80d90001);
    CHECK(!app.dispatch(scoped_app_content_nids[0],m,{.rdi=64,.rsi=128}));
    for (unsigned id=71;id<=74;++id) {
        CHECK(call(id,{.rsi=200,.rdx=240})==0x80d90005);
        m.bytes[217]=1;
        CHECK(call(id,{.rsi=200,.rdx=240})==0x80d90002);
        m.bytes[217]=0;
    }
    CHECK(call(75,{.rdi=240})==0x80d90005);
    CHECK(call(76)==0x80d90002 && call(76,{.rdi=240})==0x80d90004);
    CHECK(call(205,{.rdi=240,.rsi=272})==0x80d90004);
    CHECK(!app.dispatch(scoped_app_content_nids[1],m,{.rsi=240}));
    CHECK(call(76,{.rdi=241})==0x80d90004 && call(76,{.rdi=8177})==0x80d90002);
    const auto mounted=m.bytes;
    CHECK(!call(76,{.rdi=240}) && app.mounted() && m.bytes==mounted);
    m.set(272,UINT64_MAX);
    CHECK(call(204,{.rdi=240,.rsi=272})==0x80d90004);
    CHECK(!call(205,{.rdi=240,.rsi=272}) && !m.get(272));
    for (unsigned id=1;id<=4;++id) {
        m.set(271,UINT64_MAX);
        CHECK(!call(257,{.rdi=id,.rsi=272}));
        CHECK(m.get(271)==(0xffffff00000000ffull | (uint64_t(params[id-1])<<8)));
    }
    CHECK(!call(257,{.rdi=4,.rsi=8188}) && (m.get(8184)>>32)==17);
    const auto before=m.bytes;
    for (auto ptr:std::array<uint64_t,4>{0,4000,8189,UINT64_MAX})
        CHECK(call(257,{.rdi=1,.rsi=ptr})==0x80d90002 && m.bytes==before);
    CHECK(call(257,{.rdi=5,.rsi=272})==0x80d90002 && m.bytes==before);
    stop(257,{.rsi=272},"missing_app_integer_metadata"); // SKU requires separate entitlement data.
    ScopedAppContent empty;
    CHECK(!empty.load(180) && !empty.dispatch(scoped_app_content_nids[0],m,{.rdi=64,.rsi=128}));
    R integer{.rdi=1,.rsi=272};
    CHECK(!batch.dispatch(nid(257),m,integer,playgo,empty,pad,save) && !uint32_t(m.get(272)));
    for (unsigned id=113;id<=118;++id) {
        CHECK(!call(id,{.rdi=user,.rsi=288}) && m.get(288)==(id==115 || id==116 || id==118));
        CHECK(call(id,{.rsi=288})==0x80960009 && call(id,{.rdi=user,.rsi=4000})==0x80960005);
    }
    // The single connected offline profile has a 32-bit age-level field.
    m.set(288,0xdeadbeef00000000ull);
    const auto untouched=m.bytes;
    CHECK(call(386)==0x80960009);
    CHECK(call(386,{.rdi=user+1,.rsi=288})==0x80960009 && m.bytes==untouched);
    for (auto ptr:std::array<uint64_t,4>{0,4000,8189,UINT64_MAX})
        CHECK(call(386,{.rdi=user,.rsi=ptr})==0x80960005 && m.bytes==untouched);
    CHECK(!call(386,{.rdi=user,.rsi=288}) && m.get(288)==0xdeadbeefffffffffull);

    CHECK(call(232)==0x80bc0031 && call(234)==0x80bc0002);
    CHECK(!call(232,{.rdi=user,.rsi=320}) && call(232,{.rdi=user,.rsi=320})==0x80bc0001);
    CHECK(call(234)==0x80bc0022 && !call(234,{.rdi=88}));
    CHECK(!call(233,{.rdi=user}) && call(233,{.rdi=user})==0x80bc0002);
    CHECK(call(239)==0x80920003 && call(245)==0x80920005);
    CHECK(!pad.dispatch(pad_init_nid,m,{}) && pad.dispatch(pad_open_nid,m,{.rdi=user})==1);
    m.set(384,UINT64_MAX);
    CHECK(!call(239,{.rdi=1,.rsi=384}) && m.get(384)==UINT64_MAX-255);
    CHECK(!call(245,{.rdi=1,.rsi=384}) && !m.get(384));
    CHECK(call(245,{.rdi=1,.rsi=4000})==0x80920001);
    CHECK(pad.dispatch(pad_open_nid,m,{.rdi=user,.rsi=2})==0x20);
    m.set(384,UINT64_MAX);
    CHECK(!call(239,{.rdi=0x20,.rsi=384}) && m.get(384)==UINT64_MAX-255);
    CHECK(!call(245,{.rdi=0x20,.rsi=384}) && !m.get(384));
    CHECK(!pad.dispatch(scoped_pad_nids[0],m,{.rdi=0x20}));
    CHECK(call(245,{.rdi=0x20,.rsi=384})==0x80920003);
    CHECK(!call(400) && call(401)==0x80b80003 && call(418)==0x80b80003 && !call(405) && call(400)==1);
    CHECK(call(401)==0x80b80005 && call(405)==0x80b80004 && call(418)==0x80b8000d);
    CHECK(!call(418,{.rdi=420}) && call(400)==3);
    for (auto p:std::array<uint64_t,4>{0,4000,8177,UINT64_MAX})
        CHECK(call(401,{.rdi=p})==0x80b8000d);
    m.set(420,UINT64_MAX); m.set(428,UINT64_MAX); m.set(436,UINT64_MAX);
    CHECK(!call(401,{.rdi=420}) && m.get(420)==1 && !m.get(428) && m.get(436)==UINT64_MAX);
    CHECK(!call(410) && call(410)==0x80b80003 && !call(405));
    batch.reset_signin();
    CHECK(!call(400) && call(401)==0x80b80003);
    stop(532,{.rdi=448},"invalid_content_export_init");
    m.set(448,16384); m.set(456,16384);
    CHECK(!call(532,{.rdi=448}));
    stop(532,{.rdi=448},"content_export_already_initialized");
    CHECK(!call(533) && call(533)==0x809d3004);
    CHECK(call(534,{.rdi=448+16})==0x809d1003 && !call(534,{.rdi=448}));
    CHECK(call(534)==0x809d1002 && !call(535) && call(535)==0x809d1001);
    CHECK(call(536)==0x809d5001 && !call(536,{.rdi=448}));
    CHECK(call(536,{.rdi=448})==0x809d5003 && !call(537) && call(537)==0x809d5002);

    m.set(520,608); m.set(608,'A');
    CHECK(call(221,{.rdi=512})==0x809f0008 && call(222,{.rsi=608})==0x809f0008);
    m.set(608,'/');
    CHECK(call(221,{.rdi=512})==0x809f0000 && call(222)==0x809f0000);
    constexpr uint64_t sync_at=8184, sync_user_slot=(7ull<<32)|user;
    m.set(sync_at,sync_user_slot);
    for (auto ptr:std::array<uint64_t,3>{0,sync_at+1,UINT64_MAX})
        CHECK(call(229,{.rdi=ptr})==0x809f0000);
    CHECK(call(229,{.rdi=sync_at})==0x809f0001);
    CHECK(call(223,{.rdi=608})==0x809f0001 && !save.initialize());
    CHECK(call(229,{.rdi=sync_at})==0x809f0012);
    CHECK(!call(223,{.rdi=608}) && !m.get(608));
    constexpr uint64_t setup=640, get=704, set=768, desc=832, data=960, dst=992;
    m.set(setup,(uint64_t(user)<<32)|1); m.set(setup+8,32); m.set(setup+24,1280); m.set(setup+40,7);
    m.set(1280,123);
    m.set(get,user); m.set(get+8,desc); m.set(get+32,7);
    m.set(set,user); m.set(set+8,desc); m.set(set+32,(7ull<<32)|2);
    m.set(desc,data); m.set(desc+8,8); m.set(desc+16,4); m.set(data,456);
    CHECK(call(226,{.rdi=setup,.rsi=4000})==0x809f0000);
    CHECK(call(227,{.rdi=get})==0x809f0012);
    CHECK(!call(226,{.rdi=setup,.rsi=1024}) && !m.get(1024));
    m.set(desc+64,UINT64_MAX); m.set(desc+72,8);
    CHECK(call(228,{.rdi=set})==0x809f0000);
    m.set(desc,dst); m.set(dst,UINT64_MAX);
    CHECK(!call(227,{.rdi=get}) && !m.get(dst));
    m.set(desc,data); m.set(desc+64,data); m.set(desc+80,16);
    CHECK(!call(228,{.rdi=set}));
    m.set(sync_at,sync_user_slot+1);
    CHECK(call(229,{.rdi=sync_at})==0x809f0012);
    m.set(sync_at,sync_user_slot+(1ull<<32));
    CHECK(call(229,{.rdi=sync_at})==0x809f0012);
    m.set(sync_at,sync_user_slot);
    CHECK(!call(229,{.rdi=sync_at}) && m.get(sync_at)==sync_user_slot);
    m.set(setup+8,64);
    CHECK(!call(226,{.rdi=setup,.rsi=1024}) && m.get(1024)==32);
    m.set(desc,dst); m.set(get+16,4000); m.set(dst,UINT64_MAX);
    CHECK(call(227,{.rdi=get})==0x809f0000 && m.get(dst)==UINT64_MAX);
    m.set(get+16,2700);
    CHECK(!call(227,{.rdi=get}) && m.get(dst)==456 && m.get(2700)==123);
    m.set(get+16,0); m.set(get+32,8);
    CHECK(call(227,{.rdi=get})==0x809f0012);
    m.set(get+32,7); m.set(get,user+1);
    CHECK(call(227,{.rdi=get})==0x809f0012);
    m.set(get,user); m.set(desc+16,UINT64_MAX);
    CHECK(call(227,{.rdi=get})==0x809f0000);
    m.set(desc+16,16);
    CHECK(!save.terminate() && call(227,{.rdi=get})==0x809f0001);
    CHECK(call(229,{.rdi=sync_at})==0x809f0001);
    CHECK(!save.initialize() && !call(227,{.rdi=get}) && m.get(dst)==456);
    CHECK(!call(229,{.rdi=sync_at}));
    m.set(get+24,4300); m.set(4300,123); m.set(4316,42);
    CHECK(!call(227,{.rdi=get}) && m.get(4300)==123 && !m.get(4316));
    m.set(get+24,0);
    m.set(set+24,4300);
    stop(228,{.rdi=set},"unsupported_save_icon_write");
    m.set(set+24,0);
    m.set(setup+32,4300);
    stop(226,{.rdi=setup},"unsupported_save_initial_icon");
    m.set(setup+32,0);
    m.set(setup+8,(32u<<20)+1);
    CHECK(call(226,{.rdi=setup})==0x809f0000);
    m.set(setup+8,64);
    m.set(set+8,UINT64_MAX);
    CHECK(call(228,{.rdi=set})==0x809f0000);
    m.set(set+8,desc);
    Batch5 independent;
    R query{.rdi=get};
    CHECK(independent.dispatch(nid(227),m,query,playgo,app,pad,save)==0x809f0012);
    if (argc>1) {
        const auto measure=[&](unsigned id,R r) {
            const auto name=nid(id);
            uint64_t sum{};
            constexpr unsigned iterations=200000;
            auto begin=std::clock();
            for (unsigned i=0;i<iterations;++i) sum+=batch.dispatch(name,m,r,playgo,app,pad,save);
            const auto elapsed=std::clock()-begin;
            std::printf("%u,%.2f,%llu\n",id,1e9*elapsed/CLOCKS_PER_SEC/iterations,(unsigned long long)sum);
        };
        measure(63,{.rdi=1,.rcx=8});
        measure(68,{.rdi=1,.rsi=32,.rdx=2});
        measure(71,{.rsi=200,.rdx=240});
        measure(113,{.rdi=user,.rsi=288});
        measure(205,{.rdi=240,.rsi=272});
        measure(257,{.rdi=1,.rsi=272});
        measure(226,{.rdi=setup,.rsi=1024});
        measure(227,{.rdi=get});
        measure(228,{.rdi=set});
        measure(239,{.rdi=1,.rsi=384});
        measure(245,{.rdi=1,.rsi=384});
        measure(400,{});
        measure(535,{});
    }
}
