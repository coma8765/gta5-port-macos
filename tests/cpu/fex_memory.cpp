#include "../../src/cpu/fex_memory.hpp"
#include "../../src/cpu/fexcore.hpp"
#include "../../src/cpu/fex_code.hpp"
#include "../../src/cpu/fex_operand.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

constexpr uint64_t page = 4096;
constexpr uint64_t base = 0x1000020000;

// Enter dispatch directly to expire the deadline *after* run_quantum's
// entry check, without a clock race. INT3 would consume a charge and advance
// RIP if either dispatcher ran the instruction before the poll.
void expired_poll() {
    FexMemory memory;
    *memory.map(base, page, 5) = 0xcc;
    uc_engine* raw{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &raw) == UC_ERR_OK, "poll engine");
    std::unique_ptr<uc_engine, decltype(&uc_close)> engine(raw, uc_close);
    check(uc_reg_write(raw, UC_X86_REG_RIP, &base) == UC_ERR_OK, "poll RIP");
    FexExecutor executor(memory, false);
    using B = FexExecutor::Boundary;
    auto probe = [&](uint64_t budget, uint64_t stop, uint8_t cancel, B expected) {
        FexExecutor::Run run{0, budget, stop, 0, cancel,
                             std::chrono::steady_clock::time_point::min(), false, true};
        check(executor.dispatch(raw, run) == expected, "poll precedence");
        if (expected == B::fallback)
            check(run.decline == FexExecutor::Decline::poll, "poll attribution");
        uint64_t rip{};
        const uint64_t charge = expected == B::service;
        check(run.remaining == budget - charge && run.pc == base + charge &&
              uc_reg_read(raw, UC_X86_REG_RIP, &rip) == UC_ERR_OK && rip == base + charge,
              "incorrect poll charge or RIP");
    };
    probe(1, 0, 0, B::fallback);
    probe(512001, 0, 0, B::fallback);
    probe(512001, 0, 1, B::cancelled);
    probe(1025, 0, 1, B::cancelled);
    probe(0, 0, 1, B::budget);
    probe(0, base, 1, B::stop);
    // Only the wider native cadence can advance past this dispatch boundary.
    const auto* wide = std::getenv("PS5_FEX_DEADLINE_500X");
    const bool skip = executor.primary_execution() && wide && std::string_view(wide) == "1";
    probe(1025, 0, 0, skip ? B::service : B::fallback);
}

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

void dynamic_accesses() {
    // Reuse one stream with colliding page tags and a dependent SIB address.
    constexpr uint64_t pc = 0x100000, first = base + 4 * page, alias = first + 256 * page;
    constexpr uint8_t program[]{
        0x48,0x8b,0x07,           // mov rax,[rdi]
        0x48,0x01,0x54,0xc8,0x08, // add [rax+rcx*8+8],rdx
        0x4c,0x8b,0x44,0xc8,0x08, // mov r8,[rax+rcx*8+8]
        0x4c,0x89,0x47,0x08,      // mov [rdi+8],r8
        0xcc,
    };
    auto control = unicorn(), trial = fexcore();
    for (auto* cpu : {control.get(), trial.get()}) {
        cpu->map(pc, page, 5);
        cpu->write(pc, program);
        for (auto addr : {base, first, alias}) cpu->map(addr, 4 * page, 6);
    }
    using Word = std::array<uint8_t, 8>;
    auto execute = [&](Engine& cpu, uint64_t addr, unsigned split) {
        cpu.write(base, std::bit_cast<Word>(addr - 16));
        auto id = cpu.create({.rip = pc, .rdi = base, .rdx = 7, .rcx = 1, .r8 = 123});
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        if (split) {
            auto stop = cpu.run(id, split, deadline);
            check(stop.reason == Reason::budget && stop.state.rip == pc + (split == 1 ? 3 : 8),
                  "dynamic memory budget");
        }
        return cpu.run(id, 32, deadline);
    };
    for (unsigned i = 0; i < 16; ++i) {
        const uint64_t addr = i == 13 ? first + page - 3 : i % 2 ? first : alias;
        const bool blocked = i == 11;
        for (auto* cpu : {control.get(), trial.get()}) {
            if (i == 11 || i == 12) cpu->protect_data(first, 4 * page, blocked ? 4 : 6);
            if (!blocked) cpu->write(addr, std::bit_cast<Word>(uint64_t{41}));
        }
        auto split = i < 3 ? i : 0;
        auto a = execute(*control, addr, split), b = execute(*trial, addr, split);
        check(a.reason == (blocked ? Reason::fault : Reason::service) && a.reason == b.reason &&
              a.detail == b.detail && a.fault_address == b.fault_address &&
              a.state.rax == b.state.rax && a.state.r8 == b.state.r8 && a.state.rip == b.state.rip,
              "dynamic operand mismatch");
        if (blocked)
            check(b.state.rip == pc + 3 && b.fault_address == addr && b.state.rax == addr - 16 &&
                  b.state.r8 == 123, "imprecise read-modify-write fault");
        for (auto* cpu : {control.get(), trial.get()}) {
            Word result{}, copy{};
            cpu->read(addr, result);
            cpu->read(base + 8, copy);
            check(std::bit_cast<uint64_t>(result) == 48 && result == copy, "dynamic operand replayed");
        }
    }
}

