#include "services/scoped_offline.hpp"
#include "checkpoint/archive.hpp"

#include <algorithm>

using namespace ps5;
namespace {
template<size_t Capacity = 256> struct Memory : cpu::GuestMemory {
    std::array<uint8_t, Capacity> data{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > data.size() || out.size() > data.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(data.data() + address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    uint64_t deny_at{};
    bool result_enabled{}, denied{};
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (!result_enabled) throw std::runtime_error("unexpected save output");
        if (address > data.size() || bytes.size() > data.size() - address)
            return cpu::CopyResult::unmapped;
        if (denied || address==deny_at) return cpu::CopyResult::protected_access;
        std::copy(bytes.begin(), bytes.end(), data.begin() + address);
        return cpu::CopyResult::ok;
    }
};
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("offline save mismatch at line " + std::to_string(line));
}

void plugin_saves() {
    using namespace services;
    constexpr uint32_t invalid = 0x809f0000, busy = 0x809f0003, stale = 0x809f0004, missing = 0x809f0008;
    constexpr uint64_t request = 16, name = 96, point = 144, out = 224, param = 320, got = 1704,
                       icon = 1728, data = 1792, tx = 1856, query = 1920, result = 2016,
                       names = 2080, fields = 2160, info = 3504, event = 3600;
    Memory<4096> mem;
    mem.result_enabled = true;
    ScopedOffline offline;
    const auto& [backup, transfer, mount_info, get, load, ps4] = scoped_save_plugin_nids;
    const auto& [list, save, set] = media_save_nids;
    const auto& [allocate, release, prepare, commit, remove] = extra_save_nids;
    auto call = [&](auto nid, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0, uint64_t e=0) {
        return offline.extra_save.call(nid,mem,{.rdi=a,.rsi=b,.rdx=c,.rcx=d,.r8=e});
    };
    auto put = [&](uint64_t p, auto value) { check(batch5_detail::write(mem,p,value)); };
    auto word = [&](uint64_t p) { uint64_t v{}; check(batch5_detail::read(mem,p,v)); return v; };
    auto str = [&](uint64_t p) { return reinterpret_cast<char*>(mem.data.data()+p); };
    auto mount = [&](uint32_t mode, uint32_t user=7, uint64_t dest=point) {
        put(request,std::array<uint64_t,10>{user,name,96,0,mode,3});
        return offline.mount(mem,{.rdi=request,.rsi=dest});
    };
    auto close = [&](uint32_t mode=0) {return offline.unmount(mem,{.rdi=mode,.rsi=point});};
    // A missing PS4 source has its own zero-output ABI, independent of PS5 initialization.
    std::fill_n(mem.data.begin()+point,65,0xa5);
    check(call(transfer,UINT64_MAX,point)==missing && !word(point) && !word(point+56) && mem.data[point+64]==0xa5);
    check(call(transfer,0,UINT64_MAX)==invalid && call(transfer)==missing);
    put(query,std::array<uint64_t,8>{7,0,name});
    put(result,std::array<uint64_t,7>{UINT64_MAX,names,UINT64_MAX,fields,info});
    check(!call(ps4,query,result) && word(result)==0xffffffff00000000 && word(result+16)==UINT32_MAX);
    check(call(ps4,query,4096-55)==invalid && call(list,query,result)==0x809f0001);
    check(!offline.extra_save.initialize());
    for (auto bad : {"../slot", "slot/other", "/tmp", "..", "a:b", "a\\b"}) {
        std::strcpy(str(name),bad);
        check(mount(32)==invalid && call(backup,query)==invalid && call(remove,query)==invalid);
    }
    std::strcpy(str(name),"one");
    check(mount(32,7,4096-63)==invalid && mount(1)==missing);
    check(!mount(32) && !std::strcmp(str(point),"/savedata0") && (word(point+24)>>32)==1);
    check(mount(1)==busy && call(backup,query)==busy && call(remove,query)==busy);
    check(offline.extra_save.terminate()==busy && !call(mount_info,point,out) && word(out)==96 && word(out+8)==96);
    check(call(mount_info,point,4096-47)==invalid && call(mount_info,point)==invalid);
    check(call(get,point,1,param,127)==invalid && call(get,point,6,param,128)==invalid);
    check(call(set,point,4,param,3)==invalid && call(set,point,1,UINT64_MAX,8)==invalid);
    std::strcpy(str(param),"title");
    check(!call(set,point,1,param,5));
    put(param,uint64_t{77});
    check(!call(set,point,4,param,4));
    put(param,uint64_t{45});
    check(!call(set,point,5,param,8));
    // Failure to write a later destination rolls back the entire transfer.
    mem.deny_at = got;
    const auto old = mem.data;
    check(call(get,point,0,param,1328,got)==invalid && mem.data==old);
    mem.deny_at = 0;
    check(!call(get,point,0,param,1328,got) && word(got)==1328 && !std::strcmp(str(param),"title"));
    check(word(param+1280)==77 && word(param+1288)==45);
    put(icon,std::array<uint64_t,7>{data,8,6});
    check(call(load,point,icon)==missing);
    std::strcpy(str(data),"abcdef");
    check(!call(save,point,icon) && !call(mount_info,point,out) && word(out+8)==95);
    put(icon,std::array<uint64_t,7>{data,3,0});
    put(data,UINT64_MAX);
    mem.deny_at = icon+16;
    check(call(load,point,icon)==invalid && word(data)==UINT64_MAX);
    mem.deny_at = 0;
    check(!call(load,point,icon) && word(icon+16)==6 && !std::memcmp(str(data),"abc",3) && mem.data[data+3]==0xff);

    // Publish one change, abort the next, and reopen through the original mount API.
    put(tx,uint32_t{3});
    check(!call(prepare,point,tx) && !call(prepare,point,tx));
    put(param,uint32_t{88});
    check(!call(set,point,4,param,4) && !call(commit,tx));
    put(param,uint32_t{99});
    check(!call(set,point,4,param,4) && !close(2) && close()==stale);
    check(call(mount_info,point,out)==stale && call(get,point,4,param,4)==stale && call(load,point,icon)==stale);
    check(call(save,point,icon)==stale && call(set,point,4,param,4)==stale);
    check(mount(1,8)==missing && mount(4)==0x809f0007);
    check(!call(backup,query) && !offline.extra_save.terminate());
    check(!offline.extra_save.initialize() && !mount(1) && !word(point+24));
    char path[] = "save-state-XXXXXX";
    const auto fd = mkstemp(path);
    check(fd >= 0 && !::close(fd) && !unlink(path));
    auto state = [&](auto& ar) { ar(offline); };
    checkpoint::Archive{}.save(path,{},state);
    offline = {};
    check(!offline.extra_save.initialize() && mount(1)==missing);
    checkpoint::Archive{}.load(path,{},state);
    check(!unlink(path));
    put(param,uint64_t{});
    check(!call(get,point,4,param,4,got) && word(got)==4 && word(param)==88);
    check(!call(load,point,icon) && word(icon+16)==6);
    check(!close(0x10000));
    check(offline.extra_save.event(mem,4096-99)==invalid && !offline.extra_save.event(mem,event));
    check(word(event)==2 && word(event+8)==7 && !std::strcmp(str(event+28),"one"));
    check(!offline.extra_save.event(mem,event) && word(event)==1 && offline.extra_save.event(mem,event)==missing);
    std::strcpy(str(name),"o_e%");
    put(result,std::array<uint64_t,7>{0,names,1,fields,info});
    check(!call(list,query,result) && word(result)==1 && word(result+16)==0x100000001ull);
    check(!std::strcmp(str(names),"one") && word(fields+1280)==88 && word(info)==96 && word(info+8)==95);
    check(!call(ps4,query,result) && !word(result) && word(result+16)==1);
    // Guest timestamps are signed. A pre-epoch slot precedes a positive time.
    std::strcpy(str(name),"two");
    put(param,int64_t{-1});
    check(!mount(32) && !call(set,point,5,param,8) && !close());
    put(query,std::array<uint64_t,8>{7,0,0,3});
    put(result,std::array<uint64_t,7>{0,names,2});
    check(!call(list,query,result) && word(result)==2 && !std::strcmp(str(names),"two") &&
          !std::strcmp(str(names+32),"one"));
    put(query,std::array<uint64_t,8>{7,0,name});
    check(!call(remove,query));
    std::strcpy(str(name),"one");
    check(!call(remove,query) && mount(1)==missing && !call(backup,query));
    check(!offline.extra_save.event(mem,event) && word(event)==0x809f000b00000002ull);
    check(!offline.extra_save.terminate());
}
}

