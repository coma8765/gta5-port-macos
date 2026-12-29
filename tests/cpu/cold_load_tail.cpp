// A scalar read may share its native leaf with a pure register suffix.
#include "cpu/cold_compiler.hpp"
#include "cpu/cold_trace.hpp"
#include "cpu/fex_memory.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x180000, data=0x200000, page=4096, end=data+4*page;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void boundary() {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* ram=mem.map(data,2*page,4);
    constexpr uint8_t image[][32]{
        // The load overwrites its own base. The second read must fail at +7.
        {0x8b,0x3f,0x83,0xc7,1,0x89,0xf8,0x8b,7,0xcc},
        // MOV EDX,[RDI], ADD EAX,EDX, SUB ECX,1, JNZ loop.
        {0x8b,0x17,0x01,0xd0,0x83,0xe9,1,0x75,0xf7,0xcc},
        // RIP-relative load, DEC preserving incoming CF.
        {0x8b,5,0,0,0,0,0xff,0xc8,0xcc},
        // Long suffix ending in a backwards branch into the registers.
        {0x8b,7,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0xff,0xc9,0x75,0xee,0xcc},
        // JO skips XOR EDI,EDI after the load overwrites its own base.
        {0x8b,0x3f,0x83,0xc7,1,0x70,2,0x31,0xff,0xcc},
        // Near JNE reads the original ZF across both MOVs.
        {0x8b,7,0x89,0xc1,0x0f,0x85,2,0,0,0,0x31,0xc0,0xcc},
        // MOVSX, DEC (preserve CF), near JMP.
        {0x48,0x0f,0xbf,7,0x48,0xff,0xc8,0xe9,2,0,0,0,0x31,0xc0,0xcc},
        {0x8b,7,0x74,2,0x31,0xc0,0xcc}, // No register suffix.
        {0x8b,7,0x85,0xc0,0x75,0xfe}, // JNZ points inside the suffix.
        {0x8b,0x15,0,0,0,0,0x85,0xd2,0x74,2,0x31,0xd2,0xcc}
    };
    std::memcpy(text,image,sizeof(image));
    constexpr int32_t disp=data+page-1-(code+64+6);
    std::memcpy(text+66,&disp,4);
    constexpr int32_t branch_disp=data+page-1-(code+288+6);
    std::memcpy(text+290,&branch_disp,4);
    constexpr uint8_t truncated[]{0x8b,7,0x85,0xc0,0x0f,0x85};
    std::memcpy(text+page-sizeof(truncated),truncated,sizeof(truncated));
    constexpr uint32_t value=0x7fffffff;
    std::memcpy(ram+page-1,&value,4);
    cold::Compiler linked(true,false), plain(false,false);
    check(linked.active() && plain.active(),"missing cold JIT");
    const auto& row=linked.links();
    uint8_t cancel{};
    struct State {
        std::array<uint64_t,16> regs{};
        uint64_t pc{}, left{};
        uint32_t flags{};
        bool checked{};
        bool operator==(const State&) const = default;
    };
    auto run=[&](cold::Compiler& c,unsigned offset,unsigned budget,uint64_t stop=0,uint64_t service=0) {
        State s;
        s.regs[7]=data+page-1;
        s.regs[1]=3;
        arm_native::Bank b{s.regs.data(),nullptr,nullptr,code+offset,budget,0,0xad7,0,false};
        s.checked=c.run(mem,b,stop,service,cancel);
        s.pc=b.pc;
        s.left=b.left;
        s.flags=b.flags;
        return s;
    };
    for (unsigned n:{1,2}) {
        const auto cut=code+(n==1?2:5);
        check(run(linked,0,n)==run(plain,0,n) &&
              run(linked,0,4,cut)==run(plain,0,4,cut) &&
              run(linked,0,4,0,cut)==run(plain,0,4,0,cut),"budget, stop or service cut");
    }
    check(!row.load_tails,"cut retired a suffix");
    const auto before=row.invocations;
    auto s=run(linked,0,4);
    check(s==run(plain,0,4) && s.checked && s.pc==code+7 && s.left==1 &&
          s.regs[7]==0x80000000 && s.regs[0]==s.regs[7] &&
          row.invocations==before+1 && row.load_tails==1 && row.tail_instructions==2,
          "aliased base or second proof");
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    auto denied=run(linked,0,4);
    check(denied==run(plain,0,4) && denied.checked && denied.pc==code && denied.left==4 &&
          denied.flags==0xad7 && denied.regs[7]==data+page-1 && !denied.regs[0] &&
          row.invocations==before+1,"denied second page retired work");
    mem.release_gpu_pages();
    auto rip=run(linked,64,2);
    check(rip==run(plain,64,2) && rip.regs[0]==value-1 && (rip.flags&1) &&
          row.load_tails==2,"RIP base or preserved carry");
    check(run(linked,32,12)==run(plain,32,12) && run(linked,96,49)==run(plain,96,49) &&
          row.load_tails==2 && !plain.links().load_tails,"fused a loop or the reference");

    for (unsigned n:{1,2}) {
        const auto cut=code+128+(n==1?2:5);
        check(run(linked,128,n)==run(plain,128,n) &&
              run(linked,128,4,cut)==run(plain,128,4,cut) &&
              run(linked,128,4,0,cut)==run(plain,128,4,0,cut),"forward branch cut");
    }
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    auto blocked=run(linked,128,4);
    check(blocked==run(plain,128,4) && blocked.checked && blocked.pc==code+128 &&
          blocked.left==4 && blocked.flags==0xad7 && blocked.regs[7]==data+page-1,
          "fenced load committed a forward branch");
    mem.release_gpu_pages();
    check(run(linked,224,2)==run(plain,224,2) && run(linked,256,3)==run(plain,256,3) &&
          row.load_tails==2 && !row.load_jcc && !row.load_jmp,"fused a bare, split or interior branch");
    const auto calls=row.invocations, suffix=row.tail_instructions;
    const auto taken=run(linked,128,4);
    check(taken==run(plain,128,4) && taken.pc==code+137 && taken.left==1 &&
          taken.regs[7]==0x80000000 && (taken.flags&0x800),"short JO over fallthrough");
    auto fallthrough=run(linked,160,3);
    check(fallthrough==run(plain,160,3) && fallthrough.pc==code+170 &&
          fallthrough.flags==0xad7 && fallthrough.regs[1]==value,"near JNE incoming flags");
    auto jump=run(linked,192,3);
    check(jump==run(plain,192,3) && jump.pc==code+206 && jump.regs[0]==UINT64_MAX-1 &&
          (jump.flags&1),"near JMP after DEC");
    auto relative=run(linked,288,3);
    check(relative==run(plain,288,3) && relative.regs[2]==value && relative.pc==code+298,
          "RIP base included suffix");
    check(row.load_jcc==3 && row.load_jmp==1 && row.invocations==calls+4 &&
          row.tail_instructions==suffix+8 && !plain.links().load_tails,"forward call count");
    const auto short_fetch=run(linked,page-sizeof(truncated),3);
    check(short_fetch==run(plain,page-sizeof(truncated),3) && short_fetch.checked &&
          short_fetch.pc==code+page-2 && short_fetch.left==1 && row.load_jcc==3,
          "incomplete branch consumed a displacement");
    const auto all_tails=row.load_tails;

    // Set cancellation after the entry check, before an uncached leaf runs.
    struct Cancel final : cold::Trace {
        uint8_t* flag{};
        void interval(const char* name,uint64_t,uint64_t) override {
            if (std::string_view(name)=="publish") *flag=1;
        }
        void miss(uint64_t,const char*,uint64_t) override {}
        ~Cancel() override { cold::observer=nullptr; }
    } observer;
    observer.flag=&cancel;
    cold::observer=&observer;
    mem.bump_text_epoch();
    const auto partial=run(linked,0,4);
    check(cancel && !partial.checked && partial.pc==code+2 && partial.left==3 &&
          partial.flags==0xad7 && partial.regs[7]==value && !partial.regs[0] &&
          row.load_tails==all_tails,"cancelled load ran a suffix");
    cancel=0;
    auto branch=run(linked,128,4);
    check(cancel && !branch.checked && branch.pc==code+130 && branch.left==3 &&
          branch.flags==0xad7 && branch.regs[7]==value && row.load_jcc==3,"cancelled JO");
    cold::observer=nullptr;
    cancel=0;
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    arm_native::Bank resumed{branch.regs.data(),nullptr,nullptr,branch.pc,branch.left,0,branch.flags,0,false};
    check(!linked.run(mem,resumed,0,0,cancel) && resumed.pc==taken.pc && resumed.left==taken.left &&
          resumed.flags==taken.flags && branch.regs==taken.regs,"branch resume repeated a load");
    mem.release_gpu_pages();
}