void immediate_groups() {
    constexpr uint64_t pc = 0x100000, stack = base + 4 * page;
    using Word = std::array<uint8_t, 8>;
    auto ref = unicorn(), candidate = fexcore();
    for (auto* cpu : {ref.get(), candidate.get()}) {
        cpu->map(pc, page, 5);
        cpu->map(base, 4 * page, 6);
        cpu->map(stack, 4 * page, 6);
    }
    for (unsigned opcode : {0x81, 0x83, 0xc7}) {
        for (unsigned group : {0, 1, 4, 5, 6, 7}) {
            if (opcode == 0xc7 && group != 0) continue;
            for (bool wide : {false, true}) {
                // Seed AF and execute a memory op with a negative immediate.
                // PUSHFQ must see the exact logical AF or arithmetic flags.
                std::array<uint8_t, 20> bytes{0x83,0xc0,1};
                unsigned n = 3;
                if (wide) bytes[n++] = 0x48;
                bytes[n++] = opcode;
                bytes[n++] = (group << 3) | 7;
                bytes[n++] = 0xff;
                if (opcode != 0x83) {
                    bytes[n++] = 0xff;
                    bytes[n++] = 0xff;
                    bytes[n++] = 0xff;
                }
                bytes[n++] = 0x9c;
                bytes[n++] = 0x59;
                bytes[n++] = 0xcc;
                for (auto* cpu : {ref.get(), candidate.get()}) {
                    cpu->write(pc, bytes);
                    cpu->write(base, std::bit_cast<Word>(0x1234567800000010ULL));
                }
                for (bool protect : {false, true}) {
                    auto run = [&](Engine& cpu) {
                        if (protect) cpu.protect_data(base, 4 * page, 4);
                        auto thread = cpu.create({.rip = pc, .rsp = stack + page, .rax = 15, .rdi = base});
                        auto result = cpu.run(thread, 128, std::chrono::steady_clock::now() + std::chrono::seconds(2));
                        if (protect) cpu.protect_data(base, 4 * page, 6);
                        return result;
                    };
                    auto a = run(*ref), b = run(*candidate);
                    const bool fault = protect && group != 7;
                    check(a.reason == (fault ? Reason::fault : Reason::service) && a.reason == b.reason &&
                          a.detail == b.detail && a.fault_address == b.fault_address &&
                          a.state.rip == b.state.rip && a.state.rcx == b.state.rcx &&
                          a.state.rax == b.state.rax && a.state.rsp == b.state.rsp,
                          "immediate flags, read-only CMP or RMW fault mismatch");
                    if (fault) check(b.state.rip == pc + 3 && b.fault_address == base, "late immediate store fault");
                    Word left{}, right{};
                    ref->read(base, left);
                    candidate->read(base, right);
                    check(left == right, "immediate operand spill or replay");
                }
            }
        }
    }
}

