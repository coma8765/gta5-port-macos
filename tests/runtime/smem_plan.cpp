#include "runtime/smem_plan.hpp"
#include "gpu/first_draw_inputs.hpp"
#include "gpu/scalar_views.hpp"
#include "../gpu/mixed_sequence.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
using namespace ps5::runtime::smem;
constexpr Word endpgm = 0xbf810000, null_offset = 0xfa000000;
constexpr Address base = 0x2345fffffff0;
constexpr std::array<Word, 4> descriptor{
    Word(base), 0x100000 | Word(base >> 32), 8, 0x4dfac};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void reject(auto operation, std::string_view expected = {}) {
    try {
        operation();
    } catch (const Error& e) {
        if (!expected.empty() && expected != e.reason) throw;
        return;
    }
    throw std::runtime_error("invalid scalar program accepted");
}

template<unsigned N>
void check_width(unsigned op) {
    const Float4Buffer reference(descriptor, 8);
    constexpr Word offset = 128 - N * 4;
    const std::array code{Word(0xf4200800 | (op << 18)), null_offset | offset, endpgm};
    check(plan_program(code, 0, descriptor) ==
          Plan{{reference.load_address<N>(offset), N * 4}}, "buffer load extent");
    auto overflow = code;
    overflow[1] += 4;
    reject([&] { plan_program(overflow, 0, descriptor); });
}

void programs() {
    check_width<1>(0);
    check_width<2>(1);
    check_width<4>(2);
    check_width<8>(3);
    check_width<16>(4);

    constexpr std::array pointer{0x2000u, 1u};
    constexpr std::array direct{endpgm, 0xf4040100u, null_offset | 12u, endpgm, 0xf4200000u};
    check(plan_program(direct, 1, pointer) == Plan{{0x10000200c, 8, 0x100002000}}, "direct extent");
    check(plan_program(direct, 0, pointer).empty(), "followed endpgm");
    reject([&] { plan_program(direct, direct.size(), pointer); });
    reject([&] { plan_program(direct, 4, descriptor); });
    reject([&] { plan_program(direct, 1, std::span(pointer).first(1)); });

    // Skip an unreachable load from a missing base, then reach a valid one.
    constexpr std::array jump{0xbf820002u, 0xf4200806u, null_offset,
                              0xf4200800u, null_offset, endpgm};
    check(plan_program(jump, 0, descriptor) == Plan{{base, 4}}, "branch reachability");
    // An SMEM-looking literal in S_MOV_B32 is never a second instruction.
    constexpr std::array literal{0xbe8803ffu, 0xf4200806u, endpgm};
    check(plan_program(literal, 0, descriptor).empty(), "literal decoded as SMEM");
    auto bad = jump;
    bad[0] = 0xbf827fff;
    reject([&] { plan_program(bad, 0, descriptor); }, "planner_branch_target");
    bad[0] = 0xbf82fffe;
    reject([&] { plan_program(bad, 0, descriptor); }, "planner_branch_target");

    // The first load replaces s0. The second must not use its entry value.
    constexpr std::array stale{0xf4200000u, null_offset, 0xf4200800u, null_offset, endpgm};
    reject([&] { plan_program(stale, 0, descriptor); });
}

void invalid_programs() {
    constexpr std::array pointer{0x2000u, 1u, 16u};
    constexpr std::array negative{0xf4000100u, null_offset | 0x1ffffcu, endpgm};
    reject([&] { plan_program(negative, 0, pointer); });
    constexpr std::array crossing{0xf4281a00u, null_offset, endpgm};
    reject([&] { plan_program(crossing, 0, descriptor); });
    constexpr std::array indexed{0xf4000080u, null_offset, 0xf4000100u,
                                 (2u << 25) | 4u, endpgm};
    check(plan_program(indexed, 2, pointer) == Plan{{0x100002014, 4, 0x100002000}}, "SGPR offset");
    reject([&] { plan_program(indexed, 2, std::span(pointer).first(2)); }, "smem_unknown_source");
    reject([&] { plan_program(indexed, 0, pointer); }, "smem_unknown_source"); // first load replaces s2
    // Fallthrough clobbers s0 while the other successor jumps over the write.
    constexpr std::array join{0xbf840001u, 0xbe800380u, 0xf4200800u, null_offset, endpgm};
    reject([&] { plan_program(join, 0, descriptor); });
    constexpr std::array payload{0xbf840001u, 0xbe8803ffu, endpgm, endpgm};
    reject([&] { plan_program(payload, 0, descriptor); });
    constexpr std::array loop{0xbf82ffffu};
    reject([&] { plan_program(loop, 0, descriptor); });
    constexpr std::array load{0xf4200800u, null_offset, endpgm};
    for (unsigned i = 0; i < 4; ++i) {
        auto bad = descriptor;
        bad[i] ^= (i == 2 ? 8u : i == 1 ? 0x10000u : 1u);
        reject([&] { plan_program(load, 0, bad); });
    }
    auto bad = load;
    bad[1] |= 2;
    reject([&] { plan_program(bad, 0, descriptor); });
    std::array<Word, 33> excess{};
    reject([&] { plan_program(load, 0, excess); });
    std::vector<Word> large(65537, endpgm);
    reject([&] { plan_program(large, 0, descriptor); });
    std::vector<Word> nops(16384, 0xbf800000);
    nops.push_back(endpgm);
    reject([&] { plan_program(nops, 0, descriptor); });
    std::vector<Word> reads;
    for (unsigned n = 0; n < 4096; ++n) reads.insert(reads.end(), {load[0], load[1], 0xbf8cc07fu});
    reads.push_back(endpgm);
    check(plan_program(reads, 0, descriptor).size() == 4096, "valid read budget");
    reads.insert(reads.begin(), {load[0], load[1], 0xbf8cc07fu});
    reject([&] { plan_program(reads, 0, descriptor); }, "planner_budget");
}

