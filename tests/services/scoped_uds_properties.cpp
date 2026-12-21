#include "scoped_providers.hpp"
#include "checkpoint/archive.hpp"

#include <algorithm>
#include <cstdio>
#include <unistd.h>

using namespace ps5;
using runtime::live_profile::ScopedUds;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("UDS properties line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 512> data{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= data.size() || out.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy_n(data.begin()+address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address >= data.size() || in.size() > data.size()-address) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.begin()+address);
        return cpu::CopyResult::ok;
    }
    uint64_t token(size_t offset) {
        uint64_t n{};
        std::memcpy(&n, data.data()+offset, sizeof(n));
        return n;
    }
};
void roundtrip(ScopedUds& state) {
    char path[] = "/tmp/uds-state-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    check(!unlink(path));
    struct Cleanup { const char* path; ~Cleanup(){ std::remove(path); } } cleanup{path};
    auto visit = [&](auto& ar){ ar(state); };
    checkpoint::Archive{}.save(path, {}, visit);
    state = ScopedUds{};
    checkpoint::Archive{}.load(path, {}, visit);
}
}
int main() {
    constexpr uint32_t invalid = uint32_t(-2141900542), uninitialized = uint32_t(-2141900521),
        bad_object = uint32_t(-2141900519), bad_array = uint32_t(-2141900518),
        bad_key = uint32_t(-2141900524), bad_string = uint32_t(-2141900523);
    Memory m;
    ScopedUds state;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0) {
        return state.dispatch(nid, m, {.rdi=a, .rsi=b, .rdx=c, .rcx=d});
    };
    constexpr uint64_t key=128, other=136;
    m.data[key]='a';
    m.data[other]='b';
    std::fill(m.data.begin()+256,m.data.end(),'z');
    check(!state.load(services::uds_module_id));
    check(call("Hm7qubT3b70",64)==uninitialized);
    check(m.write(8,std::bit_cast<std::array<uint8_t,16>>(std::array<uint64_t,2>{16,1024}))==cpu::CopyResult::ok);
    check(!call(services::uds_initialize_nid,8));
    check(!call(services::uds_create_context_nid,24,1));
    check(!call(services::uds_create_handle_nid,28));
    check(!call(services::uds_register_context_nid,1,1));
    check(!call("p+GcLqwpL9M",key,0,32,40));
    const auto event=m.token(32), root=m.token(40);
    check(event && root && event!=root);
    check(call("Hm7qubT3b70")==invalid && call("s6W4Zl4Slgk",511)==invalid);
    check(!call("Hm7qubT3b70",64) && !call("s6W4Zl4Slgk",72));
    const auto list=m.token(64), obj=m.token(72);
    check(list && obj && list!=obj && list!=root && obj!=root);
    for (auto id:{"Fidd8vWgyVE","lbPlT4+QVcE","4Fu8tHW+u-k","56QLTqx911s","AzD4irAcKE4","xvsP5Yz6FmY"}) {
        check(!call(id,obj,key,1));
        check(call(id,list,key,1)==bad_object);
        check(call(id,obj,0)==bad_key && call(id,obj,256)==bad_key);
    }
    check(!call("0+l4QSWCM4E",list,1) && !call("JmgwKm96Lq4",list));
    check(call("JmgwKm96Lq4",obj)==bad_array);
    check(call("4llLk7YJRTE",list,0)==bad_string && call("MfDb+4Nln64",obj,key,0)==bad_string);

    // The old event API produces a property root and nested arrays. New
    // setters and legacy scalar writes must share that graph after restore.
    check(!call("Wxbg5x3pTXA",root,key,list,80));
    const auto child=m.token(80);
    check(!call("rdi9BAfDLq8",child,list,88));
    check(!call("XY14n3jNIpE",child,obj,96));
    const auto nested=m.token(88), item=m.token(96);
    check(nested && nested!=child && item && item!=obj);
    check(!call("74ASEqxSnkM",item,other,obj,104));
    const auto leaf=m.token(104);
    check(!call("MfDb+4Nln64",leaf,key,other));
    check(!call("4llLk7YJRTE",nested,key));
    roundtrip(state);
    check(!call("CzkKf7ahIyU",1,1,event));
    const auto before=m.data;
    check(call("74ASEqxSnkM",root,key,list,80)==bad_object);
    check(call("Wxbg5x3pTXA",root,key,obj,80)==bad_array);
    check(call("74ASEqxSnkM",root,key,obj,511)==invalid);
    check(m.data==before && !call("0+l4QSWCM4E",nested,1) && !call("YE4dbtbz6OE",leaf,key,7));
    check(!call("74ASEqxSnkM",root,key,obj,112));
    const auto replacement=m.token(112);
    check(replacement && replacement!=leaf && !call("Fidd8vWgyVE",replacement,key));
    check(call("0+l4QSWCM4E",nested,1)==bad_array && call("0+l4QSWCM4E",child,1)==bad_array);
    check(call("Fidd8vWgyVE",leaf,key)==bad_object && call("Fidd8vWgyVE",item,key)==bad_object);
    check(!call("YE4dbtbz6OE",root,key,7) && call("Fidd8vWgyVE",replacement,key)==bad_object);
    check(!call("Wxbg5x3pTXA",root,other,0,120));
    check(!call("wG+84pnNIuo",event));
    check(call("0+l4QSWCM4E",m.token(120),1)==bad_array && call("Fidd8vWgyVE",root,key)==bad_object);
    check(!call("0+l4QSWCM4E",list,1) && !call("Fidd8vWgyVE",obj,key));
    check(!call("AUIHb7jUX3I",1) && !call("wB7IWzGp2v0",1));
    check(!call(services::uds_create_context_nid,24,1) && !call(services::uds_create_handle_nid,28));
    check(!call(services::uds_register_context_nid,1,1));
    check(!call("47UAEuQl+iI") && call("Fidd8vWgyVE",obj,key)==uninitialized);
    check(!call(services::uds_initialize_nid,8));
    check(call("0+l4QSWCM4E",list,1)==bad_array && call("Fidd8vWgyVE",obj,key)==bad_object);
}