void vector_moves() {
    constexpr uint64_t pc = 0x100000;
    auto ref = unicorn(), candidate = fexcore();
    for (auto* cpu : {ref.get(), candidate.get()}) {
        cpu->map(pc, page, 5);
        cpu->map(base, 4 * page, 6);
    }
    using Buffer = std::array<uint8_t, 128>;
    Buffer input{};
    for (unsigned i = 0; i < input.size(); ++i) input[i] = uint8_t(i + 1);
    for (unsigned size : {4, 8}) {
        const uint8_t prefix = size == 4 ? 0xfa : 0xfb;
        const uint8_t ops[]{
            0xc5,0xfe,0x6f,0x07,             // vmovdqu ymm0,[rdi]
            0xc5,prefix,0x10,0x47,0x20,      // vmovss/sd xmm0,[rdi+32]
            0xc5,0xfe,0x7f,0x47,0x40,        // vmovdqu [rdi+64],ymm0
            0xc5,prefix,0x11,0x47,0x60,      // vmovss/sd [rdi+96],xmm0
            0xcc
        };
        for (auto* cpu : {ref.get(), candidate.get()}) cpu->write(pc, ops);
        for (unsigned split : {0, 1, 2}) {
            // Run the protected scalar store from its own entry, since
            // the earlier packed store would otherwise fault first.
            for (unsigned denied : {0, 64, 96}) {
                if (split && denied == 96) continue;
                const bool protect = denied != 0;
                const auto entry = denied == 96 ? pc + 14 : pc;
                auto run = [&](Engine& cpu) {
                    cpu.write(base, input);
                    if (protect) cpu.protect_data(base, 4 * page, 4);
                    auto thread = cpu.create({.rip = entry, .rdi = base});
                    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                    if (split) {
                        auto boundary = cpu.run(thread, split, deadline);
                        check(boundary.reason == Reason::budget && boundary.state.rip == pc + (split == 1 ? 4 : 9),
                              "vector budget boundary");
                    }
                    auto result = cpu.run(thread, 128, deadline);
                    if (protect) cpu.protect_data(base, 4 * page, 6);
                    return result;
                };
                auto a = run(*ref);
                // Isolate only the uninterrupted four moves and INT3.
                // The wrapper rejects any delegation to the reference.
                const bool profile = !split && !protect;
                if (profile) candidate->profile_frame(size);
                auto b = run(*candidate);
                if (profile) candidate->profile_frame(size + 1);
                check(a.reason == (protect ? Reason::fault : Reason::service) && a.reason == b.reason &&
                      a.detail == b.detail && a.state.rip == b.state.rip && a.fault_address == b.fault_address,
                      "vector exit mismatch");
                if (protect) check(b.state.rip == pc + (denied == 64 ? 9 : 14) &&
                                   b.fault_address == base + denied && b.detail == "write_protected",
                                   "late vector fault or incorrect protection");
                Buffer expected = input, left{}, right{};
                if (!protect) {
                    for (unsigned i = 0; i < 16; ++i) {
                        expected[64 + i] = i < size ? input[32 + i] : 0;
                        expected[80 + i] = 0; // VEX scalar loads zero the rest of YMM
                    }
                    for (unsigned i = 0; i < size; ++i) expected[96 + i] = input[32 + i];
                }
                ref->read(base, left);
                candidate->read(base, right);
                check(left == expected && right == expected, "vector upper lanes, width or partial store");
            }
        }
    }
}

