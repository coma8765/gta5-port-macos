#include "scoped_indexed_compute.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool value, int line = __builtin_LINE()) {
    if (!value) throw std::logic_error("indexed_compute_test_failed at " + std::to_string(line));
}
using Pair = services::Shader::ProgramPair;
auto prefix(Pair pair) {
    check(pair[0] == 0x20c && pair[2] == 0x20d && pair[3] == 0);
    std::array<uint32_t, scoped_extra_words> code{};
    code[0] = pair[1];
    return code;
}
// Assemble only the documented GFX10 operations, without a program image.
void buffer_fill(bool vector) {
    using K = ScopedExtraKernel;
    const uint32_t index = vector ? 4 : 0;
    const uint32_t scalar = vector ? 12 : 106;
    const uint32_t data = vector ? 0 : 1;
    std::vector<uint32_t> code{
        0xd7460000u | index, 8u | (134u << 9) | (256u << 18), // group * 64 + lane
        0xf4200002u | (scalar << 6) | (vector ? 2u << 18 : 0u), 0xfa000000u,
        0xbf8cc07fu};
    for (uint32_t i = 0; i < (vector ? 4u : 1u); ++i)
        code.push_back(0x7e000200u | ((data + i) << 17) | (scalar + i));
    code.insert(code.end(), {vector ? 0xe01c2000u : 0xe0102000u,
                             0x80000000u | (data << 8) | index, 0xbf810000u});
    const auto expected = vector ? K::buffer_xyzw : K::buffer_x;
    check(decode_scoped_extra(code) == expected);
    for (size_t n = 0; n < code.size(); ++n) {
        check(decode_scoped_extra(std::span(code).first(n)) == K::unknown);
        auto bad = code;
        bad[n] ^= 1u;
        check(decode_scoped_extra(bad) == K::unknown);
    }

    gpu::SubmissionCapture capture{gpu::Origin::generated, 1, 1, 0x100, {0x1000, {}}, {}, {}, {}};
    auto& words = capture.commands.words;
    words = {0xc0027600, 0x20c, 0x1234, 0,
             0xc0017600, 0x213, 0x90,
             0xc0037600, 0x207, 64, 1, 1,
             0xc0087600, 0x240, 0x80000, vector ? 0x1000000u : 0x40000u, 256, 0x14204,
             0x2004, 0x100001, 1, 0x4dfac};
    const std::array<size_t,1> offsets{words.size()};
    words.insert(words.end(), {0xc0031500, 4, 1, 1, 0x41});
    auto decode = [&] {
        return capture_indexed_compute(capture, offsets, [&](Pair pair) {
            auto result = prefix(pair);
            std::ranges::copy(code, result.begin());
            return result;
        });
    };
    const auto states = decode();
    check(states.size() == 1 && states[0].present[7] && !states[0].present[8]);
    const auto& state = states.front();
    const auto input = scoped_extra_input(state.code, state.user);
    check(input && input->address == 0x100002004ull && input->bytes == (vector ? 16u : 4u));
    auto bad = state.user;
    bad[6] = 2;
    try { (void)scoped_extra_input(state.code, bad); check(false); }
    catch (const gpu::Error& e) { check(std::string_view(e.reason) == "buffer_bounds"); }

    // Eight user words cannot satisfy the image kernel ABI.
    words[6] = 0xb98;
    try { (void)decode(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "invalid_indexed_compute_state");
        return;
    }
    check(false);
}
}

#include "scoped_mixed_copy_test.hpp"
#include "scoped_interrupted_copy_test.hpp"
#include "scoped_split_copy_test.hpp"
#include "scoped_dcc_transfer_test.hpp"
#include "scoped_block_move_test.hpp"
#include "scoped_r16_upload_test.hpp"