void pending_writes() {
    constexpr std::array<Word, 8> users{0x5000, 0x100000, 1, 0x4dfac, 0x90000, 0, 0xa0000, 0};
    constexpr Word wait = 0xbf8cc07f;
    // s[32:35] from two different roots, or just its final one or two words.
    constexpr Word first = 0xf4080802, second = 0xf4080803;
    constexpr Word single = 0xf40008c2, pair = 0xf4040882, buffer = 0xf42008c0;
    for (Word load : {first, single, pair, buffer}) {
        const std::array code{load, null_offset, second, null_offset, wait, endpgm};
        reject([&] { plan_program(code, 0, users); }, "smem_pending_write");
    }
    constexpr std::array waited{first, null_offset, wait, second, null_offset, wait, endpgm};
    check(plan_program(waited, 0, users) == Plan{{0x90000, 16, 0x90000}, {0xa0000, 16, 0xa0000}},
          "waited overwrite");
    // Only the taken path writes s35. The join must retain that pending bit
    // even if the path with no outstanding write reached the second load first.
    constexpr std::array branch{0xbf840001u, 0xbf820002u, single, null_offset,
                                second, null_offset, wait, endpgm};
    reject([&] { plan_program(branch, 0, users); }, "smem_pending_write");
}

void assembled_shaders() {
    // The public gfx1010 assembly fixtures share the same parameter ABI.
    // Populate s[12:15] and s[16:19], including a carry into the high word.
    const std::array<Word, 20> users{
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        Word(base), 0x100000 | Word(base >> 32), 91, 0x4dfac,
        0x5000, 0x100000, 1, 0x4dfac};
    const Plan pair{{0x5000, 8}, {base + 0x570, 4}};
    const Plan step{{base + 0x584, 4}};
    const Plan color{{0x5000, 8}, {base + 0x4e0, 16}, {base + 0x570, 4}};
    check(plan_program(batch_shaders::modulation, 0, users) == pair, "modulation");
    check(plan_program(procedural_fixture, 0, users) == pair, "procedural");
    check(plan_program(color_fixture, 0, users) == color, "color");
    check(plan_program(batch_shaders::horizontal_filter, 0, users) == step, "horizontal");
    check(plan_program(batch_shaders::vertical_filter, 0, users) == step, "vertical");
    check(plan_program(batch_shaders::mask, 0, users).empty(), "mask");
}

Plan reduced(const SubmissionCapture& capture, bool roots_only = false) {
    std::vector<Snapshot> memory;
    for (auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                     capture.commands.address, FramePolicy::generic);
    Plan expected;
    try {
        expected = roots_only ? roots(capture, frame) : plan(capture, frame);
    } catch (const Error& baseline) {
        for (bool reuse : {false, true}) {
            ProgramCopies copies;
            try {
                (void)plan_borrowed(capture, frame, roots_only, copies, reuse);
                throw std::runtime_error("borrowed planner accepted invalid capture");
            } catch (const Error& actual) {
                check(std::string_view(actual.reason) == baseline.reason && actual.offset == baseline.offset &&
                      actual.address == baseline.address && actual.bytes == baseline.bytes,
                      "borrowed planner changed error");
            }
        }
        throw;
    }
    ProgramCopies copies, reused;
    check(plan_borrowed(capture, frame, roots_only, copies) == expected, "borrowed plan mismatch");
    check(plan_borrowed(capture, frame, roots_only, reused, true) == expected, "scratch plan mismatch");
    check(copies.avoided && copies.bytes >= copies.avoided * 8, "missing shader copy accounting");
    check(reused.avoided == copies.avoided && reused.bytes == copies.bytes, "scratch changed copy accounting");
    return expected;
}

