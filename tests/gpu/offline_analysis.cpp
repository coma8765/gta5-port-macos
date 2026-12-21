#include "offline_analysis.hpp"
#include "offline_fill_fixture.hpp"

#include <iostream>
#include <sstream>

using namespace ps5::gpu;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("offline analysis check failed at " + std::to_string(line));
}

std::string analyze(const SubmissionCapture& capture) {
    const auto original = capture;
    std::ostringstream out;
    analyze_all(capture, out);
    check(capture == original);
    const auto result = out.str();
    check(result.starts_with(R"({"diagnostic_only":true,"executed":false)") &&
          result.ends_with("]}") && result.find('\n') == std::string::npos);
    return result;
}
}

int main() try {
    SubmissionCapture c{Origin::generated, 1, 1, 0x4000};
    c.commands = {0x1000, {0xc000fe00, 0, 0xc0036300, 0x9000, 0, 0x80000000, 2,
                           0xc000fc00, 0, 0xc0047600, 0}};
    c.vertex = {0x2000, {0, 0x01020000, 0x01030002}};
    c.fragment = {0x3000, {0, 0, 0}};
    auto report = analyze(c);
    for (auto token : {"unsupported_operation", "missing_range", R"("address":36864,"bytes":16)",
                       R"("packet_opcode":254)", R"("packet_opcode":252)", "truncated_packet",
                       "unsupported_vertex_opcode", "unsupported_vertex_mask", "unsupported_vertex_uv",
                       "unsupported_shader", "unsupported_fragment_opcode"})
        check(report.find(token) != report.npos);

    // The literal after the first bad opcode must never be classified as
    // an instruction. The next genuine ALU op must still appear in the list.
    c.vertex.words = {0x01030000, 0x01030100, 0x01030001};
    c.fragment.words = {0xf0800f08, 0x00400200, 0xbf8c3f70, 0x120000ff, 0x24000002,
                        0x140000f0, 0xf800180f, 0x05040302, 0xbf810000};
    report = analyze(c);
    check(report.find(R"("word_offset":3,)") != report.npos);
    check(report.find(R"("word_offset":4,)") == report.npos);
    check(report.find(R"("word_offset":5,)") != report.npos);
    check(report.find(R"("encoding_family":"VOP2")") != report.npos);

    // A draw with independent image format and render target failures.
    c.fragment.words = {0xf0800f08, 0x00400200, 0xbf8c3f70, 0xf800180f, 0x05040302, 0xbf810000};
    c.commands.words = {0xc00c7600, 12, 0, 99u << 20, 0, 0, 0, 0, 0, 0,
                        0x92, 0, 0, 0, 0xc0012d00, 3, 2};
    report = analyze(c);
    check(report.find(R"("type":"image","value":99)") != report.npos);
    check(report.find("unsupported_image") != report.npos);
    check(report.find(R"("probe":"target")") != report.npos);

    c.vertex = {};
    c.fragment = {};
    c.commands.words = {0xc0064900, 0x528, 0x40000000, 0x8000, 0, 1, 0, 0};
    check(analyze(c).find("requires_prior_label") != report.npos);
    c.resources = {{0x8000, std::vector<uint8_t>(8)}};
    check(analyze(c).find(R"("finding_count":0)") != report.npos);

    OfflineAnalysis stream;
    auto submit = [&](size_t index, bool retired = true, size_t samples = 0) {
        std::ostringstream out;
        stream.submit(c, out, samples, index, retired);
        return out.str();
    };
    auto observed = c.resources;
    check(submit(1).find(R"("finding_count":0)") != report.npos);
    c.resources.clear();
    ++c.queue_id;
    report = submit(2);
    check(report.find(R"("address":32768,"bytes":8,"producer_index":1)") != report.npos);
    check(report.find(R"("finding_count":0)") != report.npos);
    check(submit(3, false).find(R"("producer_index":2)") != report.npos);
    check(submit(4).find("requires_prior_label") != report.npos);
    c.resources = observed;
    submit(5);
    c.resources.clear();
    check(submit(7).find("requires_prior_label") != report.npos); // unreadable sixth item
    c.resources = observed;
    submit(8);
    c.resources = {{0x8007, {0}}};
    check(submit(9).find("requires_prior_label") != report.npos); // partial overlap
    c.resources = observed;
    c.commands.words[2] = 0x60000000;
    check(submit(10).find("missing_release_timestamp") != report.npos);
    c.resources.clear();
    check(submit(11, true, 1).find("requires_prior_label") != report.npos);
    c.resources = observed;
    submit(12, true, 1);
    c.resources.clear();
    check(submit(13, true, 1).find(R"("producer_index":12)") != report.npos);

    // Unsorted adjacent snapshots can jointly cover a table starting
    // inside an existing range. Removing the tail locates the missing bytes.
    c.commands.words = {0xc000fe00, 0, 0xc0036300, 0x9004, 0, 0x80000000, 1};
    c.resources = {{0x9008, {0, 0, 0, 0}}, {0x9000, {0, 0, 0, 0, 0, 0, 0, 0}}};
    check(analyze(c).find("missing_range") == report.npos);
    c.resources.erase(c.resources.begin());
    report = analyze(c);
    check(report.find(R"("probe":"register_table","packet_offset":2)") != report.npos);
    check(report.find(R"("address":36872,"bytes":4)") != report.npos);
    c.resources.clear();

    // An unsupported barrier must not hide later shader observations.
    // Pair-table state is amended by direct writes. The second dispatch
    // changes both the program and one resource, then a lost table must
    // invalidate both bindings before the third dispatch.
    c.resources = {{0x4000, {}}, {0x5000, {0, 0, 0, 0}}, {0x7000, std::vector<uint8_t>(8)}};
    for (Word w : {0x20c, 0x50, 0x20d, 0, 0x213, 24})
        for (unsigned i = 0; i < 4; ++i) c.resources[0].bytes.push_back(uint8_t(w >> (8*i)));
    c.commands.words = {
        0xc0004600, 0xdead,
        0xc0036300, 0x4000, 0, 0x80000000, 3,
        0xc00c7600, 0x240, 0x90, 99 << 20, 0, 0x91b00fac, 0, 0, 0, 0,
        0x7000, 4 << 16, 2, 0x01014fac,
        0xc0031500, 1, 1, 1, 0x41,
        0xc0017600, 0x20c, 0x60, 0xc0017600, 0x248, 0x8000,
        0xc0031500, 1, 2, 1, 0x41,
        0xc0036300, 0xb000, 0, 0x80000000, 3,
        0xc0031500, 1, 1, 1, 0x41};
    report = analyze(c);
    for (auto token : {R"("probe":"reduction")", R"("packet_offset":21,"entry":20480)",
                       R"("packet_offset":32,"entry":24576)", R"("packet_offset":42,"candidate_resources":[])",
                       R"("address":28672,"bytes":8,"captured":true)",
                       R"("address":32768,"bytes":8,"captured":false)",
                       R"("kind":"image","format":99)", "unsupported_tiled_image",
                       "missing_compute_entry", "rdna_buffer_order", "unobserved_compute_range",
                       R"("address":24576,"bytes":4)"})
        check(report.find(token) != report.npos);
    c.resources.clear();
    c.commands.words = {0xc000fe00, 0};
    for (unsigned i = 0; i < 1025; ++i)
        c.commands.words.insert(c.commands.words.end(), {0xc0031500, 1, 1, 1, 0x41});
    report = analyze(c);
    check(report.find(R"("opcode":21,"count":1025)") != report.npos);
    check(report.find(R"("diagnostic_dispatches_truncated":true)") != report.npos);
    check(report.find(R"("packet_offset":5122,"candidate_resources")") == report.npos);

    // A broken kernel cannot hide an independent later unsupported packet.
    auto mixed = fill_fixture::fixture(false);
    auto& words = mixed.commands.words;
    words.insert(words.begin(), {0xc0064900, 0x528, 0x40000000, 0, 0, 0, 0, 0});
    check(analyze(mixed).find("static_inputs_validated") != report.npos);
    mixed.resources[1].bytes[16] ^= 2;
    words.insert(words.end(), {0xc000fe00, 0});
    report = analyze(mixed);
    check(report.find("unsupported_scalar_fill_instruction") != report.npos);
    check(report.find("unsupported_compute_packet") != report.npos);
    check(report.find("static_inputs_validated") == report.npos);

    c.commands.words.clear();
    for (unsigned i = 0; i < 1200; ++i)
        c.commands.words.insert(c.commands.words.end(), {0xc000ff00, 0});
    report = analyze(c);
    check(report.find(R"("findings_truncated":true)") != report.npos);
    check(report.find(R"("opcode":255,"count":1200)") != report.npos);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
