#include "services/batch6.hpp"
#include <cstdio>
#include <ctime>
#include <cstring>
#include <vector>

using namespace ps5;
namespace {
void check(bool ok, int line=__builtin_LINE()) {
    if (!ok) throw std::logic_error("batch6 test line "+std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,8192> data{};
    bool locked{};
    cpu::CopyResult read(uint64_t p,std::span<uint8_t> bytes) override {
        if (!p || p>=data.size() || bytes.size()>data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(),data.data()+p,bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p,std::span<const uint8_t> bytes) override {
        if (locked) return cpu::CopyResult::protected_access;
        if (!p || p>=data.size() || bytes.size()>data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+p,bytes.data(),bytes.size());
        return cpu::CopyResult::ok;
    }
    uint32_t word(size_t p) {
        uint32_t result;
        std::memcpy(&result,data.data()+p,4);
        return result;
    }
};
}

int main() {
    using B=services::Batch6;
    B b;
    Memory m;
    services::ScopedNpManager np;
    services::ScopedOffline offline;
    auto call=[&](std::string_view nid,uint64_t a=0,uint64_t s=0,uint64_t d=0,uint64_t c=0) {
        return b.session6(nid,m,{.rdi=a,.rsi=s,.rdx=d,.rcx=c},np,offline);
    };
    auto stop=[&](std::string_view nid,std::string_view reason,uint64_t a=100) {
        try { call(nid,a); }
        catch (const std::runtime_error& e) { check(e.what()==reason); return; }
        check(false);
    };
    static_assert(std::size(B::bindings)==36+services::scoped_entitlement_nids.size()+
                                             services::scoped_bandwidth_nids.size());
    for (const auto& row:B::bindings) {
        check(B::accepts(row.module,row.library,row.nid));
        check(!B::accepts("other.prx",row.library,row.nid));
        check(!B::accepts(row.module,"other",row.nid));
        check(B::lookup(row.nid)==&row);
    }
    stop("not-a-call","unknown_batch6_service");
    m.data.fill(0xab);
    const auto untouched=m.data;
    for (auto id:{"b7kJI+nx2hg","54phPH2LZls","cJLufzou6bc"})
        check(call(id,100,200)==0x804e0801);
    for (auto id:{"UOjiprYwVNw","SoWHuVW0gpU","2jiIxUmcsGo","X0HZNbSiqyg",
                  "t4e879M-cSw","8ntsRd07EQA","08JSg9p6bgQ"})
        check(call(id,100)==0x8002002d);
    check(call("vzHs3C8lWJk",100)==0x80460005 && m.data==untouched);
    m.data[100+0x3b]=7;
    check(call("6DFUkCwQLa8",100,200)==0 && m.word(200)==7);
    check(call("6DFUkCwQLa8",UINT64_MAX-12,200)==0x80460002);
    check(call("6DFUkCwQLa8",100,8190)==0x80460002 && m.data[8190]==0xab);
    check(call("jO8DM8oyego",100,200)==0x817d0002);
    m.data.fill(0);
    check(call("jO8DM8oyego",100,8170)==0x817d0002);
    m.data[231]=1;
    check(call("jO8DM8oyego",100,200)==0x817d0002);
    m.data[231]=0;
    check(!call("jO8DM8oyego",100,200) && call("jO8DM8oyego",0,0)==0x817d0003);
    m.data.fill(0xab);
    check(call("TFyU+KFBv54",0,0,1,100)==0x80558003 && m.data==untouched);
    check(!call("TFyU+KFBv54",0,200,1,100) && m.word(100)==0 && m.word(200)==0xabababab);
    m.data.fill(0xab);
    check(call("xddD23+8TfQ",0,8175,100)==0x80558007);
    check(call("xddD23+8TfQ",0,8176,100)==0x80558003);
    check(call("y7JD1gfwyfA")==0x817d0002);
    stop("y7JD1gfwyfA","unsupported_entitlement_trial_state");
    check(call("IQtb-TaIjSM")==0x80558003 && call("IQtb-TaIjSM",100)==0x80550006);
    check(b.session6("eOxGbG3sPb0",m,{.rdi=1,.rdx=100,.rcx=200,.r8=1,.r9=300},np,offline)==0x80550006);
    check(call("69u+XqsoNd0",3,100,200)==0x80550006);
    stop("HFcQl9TMcFQ","no_entitlement_request_to_abort");
    stop("Z0eQj8m7XA8","no_entitlement_request_to_delete");
    check(m.data==untouched);
    stop("ErH6tKS7fzE","share_not_loaded");
    check(!offline.load_share());
    check(call("Sygnk9dr5WQ")==0x81960002 && !call("Sygnk9dr5WQ",100,101));
    stop("Sygnk9dr5WQ","unsupported_multiple_share_callbacks");
    stop("KnsfHKmZqFA","unregistered_share_callback",101);
    check(!call("KnsfHKmZqFA",100) && !call("Sygnk9dr5WQ",100,101));
    check(call("ErH6tKS7fzE",0,100)==0x81960007 && m.word(100)==UINT32_MAX);
    check(call("ErH6tKS7fzE",0,UINT64_MAX)==0x81960002);
    check(call("UaLjloJinow")==0x810e0004 && call("isruqthpYcw",100,6143)==0x810e0001);
    check(call("isruqthpYcw",4096,6144)==0x810e0001);
    check(!call("isruqthpYcw",100,6144) && call("isruqthpYcw")==0x810e0003);
    check(!call("UaLjloJinow") && !call("isruqthpYcw"));
    check(call("JT+t00a3TxA",services::ScopedUser::initial_user,100)==0x80550006);
    check(call("JT+t00a3TxA",17,100)==0x80550007 && call("JT+t00a3TxA")==0x80550003);
    check(call("+4DegjBqV1g",1,1,200)==0x80550006 && call("+4DegjBqV1g")==0x80550003);
    check(!call("eQH7nWPcAgc",0,100) && m.word(100)==1);
    m.locked=true;
    check(call("eQH7nWPcAgc",0,100)==0x80550003 && call("TFyU+KFBv54",0,0,0,100)==0x80558003);
    m.locked=false;
    check(call("+yqjab2fUJA")==0x80550003 && !call("+yqjab2fUJA",100));
    check(call("+yqjab2fUJA",200)==0x80550008 && !call("-Rjp3-YViXc"));
    check(call("-Rjp3-YViXc")==0x80550009 && !call("+yqjab2fUJA",200));
    auto add = [&](uint64_t target, uint64_t user = 0) {
        return np.dispatch("qQJfO8HAiaY", m, {.rdi=target, .rsi=user});
    };
    auto remove_reach = [&] { return np.dispatch("cRILAEvn+9M", m, {}); };
    check(!np.poll().next(np).target && remove_reach()==0x80550009);
    check(call("hw5KNqAAels")==0x80550003 && !call("hw5KNqAAels",100,200));
    check(call("hw5KNqAAels",101)==0x80550008 && !remove_reach());
    check(!np.poll().next(np).target && !call("hw5KNqAAels",101,201));
    check(add(0)==0x80550003 && call("M3wFXbYQtAA",0)==0x80550015);
    for (unsigned i=1; i<=8; ++i) check(add(1000+i,2000+i)==i);
    check(add(1003,99)==0x80550008 && add(1009)==0x8055001d);
    check(!call("M3wFXbYQtAA",2) && add(1009,3009)==2 && !call("M3wFXbYQtAA",8));
    auto poll=np.poll();
    // Replacing a registration during delivery leaves the claimed snapshot intact.
    check(!call("M3wFXbYQtAA",3) && add(1010,3010)==3);
    for (unsigned i=1; i<=7; ++i) {
        const auto event=poll.next(np);
        check(event.target==(i==2 ? 1009 : 1000+i) && event.user==(i==2 ? 3009 : 2000+i) && event.state==1);
    }
    check(!remove_reach() && !poll.next(np).target);
    check(!call("hw5KNqAAels",102,202));
    auto next=np.poll();
    check(next.next(np).target==1010);
    const auto reach_event=next.next(np);
    check(reach_event.target==102 && reach_event.user==202 && !reach_event.state);
    check(!next.next(np).target && !np.poll().next(np).target);
    check(!remove_reach() && !call("hw5KNqAAels",103,203));
    check(call("M3wFXbYQtAA",8)==0x80550009 && call("M3wFXbYQtAA",9)==0x80550015);
    check(call("eiqMCt9UshI",UINT64_MAX)==0x80550003 && call("eiqMCt9UshI",100)==0x80550011);
    m.data.fill(0); m.data[100]=24;
    const auto id=call("eiqMCt9UshI",100);
    check(id==0x20000001 && call("OzKvTvg3ZYU",id)==0);
    check(!call("uqcPJLWL08M",id,200) && m.word(200)==0x80550006);
    check(call("uqcPJLWL08M",id,8191)==0x80550003);
    // In-memory checkpoint visitor. Restore into separate providers.
    std::vector<uint64_t> fields;
    auto save=[&](auto&... v){ (fields.push_back(v),...); };
    b.checkpoint(save); np.checkpoint(save);
    B restored;
    services::ScopedNpManager other;
    size_t pos=0;
    auto load=[&](auto&... v){ ((v=fields.at(pos++)),...); };
    restored.checkpoint(load); other.checkpoint(load);
    check(pos==fields.size() && restored.premium_callback==200 && restored.share_callback==100 &&
          restored.share_userdata==101 && restored.ent_ready && restored.shareplay_ready);
    auto saved=other.poll();
    check(saved.next(other).user==203 && !saved.next(other).target);
    check(!other.poll().next(other).target && np.poll().next(np).user==203);
    check(other.dispatch("qQJfO8HAiaY",m,{.rdi=1001})==0x80550008);
    check(!np.dispatch("S7QTn72PrDw",m,{.rdi=id}));
    check(call("uqcPJLWL08M",id,200)==0x80550014 && call("OzKvTvg3ZYU",id)==0x80550014);
    check(np.dispatch("GpLQDNKICac",m,{})==id && call("uqcPJLWL08M",id,200)==0x80550015);
    check(!restored.session6("uqcPJLWL08M",m,{.rdi=id,.rsi=200},other,offline));
    for (unsigned i=1;i<32;++i) check(call("eiqMCt9UshI",100)==id+i);
    check(call("eiqMCt9UshI",100)==0x80550013);
#ifdef BATCH6_TIMING
    for (auto nid:{"eQH7nWPcAgc","uqcPJLWL08M","TFyU+KFBv54","6DFUkCwQLa8","08JSg9p6bgQ"}) {
        auto now=[] { timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t); return t.tv_sec*1e9+t.tv_nsec; };
        constexpr unsigned n=200000;
        uint64_t sum=0;
        const auto start=now();
        for (unsigned i=0;i<n;++i)
            sum+=call(nid,nid[0]=='u' ? id+1 : 100,200+(i&3)*4,1,300);
        std::printf("%s %.2f ns/call checksum %llu\n",nid,(now()-start)/n,(unsigned long long)sum);
    }
#endif
}
