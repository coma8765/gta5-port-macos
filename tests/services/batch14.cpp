#include "provider_catalog.hpp"
#include <cerrno>
#include <cstdio>
#include <ctime>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch14 line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(), data.data()+p, bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> bytes) override {
        if (!p || p > data.size() || bytes.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+p, bytes.data(), bytes.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(size_t p) const {
        uint64_t value;
        std::memcpy(&value,data.data()+p,sizeof(value));
        return value;
    }
};
void catalog() {
    using namespace loader;
    const auto options = provider_catalog(session_providers(nullptr));
    std::set<uint64_t> seen;
    auto verify = [&](std::string_view module, std::string_view library, uint16_t version,
                      std::initializer_list<std::string_view> nids) {
        const auto it = std::ranges::find_if(options.native_dependencies,[&](const auto& d) {
            return d.dependency==module && d.library==library;
        });
        check(it!=options.native_dependencies.end() && it->abi==0x209 &&
              it->module_bits==version && it->library_bits==1 && it->startup==NativeStartup::stateless);
        for (auto nid : nids) {
            check(std::ranges::count(it->exports,nid,&NativeExport::nid)==1);
            const auto& e=*std::ranges::find(it->exports,nid,&NativeExport::nid);
            check(e.kind==SymbolKind::function && e.address && seen.insert(e.address).second);
        }
    };
    verify("libkernel.prx", "libkernel", 257, {
        "iMp8QpE+XO4", "cmo1RIYva9o", "2Of0f+3mhhE", "smWEktiyyG0", "9UK1vLZQft4",
        "upoVrzMHFeE", "tn3VlD0hG60", "nsYoNRywwNg", "aI+OeCz8xrQ", "-fA+7ZlGDQs",
        "62KCwEMmzcM", "EI-5-jlq2dE", "-Wreprtu0Qs", "eXbUSpEaTsA", "4+h9EzwKF4I",
        "3qxgM4ezETA", "UTXzJbWhhTE", "DzES9hQF4f4", "6UgtwV+0zb4", "onNY9Byn-W8",
        "bt3CTBKmGyI", "rcrVFJsQWRY", "JTvBflhYazQ", "IOnSvHzqu6A", "vSMAm3cxYTY",
        "BpFoboUJoZU", "8mql9OcQnd4", "rVjRvHJ0X6c", "D0OdFMjp46I", "jpFjmgAC5AE",
        "BQQniolj9tQ", "fzyMKs9kim0", "fgxnMeTNUtY", "JGgj7Uvrl+A", "g+PZd2hiacg",
        "2Tb92quprl0", "kDh-NfxgMtE", "WKAXJ4XBPQ4", "w5fcCG+t31g", "ApkYaHb8Sek",
        "eE4Szl8sil8",
    });
    check(seen.size()==41);
}
void blocked(auto action, std::string_view expected) {
    try { action(); }
    catch (const std::runtime_error& e) { check(e.what()==expected); return; }
    check(false);
}
void timed_queue() {
    Memory m;
    services::ScopedEqueue q;
    const auto& ops=services::scoped_equeue_nids;
    check(!q.dispatch(ops[0],m,{.rdi=8,.rsi=16}));
    const auto h=m.word(8);
    check(!q.dispatch(ops[3],m,{.rdi=h,.rsi=1}));
    auto wait=[&](uint64_t fs) {
        return q.dispatch(ops[7],m,{.fs=fs,.rdi=h,.rsi=64,.rdx=1,.rcx=32,.r8=40});
    };
    auto park=[&](uint64_t fs) { blocked([&]{ wait(fs); },"equeue_would_block"); };
    m.data[40]=1;
    park(1);
    while (std::chrono::steady_clock::now()<q.deadline(1)) {}
    check(wait(1)==0x8002003c && !m.word(32));
    m.data[43]=1;
    park(1);
    park(2);
    const auto deadline=q.deadline(2);
    check(!q.timed_ready(1));
    check(!q.dispatch(ops[4],m,{.rdi=h,.rsi=1,.rdx=9}));
    check(q.timed_ready(1) && q.timed_ready(2));
    check(!wait(1) && m.word(32)==1 && m.word(80)==9);
    m.data[43]=m.data[40]=0;
    park(2);
    check(q.deadline(2)==deadline && !q.timed_ready(2));
    check(!q.dispatch(ops[1],m,{.rdi=h}) && q.timed_ready(2));
    check(wait(2)==0x80020009 && !m.word(32) && !q.timed_ready(2));
}
void threads() {
    Memory m;
    services::ScopedPosix p;
    auto call=[&](std::string_view nid,uint64_t id,uint64_t slot,uint64_t arg=0) {
        return p.dispatch_kernel(nid,m,{.fs=id,.rdi=slot,.rsi=arg},id);
    };
    check(call("aI+OeCz8xrQ",128,0)==128);
    check(!call("F8bUHwAG284",128,8) && !call("iMp8QpE+XO4",128,8,2));
    check(!call("cmo1RIYva9o",128,16,8) && !call("smWEktiyyG0",128,8));
    check(!call("2Tb92quprl0",128,24));
    auto lock=[&](uint64_t id){ return call("9UK1vLZQft4",id,16); };
    auto unlock=[&](uint64_t id){ return call("tn3VlD0hG60",id,16); };
    auto wait=[&](uint64_t id){ return call("WKAXJ4XBPQ4",id,24,16); };
    for (auto id : {128,256,384}) {
        check(!lock(id) && !lock(id));
        blocked([&]{wait(id);},"scoped_cond_release");
    }
    check(!lock(512) && call("upoVrzMHFeE",128,16)==0x80020010);
    check(!call("kDh-NfxgMtE",512,24) && p.condition_signalled(128) && !p.condition_signalled(256));
    blocked([&]{wait(128);},"scoped_lock_wait");
    check(!unlock(512) && !call("JGgj7Uvrl+A",512,24));
    for (auto id : {128,256,384}) {
        check(!wait(id) && !unlock(id));
        check(call("upoVrzMHFeE",512,16)==0x80020010 && !unlock(id));
    }
    check(!call("g+PZd2hiacg",128,24) && !call("2Of0f+3mhhE",128,16));
    services::FallbackKernel k(nullptr,128);
    check(!k.dispatch("bt3CTBKmGyI",m,{.rdi=128,.rsi=0x4003}));
    check(!k.dispatch("rcrVFJsQWRY",m,{.rdi=128,.rsi=32}) && m.word(32)==3);
    check(k.dispatch("bt3CTBKmGyI",m,{.rdi=128,.rsi=0x4000})==0x80020016);
    services::Counter c(services::Counter::Time{});
    check(c.read(services::Counter::Time{}+std::chrono::seconds(1))==c.frequency());
}
}
int main() {
    catalog();
    timed_queue();
    threads();
}
