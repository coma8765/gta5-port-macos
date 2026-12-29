#include "services/batch1.hpp"
#include "checkpoint/archive.hpp"
#include "services/fallback_kernel.hpp"
#include "services/scoped_apr.hpp"
#include "services/scoped_event_flag.hpp"
#include "services/guest_files.hpp"
#include "services/scoped_thread_attrs.hpp"
#include <cstdio>
#include <cstring>
#include <ctime>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("batch1 test line " + std::to_string(line));
}
void stops(std::string_view why, auto f) {
    try { f(); } catch (const std::runtime_error& e) { check(why == e.what()); return; }
    throw std::logic_error("expected checked stop");
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t,4096> data{};
    unsigned reads{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        ++reads;
        if (!p || p > data.size() || out.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(),data.data()+p,out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (!p || p > data.size() || in.size() > data.size()-p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+p,in.data(),in.size());
        return cpu::CopyResult::ok;
    }
    template<class T = uint64_t> T get(uint64_t p) {
        T v{};
        check(Batch1::read(*this,p,v));
        return v;
    }
};
struct Tree final : content::Tree {
    std::vector<content::Entry> list(std::string_view) const override { return {}; }
    std::optional<content::Entry> stat(std::string_view name) const override {
        if (name == "file") return content::Entry{"file",123};
        return {};
    }
    content::Bytes read(std::string_view,uint64_t,size_t) const override { throw std::logic_error("unexpected read"); }
};
void semaphore_evidence() {
    SemaphoreEvidence evidence;
    auto exercise = [&](bool enabled) {
        Memory m;
        Batch1 b;
        if (enabled) b.evidence = &evidence;
        cpu::Registers create{.rdi=384,.rsi=200,.r8=2};
        check(!b.dispatch("188x57JYp0g",m,create));
        const auto handle = m.get(384);
        cpu::Registers args{.fs=987654321,.rdi=handle,.rsi=1};
        auto poll = [&] { return b.dispatch("12wOHk8ywb0",m,args); };
        auto signal = [&] { return b.dispatch("4czppHBiriw",m,args); };
        check(!b.try_semaphore(Batch1::wait_sema_nid,m,args,700));
        evidence.thread = 3;
        evidence.event = 10;
        evidence.services = 8;
        check(!signal() && b.ready(args.fs));
        evidence.thread = 0;
        check(b.try_semaphore(Batch1::wait_sema_nid,m,args,700) == 0);
        check(!signal() && !poll());
        for (unsigned i=0; i<1000; ++i) check(poll()==Batch1::busy);
        if (enabled) {
            const auto& rows = evidence.transitions.rows;
            check(evidence.transitions.total==6 && rows[0].generation==1 && !rows[1].result);
            check(rows[2].thread==3 && rows[2].event==10 && rows[2].services==8 &&
                  rows[2].before.pending==1 && rows[2].after.pending==0 && rows[2].after.ready==1);
            check(rows[3].operation=="resume" && rows[3].outcome=="wake" && rows[3].generation==1);
            check(rows[5].before.count==1 && rows[5].after.count==0);
            check(evidence.busy.total==1 && evidence.busy.rows[0].repeats==1000);
        }
        evidence.event = 20;
        evidence.thread = 4;
        args.rsi = 3;
        check(signal()==Batch1::invalid);
        args.rsi = 1;
        check(!b.dispatch("R1Jvn8bSCW8",m,args) && poll()==Batch1::missing);
        b.next = handle; // Force reuse of the retired handle.
        check(!b.dispatch("188x57JYp0g",m,create));
        if (enabled) {
            check(evidence.transitions.rows[8].generation==1 && evidence.transitions.rows[9].generation==2);
            std::ostringstream out;
            evidence.report(out);
            check(out.str().find(R"("woken":1)")!=std::string::npos);
            check(out.str().find(std::to_string(handle))==std::string::npos &&
                  out.str().find("987654321")==std::string::npos);
        }
        args.rdi = m.get(384);
        for (unsigned i=0; i<20; ++i) check(!signal() && !poll() && poll()==Batch1::busy);
        args.rsi = 2;
        check(!signal() && b.try_semaphore(Batch1::wait_sema_nid,m,args,700)==0);
        check(!b.dispatch("R1Jvn8bSCW8",m,args) && signal()==Batch1::missing);
        return std::pair{m.data,m.reads};
    };
    const auto disabled = exercise(false);
    check(!evidence.transitions.total && !evidence.busy.total);
    std::ostringstream empty;
    evidence.report(empty);
    check(evidence.generations.empty() && empty.str().empty());
    evidence = {};
    check(exercise(true)==disabled);
    std::ostringstream out;
    evidence.report(out);
    check(out.str().find(R"("evicted":22)")!=std::string::npos);
    check(out.str().find(R"("busy":{"evicted":5)")!=std::string::npos);
    check(evidence.generations.size()==2);
    const auto& first = evidence.generations[0];
    check(first.first.operation=="create" && first.count==-1 && first.busy_polls==1000);
    check(first.first_signal.event==10 && first.first_signal.thread==3 && first.first_signal.result==0);
    check(first.last_signal.event==20 && first.last_signal.thread==4 && first.last_signal.result==Batch1::invalid);
    check(first.signals==2 && first.failed_signals==1 && first.signal_units==2 && first.failures==2);
    check(first.direct_wakes==1 && first.deferred_returns==1 && first.polls==1 && first.consumed_units==2);
    const auto& second = evidence.generations[1];
    check(second.signals==21 && second.busy_polls==20 && second.waits==1 && second.consumed_units==22);
    check(second.failed_signals==1 && second.last_signal.result==Batch1::missing);
    check(out.str().find(R"("first_signal":{"event":10,"service_count":8,"thread":3)")!=std::string::npos);
    check(out.str().find(R"("worker_generation":null)")!=std::string::npos);
    check(out.str().find(R"("consumptions":2,)")!=std::string::npos);
}
void semaphore_generation_limit() {
    Memory m;
    Batch1 b;
    SemaphoreEvidence evidence;
    b.evidence = &evidence;
    cpu::Registers create{.rdi=384,.rsi=200,.r8=2};
    check(!b.dispatch("188x57JYp0g",m,create));
    cpu::Registers early{.rdi=m.get(384),.rsi=3};
    check(b.dispatch("4czppHBiriw",m,early)==Batch1::invalid);
    early.rsi = 1;
    for (size_t i=0; i<SemaphoreEvidence::generation_limit; ++i) {
        check(!b.dispatch("188x57JYp0g",m,create));
        cpu::Registers current{.rdi=m.get(384)};
        check(!b.dispatch("R1Jvn8bSCW8",m,current));
    }
    cpu::Registers unknown{.rdi=987654321,.rsi=1};
    check(b.dispatch("4czppHBiriw",m,unknown)==Batch1::missing);
    check(!b.dispatch("4czppHBiriw",m,early));
    check(evidence.generations.size()==SemaphoreEvidence::generation_limit);
    check(evidence.generations.front().first_signal.result==Batch1::invalid);
    check(evidence.generations.front().count==1 && evidence.generations.front().signals==1);
    std::ostringstream out;
    evidence.report(out);
    check(out.str().find(R"("truncated":1,"unknown_operations":1,"unknown_signals":1)")!=std::string::npos);
    check(out.str().find("987654321")==std::string::npos);
    check(out.str().find(R"("first_signal":null,"last_signal":null)")!=std::string::npos);
}
void parked_semaphores() {
    Memory m;
    FallbackKernel kernel(nullptr,80);
    kernel.register_thread(81,1,600);
    kernel.register_thread(82,1,600);
    Batch1 b;
    cpu::Registers create{.rdi=384,.rsi=200,.rdx=2,.r8=3};
    check(!b.dispatch("188x57JYp0g",m,create));
    const auto handle = m.get(384);
    auto wait = [&](uint64_t fs, uint64_t timeout=0, uint64_t count=1) {
        return b.wait_sema(m,{.fs=fs,.rdi=handle,.rsi=count,.rdx=timeout},kernel);
    };
    cpu::Registers signal{.rdi=handle,.rsi=1};
    check(wait(80,400)==Batch1::expired && wait(80,4095)==Batch1::fault);
    check(Batch1::store(m,400,uint32_t{60000000}));
    check(!wait(80,400) && !wait(81) && !wait(82));
    const auto deadline = b.deadline(80);
    check(deadline && !wait(80,400) && b.deadline(80)==deadline && b.waits.size()==3);
    stops("changed_semaphore_wait",[&]{wait(80,400,2);});
    // Higher priority first, preserving FIFO within one priority.
    check(!b.dispatch("4czppHBiriw",m,signal) && b.ready(81) && !b.ready(80) && !b.ready(82));
    char path[] = "scoped-semaphore-XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    check(unlink(path)==0);
    struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
    SemaphoreEvidence evidence;
    b.evidence = &evidence;
    check(!wait(82) && evidence.transitions.total == 1);
    checkpoint::Archive{}.save(path, {}, [&](auto& ar) { ar(b); });
    check(evidence.transitions.total == 1);
    b.waits.clear();
    b.semas.clear();
    checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(b); });
    check(!evidence.transitions.total && evidence.generations.empty());
    check(b.ready(81) && wait(81)==0 && b.deadline(80) && !wait(82));
    check(evidence.transitions.rows[0].operation == "resume" && evidence.transitions.rows[0].before.ready == 1);
    check(!b.dispatch("4czppHBiriw",m,signal) && b.ready(82) && wait(82)==0 && !b.ready(80));
    check(!b.dispatch("4czppHBiriw",m,signal) && wait(80,400)==0 && m.get<uint32_t>(400)>0);
    check(!wait(80,400));
    b.waits.front().until=Batch1::Clock::now();
    check(wait(80,400)==Batch1::expired && !m.get<uint32_t>(400));
    const auto& timeout = evidence.transitions.rows[evidence.transitions.total-1];
    check(timeout.operation == "resume" && timeout.outcome == "timeout" && timeout.result == Batch1::expired);
    check(!wait(81) && !b.dispatch("R1Jvn8bSCW8",m,signal));
    check(wait(81)==Batch1::base+13 && b.waits.empty() && wait(81)==Batch1::missing);
    check(evidence.generations.size()==1);
    const auto& loaded = evidence.generations.front();
    check(loaded.direct_wakes==2 && loaded.deferred_returns==3 && loaded.consumed_units==2);
    check(loaded.failures==3 && loaded.count==-1);
    std::ostringstream out;
    evidence.report(out);
    check(out.str().find(R"("provenance":"loaded")")!=std::string::npos);
    const auto n = evidence.transitions.total;
    check(evidence.transitions.rows[n-3].after.deleted == 1 &&
          evidence.transitions.rows[n-2].result == Batch1::base+13 &&
          evidence.transitions.rows[n-1].generation == evidence.transitions.rows[0].generation);
}
struct Schedule {
    struct Worker { uint64_t bottom = 5000, top = 9500; bool detached{}; int policy{}; } worker;
    Worker* live_worker(uint64_t id) { return id == 80 ? &worker : nullptr; }
};
}
int main(int argc, char**) {
    semaphore_evidence();
    semaphore_generation_limit();
    parked_semaphores();
    Memory m;
    Batch1 b;
    Tree tree;
    GuestFiles stat(tree);
    ScopedApr apr(stat);
    ScopedThreadAttrs attrs;
    FallbackKernel kernel(nullptr,80);
    ScopedEventFlag flags;
    ScopedPosix posix;
    Schedule schedule;
    Counter counter;
    auto run = [&](std::string_view id,uint64_t a=0,uint64_t c=0,uint64_t d=0,uint64_t e=0,
                   uint64_t f=0,uint64_t g=0,uint64_t fs=80) {
        cpu::Registers r{.fs=fs,.rdi=a,.rsi=c,.rdx=d,.rcx=e,.r8=f,.r9=g};
        return b.session(id,m,r,128,counter,flags,attrs,kernel,schedule,posix,stat,"",apr,64);
    };
    check(Batch1::accepts("libkernel.prx","libkernel","yu17wG8L5FI"));
    check(!Batch1::accepts("libkernel.prx","libScePosix","yu17wG8L5FI"));
    check(!Batch1::accepts("libkernel_sys.prx","libkernel","yu17wG8L5FI"));
    check(!Batch1::accepts("libkernel.prx","libkernel","tU5e3f9gSiU"));
    check(!Batch1::accepts("libkernel.prx","libScePosix","-2IRUCO--PM"));
    check(Batch1::accepts("libkernel.prx","libkernel","-2IRUCO--PM"));
    // Physical hardware query has no arguments or guest output buffer.
    const auto before_query = m.data;
    check(run("yu17wG8L5FI")==0);
    check(run("yu17wG8L5FI",UINT64_MAX,1,2,3,4,5,UINT64_MAX)==0 && before_query==m.data);
    stops("unsupported_kernel_batch_call",[&]{ run("tU5e3f9gSiU"); });
    stops("guest_stack_check_failed",[&]{ run("Ou3iL1abvng"); });
    const auto first = run("-2IRUCO--PM");
    check(run("-2IRUCO--PM") >= first && run("1j3S3n-tTW4") == counter.frequency());
    check(Batch1::store(m,136,uint64_t{200}));
    check(run("iKJMWrAumPE")==1 && run("FJmglmTMdr4")==136);
    check(!run("ejekcaNQNq0",256) && m.get(264)<1000000 && run("ejekcaNQNq0",UINT64_MAX)==Batch1::fault);
    check(!run("T72hz6ffq08") && run("nKWi-N2HBV4")==0xffffffff80020009ull);
    check(!run("bDEVVP4bTjQ",256,951782400) && !run("BtqmpTRXHgk",256,272));
    check(m.get(272)==951782400 && m.get<uint16_t>(260)==29);
    check(run("bDEVVP4bTjQ",256,UINT64_MAX)==0x80b50003);
    m.data[260]=30;
    check(run("BtqmpTRXHgk",256,272)==0x80b5000a);
    check(!run("8lfvnRMqwEM",256,60) && !run("zO9UL3qIINQ",272) && m.get(272)>62135596800000000ull);
    check(run("8lfvnRMqwEM",4095)==0x80b50002 && run("PI7jIZj4pcE",256,65)==0x817c0016);
    m.data[320]=99;
    check(!run("PI7jIZj4pcE",256,64) && m.data[320]==99 && run("PI7jIZj4pcE",UINT64_MAX,2)==0x817c0016);
    check(!run("XbbJC3E+L5M") && b.power_ticks==1 && !run("8Lo6Zv94aho") && b.manual);
    check(!run("3RQ5aQfnstU",336) && !m.data[336] && !run("Q3utJvma4Mo"));
    check(!run("3RQ5aQfnstU",336) && m.data[336]==1 && run("3RQ5aQfnstU",0)==0x80a10003);
    check(!run("mPpPxv5CZt4",352) && m.get<float>(352)==100.f && !m.get<float>(360));
    std::memcpy(m.data.data()+200,"hello",6);
    check(!run("32KQRUK13kI",2,200,5) && b.strings[2][4]=='o');
    check(run("32KQRUK13kI",16,200,5)==0x81180000);
    check(!run("dei8oUx6DbU",200,5) && b.debug.size()==5);
    stops("invalid_coredump_text",[&]{run("dei8oUx6DbU",0,1);});
    check(!run("8zLSfEfW5AU",1000,16384,1) && run("8zLSfEfW5AU",1000,16384)==0x81180002);
    check(!run("Uxqkdta7wEg",7) && b.data_type==7);
    check(run("Dbbkj6YHWdo",200,5)==0xffffffff81180003ull && run("DoKHmUw1yiQ",1,200,5)==0x81180003);
    check(run("9bfdLIyuwCY",4096,16,10)==0x8002000d);
    stops("unsupported_guest_memory_type_change",[&]{run("9bfdLIyuwCY",4096,16,1);});

    check(run("188x57JYp0g",4095,200,1,1,2)==Batch1::fault && b.semas.empty());
    check(!run("188x57JYp0g",384,200,1,1,2));
    auto sem = m.get(384);
    check(!run("12wOHk8ywb0",sem,1) && run("12wOHk8ywb0",sem,1)==Batch1::busy);
    check(run("Zxa0VhQVTsk",sem,1,400)==Batch1::expired);
    stops("semaphore_wait",[&]{run("Zxa0VhQVTsk",sem,2);});
    check(!b.ready(80) && !run("4czppHBiriw",sem,1) && !b.ready(80));
    check(!run("4czppHBiriw",sem,1) && b.ready(80) && !run("Zxa0VhQVTsk",sem,2));
    check(run("4czppHBiriw",sem,3)==Batch1::invalid);
    stops("semaphore_wait",[&]{run("Zxa0VhQVTsk",sem,1);});
    check(!run("R1Jvn8bSCW8",sem) && run("Zxa0VhQVTsk",sem,1)==0x8002000d);
    check(run("12wOHk8ywb0",sem,1)==Batch1::missing);
    check(!run("188x57JYp0g",384,200,1,1,2));
    sem = m.get(384);
    check(!flags.dispatch(scoped_event_flag_nids[0],m,{.rdi=416,.rsi=200,.rcx=5},80));
    check(!run("9lvj5DjHZiA",m.get(416),1,0x21,424) && m.get(424)==5);
    check(run("9lvj5DjHZiA",m.get(416),1,1,424)==Batch1::busy && m.get(424)==4);
    check(!attrs.dispatch_kernel(scoped_kernel_attr_nids[0],m,{.rdi=440}));
    check(!run("x1X76arYMxU",80,440) && !run("Ru36fiTtJzA",440,448) && m.get(448)==5000);
    check(!run("El+cQ20DynU",440,8192));
    ScopedThreadAttrs::Attributes attr;
    check(!attrs.for_create(m,440,attr) && attr.guard_size==8192 && attr.stack_size==4500);
    check(!run("W0Hpm2X0uPE",80,600) && !run("1tKyG7RlMJo",80,456) && m.get<uint32_t>(456)==600);
    check(run("W0Hpm2X0uPE",80,99)==Batch1::invalid && m.get<uint32_t>(64)==22);
    check(!posix.dispatch(scoped_posix::mutex_lock,m,{.rdi=480},80));
    stops("scoped_cond_release",[&]{run("BmMjYxmew1w",488,480,0);});
    check(run("BmMjYxmew1w",488,480,0)==Batch1::expired);
    check(!posix.dispatch(scoped_posix::mutex_unlock,m,{.rdi=480},80));
    std::memcpy(m.data.data()+512,"/app0/file",11);
    check(!run("E6ao34wPw+U",512,800) && m.get(872)==123);
    check(run("E6ao34wPw+U",0,800)==UINT32_MAX && m.get<uint32_t>(64)==14);
    std::memcpy(m.data.data()+544,"/app0/",7);
    check(Batch1::store(m,560,uint64_t{518}) && Batch1::store(m,568,uint64_t{200}));
    check(run("C+Khtbbx2g8",544,560,2,600,624,648)==1 && m.get(624)==123 && !m.get(632));
    check(!m.get<uint32_t>(648) && m.get<uint32_t>(652)==0x80020002);
    if (argc > 1) {
        auto bench = [&](const char* id, uint64_t a, uint64_t c, uint64_t d=0) {
            constexpr unsigned n=200000;
            volatile uint64_t result{};
            const auto start=std::clock();
            for (unsigned i=0; i<n; ++i) result=run(id,a,c,d);
            const double ns=1e9*(std::clock()-start)/CLOCKS_PER_SEC/n;
            std::printf("%s %.2f %llu\n",id,ns,(unsigned long long)result);
        };
        bench("-2IRUCO--PM",0,0);
        bench("1j3S3n-tTW4",0,0);
        bench("yu17wG8L5FI",0,0);
        bench("12wOHk8ywb0",sem,2);
        bench("9lvj5DjHZiA",m.get(416),4,1);
        bench("1tKyG7RlMJo",80,456);
        bench("bDEVVP4bTjQ",256,951782400);
        bench("BtqmpTRXHgk",256,272);
        bench("8lfvnRMqwEM",256,0);
        bench("zO9UL3qIINQ",256,0);
        bench("ejekcaNQNq0",256,0);
        bench("PI7jIZj4pcE",256,16);
    }
}
