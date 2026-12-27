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

FrameCommands frame_for(const SubmissionCapture& capture) {
    std::vector<Snapshot> memory;
    for (auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    return CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                         capture.commands.address, FramePolicy::generic);
}

Plan reduced(const SubmissionCapture& capture, bool roots_only = false) {
    const auto frame = frame_for(capture);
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

void same_failure(auto reference, auto candidate, std::string_view reason) {
    try {
        (void)reference();
    } catch (const Error& a) {
        try {
            (void)candidate();
        } catch (const Error& b) {
            check(reason == a.reason && reason == b.reason && a.offset == b.offset &&
                  a.address == b.address && a.bytes == b.bytes, "site replay changed first error");
            return;
        }
    }
    throw std::runtime_error("expected a planner fault in both paths");
}

void load_sites(bool scratch) {
    auto c = mixed_sequence::fixture(false, 1, false, true);
    const auto at = mixed_sequence::modulation;
    const auto set_users = [&](Word pointer) {
        c.commands.words.insert(c.commands.words.end()-3, {0xc0037600, 0x0b, 4, pointer, 0});
    };
    set_users(0x90000);
    mixed_sequence::draw(c, 2, at, 0, 1);
    set_users(0xa0000);
    // Both arms lead to a load. Replay must use the current pointer.
    constexpr std::array code{0xbf840001u, 0xbf800000u, 0xf4040100u, null_offset, endpgm};
    auto& bytes = mixed_sequence::resource(c, at).bytes;
    check(bytes.size() > sizeof(code), "short site fixture");
    std::memcpy(bytes.data(), code.data(), sizeof(code));
    const auto frame = frame_for(c);
    const Plan expected{{0x90000,8,0x90000}, {0xa0000,8,0xa0000}};
    check(roots(c, frame) == expected && plan(c, frame) == expected, "bad site fixture");
    ProgramCopies copies;
    ProgramSites sites(c);
    check(sites.ranges(c, frame, copies, scratch) == expected && !copies.site_hits, "unproved reuse");
    check(sites.roots(frame, copies, scratch) == expected && copies.site_hits == 1 &&
          copies.site_work == 3, "missing direct reuse");
    check(sites.ranges(c, frame, copies, scratch) == expected && copies.site_hits == 3 &&
          copies.site_work == 9, "missing full reuse");

    // Invalidate even a changed allocation tail or a different slot. The
    // second pass always resolves the header again before trying a hit.
    bytes.back() ^= 1;
    check(sites.ranges(c, frame, copies, scratch) == expected && copies.site_hits == 3, "stale tail");
    bytes.back() ^= 1;
    auto& slot = mixed_sequence::resource(c, at);
    auto& other = &slot == &c.resources.front() ? c.resources.back() : c.resources.front();
    std::swap(other, slot);
    check(sites.ranges(c, frame, copies, scratch) == expected && copies.site_hits == 3, "stale slot");
    std::swap(other, slot);
    auto changed = c;
    auto& shader = mixed_sequence::resource(changed, at).bytes;
    const Word invalid = 0xbf82ffff;
    std::memcpy(shader.data(), &invalid, sizeof(invalid));
    same_failure([&] { return plan(changed, frame); },
                 [&] { return sites.ranges(changed, frame, copies, scratch); }, "missing_fragment_end");
    auto invalid_header = c;
    std::erase_if(invalid_header.resources, [=](const auto& r) { return r.address == at + 65536; });
    same_failure([&] { return plan(invalid_header, frame); },
                 [&] { return sites.ranges(invalid_header, frame, copies, scratch); },
                 "missing_fragment_header");
    auto fewer = c;
    fewer.commands.words[fewer.commands.words.size()-6] = 2;
    const auto shorter = frame_for(fewer);
    same_failure([&] { return plan(fewer, shorter); },
                 [&] { return sites.ranges(fewer, shorter, copies, scratch); }, "smem_unknown_source");

    auto bad = c;
    bad.commands.words[bad.commands.words.size()-5] = 0;
    const auto poisoned = frame_for(bad);
    ProgramSites failed(bad);
    same_failure([&] { return roots(bad, poisoned); },
                 [&] { return failed.roots(poisoned, copies, scratch); }, "invalid_interval");
    ProgramCopies after_failure;
    check(failed.ranges(c, frame, after_failure, scratch) == expected && !after_failure.site_hits,
          "incomplete direct pass published sites");
    same_failure([&] { return plan(bad, poisoned); },
                 [&] { return sites.ranges(bad, poisoned, copies, scratch); }, "invalid_interval");
}

void site_limits() {
    for (unsigned reads : {513u, 256u}) {
        auto c = mixed_sequence::fixture(false, 1, false, true);
        constexpr Address address = 0x500000000ULL;
        std::vector<Word> shader;
        for (unsigned n = 0; n < reads; ++n)
            shader.insert(shader.end(), {0xf4040100u, null_offset, 0xbf8cc07fu});
        shader.push_back(endpgm);
        mixed_sequence::program(c, address, shader);
        const auto draws = reads == 513 ? 2u : 17u;
        for (unsigned i = 0; i < draws; ++i) {
            mixed_sequence::draw(c, i + 2, address, 0, 1);
            c.commands.words.insert(c.commands.words.end()-3, {0xc0037600, 0x0b, 4, 0x90000, 0});
        }
        const auto frame = frame_for(c);
        ProgramCopies copies;
        ProgramSites sites(c);
        if (reads == 513) {
            check(sites.roots(frame, copies) == roots(c, frame) && !copies.site_hits,
                  "truncated site list used");
        } else {
            same_failure([&] { return roots(c, frame); },
                         [&] { return sites.roots(frame, copies); }, "planner_budget");
            check(copies.site_hits == 15, "combined read limit bypassed");
        }
    }
    for (bool revisits : {false, true}) {
        auto c = mixed_sequence::fixture(false, 1, false, true);
        constexpr Address address = 0x500000000ULL;
        std::vector<Word> shader(16384, endpgm);
        if (revisits) {
            // The second arm clobbers a user register after the first
            // reached END. The entire shared suffix must be charged twice.
            shader[0] = 0xbf840001;
            shader[1] = 0xbf820001;
            shader[2] = 0xbe800380;
            std::fill(shader.begin()+3, shader.end()-1, 0xbf800000);
        }
        mixed_sequence::program(c, address, shader);
        mixed_sequence::draw(c, 2, address, 0, 1, 6, 0, true);
        for (unsigned n = 0; n < 64; ++n)
            c.commands.words.insert(c.commands.words.end(), {0xc0012d00, 6, 2});
        const auto frame = frame_for(c);
        ProgramCopies copies;
        ProgramSites sites(c);
        same_failure([&] { return roots(c, frame); },
                     [&] { return sites.roots(frame, copies, true); },
                     revisits ? "planner_work_budget" : "planner_code_budget");
        check(copies.site_hits >= 30, "no successful budget charges");
    }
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
    ProgramSites sites(capture);
    ProgramCopies copies;
    const auto frame = frame_for(capture);
    check(sites.roots(frame, copies) == roots(capture, frame) &&
          sites.ranges(capture, frame, copies) == plan(capture, frame) &&
          !copies.site_hits, "descriptor-producing program reused");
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
    load_sites(false);
    load_sites(true);
    site_limits();
    dependent_loads();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