void multiple_draws() {
    auto c = mixed_sequence::fixture(false, 1, false, true);
    const auto expected = reduced(c);
    const auto direct = reduced(c, true);
    Word ordinal = 1;
    auto append = [&](std::initializer_list<Word> shader) {
        const Address pc = 0x500000000ULL + 0x20000 * ++ordinal;
        mixed_sequence::program(c, pc, shader);
        mixed_sequence::draw(c, ordinal, pc, 0, 1);
        c.commands.words.insert(c.commands.words.end()-3, {0xc0017600, 0x0b, 0});
        return pc;
    };
    // Word 1 switches from literal to reachable instruction and back.
    // Reaching the same offsets in successive draws must restart the walk.
    constexpr Word nop = 0xbf800000, literal = 0xbe8803ff;
    append({literal, 0, endpgm});
    append({0xbf840001, nop, nop, nop, endpgm});
    const auto last = append({literal, 0, endpgm});
    check(reduced(c) == expected && reduced(c, true) == direct, "stale draw state");
    auto replace = [&](const std::array<Word, 4>& program) {
        auto& bytes = mixed_sequence::resource(c, last).bytes;
        check(bytes.size() == sizeof(program), "wrong scratch fixture size");
        std::memcpy(bytes.data(), program.data(), bytes.size());
    };
    replace({0xbf840001, literal, 0, endpgm});
    reject([&] { reduced(c); }, "planner_branch_target");
    replace({0xbf82ffff, nop, nop, endpgm});
    reject([&] { reduced(c, true); }, "missing_fragment_end");
}

void direct_candidates(Word loads) {
    constexpr Address entry = 0x500000000;
    auto capture = mixed_sequence::fixture(false, 1);
    std::vector<Word> shader;
    for (Word i = loads; i; --i)
        shader.insert(shader.end(), {0xf4080800, null_offset | (i - 1) * 16, 0xbf8cc07f});
    shader.push_back(endpgm);
    mixed_sequence::program(capture, entry, shader);
    auto& words = capture.commands.words;
    words.resize(8); // reset and flip
    words.insert(words.end(), {0xc0067600, 8, Word(entry >> 8), Word(entry >> 40), 0, 4, 0x90000, 0,
                               0xc0012d00, 6, 2, 0xc0017600, 0xc, 0x80000, 0xc0012d00, 6, 2});
    const auto frame = CommandReducer{}.reduce_frame({words, {}}, capture.commands.address, FramePolicy::generic);
    struct Candidates final : DirectCandidates {
        std::array<DirectPlan, 2> plans;
        std::size_t calls{};
        const DirectPlan* find(std::size_t offset, const Resource& code, uint64_t pc,
                               std::span<const Word> users, std::size_t work, std::size_t reads) override {
            check(calls < 2 && offset == 16 + 6 * calls && code.address == entry && pc == entry &&
                  users.size() == 2 && users[0] == 0x90000 - calls * 0x10000 && !users[1],
                  "candidate order or bindings changed");
            check(work == (1u << 20) - calls * plans[0].work && reads == 4096 - calls * plans[0].reads.size(),
                  "candidate escaped frame budgets");
            return &plans[calls++]; // Offer even an over-budget result to exercise the fallback.
        }
    } candidates;
    DirectInput input{mixed_sequence::resource(capture, entry), entry, {0x90000, 0}, 2};
    candidates.plans[0] = plan_direct(input);
    input.users[0] = 0x80000;
    candidates.plans[1] = plan_direct(input);
    check(candidates.plans[0].work == 2 * loads + 1, "direct walk work");
    ProgramCopies copies;
    auto run = [&](bool direct) { return plan_borrowed(capture, frame, direct, copies, true, &candidates); };
    if (loads == 2) {
        const auto expected = roots(capture, frame);
        check(expected == Plan{{0x90010,16,0x90000}, {0x90000,16,0x90000},
                               {0x80010,16,0x80000}, {0x80000,16,0x80000}}, "root order fixture");
        check(run(true) == expected && run(false) == plan(capture, frame), "candidate changed ordered reads");
    } else {
        auto failing_pc = [&](auto operation) {
            try { (void)operation(); }
            catch (const Error& e) {
                if (std::string_view(e.reason) != "planner_budget") throw;
                return e.offset;
            }
            throw std::runtime_error("candidate exceeded frame read limit");
        };
        check(failing_pc([&] { return roots(capture, frame); }) == failing_pc([&] { return run(true); }),
              "candidate changed first over-budget PC");
    }
    check(candidates.calls == 2, "missing candidate or consulted on dependent pass");
    ++input.entry;
    reject([&] { plan_direct(input); }, "unaligned_code");
    input.entry = entry - 4;
    reject([&] { plan_direct(input); }, "fragment_entry_outside_code");
    input.entry = entry;
    input.count = 33;
    reject([&] { plan_direct(input); }, "stage_user_count_overflow");
}

