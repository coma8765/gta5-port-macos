#include "services/batch3.hpp"
#include <cstdio>
#include <ctime>
#include <string>

using namespace ps5;
using namespace ps5::services;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error("batch3 test line " + std::to_string(__LINE__)); } while (false)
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
    static_assert(std::size(Batch3::entries)==40);
    Batch3 batch;
    Memory m;
    ScopedMedia media;
    ScopedJson json;
    using R = cpu::Registers;
    for (auto& e : Batch3::entries) {
        auto module=std::string(e.library)+".prx";
        CHECK(batch.accepts(module,e.library,e.nid));
        CHECK(!batch.accepts(e.library,e.library,e.nid));
        CHECK(!batch.accepts(module,"other",e.nid));
        CHECK(!batch.accepts(module,e.library,"nid:"+std::string(e.nid)));
    }
    auto call = [&](unsigned id, R r={}, uint64_t slot=16) {
        return batch.dispatch(nid(id),m,r,slot,&media,&json);
    };
    auto stop = [&](unsigned id, R r, std::string_view reason, uint64_t slot=16) {
        const auto before=m.bytes;
        try { call(id,r,slot); }
        catch (const std::runtime_error& error) { CHECK(reason==error.what() && before==m.bytes); return; }
        CHECK(false);
    };
    CHECK(call(214)==16 && call(214,{},24)==24);
    CHECK(call(213,{.rdi=1,.rsi=32,.rdx=8,.rcx=0x20080})==0xffffffff80410109ull && m.get(16)==9);
    CHECK(call(215,{.rdx=1,.rcx=0xc2},24)==0xffffffff80410116ull && m.get(24)==22 && m.get(16)==9);
    CHECK(call(215,{.rsi=32,.rdx=UINT64_MAX})==0xffffffff80410128ull);
    CHECK(call(213,{.rcx=2})==0xffffffff8041012dull);
    CHECK(call(217)==0x80410109 && m.get(16)==9);
    stop(213,{},"batch3_errno_write",4000);
    stop(214,{},"batch3_missing_errno",UINT64_MAX);
    m.set(32,UINT64_MAX);
    CHECK(!call(362) && !call(363,{.rdi=32}) && m.get(32)==0xffffffff00000000ull);
    CHECK(call(363,{.rdi=UINT64_MAX})==0x80412107);
    CHECK(call(364,{.rdi=64,.rdx=4000})==0x80412107);
    for (unsigned i=0;i<8;++i) CHECK(!call(364,{.rdi=64,.rdx=40}) && m.get(40)==i);
    CHECK(call(364,{.rdi=64,.rdx=40})==0x80412103);
    stop(362,{},"netctl_disconnected_callback_requires_guest_dispatch");
    CHECK(!call(365,{.rdi=1,.rsi=40}) && !m.get(40));
    CHECK(call(365,{.rdi=3,.rsi=40})==0x8041210f);
    stop(365,{.rdi=4,.rsi=40},"unsupported_netctl_event");
    for (unsigned i=0;i<8;++i) CHECK(!call(366,{.rdi=i}));
    CHECK(call(366)==0x80412104 && call(366,{.rdi=8})==0x80412105 && !call(362));

    auto create = [&]{ return media.dispatch(media_auth_nids[0],m,{}); };
    auto poll = [&](uint64_t id){ return media.dispatch(media_auth_nids[2],m,{.rdi=id,.rsi=80}); };
    CHECK(create()==1 && !call(382,{.rdi=1}));
    CHECK(call(383,{.rdi=1,.rsi=8,.rdx=32})==0x80550304 && poll(1)==0x80550307);
    CHECK(!call(380,{.rdi=1}) && !call(380,{.rdi=1}) && poll(1)==0x80550306);
    CHECK(call(382,{.rdi=1})==0x80550306);
    CHECK(create()==2 && !call(383,{.rdi=2,.rsi=8,.rdx=32}) && poll(2)==1);
    CHECK(!call(382,{.rdi=2}) && !poll(2) && m.get(80)==0x80550304);
    CHECK(create()==3 && !call(383,{.rdi=3,.rsi=8,.rdx=32}) && poll(3)==1 && !poll(3));
    CHECK(!call(382,{.rdi=3}) && !poll(3) && m.get(80)==0x80550006);
    media.reset(0x9d);
    CHECK(call(383,{.rdi=3,.rsi=8,.rdx=32})==0x80550306);
    CHECK(call(383)==0x80550301);
    m.set(512,UINT64_MAX);
    stop(433,{.rcx=512,.r8=4000},"invalid_trophy_memory");
    CHECK(!call(433,{.rcx=512,.r8=2048}) && m.bytes[516]==4 && !m.get(2048));
    CHECK(!std::memcmp(m.bytes.data()+544,"Trophy",7));
    CHECK(call(433,{.rdx=1,.rcx=512})==0x8055390a);
    for (auto i : {435,441}) {
        CHECK(!call(i,{.rdi=1}));
        stop(i,{},"unsupported_np_abort_handle");
    }
    for (auto i : {462,463}) CHECK(call(i)==0x80553406);
    for (auto i : {470,472,477,479,489,492,494}) CHECK(call(i)==0x80552907);
    for (auto i : {469,473}) {
        m.set(96,UINT64_MAX);
        CHECK(!call(i,{.rdi=96}) && !m.get(96) && !m.get(104));
    }
    CHECK(!call(487,{.rdi=96}) && call(486)==0x80553508);
    CHECK(call(474,{.rdi=96,.rsi=112})==0x80553502);
    m.set(112,1);
    CHECK(call(474,{.rdi=96,.rsi=112,.rdx=8,.rcx=9})==0x80553512);
    for (auto i : {471,478}) {
        m.set(128,UINT64_MAX);
        CHECK(call(i,{.rax=19,.rdi=128})==19 && !m.get(128) && !m.get(136) && !m.get(144));
    }
    CHECK(!call(480,{.rdi=128}) && !call(484,{.rdi=128}));
    m.set(128,256); m.set(136,9); m.set(144,10); m.set(256,1);
    CHECK(!call(474,{.rdi=96,.rsi=112,.rdx=8,.rcx=9,.r8=128}) && m.get(104)==104);
    CHECK(call(474,{.rdi=96,.rsi=112})==0x8055350f && !call(485,{.rdi=96}));
    stop(475,{.rdi=4000,.rsi=128},"web_owned_write");
    CHECK(!call(475,{.rdi=160,.rsi=128}) && m.get(256)==2 && m.get(176)==10);
    CHECK(call(480,{.rdi=160})==1 && call(495,{.rdi=160})==1);
    CHECK(call(481,{.rdi=160})==256 && call(482,{.rdi=256})==312);
    stop(482,{.rdi=UINT64_MAX},"native_web_invalid_model");
    CHECK(!call(476,{.rdi=160}) && m.get(256)==1);
    stop(484,{.rdi=128},"web_owned_final_release");
    CHECK(nid(507)=="Cxwy7wHq4J0");
    stop(507,{.rdi=UINT64_MAX,.rsi=320},"invalid_json_memory");
    stop(507,{.rdi=300,.rsi=4090},"invalid_json_memory");
    m.bytes[300]=1;
    CHECK(call(507,{.rdi=300,.rsi=UINT64_MAX})==0x80848111);
    m.bytes[300]=0;
    CHECK(call(507,{.rdi=300})==0x80848120 && call(507,{.rdi=300,.rsi=320})==0x80848102);
    m.set(320,128);
    stop(507,{.rdi=300,.rsi=320},"unsupported_json_legacy_allocator_callback");
    CHECK(!json.dispatch(scoped_json_nids[7],m,{.rdi=301,.rsi=320},0));
    CHECK(call(507,{.rdi=300,.rsi=320})==0x80848111);
    if (argc>1) {
        for (auto id : {213,214,215,217,362,363,463,470,480,481,482,495}) {
            const auto name=nid(id);
            R r{.rdi=uint64_t(id==363 ? 32 : 128),.rsi=32,.rdx=8};
            uint64_t sum{};
            constexpr unsigned iterations=200000;
            auto begin=std::clock();
            for (unsigned i=0;i<iterations;++i) sum+=batch.dispatch(name,m,r,16,&media,&json);
            const auto elapsed=std::clock()-begin;
            std::printf("%d,%.2f,%llu\n",id,1e9*elapsed/CLOCKS_PER_SEC/iterations,(unsigned long long)sum);
        }
    }
}
