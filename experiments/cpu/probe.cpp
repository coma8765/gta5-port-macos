#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>

#include "tick.inc"

using namespace std::chrono;
using Clock = steady_clock;
using Word = uint32_t;

namespace {
enum Op { Tick, Tls, Fault, Spin, Produce, Consume, Services };
struct alignas(4096) State {
    Word alignment, scalar, input[4], result[4], tls, payload, ready, seen, count;
    alignas(4096) std::array<unsigned char, 524288> source, destination;
};
static_assert(offsetof(State, tls) == 40 && offsetof(State, count) == 56 && offsetof(State, source) == 4096);
constexpr uintptr_t data = 0x7000000000;
constexpr uintptr_t code = 0x6000000000;

void require(bool ok, const char* reason) {
    if (!ok) {
        fprintf(stderr, "%s\n", reason);
        exit(1);
    }
}

thread_local unsigned calls;
Word service(Word n) {
    require(n == calls, "service_order");
    return ++calls;
}
} // namespace

#ifdef __x86_64__
extern "C" Word tick(State*, Op, Word (*)(Word));
extern "C" unsigned char tick_end[];
class Engine {
    State* state;
    decltype(&tick) entry;
public:
    explicit Engine(State* s, bool linked, size_t = 1) : state(s), entry(tick) {
        require(uintptr_t(tick_end) - uintptr_t(tick) == tick_bin_len &&
                !memcmp(reinterpret_cast<void*>(tick), tick_bin, tick_bin_len), "linked_bytes");
        if (linked) return;
        // Hints only. Never replace a live host mapping.
        static auto mapped = [] {
            void* p = mmap(reinterpret_cast<void*>(code), 4096, PROT_READ|PROT_WRITE|PROT_EXEC,
                           MAP_PRIVATE|MAP_ANON|MAP_JIT, -1, 0);
            require(p != MAP_FAILED, "map_jit");
            memcpy(p, tick_bin, tick_bin_len);
            require(!mprotect(p, 4096, PROT_READ|PROT_EXEC), "protect_text");
            return reinterpret_cast<decltype(entry)>(p);
        }();
        entry = mapped;
    }
    void ranges() {
        printf(",\"requested_text_match\":%s,\"requested_data_match\":%s",
               uintptr_t(entry) == code ? "true" : "false",
               uintptr_t(state) == data ? "true" : "false");
    }
    Word run(Op op, unsigned record = 0) {
        calls = 0;
        return entry(state + record, op, service);
    }
};
#else
#include <unicorn/unicorn.h>

void check(uc_err err) { require(err == UC_ERR_OK, uc_strerror(err)); }

class Engine {
    uc_engine* uc{};
    static constexpr uint64_t stack = 0x7100000000;
    static constexpr uint64_t callback = code + 2048;
    static constexpr uint64_t stop = code + 3072;

    static void on_call(uc_engine* cpu, uint64_t pc, uint32_t, void*) {
        uint64_t arg = 0;
        require(pc == callback, "callback_pc");
        check(uc_reg_read(cpu, UC_X86_REG_RDI, &arg));
        uint64_t result = service(arg);
        check(uc_reg_write(cpu, UC_X86_REG_RAX, &result));
    }
public:
    explicit Engine(State* state, bool, size_t records = 1) {
        check(uc_open(UC_ARCH_X86, UC_MODE_64, &uc));
        check(uc_mem_map_ptr(uc, data, records * sizeof(State), UC_PROT_READ|UC_PROT_WRITE, state));
        check(uc_mem_map(uc, code, 4096, UC_PROT_READ|UC_PROT_EXEC));
        check(uc_mem_map(uc, stack, 16384, UC_PROT_READ|UC_PROT_WRITE));
        check(uc_mem_write(uc, code, tick_bin, tick_bin_len));
        unsigned char ret = 0xc3;
        check(uc_mem_write(uc, callback, &ret, 1));
        uc_hook hook;
        check(uc_hook_add(uc, &hook, UC_HOOK_CODE, reinterpret_cast<void*>(on_call),
                          nullptr, callback, callback));
    }
    ~Engine() { uc_close(uc); }

    Word run(Op op, unsigned record = 0) {
        calls = 0;
        uint64_t rsp = stack + 16384 - 8, arg = op, handler = op == Tls ? 0 : callback;
        check(uc_mem_write(uc, rsp, &stop, sizeof(stop)));
        check(uc_reg_write(uc, UC_X86_REG_RSP, &rsp));
        check(uc_reg_write(uc, UC_X86_REG_RDI, &data));
        check(uc_reg_write(uc, UC_X86_REG_RSI, &arg));
        check(uc_reg_write(uc, UC_X86_REG_RDX, &handler));
        const uint64_t fs = data + record * sizeof(State);
        check(uc_reg_write(uc, UC_X86_REG_FS_BASE, &fs));
        auto err = uc_emu_start(uc, code, stop, op == Spin ? 2000 : 1000000, 0);
        if (op == Fault) {
            require(err == UC_ERR_READ_UNMAPPED, "fault_kind");
            return 0;
        }
        check(err);
        size_t timeout = 0;
        check(uc_query(uc, UC_QUERY_TIMEOUT, &timeout));
        require(timeout == (op == Spin), "deadline");
        uint64_t result, pc;
        check(uc_reg_read(uc, UC_X86_REG_RAX, &result));
        check(uc_reg_read(uc, UC_X86_REG_RIP, &pc));
        require(op == Spin || pc == stop, "return_pc");
        return result;
    }
};
#endif

