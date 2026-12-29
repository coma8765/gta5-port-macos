// A disk hit changes sampling but never supplies a native body.
#include "ps5/cpu.hpp"
#include "cpu/cold_compiler.hpp"
#include "cpu/cold_recipe_session.hpp"
#include "cpu/fex_memory.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unistd.h>

using namespace ps5::cpu;
using namespace ps5::cpu::cold::cache;
namespace fs = std::filesystem;
namespace {
constexpr uint64_t base = 0x180000, pc = base + 128;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Root {
    fs::path path;
    Root() {
        auto dir = (fs::temp_directory_path() / "ps5-promotions-XXXXXX").string();
        check(mkdtemp(dir.data()), "temporary directory");
        path = dir;
        setenv("PS5_ARM_CACHE_ROOT", path.c_str(), 1);
        setenv("PS5_EXPERIMENT_ARM_COLD", "1", 1);
        setenv("PS5_ARM_COLD_CASE", "warm", 1);
    }
    ~Root() { fs::remove_all(path); }
};

void run(uint8_t increment, Status expected, bool remap = false) {
    FexMemory memory;
    auto* text = memory.map(base, 4096, 5) + (pc - base);
    const uint8_t image[]{0x83,0xc0,increment,0x83,0xe9,1,0x75,0xf8,0xcc};
    std::memcpy(text, image, sizeof(image));
    auto compiler = std::make_unique<cold::Compiler>();
    check(compiler->active(), "JIT unavailable");
    Session session;
    session.prepare(*compiler, memory, pc);
    check(session.input.status == expected, "wrong lookup");
    const bool reuse = expected == Status::hit && !remap;
    if (remap) {
        text[2] = ++increment;
        memory.bump_text_epoch();
    }
    auto execute = [&](uint64_t rounds) {
        uint64_t regs[16]{0,rounds};
        uint8_t cancel{};
        arm_native::Bank bank{regs,nullptr,nullptr,pc,rounds*3,0,2,0,false};
        check(!compiler->run(memory, bank, 0, 0, cancel), "unexpected checked handoff");
        if (rounds)
            check(bank.pc == pc+8 && !bank.left && !regs[1] && regs[0] == rounds*increment &&
                  bank.flags == 0x46, "incorrect state");
    };
    const auto& stats = compiler->promotions();
    execute(2);
    check(stats.hinted == reuse && stats.queued == reuse, "wrong first request");
    if (!reuse) execute(128);
    check(stats.queued == 1, "no fresh local compilation");
    for (unsigned i = 0; i < 2000 && !stats.published; ++i) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        execute(0);
    }
    check(stats.published == 1 && stats.bytes, "missing publication");
    execute(17);
    check(stats.invocations && !compiler->links().checked, "optimized entry unused");
    std::printf("warm=%d request_after=%u local_bytes=%llu worker_ns=%llu publish_ns=%llu\n",
                int(reuse), reuse ? 2u : 130u, stats.bytes, stats.cpu_ns, stats.publish_ns);
    session.finish(compiler, memory);
    check(!session.input.lease && session.hinted == reuse, "lease or hint count");
    if (expected == Status::disabled)
        check(!session.input.reads && !session.output.writes, "cold probe accessed cache");
    else if (reuse)
        check(!session.output.writes, "rewrote unchanged hints");
    else if (!remap)
        check(session.output.status == Status::stored && session.output.writes == 1, "save failed");
    else check(!session.output.writes, "published under stale identity");
}
void engine_probe() {
    auto cpu = fexcore();
    constexpr uint8_t image[]{0x83,0xc0,1,0x83,0xe9,1,0x75,0xf8,0xcc};
    cpu->map(base, 4096, 5);
    cpu->write(pc, image);
    const auto thread = cpu->create({.rip=pc,.rcx=2});
    auto run_loop = [&](uint64_t iterations) {
        auto outcome = cpu->run(thread, 3*iterations+1, std::chrono::steady_clock::time_point::max(), pc+8);
        check(outcome.reason == Reason::stopped && outcome.state.rax == iterations &&
              !outcome.state.rcx && outcome.state.rip == pc+8, "engine recipe state");
    };
    run_loop(2);
    cpu->profile_frame(1);
    // Allow the asynchronous compiler to publish. Only the fixture waits.
    for (unsigned i = 0; i < 50; ++i) {
        cpu->reset_thread(thread, {.rip=pc,.rcx=128});
        run_loop(128);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    cpu->profile_frame(2);
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--engine") {
        engine_probe();
        return 0;
    }
    Root root;
    run(1, Status::missing);
    run(1, Status::hit);
    run(1, Status::hit, true);
    auto file = fs::directory_iterator(root.path / "arm-recipes-v1")->path();
    std::ofstream(file) << "incomplete";
    run(1, Status::corrupt);
    run(7, Status::missing);
    run(1, Status::hit);
    setenv("PS5_ARM_COLD_CASE", "cold", 1);
    run(1, Status::disabled);
    setenv("PS5_ARM_COLD_CASE", "warm", 1);
    unsetenv("PS5_ARM_CACHE_ROOT");
    run(1, Status::disabled);
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
