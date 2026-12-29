// CMP memory forms must neither write a source nor consume a denied read.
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

struct Form { std::array<uint8_t,12> bytes; unsigned length, width; };
constexpr Form forms[]{
    {{0x66,0x83,0x3f,0xff},4,2},                // CMP word [RDI], -1
    {{0x66,0x81,0x3f,0x01,0x80},5,2},           // CMP word [RDI], 0x8001
    {{0x83,0x3f,0x80},3,4},                     // CMP dword [RDI], -128
    {{0x81,0x3f,0x01,0,0,0x80},6,4},            // CMP dword [RDI], 0x80000001
    {{0x39,7},2,4}, {{0x3b,7},2,4},             // [RDI], EAX and EAX, [RDI]
    {{0x47,0x39,0x5c,0x81,0xf0},5,4},           // [R9+R8*4-16], R11D
    {{0x47,0x3b,0x5c,0x81,0xf0},5,4},           // R11D, [R9+R8*4-16]
    {{0x66,0x43,0x83,0x7c,0x81,0xf0,1},7,2},   // word [R9+R8*4-16], 1
    {{0x39,0x3f},2,4}                           // [RDI], EDI
};

auto state(const Exit& e) {
    return std::tuple{e.reason,e.trap_pc,e.fault_address,std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

struct Direct {
    FexMemory memory;
    uint8_t* text=memory.map(code,page,5);
    uint8_t* ram=memory.map(data,end-data,4);
    cold::Compiler compiler;

    // Observe the precise boundary before a checked retry can hide changes.
    void run(uint64_t offset, uint64_t src, uint64_t reg, unsigned length, uint32_t flags,
             uint8_t cancel=0) {
        std::array<uint64_t,16> regs{};
        regs[0]=regs[11]=reg;
        regs[7]=regs[9]=src;
        regs[8]=4;
        const auto before=regs;
        arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,0xad7,0,false};
        const bool bridge=compiler.run(memory,bank,0,0,cancel);
        check(bridge==(!length && !cancel) && bank.pc==code+offset+length && bank.left==!length &&
              bank.flags==(length?(flags&0x8d5)|0x202:0xad7) && regs==before,"CMP boundary");
    }

    void branches() {
        // Short JE, near JNE, backwards JE and RIP-relative CMP / JE.
        constexpr uint8_t image[][16]{
            {0x83,0x3f,1,0x74,2},
            {0x66,0x83,0x3f,0xff,0x0f,0x85,2,0,0,0},
            {0x83,0x3f,1,0x74,0xfb},
            {0x66,0x81,0x3d,0,0,0,0,0x23,0x81,0x74,2}
        };
        std::memcpy(text,image,sizeof(image));
        constexpr int32_t disp=end-2-(code+48+9);
        std::memcpy(text+51,&disp,4);
        std::memcpy(ram+(end-data-2),image[3]+7,2);
        std::memcpy(text+page-4,image[0],4); // Incomplete Jcc.
        memory.bump_text_epoch();
        uint64_t regs[16]{};
        regs[7]=data+page-1;
        uint8_t cancel{};
        auto step=[&](unsigned pc, unsigned limit, unsigned next, unsigned left,
                      uint64_t stop=0, uint64_t service=0, bool denied=false) {
            arm_native::Bank bank{regs,nullptr,nullptr,code+pc,limit,0,2,0,false};
            const auto bridge=compiler.run(memory,bank,stop,service,cancel);
            check(bridge==denied && bank.pc==code+next && bank.left==left,"CMP/Jcc boundary");
            return bank.flags;
        };
        const auto& links=compiler.links();
        auto* operand=ram+page-1;
        const uint32_t one=1;
        std::memcpy(operand,&one,4);
        check(step(0,2,7,0)==0x46,"taken short JE");
        step(16,2,28,0);
        step(48,2,61,0);
        check(links.cmp_jcc==3,"missing CMP fusion");
        check(step(0,1,3,0)==0x46 && step(0,2,3,1,code+3)==0x46 &&
              step(0,2,3,1,0,code+3)==0x46,"split CMP flags");
        step(page-4,1,page-1,0);
        memory.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
        check(step(0,2,0,2,0,0,true)==2,"denied CMP changed flags");
        memory.release_gpu_pages();
        const auto before=links.invocations;
        step(32,6,32,0);
        check(links.invocations-before==3 && links.cmp_jcc==3,"repeated memory in one leaf");
        std::memset(operand,0xff,4);
        step(32,2,37,0);
        step(0,2,5,0);
        step(16,2,26,0);
        check(links.cmp_jcc==5,"incorrect CMP fusion count");

        // Request cancellation after the entry poll but before executing
        // the newly published pair. The original between-leaf poll wins.
        struct Cancel final : cold::Trace {
            uint8_t* flag{};
            void interval(const char* stage,uint64_t,uint64_t) override {
                if (std::string_view(stage)=="publish") *flag=1;
            }
            void miss(uint64_t,const char*,uint64_t) override {}
            ~Cancel() override { cold::observer=nullptr; }
        } observer;
        observer.flag=&cancel;
        cold::observer=&observer;
        memory.bump_text_epoch();
        std::memcpy(operand,&one,4);
        check(step(0,2,3,1)==0x46 && cancel && links.cmp_jcc==5,"cancelled CMP/Jcc");
    }

    void edges() {
        constexpr uint8_t invalid[][8]{
            {0x66,0x83,7,1}, {0x48,0x83,0x3f,1}, {0xf0,0x39,7}, {0x67,0x39,7},
            {0x80,0x3f,1}, {0x48,0x3b,7}, {0x66,0x48,0x81,0x3f,1,2,3,4}
        };
        std::memcpy(text,invalid,sizeof(invalid));
        // The RIP base includes the immediate. The final word ends at a hole.
        constexpr uint8_t rip[]{0x66,0x81,0x3d,0,0,0,0,0x23,0x81};
        constexpr int32_t disp=end-2-(code+128+sizeof(rip));
        std::memcpy(text+128,rip,sizeof(rip));
        std::memcpy(text+131,&disp,4);
        std::memcpy(text+page-8,rip,8); // Missing last immediate byte.
        std::memcpy(ram+(end-data-2),rip+7,2);
        memory.bump_text_epoch();
        for (unsigned i=0;i<std::size(invalid);++i) run(i*8,data,0,0,0);
        run(page-8,data,0,0,0);
        run(128,data,0,0,0,1);
        run(128,data,0,sizeof(rip),0x46);
        memory.fence_gpu_pages(std::array{GpuWriteRange{end-1,1}});
        run(128,data,0,0,0);
        memory.release_gpu_pages();
        run(128,data,0,sizeof(rip),0x46);
        memory.protect(end-page,page,FexMemory::gpu_only);
        run(128,data,0,0,0);
    }
};

void differential(Engine& cpu) {
    Direct direct;
    check(direct.compiler.active(),"missing cold compiler");
    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(data,end-data,4);
        engine->map(end+page,page,6);
        engine->create({});
    }
    for (auto form:forms) {
        // PUSHFQ and POP RDX expose the actual guest flags including OF.
        form.bytes[form.length]=0x9c;
        form.bytes[form.length+1]=0x5a;
        form.bytes[form.length+2]=0xcc;
        for (auto* engine:{oracle.get(),&cpu}) engine->write(code,form.bytes);
        std::memcpy(direct.text,form.bytes.data(),form.bytes.size());
        direct.memory.bump_text_epoch();
        for (uint32_t value:{0u,1u,0x8000u,0xffffu,0x80000000u,0x80000001u,0xffffff80u,0xffffffffu})
        for (uint64_t src:{data,data+1,data+page-1,end-form.width})
        for (unsigned split:{0,1}) {
            const uint64_t reg=0xabcdef0000000010;
            auto word=std::bit_cast<std::array<uint8_t,4>>(value);
            auto bytes=std::span(word).first(form.width);
            auto run=[&](Engine& engine) {
                engine.write(src,bytes);
                engine.reset_thread(0,{.rip=code,.rsp=end+2*page,.rax=reg,.rdi=src,.r11=reg,.r8=4,.r9=src});
                if (split) check(engine.run(0,1,forever).reason==Reason::budget,"CMP budget");
                auto e=engine.run(0,16,forever);
                auto actual=word;
                engine.read(src,std::span(actual).first(form.width));
                check(e.reason==Reason::service && e.trap_pc==code+form.length+2 &&
                      e.state.rax==reg && e.state.r11==reg && word==actual,"CMP changed input");
                return e;
            };
            auto expected=run(*oracle);
            check(state(expected)==state(run(cpu)),"CMP flags differential");
            auto* operand=direct.ram+(src-data);
            std::memcpy(operand,bytes.data(),bytes.size());
            direct.run(0,src,reg,form.length,expected.state.rdx);
            check(!std::memcmp(operand,bytes.data(),bytes.size()),"CMP wrote memory");
        }
        for (auto src:{end-form.width+1,end}) {
            direct.run(0,src,1,0,0);
            auto fault=[&](Engine& engine) {
                engine.reset_thread(0,{.rip=code,.rax=1,.rdi=src,.r11=1,.r8=4,.r9=src});
                auto e=engine.run(0,16,forever);
                check(e.reason==Reason::fault && e.state.rip==code,"CMP fault PC");
                return state(e);
            };
            check(fault(*oracle)==fault(cpu),"CMP fault differential");
        }
    }
    direct.branches();
    direct.edges();
}

// The following JNE observes the flags of each comparison.
void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0x66,0x83,0x3f,0xff,0x75,12, // CMP word [RDI], -1, JNE fail
        0x3b,0x44,0x8f,0xfc,0x75,6,  // CMP EAX, [RDI+RCX*4-4], JNE fail
        0x83,0xe9,1,0x75,0xef,       // SUB ECX,1, JNZ loop
        0xcc,0x0f,0x0b               // INT3, fail: UD2
    };
    constexpr uint32_t value=0x8000ffff;
    std::array<uint32_t,4096> words;
    words.fill(value);
    cpu.map(code,page,5);
    cpu.map(data,sizeof(words),6);
    cpu.write(code,loop);
    cpu.write(data,std::bit_cast<std::array<uint8_t,sizeof(words)>>(words));
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rax=value,.rdi=data,.rcx=words.size()});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,6*words.size()+2,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.trap_pc==code+17 && !e.state.rcx &&
              e.state.rax==value,"timed CMP loop");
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
    if (argc==2 && std::string_view(argv[1])=="--benchmark") benchmark(*trial);
    else differential(*trial);
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_compare %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
