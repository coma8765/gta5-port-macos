#include "scoped_service_fixture.hpp"
#include "services/scoped_trophy.hpp"
#include "services/scoped_uds_properties.hpp"
#include <cstring>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("plugin trophy/UDS line " + std::to_string(line));
}

void trophy(test::ServiceFixture& engine) {
    ScopedTrophy state;
    auto& mem = engine.memory();
    auto& data = engine.ram.pages.at(0);
    data.fill(0xa7);
    auto call = [&](std::string_view nid, cpu::Registers regs) { return state.dispatch(nid, mem, regs); };
    check(!call("Bagshr7OQ6Q", {.rdi=8}));
    check(!call("Gz1rmUZpROM", {.rdi=12}));
    check(!call("bIDov3wBu5Q", {.rdi=1, .rsi=1}));
    check(!call("DoZWauG8mu0", {.rdi=1, .rsi=1, .rdx=7, .rcx=40, .r8=200}));
    auto empty = [&](size_t start, size_t size) {
        return std::all_of(data.begin()+start, data.begin()+start+size, [](uint8_t b){return b == 0;});
    };
    check(data[39]==0xa7 && data[40]==7 && empty(41,151) && data[192]==0xa7);
    check(data[199]==0xa7 && data[200]==7 && empty(201,31) && data[232]==0xa7);
    check(!call("DoZWauG8mu0", {.rdx=UINT32_MAX, .r8=200}) && empty(200,32));
    const auto before = data;
    for (auto regs : {cpu::Registers{}, cpu::Registers{.rcx=40, .r8=4090}, cpu::Registers{.rcx=UINT64_MAX}}) {
        try { call("DoZWauG8mu0", regs); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what())=="invalid_trophy_memory"); }
    }
    check(data == before);
    constexpr uint32_t no_icon = uint32_t(-2141898479);
    check(call("2QgUy+xJqS0", {.rdx=300, .rcx=320})==no_icon && empty(320,8));
    for (auto id : {"6IjXJUy6ZnA", "-9LLVU0uvs8", "BsE-m8JxIOg"}) {
        data[336]=123;
        check(call(id, {.rdi=1, .rsi=1, .rcx=300, .r8=336})==no_icon);
        check(empty(336,8) && data[300]==0xa7 && call(id, {})==no_icon);
    }
    check(!call("EHQEDVXZ0TI", {.rdi=1}));
    check(!call("d8P11CI40KE", {.rdi=1}) && !call("sysY2FHYff4", {.rdi=1}));
}

