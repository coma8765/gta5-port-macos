#include "cpu/cold_trace.hpp"
#include "cpu/cold_mutations.hpp"
#include "cpu/cold_rebuild.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

using namespace ps5::cpu;
namespace {
constexpr uint64_t base = 0x180000, page = 4096, target = base+page+32;
constexpr uint64_t data = 0x200000, data_size = 16384;

struct Diagnostic final : cold::Trace {
    void interval(const char*, uint64_t, uint64_t) override {}
    void miss(uint64_t, const char*, uint64_t) override {}
    ~Diagnostic() override { cold::observer = nullptr; }
};

void mutation_bounds() {
    cold::Mutations events;
    events.record(cold::Mutation::write, base+page, 1);
    if (events.since(0, base, base+page) != cold::Impact::disjoint ||
        events.since(0, base+page-1, base+page+1) != cold::Impact::overlap)
        throw std::runtime_error("incorrect half-open mutation range");
    events.record(cold::Mutation::unknown, 0, 0);
    if (events.since(1, base, base+page) != cold::Impact::unknown)
        throw std::runtime_error("unknown write was localized");
    for (size_t i = 0; i < events.ring.size(); ++i)
        events.record(cold::Mutation::write, base+page, 1);
    if (events.since(0, base, base+page) != cold::Impact::unknown)
        throw std::runtime_error("overwritten history was localized");
}

// Deterministic metric deltas exercise multiple compiler callbacks per
// miss, a retry that compiles, and ambiguous work without a usable PC.
void compile_fixture() {
    FexMemory memory;
    auto* text=memory.map(base,page,5);
    constexpr uint8_t image[]{0xc7,0xc0,1,0,0,0,0x83,0xc0,1}; // MOV / ADD immediate
    std::copy_n(image,sizeof(image),text);
    cold::CheckedProfile profile;
    cold::CheckedRebuilds costs(memory,&profile);
    auto select=[&] {
        profile.select(profile.decode(base,memory.text_epoch(),{text,15}),cold::CheckedProfile::semantics);
    };
    select();
    costs.sample(1,12,56,base);
    costs.sample(2,28,120,base+6);
    costs.drain(base);
    profile.record(base,0,0);
    costs.sample(3,41,168,base);
    costs.drain(base);
    profile.record(base,1,0);
    costs.clear();
    text[0]=0xf7; // TEST EAX,imm32 at the original PC
    memory.bump_text_epoch();
    select();
    costs.sample(4,51,224,base);
    costs.drain(base);
    profile.record(base,1,0);
    select();
    costs.sample(6,68,240,base); // Batch, do not blame the last PC.
    costs.drain(base);
    profile.record(base,1,0);
    costs.report(1);
}

void exercise(Engine& cpu) {
    std::array<uint8_t, 2*page> text{};
    // Independent ADD/SUB/JNZ loop. Both a direct jump and JMP RDX reach
    // the mutable MOV on the next page. Another MOV starts two bytes
    // before that page, so patching only page two changes its immediate.
    constexpr uint8_t loop[]{0x83,0xc0,1,0x83,0xe9,1,0x75,0xf8,0xcc};
    std::copy_n(loop, sizeof(loop), text.data());
    text[32] = 0xe9;
    constexpr uint32_t distance = target-(base+37);
    std::memcpy(text.data()+33, &distance, sizeof(distance));
    text[48] = 0xff;
    text[49] = 0xe2;
    text[page-2] = text[page+32] = 0xb8;
    text[page-1] = 42;
    text[page+3] = text[page+37] = 0xcc;
    text[64] = text[page+64] = 0x9f; // LAHF exercises the checked compiler.
    text[65] = text[page+65] = 0xcc;
    cpu.map(base, text.size(), 5);
    cpu.map(data, data_size, 6);
    cpu.write(base, text);
    auto thread = cpu.create({.rip=base});
    auto run = [&](uint64_t offset, uint64_t trap, uint64_t expected) {
        cpu.reset_thread(thread, {.rip=base+offset, .rdx=target, .rcx=256});
        auto result = cpu.run(thread, 4096, std::chrono::steady_clock::time_point::max());
        if (result.reason != Reason::service || result.trap_pc != base+trap ||
            result.state.rip != base+trap+1 || result.state.rax != expected ||
            result.state.rcx != (offset ? 256 : 0))
            throw std::runtime_error("stale or incorrect block at offset " + std::to_string(offset));
        std::printf("%llu %llu %llu %llu\n", offset, result.state.rip, result.state.rax, result.state.rcx);
    };
    unsigned value = 0;
    for (unsigned frame = 1; frame <= 11; ++frame) {
        if (frame > 1 && frame <= 9) {
            ++value;
            text[page] = text[page+33] = value;
            cpu.write(base+page, std::span(text).subspan(page));
        } else if (frame == 10) cpu.protect_data(data, data_size, 4);
        else if (frame == 11) cpu.unmap_data(data, data_size);
        for (unsigned pass = 0; pass < 2; ++pass) {
            run(0, 8, 256);
            run(32, page+37, value);
            run(48, page+37, value);
            run(page-2, page+3, 42+256*value);
            run(64, 65, 0x200);
            run(page+64, page+65, 0x200);
        }
        cpu.profile_frame(frame);
    }
}
}

int main(int argc, char** argv) try {
    mutation_bounds();
    if (argc==2 && std::string_view(argv[1])=="--compile-fixture") {
        compile_fixture();
        return 0;
    }
    Diagnostic trace;
    if (argc == 2 && std::string_view(argv[1]) == "--diagnose") cold::observer = &trace;
    exercise(*fexcore());
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
