#include "gpu/indexed_resources.hpp"
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>

using namespace ps5::gpu;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("indexed instance assertion " + std::to_string(line));
}

void reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const Error& e) { check(e.reason == reason && e.offset == 17); return; }
    check(false);
}

constexpr Word instance = 1u<<26, table = 0x2000, selectors = 0x3000, stream = 0x4000;
constexpr auto padded = IndexedInstanceBounds::zero_select;
using Descriptor = std::array<Word,4>;

void capture_ranges() {
    IndexedFetchLayout layout{.semantics={0,1}};
    std::array<Word,2> attrs{0,instance};
    Descriptor descriptor{stream,16<<16,128,0x4022c};
    auto fetch = [&](Address a, size_t n) -> std::span<const uint8_t> {
        if (a == selectors && n == sizeof(attrs)) return {reinterpret_cast<const uint8_t*>(attrs.data()),n};
        check(a == table && n == sizeof(descriptor));
        return {reinterpret_cast<const uint8_t*>(descriptor.data()),n};
    };
    using Ranges = std::vector<std::pair<Address,size_t>>;
    auto observe = [&](Word count) {
        Ranges ranges;
        observe_indexed_fetch_streams(layout,table,selectors,std::array<Word,3>{9,5,6},count,fetch,
            [&](Address a,size_t n){ ranges.emplace_back(a,n); });
        return ranges;
    };
    check(observe(1)==Ranges{{stream+80,80},{stream,16}});
    check(observe(128)==Ranges{{stream+80,80},{stream,2048}});
    check(observe(0).empty());
    descriptor[2]=1;
    for (auto order : {false,true}) {
        attrs={instance|(4<<14),instance};
        if (order) std::swap(attrs[0],attrs[1]);
        check(observe(128)==Ranges{{stream,16}});
    }
    descriptor[3] |= 2u<<28;
    check(observe(128).empty());
    descriptor[2]=0;
    descriptor[3]=0x4022c;
    check(observe(1).empty());
}

void bindings() {
    CompiledDraw draw{1,1,17,5,3};
    draw.vertex={.stage=CompiledStage::vertex,.guest_entry=0x5000,.runtime_abi=14};
    draw.fragment={.stage=CompiledStage::fragment,.guest_entry=0x6000,.runtime_abi=14};
    IndexedBindingInputs in{draw,{.base=0x1000,.address=0x1000,.bytes=6,.capacity=3,.count=3,.width=2},
                            5,{{.buffers=0,.attributes=2,.semantics={0}},{table,0,selectors,0}}};
    Word attr=instance;
    Descriptor d{stream,16<<16,128,0x4022c};
    size_t read_bytes=0;
    bool unreadable=false;
    in.read=[&](Address a,std::span<uint8_t> bytes) {
        auto copy = [&](const auto& v) {
            check(sizeof(v)==bytes.size());
            std::memcpy(bytes.data(),&v,bytes.size());
        };
        if (a==0x1000) copy(std::array<uint16_t,3>{4,0,1});
        else if (a==selectors) copy(attr);
        else if (a==table) copy(d);
        else {
            check(a==stream && bytes.size()<=Address(d[2])*(d[1]>>16));
            if (unreadable) throw Error{"missing_range",17};
            read_bytes+=bytes.size();
            std::ranges::fill(bytes,0xa5);
        }
    };
    auto resolve = [&](Word count, IndexedInstanceBounds policy = padded) {
        read_bytes=0;
        in.packet.instances=count;
        draw.vertex.vertex_attributes={{0,4,1,2,{d.begin(),d.end()}}};
        return indexed_resources::Resolver(in,policy).resolve().streams.at(0);
    };
    for (Word count : {1u,128u}) {
        auto result=resolve(count,IndexedInstanceBounds::strict);
        check(result.instance && !result.prefix && result.stride==16);
        check(result.bytes.size()==16*(count-1)+8 && read_bytes==result.bytes.size());
        check(result.bytes==resolve(count).bytes);
    }
    d[2]=1;
    constexpr auto extent="invalid_indexed_vertex_extent";
    reject(extent,[&]{resolve(128,IndexedInstanceBounds::strict);});
    auto result=resolve(128);
    check(result.bytes.size()==2040 && read_bytes==16);
    for (size_t i=0;i<result.bytes.size();++i) check(result.bytes[i]==(i<16 ? 0xa5 : 0));
    unreadable=true;
    reject("missing_range",[&]{resolve(128);});
    unreadable=false;
    reject("invalid_indexed_fetch_packet",[&]{resolve(0);});
    reject("invalid_indexed_read",[&]{resolve(1u<<21);});
    check(!read_bytes);
    attr=0;
    reject(extent,[&]{resolve(128);});
    attr=instance|(4<<14);
    reject(extent,[&]{resolve(128);});
    attr=instance;
    d[2]=0;
    reject(extent,[&]{resolve(1);});
    d[2]=1;
    d[3]|=2u<<28;
    reject("unsupported_indexed_vertex_format",[&]{resolve(128);});
}
}
int main() {
    capture_ranges();
    bindings();
}
