#include "../../src/cpu/fex_memory.hpp"
#include "../../src/cpu/fex_code.hpp"
#include "../../src/cpu/fex_operand.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

constexpr uint64_t page = 4096;
constexpr uint64_t base = 0x1000020000;

void private_code() {
    FexCode code;
    std::array<uint8_t*, 512> entries;
    for (unsigned i = 0; i < entries.size(); ++i) {
        auto* p = entries[i] = code.allocate(16);
        check((uintptr_t(p) % page) + 32 <= page, "private RIP spans pages");
        p[0] = uint8_t(i);
        p[15] = 0xcc;
    }
    check(code.pages() == 4, "sparse private code pages");
    for (unsigned i = 0; i < entries.size(); ++i) {
        const auto* p = entries[i];
        check(p[0] == uint8_t(i) && p[15] == 0xcc && !p[16] && !p[31], "private code changed");
    }
}

void translations() {
    FexMemory m;
    auto* bytes = m.map(base, 2 * page, 6);
    check(m.lookup(base + 9, 1, 4) == bytes + 9, "cold read");
    check(m.lookup(base + page - 16, 16, 2) == bytes + page - 16, "cached last vector");
    check(!m.lookup(base, UINT64_MAX, 4) && !m.lookup(base, 0, 4) &&
          !m.lookup(base, 1, 0) && !m.lookup(base, 1, page), "invalid cached request");

    m.protect(base + page, page, 4);
    check(!m.read_only_data(base + 3, 8) && m.read_only_data(base + page + 3, 8),
          "staged read eligibility");
    check(m.lookup(base + page - 8, 16, 4) == bytes + page - 8, "cross-page read");
    check(!m.lookup(base + page - 8, 16, 2), "cross-page write used first tag");
    m.protect(base, page, 4);
    check(!m.lookup(base + 9, 1, 2), "cached write after downgrade");
    check(!m.read_only_data(base + page - 1, 8), "staged page crossing");
    m.protect(base, 2 * page, 6);
    check(!m.read_only_data(base + page + 3, 8), "staged read after write grant");
    check(m.lookup(base, 1, 2) == bytes, "write after upgrade");

    constexpr auto alias = base + 256 * page;
    auto* text = m.map(alias, page, 7);
    check(!m.ordinary_read(alias, 8), "executable pointer capture");
    check(m.lookup(alias, 1, 1) == text && !m.immutable(alias, 1), "colliding execute");
    check(!m.ordinary_read(alias, 8), "cached executable pointer capture");
    check(!m.lookup(alias, 1, 2) && !m.lookup(alias, 1, 3) && !m.lookup(alias, 1, 7),
          "cached writable text");
    check(m.lookup(base, 1, 2) == bytes, "colliding translation");
    m.discard_unpublished(base, 2 * page);
    check(!m.lookup(base, 1, 4), "discarded backing cached");
    auto* replacement = m.map(base, page, 5);
    check(!m.read_only_data(base + 1, 8), "staged executable read");
    check(m.lookup(base, 1, 4) == replacement && m.immutable(base, 1) &&
          !m.lookup(base, 1, 2) && !m.lookup(base + page, 1, 4), "stale remapping");
}

void backing() {
    FexMemory m;
    auto cpu = shared_unicorn(m);
    cpu->map(base, 8 * page, 6);
    auto* bytes = m.lookup(base, 8 * page, 6);
    check(bytes && !m.immutable(base, 1), "missing writable backing");
    check(!m.lookup(base - 1, 2, 4) && !m.lookup(base + 8 * page - 1, 2, 4), "mapping overrun");
    check(!m.lookup(UINT64_MAX, 2, 4) && !m.lookup(base, 0, 4), "invalid range accepted");
    check(!m.lookup(base, 1, 0) && !m.lookup(base, 1, 1), "invalid permission accepted");
    check(!m.lookup(reinterpret_cast<uintptr_t>(bytes), 1, 4), "host pointer accepted");

    bytes[5 * page] = 19;
    cpu->protect_data(base + 4 * page, 4 * page, 4);
    const auto crossing = base + 4 * page - 1;
    check(!m.lookup(crossing, 2, 2) && m.lookup(crossing, 2, 4), "mixed protection range");
    std::array<uint8_t, 1> data{};
    check(cpu->memory().read(base + 5 * page, data) == CopyResult::ok && data[0] == 19,
          "split lost native write");
    cpu->protect_data(base + 4 * page, 4 * page, 6);
    check(m.lookup(base + 5 * page, 1, 6) == bytes + 5 * page, "stale protection");
    check(cpu->memory().write(base + 5 * page, std::array<uint8_t, 1>{11}) == CopyResult::ok &&
          bytes[5 * page] == 11, "service write lost");

    cpu->map(0, page, 1);
    cpu->map(page, page, 7);
    check(m.immutable(0, 1) && !m.lookup(0, 1, 4), "execute-only permissions");
    check(!m.immutable(page, 1) && !m.lookup(page, 1, 2) && !m.lookup(page, 1, 7),
          "native writable text");
    check(!m.lookup(page - 1, 2, 1), "adjacent allocations joined");
    cpu->map_tail(2 * page, 3);
    bool rejected = false;
    try {
        cpu->map(2 * page, page, 6);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected && !m.lookup(2 * page, 1, 4), "tail mapping published");
}

