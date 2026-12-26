#include "services/scoped_media.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_media_test");
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> b) override {
        if (a>data.size() || b.size()>data.size()-a) return cpu::CopyResult::unmapped;
        std::memcpy(b.data(),data.data()+a,b.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> b) override {
        if (a>data.size() || b.size()>data.size()-a) return cpu::CopyResult::unmapped;
        if (a==4000) return cpu::CopyResult::protected_access;
        std::memcpy(data.data()+a,b.data(),b.size());
        return cpu::CopyResult::ok;
    }
    uint32_t word(size_t a) const {
        uint32_t out{};
        std::memcpy(&out,data.data()+a,4);
        return out;
    }
};
}

int main() {
    ScopedMedia media;
    Memory m;
    auto call = [&](std::string_view id, cpu::Registers r={}) {
        return media.dispatch(id,m,r,true,true,true);
    };
    auto stops = [&](std::string_view id, cpu::Registers r, std::string_view reason) {
        const auto saved=m.data;
        try { call(id,r); }
        catch (const std::runtime_error& e) { check(e.what()==reason && saved==m.data); return; }
        check(false);
    };
    const auto& a=media_acm_nids;
    check(call(a[2],{.rdi=4000})==0x81940006);
    check(!call("ZIXln2K3XMk",{.rdi=8}) && m.word(8)==1);
    check(call(a[0],{.rdi=1,.rdx=32,.r8=64})==0x81940006); // null batch descriptor
    stops(a[1],{.rdi=1},"acm_wait_without_batch");
    check(!call(a[3],{.rdi=1}) && call(a[3],{.rdi=1})==0x81940002);
    check(!call(a[2],{.rdi=8}) && m.word(8)==2);
    media.reset(0x10b);
    check(call(a[1],{.rdi=2})==0x81940002);
    check(call(a[4])==0x81940006 && call(a[5])==0x81940006);

    const auto& j=media_ajm_nids;
    check(call(j[0])==0x80930004 && call(j[10])==0x80930004);
    check(media.dispatch(j[0],m,{})==0x80930002);
    m.data.fill(0xa5);
    check(!call(j[1],{.rsi=16}) && m.word(16)==0 && m.word(44)==0 && m.data[48]==0xa5);
    for (unsigned i=2;i<=8;++i) {
        check(call(j[i])==0x80930005);
        // The poisoned base + offset wraps for supported job builders.
        const bool recorded=i==2 || i==3 || i==4 || i==6;
        check(call(j[i],{.rdi=64})==(recorded ? 0x80930005u : 0x80930012u));
    }
    check(call(j[9])==0x80930005 && call(j[11],{.rcx=32})==0x80930007);
    check(call(j[11],{.rdx=0x180,.rcx=32})==0x8093000c);
    check(call(j[12])==0x80930003 && !call(j[13]));
    const auto& n=media_ngs_nids;
    check(!call(n[6],{.rdi=32}) && m.word(32)==144 && m.word(32+116)==48000 && m.data[176]==0xa5);
    check(call(n[6],{.rdi=4000})==0x804a8010);
    m.data.fill(0);
    m.data[64]=0x12;
    m.data[68]=2;
    check(!call(n[0],{.rdi=64,.rsi=32,.rdx=48,.rcx=128}));
    check(m.word(128)==128 && m.word(136)==192 && m.word(152)==48);
    check(call(n[1],{.rdx=128})==0x804a8430 && !m.word(128));
    check(call(n[2])==0x804a8023 && call(n[3])==0x804a8202 && call(n[4])==0x804a8023);
    check(call(n[5])==0x804a8201 && call(n[7])==0x804a8203);

    const auto& q=media_auth_nids;
    check(call(q[0])==1 && call(q[2],{.rdi=1,.rsi=80})==0x80550307);
    check(!call(q[1],{.rdi=1,.rsi=8,.rdx=16}));
    check(call(q[1],{.rdi=1,.rsi=8,.rdx=16})==0x80550301);
    check(call(q[2],{.rdi=1,.rsi=80})==1 && m.word(80)==0);
    check(call(q[2],{.rdi=1,.rsi=4000})==0x80550301);
    check(!call(q[2],{.rdi=1,.rsi=80}) && m.word(80)==0x80550006);
    media.reset(0x9d);
    check(call(q[2],{.rdi=1,.rsi=80})==0x80550306);

    check(call(q[0])==2);
    check(call(q[1],{.rdi=1,.rsi=8,.rdx=16})==0x80550306);
    check(!call(q[1],{.rdi=2,.rsi=8,.rdx=16}));
    check(call(q[2],{.rdi=2,.rsi=80})==1);
    media.reset(0x9d);
    check(call(q[0])==3 && call(q[2],{.rdi=2,.rsi=80})==0x80550306);
    for (unsigned i=4; i<=256; ++i) check(call(q[0])==i);
    media.reset(0x9d);
    stops(q[0],{},"np_auth_request_limit");

    const auto& w=media_web_nids;
    check(call(w[0],{.rsi=UINT64_MAX,.rdx=8})==0x80553402);
    check(call(w[1],{.rsi=8,.rdx=16,.rcx=24,.r8=80,.r9=128})==0x80553408);
    check(call(w[2])==0x80553404 && !call(w[3]) && call(w[4])==0x80553404);
    check(media.dispatch(media_intent_nids[0],m,{})==0x80553802);
    m.data[90]=0xaa;
    check(call(media_intent_nids[0],{.rdi=8,.rsi=80,.rdx=90,.rcx=8})==0x80553807 && !m.data[90]);

    m.data.fill(0);
    const auto& s=media_save_nids;
    check(media.dispatch(s[0],m,{})==0x809f0001);
    m.data[128]=m.data[144]=m.data[148]=5;
    check(!call(s[0],{.rdi=32,.rsi=128}) && !m.word(128) && !m.word(148) && m.word(144)==5);
    m.data[192]=1;
    check(call(s[1],{.rdi=32,.rsi=192})==0x809f0004);
    check(call(s[2],{.rdi=32,.rdx=192})==0x809f0004);
    check(call(media_savedialog_nids[0])==0x80b80005 && call(media_savedialog_nids[1])==0x80b80003);

    const auto& t=media_trophy_nids;
    check(!call(t[0],{.rdx=256,.rcx=440}) && m.word(256)==1 && m.word(276)==1);
    m.data[16]=64;
    check(!call(t[1],{.rsp=8,.rcx=1,.r8=512,.r9=2048}) && m.word(64)==1 && m.word(516)==4);
    check(!call(t[1],{.rsp=8,.rdx=1,.rcx=1}) && !m.word(64));
    m.data[16]=0xa0;
    m.data[17]=0xf;
    m.data[516]=m.data[2048]=99;
    stops(t[1],{.rsp=8,.rcx=1,.r8=512,.r9=2048},"invalid_trophy_memory");
    stops("unknown",{},"unsupported_scoped_media");
}