void differential(Engine& cpu) {
    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(data,end-data,4);
        engine->map(end+page,page,6);
        engine->create({});
    }
    struct Form { std::array<uint8_t,20> bytes; unsigned length,width; };
    constexpr Form forms[]{
        {{0x8b,0x3f,0x83,0xc7,1,0x89,0xf8},7,4},  // EDI aliases base
        {{0x8b,0x0c,0x8f,0x01,0xc8,0x89,0xc1},7,4}, // ECX aliases SIB index
        {{0x66,0x8b,7,0x48,0x83,0xc0,1},7,2},     // AX
        {{0x8a,0x27,0x48,0x83,0xe8,1},6,1},       // AH
        {{0x48,0x8b,7,0x48,0x83,0xe8,1},7,8},     // RAX
        {{0x48,0x63,7,0x48,0x83,0xe8,1},7,4},     // MOVSXD
        {{0x48,0x0f,0xbf,7,0x48,0xff,0xc8},7,2},  // MOVSX, DEC
        {{0x0f,0xb6,7,0x83,0xc0,1},6,1},          // MOVZX
        {{0x66,0x0f,0xbe,7,0x48,0x83,0xe8,1},8,1}, // MOVSX to AX
        {{0x48,0x0f,0xbf,7,0x48,0xff,0xc8,0x0f,0x85,2,0,0,0,0x89,0xc1},15,2},
        {{0x8a,0x27,0x89,0xc1,0xeb,2,0x31,0xc0},8,1},
        {{0x8b,0x0c,0x8f,0x01,0xc8,0xe9,2,0,0,0,0x31,0xc0},12,4}
    };
    auto compare=[&](Form form) {
        form.bytes[form.length]=0x9c; // PUSHFQ, POP RDX, INT3
        form.bytes[form.length+1]=0x5a;
        form.bytes[form.length+2]=0xcc;
        for (auto* engine:{oracle.get(),&cpu}) engine->write(code,form.bytes);
        for (auto src:{data,data+1,data+page-1,end-form.width,end})
        for (auto value:{0ull,0x7fffffffULL,0x8000000080008080ULL,~0ull}) {
            const auto bytes=std::bit_cast<std::array<uint8_t,8>>(value);
            auto run=[&](Engine& engine) {
                if (src!=end) engine.write(src,std::span(bytes).first(form.width));
                engine.reset_thread(0,{.rip=code,.rsp=end+2*page,.rax=0xfeedbeef00000010,.rdi=src});
                auto e=engine.run(0,16,forever);
                if (src==end) check(e.reason==Reason::fault && e.state.rip==code,"load fault PC");
                else check(e.reason==Reason::service && e.trap_pc==code+form.length+2,"load tail trap");
                return std::tuple{e.reason,e.trap_pc,e.fault_address,
                                  std::bit_cast<std::array<uint64_t,12>>(e.state)};
            };
            check(run(*oracle)==run(cpu),"load tail result or flags differential");
        }
    };
    for (auto form:forms) compare(form);
    for (uint8_t op=0x70;op<=0x7f;++op)
        compare({{0x8b,0x3f,0x83,0xc7,1,op,2,0x89,0xf8},9,4});
}

