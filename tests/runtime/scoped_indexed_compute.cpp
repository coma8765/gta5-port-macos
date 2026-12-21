#include "scoped_indexed_compute.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool value) {
    if (!value) throw std::logic_error("indexed_compute_test_failed");
}
using Pair = services::Shader::ProgramPair;
auto prefix(Pair pair) {
    check(pair[0] == 0x20c && pair[2] == 0x20d && pair[3] == 0);
    std::array<uint32_t, scoped_extra_words> code{};
    code[0] = pair[1];
    return code;
}
}

int main() {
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