void properties(test::ServiceFixture& engine) {
    constexpr uint32_t invalid = uint32_t(-2141900542), bad_object = uint32_t(-2141900519),
        bad_array = uint32_t(-2141900518), bad_event = uint32_t(-2141900522),
        bad_value = uint32_t(-2141900523), uninitialized = uint32_t(-2141900521);
    auto& mem = engine.memory();
    auto& data = engine.ram.pages.at(0);
    data.fill(0);
    Uds uds;
    OfflineUdsEvents events;
    ScopedUdsProperties state;
    auto call = [&](std::string_view nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0) {
        return state.call(uds, events, nid, mem, {.rdi=a,.rsi=b,.rdx=c,.rcx=d},
                          ScopedUdsProperties::real_arg(nid, engine, 0));
    };
    auto token = [&](size_t offset) {
        uint64_t result{};
        check(scoped_io::get(mem, offset, result));
        return result;
    };
    for (auto id : scoped_plugin_uds_nids) check(call(id)==uninitialized);
    check(scoped_io::put(mem, 8, std::array<uint64_t,2>{16, 1024}));
    check(!uds.initialize(mem, 8, Uds::PoolPolicy::offline));
    check(!call("Hm7qubT3b70",24) && !call("s6W4Zl4Slgk",32));
    const auto list = token(24), obj = token(32);
    constexpr uint64_t name=128, key=132, other=136, bytes=140;
    data[name]='e'; data[key]='a'; data[other]='b';
    data[bytes]=0x0e; data[bytes+1]=0xab;
    check(call("IEdUCV9j2Cw",list)==bad_value && call("wAcxBDLHj1M",obj,key)==bad_value);
    check(call("IEdUCV9j2Cw",list,bytes,UINT64_MAX)==invalid);
    check(call("wAcxBDLHj1M",obj,key,4095,2)==invalid);
    check(!call("BypQuF113-k",list,UINT32_MAX));
    check(!call("viVXAwmmYrY",list,uint64_t(-5000000000LL)));
    check(!call("Qo9qR7v5zO4",list,UINT64_MAX));
    check(!call("yMi0xAOpmXM",list,UINT64_MAX));
    engine.doubles[0]=0.125;
    check(!call("sbSYZLR5AiE",list));
    check(!call("IEdUCV9j2Cw",list,bytes,2));
    check(!call("Wxbg5x3pTXA",obj,key,list,40));
    const auto child = token(40);
    check(!call("wAcxBDLHj1M",obj,other,bytes,2));
    data[bytes]=0;
    // The event takes a copy. Destroying the source releases its descendants
    // only. Neither a nested handle nor an event root owns the underlying data.
    check(!call("p+GcLqwpL9M",name,obj,48,56));
    const auto event = token(48), root = token(56);
    check(!call("W-0xwY0ZMjw",child) && !call("BypQuF113-k",child,12));
    check(!call("kKUH0Viib3c",root) && !call("kKUH0Viib3c",obj));
    check(call("BypQuF113-k",child,12)==bad_array && call("wAcxBDLHj1M",obj)==bad_object);
    check(!call("W-0xwY0ZMjw",list) && !call("W-0xwY0ZMjw",list));
    check(call("IEdUCV9j2Cw",list)==bad_array);
    check(call("+s14jq-KGYw",event,4095)==invalid && call("vj6CQGWtEBg",event)==invalid);
    check(call("vj6CQGWtEBg",event,256,32,4095)==invalid && data[256]==0);
    check(call("vj6CQGWtEBg",root,0,0,64)==bad_event);
    check(!call("+s14jq-KGYw",event,64) && token(64)==75);
    constexpr std::string_view expected = R"({
    "eventName": "e",
    "properties": {
        "a": [
            -1 (Int32),
            -5000000000 (Int64),
            18446744073709551615 (UInt64),
            4294967295 (UInt32),
            0.125 (Float64),
            0EAB (Binary),
        ],
        "b": 0EAB (Binary),
    },
})";
    check(!call("vj6CQGWtEBg",event,0,0,64) && token(64)==expected.size());
    data[256]=0x71;
    check(!call("vj6CQGWtEBg",event,256,0,64) && data[256]==0x71);
    check(!call("vj6CQGWtEBg",event,256,1,64) && data[256]==0);
    data[262]=0xa7;
    check(!call("vj6CQGWtEBg",event,256,6,64) && token(64)==expected.size());
    check(!std::memcmp(data.data()+256, expected.data(),5) && data[261]==0 && data[262]==0xa7);
    check(!call("vj6CQGWtEBg",event,256,1024));
    check(std::string_view(reinterpret_cast<char*>(data.data()+256))==expected);
    // Replacing a nested list drops that subtree and preserves key order.
    check(!call("wAcxBDLHj1M",root,key,bytes,0));
    check(!call("+s14jq-KGYw",event,64) && token(64)==35);
    check(!call("wG+84pnNIuo",event));
    check(call("+s14jq-KGYw",event,64)==bad_event && call("vj6CQGWtEBg",event,256,1)==bad_event);
    // A self-copy takes a bounded snapshot. A rejected append publishes no
    // output and leaves the original list usable.
    check(!call("Hm7qubT3b70",72));
    const auto repeated = token(72);
    for (unsigned i = 0; i < 9; ++i) check(!call("rdi9BAfDLq8",repeated,repeated));
    check(!call("BypQuF113-k",repeated,1));
    check(call("rdi9BAfDLq8",repeated,repeated,72)==invalid && token(72)==repeated);
    check(!call("BypQuF113-k",repeated,2) && !call("W-0xwY0ZMjw",repeated));
    check(!call("47UAEuQl+iI") && call("W-0xwY0ZMjw",list)==uninitialized);
}
}
int main() {
    test::ServiceFixture engine;
    engine.map(0,4096,6);
    trophy(engine);
    properties(engine);
}
