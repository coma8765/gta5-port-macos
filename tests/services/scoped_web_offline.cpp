#include "services/scoped_web_offline.hpp"
#include <cstring>
#include <set>

using namespace ps5;
using namespace ps5::services;
namespace {
constexpr uint64_t self = 0x220000000, body = self + 32, out = self + 128,
                   first = self + 160, empty = self + 255, magic = 0x434e507056656342ULL;
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web_offline_check_" + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> bytes{};
    bool locked{};
    unsigned reads{}, writes{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> dest) override {
        ++reads;
        auto off = addr - self;
        if (off > bytes.size() || dest.size() > bytes.size() - off) return cpu::CopyResult::unmapped;
        std::memcpy(dest.data(), bytes.data()+off, dest.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> src) override {
        ++writes;
        if (locked) return cpu::CopyResult::protected_access;
        auto off = addr - self;
        if (off > bytes.size() || src.size() > bytes.size() - off) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data()+off, src.data(), src.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t at, uint64_t value) {
        std::memcpy(bytes.data() + (at - self), &value, 8);
    }
    uint64_t run(std::string_view id, uint64_t a=self, uint64_t b=0) {
        return scoped_web_offline<empty>(id, *this, {.rax=magic, .rdi=a, .rsi=b});
    }
    void reject(std::string_view id, const char* reason, uint64_t a=self, uint64_t b=0) {
        const auto before = bytes;
        bool rejected = false;
        try { (void)run(id, a, b); }
        catch (const std::runtime_error& e) { rejected = std::string_view(e.what()) == reason; }
        check(rejected && bytes == before);
    }
};

void queries(Memory m, uint64_t address) {
    const auto before = m.bytes;
    for (size_t i = 0; i < 14; ++i) {
        const auto nid = web_query_nids[i];
        m.bytes = before;
        m.put(out, UINT64_MAX);
        Memory expected = m;
        expected.put(out, 0xffffffff00000000);
        expected.put(out+8, first + (i < 7 ? 0 : 48));
        check(m.run(nid,out,address) == out && m.bytes == expected.bytes);
        m.reject(nid, "native_web_invalid_output", first+47, address);
    }
    for (size_t i = 14; i < 18; ++i) {
        auto nid = web_query_nids[i];
        check(m.run(nid,address,1) == first+24);
        m.reject(nid,"web_vector_index_out_of_range",address,2);
        m.reject(nid,"web_vector_index_out_of_range",address,UINT64_MAX);
    }
    for (size_t i = 18; i < 25; ++i)
        check(m.run(web_query_nids[i], address) == 2 && m.run(web_query_nids[i], 0) == 0);
    m.locked = true;
    m.reject("NqoGDM7dSPs","native_web_output_denied",out,address);
}
}

int main() {
    static_assert(web_noop_nids.size()==2 && web_constant_nids.size()==79 && web_query_nids.size()==28);
    std::set<std::string_view> ids;
    Memory m;
    for (auto id : web_noop_nids) check(ids.insert(id).second && m.run(id,UINT64_MAX) == magic);
    for (auto id : web_constant_nids) check(ids.insert(id).second && m.run(id,UINT64_MAX) == 0);
    for (auto id : web_query_nids) check(ids.insert(id).second);
    m.reject("unknown","unsupported_web_offline_call");
    check(!m.reads && !m.writes);

    constexpr auto get = "3nl2tr-OsCI", has = "UQzg1PX27Q8", str = "dVCh5JiPsSY";
    check(m.run(get)==empty && m.run(str)==empty && !m.run(has));
    m.bytes.back() = 1;
    m.reject(get,"invalid_web_empty_string");
    m.reject(str,"invalid_web_empty_string");
    m.put(self+8,first);
    m.put(self+16,body);
    check(m.run(get)==body && m.run(str)==first && !m.run(has));
    m.put(body+32,255);
    check(m.run(has)==1);
    m.put(self+16,UINT64_MAX);
    m.reject(has,"native_web_invalid_model");
    check(!m.writes);

    Memory native;
    native.put(self,first);
    native.put(self+8,first+72);
    native.put(self+16,first+48);
    queries(native,self);
    for (auto end : {first-24,first+23}) {
        native.put(self+16,end);
        native.reject("Rfm9T4Fhns0","invalid_web_vector");
    }
    Memory tagged;
    tagged.put(self,body);
    tagged.put(body,magic);
    tagged.put(body+48,0x100000001);
    tagged.put(body+56,first);
    tagged.put(body+64,2);
    tagged.put(body+72,3);
    queries(tagged,self);
    queries(tagged,body);
    tagged.reject("NqoGDM7dSPs","native_web_invalid_output",body+8,self);
    tagged.put(body+72,1);
    tagged.reject("Rfm9T4Fhns0","invalid_web_vector");
    tagged.put(body+72,3);
    tagged.put(body+56,UINT64_MAX-7);
    tagged.reject("Rfm9T4Fhns0","invalid_web_vector");
    tagged.put(body+56,self+248);
    tagged.reject("MCAsOwSWmdk","native_web_member_unreadable",self,0);
    tagged.put(body+56,first);
    tagged.put(body+48,0x200000001);
    tagged.reject("NqoGDM7dSPs","invalid_web_vector",out,self);
    tagged.put(body,0);
    tagged.reject("Rfm9T4Fhns0","invalid_web_vector");
}