void extended_moves() {
    constexpr uint64_t pc = 0x100000;
    constexpr uint8_t ops[]{
        0xc5,0xfc,0x10,0x47,1,           // vmovups ymm0,[rdi+1]
        0xc4,0x61,0x7c,0x10,0x47,33,     // vmovups ymm8,[rdi+33]
        0xc4,0x61,0x78,0x28,0xc0,        // vmovaps xmm8,xmm0
        0xc5,0x7c,0x11,0x47,65,          // vmovups [rdi+65],ymm8
        0xc5,0xfc,0x28,0xc8,             // vmovaps ymm1,ymm0
        0xc5,0xf8,0x10,0x4f,33,          // vmovups xmm1,[rdi+33]
        0xc5,0xf2,0x10,0xc8,             // vmovss xmm1,xmm1,xmm0
        0xc5,0xfe,0x7f,0x4f,97,          // vmovdqu [rdi+97],ymm1
        0xc5,0xf8,0x13,0x8f,129,0,0,0,   // vmovlps [rdi+129],xmm1
        0xc4,0x61,0x79,0x13,0x87,137,0,0,0, // vmovlpd [rdi+137],xmm8
        0xcc,
    };
    using Buffer = std::array<uint8_t,160>;
    Buffer input{};
    for (unsigned i = 0; i < input.size(); ++i) input[i] = uint8_t(i * 13 + 9);
    Buffer expected = input;
    for (unsigned i = 0; i < 32; ++i) {
        // VEX.128 moves clear YMMH, including scalar register merges.
        expected[65+i] = i < 16 ? input[1+i] : 0;
        expected[97+i] = i < 16 ? input[(i < 4 ? 1 : 33) + i] : 0;
    }
    for (unsigned i = 0; i < 8; ++i) {
        expected[129+i] = expected[97+i];
        expected[137+i] = expected[65+i];
    }
    auto ref = unicorn(), trial = fexcore();
    constexpr auto boundary = base + 4 * page;
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(pc, page, 5);
        cpu->map(base, 8 * page, 6);
        cpu->write(pc, ops);
        for (unsigned split = 0; split <= 10; ++split) {
            cpu->write(base, input);
            const auto id = cpu->create({.rip=pc, .rdi=base});
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            if (split) check(cpu->run(id, split, deadline).reason == Reason::budget, "extended move split");
            const bool profile = cpu == trial.get() && !split;
            if (profile) cpu->profile_frame(16);
            const auto result = cpu->run(id, 128, deadline);
            if (profile) cpu->profile_frame(17);
            Buffer actual{};
            cpu->read(base, actual);
            check(result.reason == Reason::service && result.state.rip == pc + sizeof(ops) &&
                  actual == expected, "unaligned vector moves or high lanes");
        }
        // Fill the writable page's tag first. A store crossing by one byte
        // must delegate without modifying any part of either page.
        constexpr uint8_t crossing[]{
            0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
            0xc5,0xfc,0x11,0x47,1,     // vmovups [rdi+1],ymm0
            0xcc,
        };
        cpu->write(pc, crossing);
        cpu->write(boundary - 32, input);
        cpu->protect_data(boundary, 4 * page, 4);
        const auto id = cpu->create({.rip=pc, .rdi=boundary - 32});
        auto result = cpu->run(id, 128, std::chrono::steady_clock::now() + std::chrono::seconds(2));
        Buffer actual{};
        cpu->read(boundary - 32, actual);
        check(result.reason == Reason::fault && result.state.rip == pc + 4 &&
              result.detail == "write_protected" && result.fault_address == boundary - 31 &&
              actual == input, "cross-page vector store bypassed protection");
    }
}

void failed_arena_install() {
    FexMemory memory;
    check(memory.reserve_arena(), "missing arena");
    auto cpu = shared_unicorn(memory);
    constexpr uint64_t at = 0x40000;
    // Tail pages exist only in Unicorn. The overlapping install must
    // fail after FEX has claimed an arena slot and staged the layout.
    cpu->map_tail(at, 37);
    bool failed = false;
    try {
        cpu->map(at, 4 * page, 6);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    check(failed && !memory.mapped_bytes() && !memory.lookup(at, 1, 4), "rollback left arena grant");
    cpu->map(at + page, 3 * page, 6); // same exclusive end
    cpu->write(at + page, std::array<uint8_t, 1>{17});
    check(*memory.lookup(at + page, 1, 6) == 17, "staged record survived rollback");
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
    expired_poll();
    private_code();
    translations();
    backing();
    failed_arena_install();
    guest_store();
    word_moves();
    dynamic_accesses();
    immediate_groups();
    vector_moves();
    extended_moves();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