int main() {
    plugin_saves();
    Memory mem;
    services::ScopedOffline offline;
    {
        Memory probe;
        std::array<uint64_t,10> request{0x10000000, 96, 96, 0, 1, 1};
        auto mount = [&](uint64_t input = 8, uint64_t result = 160) {
            std::memcpy(probe.data.data() + 8, request.data(), sizeof(request));
            return offline.mount(probe, {.rdi=input, .rsi=result});
        };
        std::fill_n(probe.data.data() + 96, 30, 'a');
        check(mount() == 0x809f0008);
        check(mount(0) == 0x809f0000 && mount(8, 0) == 0x809f0000);
        check(mount(177) == 0x809f0000 && mount(UINT64_MAX) == 0x809f0000);
        request[0] = request[2] = 0;
        request[4] = 2;
        check(mount() == 0x809f0008);
        request[4] = 0;
        bool rejected = false;
        try { (void)mount(); }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()) == "unsupported_save_mount_mode";
        }
        check(rejected);
        for (unsigned mode : {5u, 0x22u}) {
            request[4] = mode;
            probe.result_enabled = true;
            for (uint64_t blocks : std::array<uint64_t,5>{0, 17, 16384, 16385, UINT64_MAX}) {
                request[2] = blocks;
                std::fill(probe.data.begin() + 144, probe.data.end(), 0xa5);
                std::memcpy(probe.data.data() + 8, request.data(), sizeof(request));
                auto expected = probe.data;
                std::fill_n(expected.begin() + 160, 64, 0);
                const uint64_t required = blocks && blocks < 16384 ? blocks : 16384;
                std::memcpy(expected.data() + 176, &required, sizeof(required));
                check(mount() == 0x809f000a && probe.data == expected);
            }
            std::fill(probe.data.begin() + 144, probe.data.end(), 0xa5);
            const auto before = probe.data;
            probe.denied = true;
            check(mount() == 0x809f0000 && probe.data == before);
            probe.denied = false;
            for (uint64_t output : std::array<uint64_t,4>{0, 193, 256, UINT64_MAX - 62})
                check(mount(8, output) == 0x809f0000 && probe.data == before);
            probe.result_enabled = false;
        }
        request[2] = 0;
        request[4] = 1;
        for (auto name : {"", ".", "..", "a/b", "a\\b", "a:b", "12345678901234567890123456789012"}) {
            std::memcpy(probe.data.data() + 96, name, std::strlen(name) + 1);
            for (unsigned mode : {1u, 5u, 0x22u}) {
                request[4] = mode;
                check(mount() == 0x809f0000);
            }
        }
        request[4] = 1;
        request[1] = UINT64_MAX;
        check(mount() == 0x809f0000);
        request[1] = 0;
        check(mount() == 0x809f0000);
    }
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0) {
        return offline.extra_save.call(nid, mem, {.rdi = a, .rsi = b});
    };
    for (const auto nid : services::extra_save_nids) check(call(nid) == 0x809f0001);
    check(!offline.save("TywrFKCoLGY"));
    check(offline.save("gjRZNnw0JPE") == 1);
    check(call("gjRZNnw0JPE") == 2);
    check(call("lJUQuaKqoKY", 2) == 0);
    check(call("gjRZNnw0JPE") == 3);
    check(call("sDCBrmc61XU", 0) == 0x809f0000);
    check(call("sDCBrmc61XU", 16, 32) == 0x809f0004);
    check(call("ie7qhZ4X0Cc", 32) == 0x809f0004);
    check(call("ie7qhZ4X0Cc", UINT64_MAX) == 0x809f0000);
    mem.data[36] = 1;
    check(call("sDCBrmc61XU", 16, 32) == 0x809f0000);
    check(call("ie7qhZ4X0Cc", 32) == 0x809f0000);
    check(call("S1GkePI17zQ", 80) == 0x809f0000);
    mem.data[96] = 160;
    std::memcpy(mem.data.data() + 160, "../foo", 7);
    check(call("S1GkePI17zQ", 80) == 0x809f0000);
    std::memcpy(mem.data.data() + 160, "slot", 5);
    check(call("S1GkePI17zQ", 80) == 0x809f0008);
    check(!offline.save("yKDy8S5yLA0"));
    check(call("gjRZNnw0JPE") == 0x809f0001);

    services::ExtraSave live;
    check(live.call("gjRZNnw0JPE", mem, {}, true) == 1);
    check(live.call("gjRZNnw0JPE", mem, {}, false) == 0x809f0001);
    check(live.call("4tPhsP6FpDI", mem, {}) == 0x80b80006);
    check(live.call("4tPhsP6FpDI", mem, {}, true, true) == 0x80b8000d);
    check(live.call("4tPhsP6FpDI", mem, {.rdi = 137}, true, true) == 0x80b8000d);
    check(live.call("4tPhsP6FpDI", mem, {.rdi = 16}, true, true) == 0x80b80006);
}