void dependent_loads() {
    auto capture = mixed_sequence::fixture(false, 1, false, true);
    // Replace the s[16:17] input with a raw pointer to a descriptor table.
    auto& table = mixed_sequence::resource(capture, 0x41000).bytes;
    for (std::size_t i = 0; i < table.size(); i += 8) {
        Word reg;
        std::memcpy(&reg, table.data() + i, 4);
        if (reg == 0x1c || reg == 0x1d) {
            const Word value = reg == 0x1c ? 0x90000 : 0;
            std::memcpy(table.data() + i + 4, &value, 4);
        }
    }
    auto program = [&](std::initializer_list<Word> words) {
        auto& code = mixed_sequence::resource(capture, mixed_sequence::modulation).bytes;
        check(code.size() >= words.size() * 4, "short shader fixture");
        std::memcpy(code.data(), words.begin(), words.size() * 4);
    };
    // s_load_dwordx4 s[32:35], s[16:17], null
    // s_waitcnt lgkmcnt(0)
    // s_buffer_load_dwordx2 s[0:1], s[32:35], null
    constexpr Word direct = 0xf4080808, wait = 0xbf8cc07f, indirect = 0xf4240010;
    program({direct, null_offset, wait, indirect, null_offset, endpgm});
    check(reduced(capture, true) == Plan{{0x90000, 16, 0x90000}}, "descriptor roots");
    reject([&] { reduced(capture); });
    capture.resources.push_back(mixed_sequence::bytes(0x90000, {0x5000, 0x100000, 1, 0x4dfac}));
    check(reduced(capture) == Plan{{0x90000, 16, 0x90000}, {0x5000, 8}}, "dependent read");
    constexpr Word vcc_lo = 106u << 25;
    program({direct, null_offset, wait, indirect, vcc_lo, endpgm});
    check(reduced(capture) == Plan{{0x90000, 16, 0x90000}, {0x5000, 16}}, "dynamic buffer extent");
    constexpr std::array variable{0xf4200800u, vcc_lo, endpgm};
    reject([&] { plan_program(variable, 0, descriptor); }); // exact mode
    program({direct, vcc_lo, endpgm});
    reject([&] { reduced(capture, true); });
    reject([&] { reduced(capture); });
    program({direct, null_offset, 0xbf840001, wait, indirect, null_offset, endpgm});
    reject([&] { reduced(capture); }); // one incoming path bypasses lgkmcnt(0)
    program({direct, null_offset, indirect, null_offset, endpgm});
    reject([&] { reduced(capture); }, "smem_missing_wait");
    program({direct, null_offset, wait | 0x100u, indirect, null_offset, endpgm});
    reject([&] { reduced(capture); }, "smem_missing_wait");
    program({direct, null_offset, wait, 0xbf840001, 0xbea10380, indirect, null_offset, endpgm});
    reject([&] { reduced(capture); }, "smem_unknown_source"); // conditional clobber
    program({direct, null_offset, wait, 0xbea10380, indirect, null_offset, endpgm});
    reject([&] { reduced(capture); }); // s_mov_b32 clobbers s33
    program({indirect, null_offset, endpgm});
    reject([&] { reduced(capture); });
}

void draw() {
    auto capture = mixed_sequence::fixture(false, 1, false, true);
    std::erase_if(capture.resources, [](const Resource& r) {
        return r.address == 0x16000 || r.address == 0x15570;
    });
    const auto before = capture;
    const auto reference = first_draw_inputs(capture, true);
    const auto& prefix = reference.fragment_phase_prefix;
    check(prefix && prefix->address == 0x15000 && prefix->bytes == 91 * 16, "phase fixture");
    check(reduced(capture) == Plan{{0x16000, 8}, {prefix->address, prefix->bytes}}, "modulation reads");
    check(capture == before, "mutated capture");
    reject([&] { reduced(mixed_sequence::fixture(false, 1)); });
}
}

int main() try {
    programs();
    invalid_programs();
    pending_writes();
    assembled_shaders();
    draw();
    multiple_draws();
    direct_candidates(2);
    direct_candidates(2049);
    dependent_loads();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
