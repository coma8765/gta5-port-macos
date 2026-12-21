#include "offline_analysis.hpp"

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