static int register_tests() {
    buffer_fill(false);
    buffer_fill(true);
    gpu::SubmissionCapture capture{gpu::Origin::generated, 1, 1, 0x100, {0x1000, {}}, {}, {}, {}};
    const std::array<uint32_t,12> table{0x20c, 0x1234, 0x20d, 0, 0x213, 0xb98,
                                        0x207, 8, 0x208, 8, 0x209, 1};
    auto& bytes = capture.resources.emplace_back().bytes;
    capture.resources.back().address = 0x2000;
    bytes.resize(sizeof(table));
    std::memcpy(bytes.data(), table.data(), bytes.size());
    capture.commands.words = {
        0xc0036300, 0x2000, 0, 0x80000000, 6,
        0xc00c7600, 0x240, 1,2,3,4,5,6,7,8,9,10,11,12,
        0xc0031500, 128,128,1,0x41,
        0xc0027600, 0x20c, 0x5678, 0,
        0xc00c7600, 0x240, 13,14,15,16,17,18,19,20,21,22,23,24,
        0xc0031500, 64,64,1,0x41};
    const std::array<size_t,2> offsets{19,42};
    check(capture_indexed_compute(capture, offsets, prefix, true).size() == 2);
    for (uint32_t reg : {0xcu, 0x8cu, 0x24eu}) {
        auto altered = capture;
        auto& data = altered.resources.front().bytes;
        const std::array<uint32_t,2> extra{reg, 1};
        data.resize(sizeof(table)+sizeof(extra));
        std::memcpy(data.data()+sizeof(table), extra.data(), sizeof(extra));
        altered.commands.words[4]++;
        bool refused = false;
        try { (void)capture_indexed_compute(altered, offsets, prefix, true); }
        catch (const std::runtime_error& e) { refused = std::string_view(e.what()) == "invalid_indexed_compute_state"; }
        check(refused);
    }
    auto states = capture_indexed_compute(capture, offsets, prefix);
    check(states.size() == 2 && states[0].code[0] == 0x1234 && states[1].code[0] == 0x5678);
    for (size_t i = 0; i < states.size(); ++i) {
        auto& s = states[i];
        check(s.offset == offsets[i] && s.resource2 == 0xb98);
        check(s.threads == std::array<uint32_t,3>{8,8,1});
        for (size_t j = 0; j < 12; ++j) check(s.present[j] && s.user[j] == 12*i + j + 1);
        check(!s.present[12]);
    }
    auto reject = [&](auto mutate) {
        auto copy = capture;
        auto selected = offsets;
        mutate(copy, selected);
        try { (void)capture_indexed_compute(copy, selected, prefix); }
        catch (const std::runtime_error&) { return; }
        catch (const gpu::Error&) { return; }
        check(false);
    };
    reject([](auto&, auto& o) { ++o[0]; });
    reject([](auto&, auto& o) { o[1] = o[0]; });
    reject([](auto& c, auto&) { c.resources[0].bytes.pop_back(); });
    reject([](auto& c, auto&) { c.commands.words[4] = 1; });
    reject([](auto& c, auto&) { c.commands.words[4] = 5; });
    reject([](auto& c, auto&) { c.commands.words[6] = 0x241; });
    reject([](auto& c, auto&) { c.commands.words[25] = 0x204; });
    reject([](auto& c, auto&) { c.commands.words[25] = 0x20d; });
    reject([](auto& c, auto&) { c.commands.words[25] = 0x20b; });
    reject([](auto& c, auto&) { c.commands.words.pop_back(); });
    try {
        (void)capture_indexed_compute(capture, offsets, [](Pair p) {
            if (p[1] == 0x5678) throw std::runtime_error("unverified_scoped_shader");
            return prefix(p);
        });
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unverified_scoped_shader");
        return 0;
    }
    return 1;
}

int main() try {
    if (register_tests()) return 1;
    mixed_copy_test();
    for (bool array : {false,true}) interrupted_copy_test(array);
    block_move_test();
    r16_upload_tests::check_upload(generated_volume_shader());
    split_copy_test();
    dcc_transfer_test();
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
