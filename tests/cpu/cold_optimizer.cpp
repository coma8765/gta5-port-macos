// Differential test for the optional worker. The owner never sleeps in production.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/native_threads.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

using namespace ps5::cpu;
namespace {
using namespace std::chrono_literals;
constexpr uint64_t pc=0x150000;
constexpr uint8_t count[]{0x83,0xc0,1,0x83,0xe9,1,0x75,0xf8,0xcc};
constexpr uint8_t mixed[]{0x48,0x01,0xd0,0x31,0xc2,0x83,0xe9,1,0x75,0xf6,0xcc};
constexpr uint8_t dec[]{0x49,0x89,0xc0,0xff,0xc9,0x75,0xf9,0xcc};
// SUB ECX,1 defines the flags across AH -> AX, EAX -> RDX, AL -> R8D.
constexpr uint8_t widen[]{0x83,0xe9,1,0x66,0x0f,0xbe,0xc4,0x48,0x63,0xd0,0x44,0x0f,0xb6,0xc0,
                          0x75,0xf0,0xcc};
// ADD EAX,1 / MOV AH,AL / AND AH,0xf0 / MOV DX,AX / SUB ECX,1 /
// TEST CL,0xff / MOV R8B,DL / JNZ. Only the tested low byte controls exit.
constexpr uint8_t lanes[]{0x83,0xc0,1,0x88,0xc4,0x80,0xe4,0xf0,0x66,0x89,0xc2,
                          0x83,0xe9,1,0xf6,0xc1,0xff,0x44,0x8a,0xc2,0x75,0xea,0xcc};
constexpr uint8_t overflow[]{0x01,0xd0,0x01,0xde,0x01,0xef,0x44,0x01,0xc0,0x83,0xe9,1,0x75,0xf2,0xcc};

void check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

struct State {
    std::array<uint64_t,16> regs{};
    uint64_t next{},left{};
    uint32_t flags{};
    bool operator==(const State&) const = default;
};

struct Fixture {
    FexMemory memory;
    uint8_t* text=memory.map(pc,4096,5);
    uint8_t cancel{};
    cold::Compiler hot, baseline{true,false};
    explicit Fixture(std::span<const uint8_t> image=count) {
        check(hot.active() && baseline.active(),"no JIT backing");
        std::memcpy(text,image.data(),image.size());
    }
    State run(cold::Compiler& compiler, uint64_t rounds, uint64_t budget=UINT64_MAX,
              uint64_t stop=0) {
        State s{{0xffffffffffabcdef,rounds,2,4,8,16,32,64,128}};
        arm_native::Bank bank{s.regs.data(),nullptr,nullptr,pc,budget,0,3,0,false};
        check(!compiler.run(memory,bank,stop,0,cancel),"unexpected fallback");
        s.next=bank.pc;
        s.left=bank.left;
        s.flags=bank.flags;
        return s;
    }
    void drain() {
        for (unsigned i=0;i<2000;++i) {
            const auto& h=hot.promotions();
            if (h.published+h.stale+h.declined==h.queued) return;
            run(hot,0,0);
            std::this_thread::sleep_for(100us);
        }
        check(false,"worker did not finish");
    }
};

void compare(std::span<const uint8_t> image, bool benchmark) {
    Fixture f(image);
    const auto& h=f.hot.promotions();
    constexpr unsigned rounds=8192;
    auto expected=f.run(f.baseline,rounds);
    check(expected==f.run(f.hot,rounds) && h.queued==1,"baseline mismatch");
    f.drain();
    check(h.published==1 && h.bytes && !h.stale,"promotion failed");
    const auto done=f.hot.completed_register_loops(f.memory.text_epoch());
    check(done.size()==1 && done[0].first==pc && done[0].second==image.size()-1,"bad recipe");
    for (unsigned budget=0;budget<32;++budget)
        check(f.run(f.hot,5,budget)==f.run(f.baseline,5,budget),"precise budget mismatch");
    check(f.run(f.hot,4,123,pc+3)==f.run(f.baseline,4,123,pc+3),"precise stop mismatch");
    check(expected==f.run(f.hot,rounds) && h.invocations && !f.baseline.promotions().queued,
          "hot state mismatch or control promoted");
    if (!benchmark) return;
    std::array<uint64_t,31> samples[2];
    for (unsigned i=0;i<samples[0].size();++i) {
        for (unsigned mode : {i%2,1-i%2}) {
            auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            auto result=f.run(mode?f.hot:f.baseline,rounds);
            samples[mode][i]=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
            check(result==expected,"benchmark state changed");
        }
    }
    for (unsigned mode : {0,1}) {
        auto& a=samples[mode];
        std::sort(a.begin(),a.end());
        std::printf("size=%zu optimized=%u median_ns=%llu p95_ns=%llu max_ns=%llu\n",
                    image.size()-1,mode,a[15],a[29],a[30]);
    }
    f.hot.report(0);
}

void multiply() {
    // The odd initial RAX reaches zero after 64 doublings. The final
    // product is -2^64, so the low half is zero and both CF and OF are set.
    constexpr uint8_t image[]{0x48,0x0f,0xaf,0xc2,0x75,0xfa,0xcc};
    Fixture f(image);
    f.hot.hint_register_loop(pc,6,f.memory.text_epoch());
    const auto expected=f.run(f.baseline,0);
    check(!expected.regs[0] && expected.flags==0x847 && expected.next==pc+6 &&
          expected.left==UINT64_MAX-128 && expected==f.run(f.hot,0),"IMUL backedge");
    f.drain();
    check(f.hot.promotions().published==1 && f.run(f.hot,0)==expected,"promoted IMUL flags");
    for (unsigned budget=124;budget<=128;++budget)
        check(f.run(f.hot,0,budget)==f.run(f.baseline,0,budget),"promoted IMUL budget");
}

void shift() {
    // SHL RAX,1 / SHR ECX,32 / JNZ. ECX is zero-extended even though
    // its count is masked to zero. SHL still supplies ZF, CF and OF.
    constexpr uint8_t image[]{0x48,0xd1,0xe0,0xc1,0xe9,32,0x75,0xf8,0xcc};
    Fixture f(image);
    constexpr uint64_t input=0x100000005ull;
    f.hot.hint_register_loop(pc,8,f.memory.text_epoch());
    const auto expected=f.run(f.baseline,input);
    check(!expected.regs[0] && expected.regs[1]==5 && expected.flags==0x847 &&
          expected.next==pc+8 && expected.left==UINT64_MAX-192 &&
          f.run(f.hot,input)==expected,"shift backedge");
    f.drain();
    check(f.hot.promotions().published==1 && f.run(f.hot,input)==expected &&
          f.hot.promotions().invocations,"promoted shift flags");
    for (unsigned budget=186;budget<=192;++budget)
        check(f.run(f.hot,input,budget)==f.run(f.baseline,input,budget),"promoted shift budget");
}

void hint_and_remap() {
    Fixture f;
    const auto& h=f.hot.promotions();
    arm_native::Worker a,b;
    for (unsigned i=0;i<3;++i) {
        f.memory.bump_text_epoch();
        f.hot.hint_register_loop(pc,i==0?7:8,f.memory.text_epoch()+(i==1));
        auto prepare=[&] { check(f.run(f.hot,2)==f.run(f.baseline,2),"hint changed execution"); };
        a.invoke(prepare);
        check(h.queued==(i==2) && h.hinted==h.queued,"accepted wrong size or epoch");
    }
    f.text[2]=7;
    f.memory.bump_text_epoch();
    auto replace=[&] {
        check(f.run(f.hot,5)==f.run(f.baseline,5),"remap used stale words");
        f.drain();
    };
    b.invoke(replace);
    check(h.stale==1 && !h.published && f.hot.completed_register_loops(f.memory.text_epoch()).empty(),
          "published invalidated output");
    Fixture full(overflow);
    check(full.run(full.hot,70)==full.run(full.baseline,70),"overflow mismatch");
    full.drain();
    check(full.hot.promotions().declined==1,"overcommitted volatile registers");
}

void pressure() {
    Fixture f;
    // Twelve distinct inner loops, twice, within one owner call. No publication
    // boundary until the return. Eight fit and duplicate requests coalesce.
    uint8_t* p=f.text;
    for (unsigned i=0;i<12;++i) {
        constexpr uint8_t reset[]{0xb9,99,0,0,0};
        p=std::copy_n(reset,sizeof(reset),p);
        p=std::copy_n(count,sizeof(count)-1,p);
    }
    constexpr uint8_t repeat[]{0x83,0xea,1,0x0f,0x85,0,0,0,0,0xcc};
    std::copy_n(repeat,sizeof(repeat),p);
    int32_t disp=f.text-p-9;
    std::memcpy(p+5,&disp,4);
    const auto& h=f.hot.promotions();
    auto ref=f.run(f.baseline,0);
    check(f.run(f.hot,0)==ref && h.queued==8 && h.deferred==8 && h.coalesced==8,
          "bounded queue or duplicate request accounting");
    f.drain();
    check(h.published==8 && f.run(f.hot,0)==ref,"partial publication changed execution");
    // Deliberately close the session while the deferred work is still pending.
}

void cancel() {
    Fixture f;
    f.run(f.hot,80);
    f.drain();
    std::jthread signal([&] {
        std::this_thread::sleep_for(3ms);
        std::atomic_ref(f.cancel).store(1);
    });
    auto state=f.run(f.hot,UINT32_MAX);
    auto retired=UINT32_MAX-state.regs[1];
    check(retired && retired<UINT32_MAX && state.next==pc && state.left==UINT64_MAX-3*retired &&
          state.regs[0]==uint32_t(0xffabcdef+retired),"imprecise cancellation");
}
}

int main(int argc,char** argv) try {
    const bool bench=argc==2 && std::string_view(argv[1])=="--benchmark";
    for (auto image : {std::span<const uint8_t>(count),std::span<const uint8_t>(mixed),
                       std::span<const uint8_t>(dec)}) compare(image,bench);
    compare(widen,false);
    compare(lanes,false);
    // AND RAX,imm32 / NEG ECX twice. The final NEG defines ZF and the
    // immediate must sign-extend without clobbering the resident count.
    constexpr uint8_t neg[]{0x83,0xe9,1,0x48,0x25,0,0xff,0,0x80,0xf7,0xd9,0xf7,0xd9,0x75,0xf1,0xcc};
    compare(neg,false);
    hint_and_remap();
    multiply();
    shift();
    cancel();
    for (unsigned i=0;i<8;++i) {
        std::jthread other(pressure);
        pressure();
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_optimizer %s\n",e.what());
    return 1;
}
