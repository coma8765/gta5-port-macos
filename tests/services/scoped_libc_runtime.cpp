#include "services/scoped_libc_runtime.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped_libc_runtime_test_failed " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    bool repeating_digit{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (repeating_digit && p >= data.size() && out.size() == 1) {
            out[0] = '1';
            return cpu::CopyResult::ok;
        }
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    uint64_t denied{};
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        if (p==denied) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    using namespace services;
    using R = cpu::Registers;
    Memory m;
    ScopedLibcRuntime libc;
    Heap heap;
    const auto& [fsinh, lock, unlock, weak, runtime, global, facet, loc, endloc, failure, ios,
        raise, category, uncaught, open, del, sized_del, create, caught, cast, atof_id, search,
        print, putc_id, reopen, scan, character, buffer, trig_id, sscanf_id, strtod_id, token,
        unget, vprint, vsprint, wide] = libc_runtime_nids;
    // XMM register dispatch lives in scoped_live. Only the converters and
    // paired guest writes can be tested via this service header.
    check(fsinh=="O4L+0oCN9zA" && atof_id=="SRI6S9B+-a4" && trig_id=="jMB7EFyu30Y" && strtod_id=="2vDqwBlpF-o");
    auto set = [&](size_t p, auto v) { std::memcpy(&m.data.at(p), &v, sizeof(v)); };
    auto str = [&](size_t p) { return reinterpret_cast<char*>(&m.data.at(p)); };
    auto word = [&](size_t p) { uint64_t v; std::memcpy(&v, str(p), 8); return v; };
    auto reject = [](std::string_view why, auto f) {
        try { f(); }
        catch (const std::runtime_error& e) { if (why!=e.what()) throw; return; }
        throw std::logic_error("expected scoped runtime rejection");
    };
    constexpr uint64_t console=7200;
    uint64_t fs=1;
    auto call = [&](auto nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0) {
        R r{};
        r.rdi=a; r.rsi=b; r.rdx=c; r.rcx=d; r.fs=fs;
        if (std::ranges::count(aligned_nids, nid)) {
            Allocation change;
            auto result = change.prepare(nid, heap, m, r);
            change.commit(heap);
            return result;
        }
        return libc.dispatch(nid,m,r,console,false);
    };
    check(!call(lock,console) && !call(lock,console) && !call(unlock,console));
    fs=2;
    reject("scoped_lock_wait",[&]{call(lock,console);});
    reject("stream_lock_owner",[&]{call(unlock,console);});
    fs=1;
    check(!call(unlock,console));
    reject("invalid_guest_stream",[&]{call(lock,71);});
    check(!call(weak) && !call(runtime,128) && !call(failure,128) && !call(uncaught));
    set(136,uint64_t{123});
    reject("unsupported_exception_message_release",[&]{call(runtime,128);});
    reject("unsupported_guest_classic_locale",[&]{call(global);});
    reject("unsupported_guest_iostream_category",[&]{call(category);});
    reject("unsupported_ios_base_cleanup",[&]{call(ios);});
    reject("guest_throw_c_error",[&]{call(raise);});
    reject("unsupported_guest_begin_catch",[&]{call(caught);});
    check(!call(cast) && call(cast,123,56,56)==123);
    reject("unsupported_guest_rtti_cast",[&]{call(cast,123,56,57);});
    check(!call(facet,136));
    reject("invalid_locale_facet",[&]{call(facet,136);});
    std::strcpy(str(256),"C");
    std::memset(str(300),0xff,65);
    check(!call(loc,300,256) && !word(300) && !word(356) && m.data[364]==255 && !call(endloc,300));
    reject("unsupported_guest_locale",[&]{call(loc,300,257);});
    check(!call(open) && !call(reopen));
    auto first=heap.malloc(1);
    check(ScopedLibcRuntime::scaled_sinh(1000.f,0.f)==0 &&
          ScopedLibcRuntime::scaled_sinh(1.f,2.f)==float(2*std::sinh(1.0)));
    auto zero=call(create,0,32);
    check(!(zero%32) && heap.contains(zero,1) && !call(del,zero,32));
    auto ptr=call(create,75,256);
    check(ptr && !(ptr%256) && heap.contains(ptr,75));
    reject("invalid_aligned_delete",[&]{call(del,ptr,128);});
    reject("invalid_aligned_delete",[&]{call(sized_del,ptr,74,256);});
    reject("invalid_heap_free",[&]{heap.free(ptr);});
    check(heap.owns(ptr,75) && !heap.contains(ptr,76));
    check(!call(del,ptr,256) && !heap.contains(ptr,75));
    reject("invalid_aligned_delete",[&]{call(del,ptr,256);});
    reject("invalid_aligned_new",[&]{call(create,1,24);});
    check(call(create,75,256)==ptr && !call(sized_del,ptr,75,256) && !heap.contains(ptr,75));
    heap.free(first);
    R r{};
    std::strcpy(str(400)," -12.75x");
    r.rdi=400; r.rsi=480;
    check(libc.number(m,r,false)==-12.75 && !word(480));
    check(libc.number(m,r,true)==-12.75 && word(480)==407);
    // Only the necessary token lookahead is mapped. No terminating NUL.
    auto parse = [&](const char* literal) {
        const std::string_view text(literal);
        r.rdi = m.data.size() - text.size();
        std::memcpy(str(r.rdi), text.data(), text.size());
        char* end{};
        const auto expected = std::strtod(literal, &end);
        errno = EDOM;
        const auto actual = libc.number(m,r,true);
        check(errno == EDOM && word(r.rsi) == r.rdi + uint64_t(end - text.data()));
        check(std::bit_cast<uint64_t>(actual) == std::bit_cast<uint64_t>(expected));
        check(std::bit_cast<uint64_t>(libc.number(m,r,false)) == std::bit_cast<uint64_t>(expected));
    };
    for (auto text : {" -1.5e2,", "0.0;", " +.5!", " -0e+/", "1.e-4:", "0x1.2p+3Z",
                      "0X.EP-;", "0x;", "0x1p+,", "1e99999!", "1e-99999!", "x", " +.!",
                      "-INFINITY", "inf!", "infinX", "nan!", "NaN(1 2)", "nan(payload)",
                      "nan(a!)"}) {
        parse(text);
    }
    set(480, uint64_t{123});
    r.rdi=m.data.size()-1;
    m.data.back()='1';
    reject("invalid_libc_runtime_memory",[&]{libc.number(m,r,true);});
    m.repeating_digit = true;
    reject("libc_string_limit",[&]{libc.number(m,r,true);});
    r.rdi=UINT64_MAX;
    reject("invalid_libc_runtime_memory",[&]{libc.number(m,r,true);});
    m.repeating_digit = false;
    check(word(480)==123);
    std::strcpy(str(400),"22;");
    r.rdi=400;
    m.denied=480;
    reject("invalid_libc_runtime_memory",[&]{libc.number(m,r,true);});
    m.denied=0;
    check(word(480)==123);
    r.rdi=512; r.rsi=520;
    libc.trig(m,r,0);
    check(!word(512) && std::bit_cast<double>(word(520))==1);
    r.rsi=UINT64_MAX;
    reject("invalid_libc_runtime_memory",[&]{libc.trig(m,r,1);});
    check(!word(512));
    check(!call(search));
    reject("unsupported_bsearch_guest_comparator",[&]{call(search,1,2,3);});
    std::strcpy(str(600),"%d:%d");
    const auto snapshot=m.data;
    check(call(print,console,600,1,1234)==6 && m.data==snapshot);
    check(call(print,0,600,1,2)==UINT32_MAX);
    set(640,std::array<uint64_t,3>{0,0,720});
    set(720,std::array<uint64_t,2>{12,345});
    check(call(vprint,console,600,640)==6 && !word(console));
    check(call(vsprint,800,600,640)==6 && !std::strcmp(str(800),"12:345"));
    check(call(putc_id,0x1ff,console)==255 && call(character,0x123)==35);
    check(call(unget,'c',console)==UINT32_MAX && call(scan,console)==UINT32_MAX);
    check(!call(buffer,console,0,2) && call(buffer,console,0,3)==UINT32_MAX);
    std::strcpy(str(960),"23:42");
    check(call(sscanf_id,960,600,1100,1108)==2 && word(1100)==23 && word(1108)==42);
    set(1100,uint64_t{55});
    reject("scan_read_denied",[&]{call(sscanf_id,960,600,1100,8191);});
    m.denied=1108;
    reject("scan_write_denied",[&]{call(sscanf_id,960,600,1100,1108);});
    m.denied=0;
    check(word(1100)==55);
    std::strcpy(str(1200),",a,b");
    std::strcpy(str(1300),",");
    check(call(token,1200,1300)==1201 && m.data[1202]==0);
    fs=2;
    check(!call(token,0,1300));
    fs=1;
    check(call(token,0,1300)==1203 && !call(token,0,1300));
    set(1400,uint64_t{1500});
    set(1500,std::array<uint16_t,4>{0x41,0xe9,0x20ac,0});
    check(call(wide,0,1400,0)==6 && word(1400)==1500);
    check(call(wide,1600,1400,2)==1 && word(1400)==1502 && m.data[1600]=='A');
    check(call(wide,1601,1400,6)==5 && !word(1400) && !std::strcmp(str(1600),"A\xc3\xa9\xe2\x82\xac"));
    set(1400,uint64_t{1500});
    set(1500,std::array<uint16_t,2>{0xd800,0});
    check(call(wide,1600,1400,6)==3 && !word(1400) && !std::strcmp(str(1600),"\xed\xa0\x80"));
    reject("invalid_libc_runtime_memory",[&]{call(endloc,0);});
}