// Two indexed loads with arithmetic consumers, then an independent store.
void benchmark(Engine& cpu, bool branches) {
    constexpr uint8_t loop[]{
        0x8b,0x54,0x8f,0xfc,      // MOV EDX,[RDI+RCX*4-4]
        0x01,0xd0,                // ADD EAX,EDX
        0x0f,0xb6,0x54,0x0f,0xff, // MOVZX EDX,byte [RDI+RCX-1]
        0x31,0xd0,                // XOR EAX,EDX
        0x89,6,                   // MOV [RSI],EAX
        0x83,0xe9,1,0x75,0xec,0xcc // SUB ECX,1, JNZ loop, INT3
    };
    constexpr uint8_t forward[]{
        0x8b,0x54,0x8f,0xfc,       // MOV EDX,[RDI+RCX*4-4]
        0x85,0xd2,0x78,2,          // TEST EDX,EDX, JS skip
        0x01,0xd0,                 // ADD EAX,EDX
        0x0f,0xb6,0x54,0x0f,0xff,  // skip: MOVZX EDX,byte [RDI+RCX-1]
        0x31,0xd0,0xeb,2,0x0f,0x0b,// XOR EAX,EDX, JMP over UD2
        0x89,6,                    // MOV [RSI],EAX
        0x83,0xe9,1,0x75,0xe4,0xcc // SUB ECX,1, JNZ loop, INT3
    };
    std::span<const uint8_t> image=branches ? std::span<const uint8_t>(forward)
                                            : std::span<const uint8_t>(loop);
    std::array<uint32_t,4096> words{};
    for (unsigned i=0;i<words.size();++i) words[i]=(17+11*i) | (branches && i%2 ? 0x80000000u : 0u);
    auto bytes=std::bit_cast<std::array<uint8_t,sizeof(words)>>(words);
    uint32_t expected{};
    for (unsigned i=words.size();i;--i) {
        if (!(words[i-1]>>31)) expected+=words[i-1];
        expected^=bytes[i-1];
    }
    cpu.map(code,page,5);
    cpu.map(data,sizeof(words)+page,6);
    cpu.write(code,image);
    cpu.write(data,bytes);
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rdi=data,.rsi=end,.rcx=words.size()});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,(branches?10:7)*words.size()+2,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        std::array<uint8_t,4> result;
        cpu.read(end,result);
        check(e.reason==Reason::service && e.trap_pc==code+image.size()-1 && !e.state.rcx &&
              e.state.rax==expected && std::bit_cast<uint32_t>(result)==expected,"timed load loop");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("iterations=4096 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                samples[15],samples[29]);
}
}

int main(int argc,char** argv) try {
    auto trial=fexcore();
    check(arm_native_active(*trial),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--benchmark") benchmark(*trial,false);
    else if (argc==2 && std::string_view(argv[1])=="--benchmark-forward") benchmark(*trial,true);
    else {
        boundary();
        differential(*trial);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_load_tail %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