void word_moves() {
    constexpr uint64_t code = 0x100000, end = base + 4 * page;
    constexpr uint8_t program[]{
        0x66,0x8b,0x07,             // mov ax,[rdi] (last two mapped bytes)
        0x66,0x8b,0x10,             // mov dx,[rax] (depends on full merged RAX)
        0x66,0x44,0x8b,0xc2,        // mov r8w,dx
        0x66,0x45,0x89,0xc1,        // mov r9w,r8w
        0x66,0x44,0x89,0x4f,0xfc,   // mov [rdi-4],r9w
        0xcc
    };
    auto load = decode_operand(program);
    check(load.length == 3 && load.width == 2 && load.word_move && load.inputs == 0x81,
          "missing word destination input");
    for (unsigned n = 0; n < load.length; ++n)
        check(!decode_operand({program, n}).length, "truncated word load");
    for (uint8_t prefix : {0x64, 0x65, 0x67, 0x48})
        check(!decode_operand(std::array<uint8_t, 4>{0x66,prefix,0x8b,0x07}).length,
              "mixed prefix admitted");

    auto control = unicorn(), trial = fexcore();
    auto run = [&](Engine& cpu) {
        auto thread = cpu.create({.rip = code, .rax = base + 0xffff, .rdi = end - 2,
                                  .rdx = 0x123456789abcdef0, .r8 = 0xabcdefff, .r9 = 0x9876543210000000});
        return cpu.run(thread, 16, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    };
    for (auto* cpu : {control.get(), trial.get()}) {
        cpu->map(code, page, 5);
        cpu->map(base, 4 * page, 6);
        cpu->write(code, program);
        cpu->write(base + 8, std::array<uint8_t, 2>{0x34,0x12});
        cpu->write(end - 6, std::array<uint8_t, 6>{0,0,0xaa,0xbb,8,0});
    }
    for (bool protect : {false, true}) {
        if (protect) {
            for (auto* cpu : {control.get(), trial.get()}) {
                cpu->write(end - 6, std::array<uint8_t, 2>{0,0});
                cpu->protect_data(base, 4 * page, 4);
            }
        }
        auto x = run(*control), y = run(*trial);
        check(x.reason == (protect ? Reason::fault : Reason::service) && x.reason == y.reason &&
              x.fault_address == y.fault_address && x.detail == y.detail && x.state.rip == y.state.rip &&
              x.state.rax == base + 8 && x.state.rax == y.state.rax && x.state.rdx == y.state.rdx &&
              x.state.r8 == y.state.r8 && x.state.r9 == y.state.r9 && y.state.r9 == 0x9876543210001234,
              "word move state mismatch");
        std::array<uint8_t, 6> left{}, right{};
        control->read(end - 6, left);
        trial->read(end - 6, right);
        check(left == right && left[0] == (protect ? 0 : 0x34) && left[2] == 0xaa && left[3] == 0xbb,
              "word store extent mismatch");
    }
}

void guest_store() {
    FexMemory m;
    auto cpu = shared_unicorn(m);
    constexpr uint64_t code = 0x100000;
    cpu->map(code, page, 5);
    cpu->map(base, 4 * page, 6);
    cpu->write(code, std::array<uint8_t, 4>{0xc6, 0x07, 42, 0xcc}); // mov byte [rdi],42; int3
    auto* bytes = m.lookup(base, 1, 6);
    check(bytes && !*bytes, "nonzero fresh mapping");
    auto run = [&] {
        auto thread = cpu->create({.rip = code, .rdi = base});
        return cpu->run(thread, 4, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    };
    check(run().reason == Reason::service && *bytes == 42, "fallback write not shared");
    *bytes = 1;
    cpu->protect_data(base, 4 * page, 4);
    auto fault = run();
    check(fault.reason == Reason::fault && fault.detail == "write_protected" &&
          fault.fault_address == base && *bytes == 1 && !m.lookup(base, 1, 2), "write protection lost");
}
}

int main() try {
    private_code();
    translations();
    backing();
    guest_store();
    word_moves();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
