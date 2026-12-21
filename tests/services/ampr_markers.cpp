#include "services/ampr_markers.hpp"
#include "services/scoped_apr.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("ampr_marker_check_" + std::to_string(line));
}
struct EmptyTree final : content::Tree {
    std::optional<content::Entry> stat(std::string_view) const override { throw std::logic_error("stat"); }
    std::vector<content::Entry> list(std::string_view) const override { throw std::logic_error("list"); }
    content::Bytes read(std::string_view, uint64_t, size_t) const override { throw std::logic_error("read"); }
};
constexpr uint64_t object = 0x100000000, base = object + 64, text = object + 503;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,512> data{};
    uint64_t deny{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> dst) override {
        const size_t at = a - object;
        if (at > data.size() || dst.size() > data.size()-at) return cpu::CopyResult::unmapped;
        std::memcpy(dst.data(), data.data()+at, dst.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> src) override {
        if (deny == a) return cpu::CopyResult::protected_access;
        const size_t at = a - object;
        if (at > data.size() || src.size() > data.size()-at) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+at, src.data(), src.size());
        return cpu::CopyResult::ok;
    }
    template<class T> T load(uint64_t a) {
        T v;
        check(read(a,ampr_detail::bytes(v)) == cpu::CopyResult::ok);
        return v;
    }
};
}
int main() {
    Memory m;
    auto reset = [&](uint32_t cap=400, uint64_t address=base) {
        m.data.fill(0xab);
        ampr_detail::Buffer b{1,1,0,0,cap,address};
        check(m.write(object, ampr_detail::bytes(b)) == cpu::CopyResult::ok);
        std::memcpy(m.data.data()+503, "abcdefgh", 9);
    };
    const auto& [marker, make_nop, nop, data, pop, push, push_color, set, set_color,
                 m_nop, m_data, m_pop, m_push, m_push_color, m_set, m_set_color] = scoped_ampr_marker_nids;
    auto call = [&](std::string_view id,uint64_t a=object,uint64_t b=0,uint64_t c=0,uint64_t d=0,uint64_t e=0) {
        return scoped_ampr_marker(id,m,{.rdi=a,.rsi=b,.rdx=c,.rcx=d,.r8=e});
    };
    constexpr uint32_t invalid=0x80020016, fault=0x8002000e, busy=0x80020010;
    reset();
    for (auto id : {m_nop,m_data}) {
        check(call(id,0)==invalid && call(id,17)==invalid);
        check(call(id,1)==4 && call(id,16)==64);
    }
    check(call(m_pop)==8);
    for (auto id : {m_push,m_push_color,m_set,m_set_color}) {
        check(call(id,text)==24 && call(id,text+1)==16 && call(id,text+8)==16);
        check(call(id,0)==invalid && call(id,text+9)==invalid);
    }
    EmptyTree tree;
    ScopedFileMeta meta;
    ScopedApr apr(tree,meta);
    auto submit = [&] { return apr.dispatch(scoped_apr_submit_nids[0],m,{.rdi=object}); };
    for (auto id : {push,push_color,set,set_color}) {
        reset();
        check(call(id,object,text,0x12345678)==0);
        check(m.load<uint32_t>(base)==(id==push || id==push_color ? 10 : 12));
        check(m.load<uint32_t>(base+4)==24 && m.load<uint64_t>(base+8)==0x6867666564636261);
        check(m.load<uint64_t>(base+16)==0 && call(pop)==0);
        check(m.load<uint64_t>(base+24)==0x80000000bull);
        const auto b=m.load<ampr_detail::Buffer>(object);
        check(b.offset==32 && b.count==2 && b.recording==5);
        check(submit()==0);
    }
    reset();
    check(call(marker,object,5,text,text)==0 && call(marker,object,6,text,text)==0);
    check(call(marker,object,3)==0 && m.load<uint32_t>(base)==12 && m.load<uint32_t>(base+24)==10);
    check(call(nop,object,16)==0 && m.load<uint32_t>(base+56)==0x54520f0f);
    check(m.load<uint32_t>(base+60)==0xabababab);
    check(call(data,object,2,text)==0 && m.load<uint32_t>(base+120)==0x5452020f);
    check(m.load<uint64_t>(base+124)==0x6867666564636261);
    check(call(make_nop,object,0x1f,text,3,text+4)==0);
    check(m.load<uint32_t>(base+132)==0x5452f20f && m.load<uint64_t>(base+136)==0x0063626168676665);
    check(call(data,object,0,UINT64_MAX)==0 && submit()==0);
    reset();
    auto before=m.data;
    check(call(marker,object,4,text)==invalid && call(marker,object,6,text)==invalid);
    check(call(marker,object,6,text,UINT64_MAX)==fault && call(push,object,UINT64_MAX)==fault);
    check(call(nop,object,0)==invalid && call(data,object,16)==invalid);
    check(call(make_nop,object,0,text,57,text)==invalid && call(data,object,3,text)==fault);
    check(m.data==before);
    m.deny=base;
    check(call(push,object,text)==fault && m.data==before);
    m.deny=0;
    reset(23);
    before=m.data;
    check(call(set,object,text)==busy && m.data==before);
    reset(32,object+8);
    before=m.data;
    check(call(pop)==fault && m.data==before);
    for (uint32_t bad : {0u,8u,15u,17u}) {
        std::array<uint32_t,6> words{10,bad};
        bool rejected=false;
        try { (void)ampr_marker_size(ampr_detail::bytes(words)); }
        catch (const std::runtime_error& e) { rejected=std::string_view(e.what())=="invalid_apr_marker"; }
        check(rejected);
    }
    for (uint32_t op : {10u,11u,12u,0x54520f0fu}) {
        std::array<uint32_t,2> words{op,32};
        bool rejected=false;
        try { (void)ampr_marker_size(ampr_detail::bytes(words)); }
        catch (const std::runtime_error& e) { rejected=std::string_view(e.what())=="truncated_apr_command"; }
        check(rejected);
    }
}
