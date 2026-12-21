#include "services/scoped_web_owned.hpp"
#include <cstring>
#include <set>

namespace {
using namespace ps5;
using namespace services;
using namespace web_owned;
constexpr uint64_t base=0x100003000, input=base+1024, object=base+2048, slots=base+3072;
constexpr uint32_t oom=0x80553504, invalid=0x80553503;
void check(bool ok, int line=__builtin_LINE()) {
    if (!ok) throw std::logic_error("owned_check_"+std::to_string(line));
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    uint64_t locked{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> dest) override {
        if (p-base>data.size() || dest.size()>data.size()-(p-base)) return cpu::CopyResult::unmapped;
        std::memcpy(dest.data(),data.data()+(p-base),dest.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> src) override {
        if (p==locked) return cpu::CopyResult::protected_access;
        if (p-base>data.size() || src.size()>data.size()-(p-base)) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+(p-base),src.data(),src.size());
        return cpu::CopyResult::ok;
    }
    void set(uint64_t p,uint64_t value) {
        check(write(p,std::bit_cast<std::array<uint8_t,8>>(value))==cpu::CopyResult::ok);
    }
    uint64_t get(uint64_t p) {return Update(*this).read<uint64_t>(p);}
    uint64_t call(std::string_view nid,uint64_t b=input,uint64_t c=object,uint64_t d=object) {
        return scoped_web_owned(nid,*this,{.rax=77,.rdi=base,.rsi=b,.rdx=c,.rcx=d,.r8=object});
    }
    void reject(std::string_view nid, std::string_view why) {
        const auto before=data;
        try { (void)call(nid); }
        catch(const std::runtime_error& e) {
            check(e.what()==why && data==before);
            return;
        }
        check(false);
    }
};
}
int main() {
    std::set<std::string_view> ids;
    static_assert(web_owned_nids.size()==126);
    for (const auto& [nid,op,offset] : methods) {
        Memory m;
        check(ids.insert(nid).second);
        m.set(input,object);
        m.set(object,2);
        switch(op) {
        case Op::release: case Op::release_vec: case Op::release_str: {
            const auto count=object+(op==Op::release ? 0 : op==Op::release_vec ? 48 : 56);
            m.set(base,object);
            m.set(count,2);
            m.set(base+8,0xdeadbeef);
            check(m.call(nid)==77 && m.get(count)==1 && m.get(base)==object);
            m.reject(nid,"web_owned_final_release");
            m.set(count,0);
            m.reject(nid,"web_owned_count");
            m.set(base,0);
            check(m.call(nid)==77);
            break;
        }
        case Op::member: case Op::copy: case Op::copy_str: case Op::wrap: {
            m.set(input+offset,object);
            const auto count=(op==Op::wrap ? input : object)+(op==Op::wrap || op==Op::copy_str ? 56 : 48);
            m.set(count,2);
            m.locked=base;
            m.reject(nid,"web_owned_write");
            m.locked=0;
            check(m.call(nid)==(op==Op::member ? base : 77) && m.get(count)==3);
            check(m.get(base)==(op==Op::wrap ? input : object));
            m.set(count,INT32_MAX);
            m.reject(nid,"web_owned_count");
            break;
        }
        case Op::init: case Op::text: case Op::two: case Op::body: case Op::board:
        case Op::text_body: case Op::info: case Op::allocate:
            check(m.call(nid,0)==invalid);
            m.set(input,0);
            check(m.call(nid)==0x80553502);
            m.set(input,object);
            if (op==Op::allocate) {check(m.call(nid)==oom && !m.get(base+8));break;}
            if (op==Op::body || op==Op::board || op==Op::info || op==Op::text_body) {
                m.set(object,0);
                check(m.call(nid)==0x80553512 && !m.get(base+8));
                m.set(object,1);
            }
            if (op==Op::text || op==Op::two || op==Op::info || op==Op::text_body)
                check(m.call(nid,input,0)==invalid);
            check(!m.call(nid) && m.get(base+8)==base+8 && m.call(nid)==0x8055350f);
            break;
        case Op::factory:
            check(m.call(nid,0)==invalid && m.call(nid)==oom);
            break;
        case Op::terminate:
            check(m.call(nid)==0x80553510);
            m.set(base+8,object);
            m.reject(nid,"web_owned_parameter_free");
            break;
        case Op::cloud:
            check(m.call(nid)==0x80553502);
            m.set(base+8,object);
            [[fallthrough]];
        case Op::str_assign:
            check(m.call(nid,0)==invalid && m.call(nid)==oom);
            break;
        case Op::str_destroy:
            m.set(base+16,123);
            check(m.call(nid)==77 && !m.get(base+16));
            m.set(base+8,object);
            m.reject(nid,"web_owned_string_free");
            break;
        case Op::str_vector:
            m.set(base+56,123);
            check(m.call(nid)==77 && m.get(base+16)==input && !m.get(base+56));
            break;
        case Op::ranking_init:
            check(m.call(nid)==77 && m.get(base+24)==base && m.get(base+32)==base &&
                  m.get(base+40)==base && m.get(base+56)==input);
            break;
        case Op::ranking_users:
            check(m.call(nid)==oom);
            break;
        case Op::ranking_body:
            check(m.call(nid)==77);
            m.set(base+8,slots);
            m.locked=slots+32;
            m.reject(nid,"web_owned_write");
            m.locked=0;
            check(m.call(nid)==77 && m.get(slots+8)==object && m.get(slots+32)==1 && m.get(object)==3);
            break;
        case Op::ranking_destroy:
            m.reject(nid,"web_owned_ranking_free");
            m.set(base+24,base);
            m.set(base+40,base);
            check(m.call(nid)==77);
            break;
        case Op::ranking_push:
            m.set(base+24,slots);
            m.set(base+32,slots+24);
            m.set(base+40,slots);
            check(!m.call(nid) && m.get(object)==3 && m.get(slots)==object && m.call(nid)==oom);
            break;
        case Op::str_push: case Op::reserve: case Op::push: {
            check(m.call(nid)==oom);
            m.set(base,magic);
            m.set(base+48,(op==Op::push ? 1ull : 2ull)<<32);
            m.set(base+56,slots);
            m.set(base+72,1);
            if (op==Op::reserve) {
                check(!m.call(nid,1) && !m.call(nid,UINT32_MAX) && m.call(nid,2)==oom);
                break;
            }
            m.locked=slots;
            m.reject(nid,"web_owned_write");
            m.locked=0;
            check(!m.call(nid) && m.get(base+64)==1 && m.call(nid)==oom);
            if (op==Op::push) check(m.get(object)==3 && m.get(slots)==object);
            break;
        }
        }
    }
    Memory{}.reject("unknown","unsupported_web_owned");
}
