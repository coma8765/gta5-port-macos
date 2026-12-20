#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unicorn/unicorn.h>

#define OK(expr) do { uc_err e = (expr); if (e) { \
    fprintf(stderr, "%s: %s\n", #expr, uc_strerror(e)); abort(); \
} } while (0)

#ifdef PROBE_COUNTS
extern __thread unsigned long probe_calls;
#define BEGIN_SAMPLE unsigned long initial = probe_calls
#define REPORT_SAMPLE(label) printf("%s protection calls %lu\n", label, probe_calls - initial)
#else
#define BEGIN_SAMPLE ((void)0)
#define REPORT_SAMPLE(label) ((void)0)
#endif

enum { start = 0x10000, end = start + 8 };
typedef struct { unsigned calls; int disturb, stop, redirect; } State;

static unsigned mode(void) {
    uint64_t value;
    __asm__ volatile("isb sy\nmrs %0, S3_6_c15_c1_5" : "=r"(value) :: "memory");
    return (value >> 20) & 3;
}

static void hook(uc_engine *uc, uint64_t pc, uint32_t size, void *opaque) {
    State *s = opaque;
    assert(pc == start && size == 2);
    ++s->calls;
    if (s->redirect) {
        uint64_t rip = end;
        OK(uc_reg_write(uc, UC_X86_REG_RIP, &rip));
    } else if (s->stop) {
        OK(uc_emu_stop(uc));
    }
}

static int cpuid(uc_engine *uc, void *opaque) {
    State *s = opaque;
    ++s->calls;
    if (s->disturb) {
        assert(mode() == 1);
        uint64_t rcx;
        OK(uc_reg_read(uc, UC_X86_REG_RCX, &rcx));
        assert(rcx);
        pthread_jit_write_protect_np(0);
        assert(mode() == 3);
    }
    return 1;
}

static uint64_t run(uc_engine *uc, State *s, unsigned n, unsigned step) {
    uint64_t count = n, target = start, value = 0;
    s->calls = 0;
    OK(uc_reg_write(uc, UC_X86_REG_RCX, &count));
    OK(uc_reg_write(uc, UC_X86_REG_RDX, &target));
    OK(uc_reg_write(uc, UC_X86_REG_RAX, &value));
    unsigned before = mode();
    uint64_t t = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    OK(uc_emu_start(uc, start, end, 0, 0));
    t = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - t;
    assert(mode() == before);
    OK(uc_reg_read(uc, UC_X86_REG_RAX, &value));
    assert(value == n * step);
    OK(uc_reg_read(uc, UC_X86_REG_RCX, &count));
    assert(count == 0);
    return t;
}

static void *exercise(void *bench) {
    uc_engine *uc;
    uc_hook h;
    State s = {0};
    // inc eax, dec ecx, jz end, jmp rdx
    uint8_t code[] = {0xff,0xc0,0xff,0xc9,0x74,2,0xff,0xe2};
    OK(uc_open(UC_ARCH_X86, UC_MODE_64, &uc));
    OK(uc_mem_map(uc, start, 4096, UC_PROT_ALL));
    OK(uc_mem_write(uc, start, code, sizeof(code)));
    uint64_t stack = start + 8192;
    OK(uc_mem_map(uc, start + 4096, 4096, UC_PROT_READ | UC_PROT_WRITE));
    OK(uc_reg_write(uc, UC_X86_REG_RSP, &stack));
    if (bench) {
        // pushfq, popfq (forces dispatcher exit), dec ecx, jz end, jmp rdx
        uint8_t flags[] = {0x9c,0x9d,0xff,0xc9,0x74,2,0xff,0xe2};
        OK(uc_mem_write(uc, start, flags, sizeof(flags)));
        run(uc, &s, 1000, 0);
        BEGIN_SAMPLE;
        for (int i = 0; i < 7; ++i)
            printf("flags %.3f\n", run(uc, &s, 500000, 0) / 500000.);
        REPORT_SAMPLE("flags");
        OK(uc_mem_write(uc, start, code, sizeof(code)));
        OK(uc_ctl_remove_cache(uc, start, end));
    }
    for (int hooked = 0; hooked <= 1; ++hooked) {
        if (hooked) {
            OK(uc_hook_add(uc, &h, UC_HOOK_CODE, hook, &s, start, start));
            OK(uc_ctl_remove_cache(uc, start, end));
        }
        run(uc, &s, 1000, 1);
        assert(s.calls == hooked * 1000);
        if (bench) {
            for (int i = 0; i < 7; ++i) {
                uint64_t t = run(uc, &s, 500000, 1);
                assert(s.calls == hooked * 500000);
                printf("%s %.3f\n", hooked ? "hook" : "chain", t / 500000.);
            }
        }
    }
    s.stop = 1;
    BEGIN_SAMPLE;
    for (int i = 0; i < (bench ? 7 : 1); ++i) {
        unsigned repeats = bench ? 50000 : 10;
        s.calls = 0;
        uint64_t t = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned j = 0; j < repeats; ++j) {
            OK(uc_emu_start(uc, start, end, 0, 0));
        }
        t = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - t;
        assert(mode() == 1 && s.calls == repeats);
        if (bench) printf("stop %.3f\n", (double)t / repeats);
    }
    if (bench) REPORT_SAMPLE("stop");
    // Writing RIP takes the skip_sync_pc_on_exit path and resumes at end.
    s.stop = 0;
    s.redirect = 1;
    s.calls = 0;
    for (int i = 0; i < 100; ++i) {
        OK(uc_emu_start(uc, start, end, 0, 0));
        uint64_t rip;
        OK(uc_reg_read(uc, UC_X86_REG_RIP, &rip));
        assert(rip == end && mode() == 1);
    }
    assert(s.calls == 100);
    OK(uc_hook_del(uc, h));
    OK(uc_hook_add(uc, &h, UC_HOOK_INSN, cpuid, &s, 1, 0, UC_X86_INS_CPUID));
    code[0] = 0x0f;
    code[1] = 0xa2;
    OK(uc_mem_write(uc, start, code, sizeof(code)));
    OK(uc_ctl_remove_cache(uc, start, end));
    if (bench) {
        for (int i = 0; i < 7; ++i) {
            uint64_t t = run(uc, &s, 500000, 0);
            assert(s.calls == 500000);
            printf("guard %.3f\n", t / 500000.);
        }
    }
    s.disturb = 1;
    pthread_jit_write_protect_np(0);
    run(uc, &s, 100, 0);
    assert(s.calls == 100 && mode() == 3);
    pthread_jit_write_protect_np(1);
    // Replace cpuid with dec eax and force retranslation.
    code[0] = 0xff;
    code[1] = 0xc8;
    OK(uc_mem_write(uc, start, code, sizeof(code)));
    OK(uc_ctl_remove_cache(uc, start, end));
    run(uc, &s, 100, UINT32_MAX);
    assert(s.calls == 0);
    assert(uc_emu_start(uc, start + 8192, end, 0, 0) == UC_ERR_FETCH_UNMAPPED);
    assert(mode() == 1);
    run(uc, &s, 10, UINT32_MAX);
    OK(uc_close(uc));
    return NULL;
}

int main(void) {
    assert(pthread_jit_write_protect_supported_np() && mode() == 1);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, exercise, NULL));
    exercise(NULL);
    assert(!pthread_join(worker, NULL));
    exercise(&worker);
    puts("PASS");
}