void threads(bool tls, State* state, bool linked, bool same_base) {
    // Both engines see both records through the same underlying memory.
    std::unique_ptr<State[]> records;
    if (tls) {
        records = std::make_unique<State[]>(2);
        records[0].tls = 101;
        records[1].tls = 102;
        state = records.get();
    }
    std::array<bool, 2> correct{true, true};
    std::atomic<int> ready{0};
    auto body = [&](unsigned id) {
        Engine e(state, linked, tls ? 2 : 1);
        ++ready;
        while (ready.load() != 2) std::this_thread::yield();
        if (tls) {
            for (unsigned slot : {id, 1u - id, id})
                correct[id] &= e.run(Tls, same_base ? 0 : slot) == 101 + slot;
        } else {
            e.run(id ? Consume : Produce);
        }
    };
    std::thread a(body, 0), b(body, 1);
    a.join();
    b.join();
    if (tls) {
        require(correct[0] && correct[1], "fs_base");
    } else {
        require(state->seen == 12345, "message_order");
        require(state->count == 200000, "lock_increment");
    }
}

void benchmark(Engine& engine, State& s, bool full) {
    Word seed = 0x51a7;
    for (unsigned i = 0; i < 100000; ++i) {
        seed = seed * 1664525u + 1013904223u;
        if (seed & 0x8000) seed += 17;
    }
    for (unsigned i = 0; i < 4; ++i) s.input[i] = i+1;
    for (unsigned i = 0; i < s.source.size(); ++i) s.source[i] = i*31+17;
    auto sample = [&](Op op) {
        auto start = Clock::now();
        auto result = engine.run(op);
        double us = duration<double, std::micro>(Clock::now() - start).count();
        require(result == 64 && calls == 64, "service_result");
        if (op == Tick) {
            require(s.alignment == 8 && s.scalar == seed, "stack_or_scalar");
            for (unsigned i = 0; i < 4; ++i)
                require(s.result[i] == 16384*(i+1), "paddd");
            require(s.source == s.destination, "memory");
            ++s.source[0];
        }
        return us;
    };
    sample(Services);
    if (!full) {
        sample(Tick);
        return;
    }
    double total = 0;
    for (int i = 0; i < 100; ++i) total += sample(Services);
    printf("{\"service_batch_us\":%.3f,\"batches\":[", total/100);
    for (int i = 0; i < 100; ++i) sample(Tick);
    for (int batch = 0; batch < 3; ++batch) {
        std::array<double, 1000> times;
        for (double& time : times) time = sample(Tick);
        std::sort(times.begin(), times.end());
        printf("%s{\"p50_ms\":%.6f,\"p95_ms\":%.6f}", batch ? "," : "",
               times[499]/1000, times[949]/1000);
    }
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    printf("],\"peak_bytes\":%ld,\"pagesize\":%d,\"compiler\":\"%s\"", usage.ru_maxrss,
           getpagesize(), __clang_version__);
#ifdef __x86_64__
    engine.ranges();
#else
    printf(",\"unicorn\":\"%d.%d.%d\"", UC_VERSION_MAJOR, UC_VERSION_MINOR, UC_VERSION_PATCH);
#endif
    puts("}");
}

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) return 2;
    std::string_view mode(argv[1]);
    bool linked = argc == 3 && std::string_view(argv[2]) == "linked";
#ifdef __x86_64__
    int translated = 0;
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, nullptr, 0) || translated != 1)
        return 77;
#else
    uint64_t line = 0;
    size_t size = sizeof(line);
    if (linked || sysctlbyname("hw.cachelinesize", &line, &size, nullptr, 0)) return 77;
#endif
    void* p = mmap(reinterpret_cast<void*>(data), sizeof(State), PROT_READ|PROT_WRITE,
                   MAP_PRIVATE|MAP_ANON, -1, 0);
    require(p != MAP_FAILED, "state_allocation");
    auto state = new (p) State{};
    if (mode == "threads" || mode == "tls" || mode == "tls_same_base") {
        threads(mode != "threads", state, linked, mode == "tls_same_base");
        return 0;
    }
    Engine engine(state, linked);
    if (mode == "smoke" || mode == "bench") benchmark(engine, *state, mode == "bench");
    else if (mode == "fault") engine.run(Fault);
    else if (mode == "spin") {
        puts("ready");
        fflush(stdout);
        engine.run(Spin);
    } else if (mode == "echo") {
        while (getchar() != EOF) { putchar('!'); fflush(stdout); }
    } else return 2;
}
