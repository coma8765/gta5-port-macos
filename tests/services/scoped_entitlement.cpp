#include "services/batch3.hpp"
#include "services/batch6.hpp"
#include "scoped_service_fixture.hpp"
#include <cstring>
#include <string>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line=__builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped entitlement test line "+std::to_string(line));
}

using Memory = test::ServiceFixture::Memory;

void offline_access(Memory& memory) {
    Batch6 session;
    ScopedNpManager manager;
    ScopedOffline offline;
    const auto call = [&](std::string_view nid, cpu::Registers r={}) {
        return session.session6(nid,memory,r,manager,offline);
    };
    auto& page=memory.pages[0];
    page.fill(0);
    constexpr cpu::Registers init{.rdi=32,.rsi=64};
    page[95]=1;
    check(call("jO8DM8oyego",init)==0x817d0002 && !session.ent_ready);
    page[95]=0;
    check(!call("jO8DM8oyego",init) && call("jO8DM8oyego",init)==0x817d0003);
    Batch6 other;
    check(!other.session6("jO8DM8oyego",memory,init,manager,offline));
    // State must still be delivered before reachability. Denied requests
    // cannot drain either notification or queue their own completion.
    check(!call("hw5KNqAAels",{.rdi=32,.rsi=42}));
    check(manager.dispatch(scoped_np_manager_nids[10],memory,{.rdi=64,.rsi=84})==1);
    page.fill(0xa5);
    auto expected=page;
    const auto& access=scoped_entitlement_nids;
    for (auto nid:access)
        check(Batch6::accepts("libSceNpEntitlementAccess.prx","libSceNpEntitlementAccess",nid));
    check(call(access[0])==0x80558003);
    check(call(access[0],{.rdi=4093})==0x80558003);
    check(call(access[0],{.rdi=4092})==0x80558007);
    check(call(access[1],{.rdx=128})==0x817d0002);
    check(call(access[1],{.rsi=64})==0x817d0002);
    check(call(access[1],{.rsi=64,.rdx=128})==0x817d0007);
    for (size_t i=2; i<access.size(); ++i) {
        check(call(access[i],{.rdi=1,.rsi=64,.rdx=128,.rcx=256,.r8=320,.r9=384})==0x80550006);
        check(call(access[i])==0x80550006);
    }
    const auto& bandwidth=scoped_bandwidth_nids;
    for (auto nid:bandwidth) check(Batch6::accepts("libSceNpUtility.prx","libSceNpUtility",nid));
    check(call(bandwidth[0],{.rdi=32})==0x80550006 && call(bandwidth[1])==0x80550006);
    check(call(bandwidth[3],{.rdi=1,.rsi=64})==0x80550003);
    check(call(bandwidth[2])==0x80550003);
    check(call(bandwidth[2],{.rdi=1,.rsi=4093})==0x80550003 && page==expected);
    check(call(bandwidth[2],{.rdi=1,.rsi=64})==0x80550003);
    std::fill_n(expected.begin()+64,4,0);
    check(page==expected);
    session.reset_entitlement();
    check(!session.ent_ready && other.ent_ready);
    auto events=manager.poll();
    const auto first=events.next(manager), second=events.next(manager);
    check(first.target==64 && first.state==1 && first.user==84);
    check(second.target==32 && second.state==0 && second.user==42);
    check(!events.next(manager).target && !manager.poll().next(manager).target);
    page.fill(0);
    check(!call("jO8DM8oyego",init));
}

void auth_wait(Memory& memory) {
    Batch3 control;
    ScopedMedia media;
    const auto& [create,submit,poll,wait]=media_auth_nids;
    const auto auth=[&](std::string_view nid, uint64_t id, uint64_t result=64) {
        return media.dispatch(nid,memory,{.rdi=id,.rsi=result,.rdx=128});
    };
    const auto cancel=[&](uint64_t id) {
        cpu::Registers r{.rdi=id};
        check(!control.dispatch("cE7wIsqXdZ8",memory,r,0,&media));
    };
    auto& page=memory.pages[0];
    page.fill(0xa5);
    auto expected=page;
    check(auth(wait,1)==0x80550306);
    const auto id=media.dispatch(create,memory,{});
    check(auth(wait,id)==0x80550307);
    check(!auth(submit,id));
    check(auth(wait,id,0)==0x80550301 && auth(wait,id,4093)==0x80550301 && page==expected);
    // Waiting skips the running poll. A later abort cannot change the result.
    check(!auth(wait,id));
    const uint32_t denied=0x80550006, aborted=0x80550304;
    std::memcpy(expected.data()+64,&denied,sizeof denied);
    check(page==expected);
    cancel(id);
    check(!auth(poll,id) && !auth(wait,id) && page==expected);
    const auto idle=media.dispatch(create,memory,{});
    cancel(idle);
    check(auth(wait,idle)==0x80550307 && auth(submit,idle)==aborted && page==expected);
    const auto pending=media.dispatch(create,memory,{});
    check(!auth(submit,pending) && auth(poll,pending)==1 && page==expected);
    cancel(pending);
    std::memcpy(expected.data()+64,&aborted,sizeof aborted);
    check(!auth(wait,pending) && !auth(poll,pending) && page==expected);
    cpu::Registers r{.rdi=pending};
    check(!control.dispatch("H8wG9Bk-nPc",memory,r,0,&media));
    check(auth(wait,pending)==0x80550306);
    media.reset(0x9d);
    check(media.dispatch(create,memory,{})!=id && auth(wait,id)==0x80550306 && page==expected);
}
}

int main() {
    Memory memory;
    offline_access(memory);
    auth_wait(memory);
}
