#include "gpu/shader/primitive.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
// tests/gpu/primitive.s assembled with LLVM 19 for GFX1010 wave64.
constexpr std::array<Word, primitive_words> shader{
    0xbfa00003, 0x93ebff03, 0x00080008, 0x8700ff03, 0x000000ff, 0x8f6a8c6b,
    0x887c6a00, 0xbf800000, 0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941,
    0x00000000, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1, 0x7e200280, 0xf4040109,
    0xfa000000, 0xbe8603ff, 0x022c0204, 0xbe8703ff, 0x0fac03ac, 0xf4240484,
    0xfa000000, 0xbf800000, 0xf4240206, 0xfa000000, 0x7e2202f2, 0xbf8cc07f,
    0x8f6b8404, 0x93eaff04, 0x0001001a, 0x876bff6b, 0x000001f0, 0xbf066a80,
    0xf4080008, 0xd6000000, 0x858a807e, 0x938eff04, 0x00070007, 0x93eaff04,
    0x00020005, 0x8f0f8c0e, 0x98ebff6a, 0x000c0000, 0xbf8cc07f, 0x876aff03,
    0xfff80000, 0x948c6b06, 0x886a0f6a, 0xd5010000, 0x002a0b08, 0x886a0c6a,
    0x93ebff04, 0x000c000e, 0xbf06800e, 0x7e245412, 0x85036a03, 0x8f6a8405,
    0xe00c2000, 0x6b000000, 0x876aff6a, 0x000001f0, 0x93ebff05, 0x0001001a,
    0xf4080008, 0xd4000000, 0xbf066b80, 0x7e265413, 0x858a807e, 0x9384ff05,
    0x00070007, 0x93ebff05, 0x00020005, 0xbf8cc07f, 0x870cff03, 0xfff80000,
    0x8f6a8c04, 0x98ebff6b, 0x000c0000, 0x880c6a0c, 0x94ea6b06, 0xd5010004,
    0x002a0b08, 0x886a6a0c, 0x93ebff05, 0x000c000e, 0xbf068004, 0x7e280a09,
    0x85036a03, 0x7e2a0a08, 0xe00c2000, 0x6b000404, 0x7e285514, 0x7e2a5515,
    0xbf8c3f71, 0x10002500, 0x10022701, 0x10062903, 0x10042b02, 0xd5410000,
    0x03ce00f4, 0xd5410001, 0x03ca02f5, 0xf80008cf, 0x11100100, 0xbf8c3f70,
    0xf800020f, 0x07060504, 0xf8000213, 0x00000302, 0xbf810000,
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("wrong primitive result");
}

void rejects(std::span<const Word> code, std::optional<std::size_t> pc = {}) {
    try {
        decode_primitive(code);
    } catch (const Error& e) {
        if (!e.stage || std::string_view(e.stage) != "vertex" || (pc && *pc != e.offset)) throw;
        if (e.offset < code.size()) check(e.operation == code[e.offset]);
        else check(!e.operation);
        return;
    }
    throw std::runtime_error("accepted invalid primitive");
}

void valid() {
    const auto p = decode_primitive(shader);
    check(p.vgpr_count() == 22 && p.record_bytes == 20);
    check(p.viewport_sgpr == 8 && p.texture_sgpr == 12);
    check(p.descriptors_sgpr == 16 && p.selectors_sgpr == 18);
    const auto f = p.fetches();
    check(f[0].selector_sgpr == 4 && f[0].descriptor_offset == 36 &&
          f[0].offset == 60 && f[0].first_vgpr == 0);
    check(f[1].selector_sgpr == 5 && f[1].descriptor_offset == 66 &&
          f[1].offset == 92 && f[1].first_vgpr == 4);

    // V8 supplies an index until the second CNDMASK. It can then hold the
    // converted height and its reciprocal. Route both position temporaries
    // through high VGPRs to check that the count follows physical operands.
    auto renamed = shader;
    renamed[89] = 0x7e100a09;
    renamed[94] = 0x7e105508;
    renamed[99] = 0x10061103;
    renamed[16] = 0x7e400280;
    renamed[28] = 0x7e4202f2;
    renamed[106] = 0x21200100;
    const auto alternate = decode_primitive(renamed);
    check(alternate.vgpr_count() == 34);
    check(emit_primitive(alternate) == emit_primitive(p));
    const auto full = emit_primitive(p);
    check(full.find("vertex Interpolated triangle") != std::string::npos);
    check(full.find("return {position, color, float4(uv, 0, 1)}") != std::string::npos);
    const auto rg = emit_primitive(p, PrimitiveRoute::modulation_param0);
    const auto uv = emit_primitive(p, PrimitiveRoute::modulation_param1);
    check(rg.find("vertex ModulationInput triangle") != std::string::npos);
    check(rg.find("return {position, color.xy}") != std::string::npos);
    check(uv.find("return {position, uv}") != std::string::npos);
}

void registered() {
    constexpr Address base = 0x123400010000, entry = base + 256;
    constexpr Address header = 0x222200010000, table = 0x8000;
    constexpr Word flags = 0x42000100;
    auto put = [](Resource& resource, std::size_t pos, Address value, unsigned bytes = 4) {
        for (unsigned i = 0; i < bytes; ++i) resource.bytes.at(pos+i) = uint8_t(value >> (8*i));
    };
    auto bind = [&](Resource& r, std::size_t pos, Address pc) {
        put(r, pos, 0xc8);
        put(r, pos+4, pc >> 8);
        put(r, pos+8, 0xc9);
        put(r, pos+12, flags | (pc >> 40));
    };
    auto registration = [&](Address address) {
        Resource r{address, std::vector<uint8_t>(376)};
        put(r, 0, 0x34333231);
        put(r, 4, 0x18);
        put(r, 8, address + 96, 8);
        put(r, 16, base, 8);
        put(r, 32, address + 152, 8);
        put(r, 64, 376);
        put(r, 68, 800);
        r.bytes[90] = r.bytes[92] = 2;
        bind(r, 152, entry);
        return r;
    };
    Resource code{base, std::vector<uint8_t>(800, 0xfd)};
    for (std::size_t i = 0; i < shader.size(); ++i) put(code, 256 + 4*i, shader[i]);
    Resource sh{table, std::vector<uint8_t>(16)};
    bind(sh, 0, entry);
    SubmissionCapture capture{Origin::generated, 1, 1, 0x4000,
        {0x10000, {0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0,
                   0xc0036300, Word(table), 0, 0x80000000, 2,
                   0xc0012d00, 6, 2, 0xc0012d00, 24, 2}},
        {}, {}, {sh, registration(header), code}};
    auto frame = [](const auto& c) {
        std::vector<Snapshot> memory;
        for (const auto& r : c.resources) memory.push_back({r.address, r.bytes});
        return CommandReducer{}.reduce_frame({c.commands.words, memory}, c.commands.address);
    };
    const auto saved = decode_submission(encode_submission(capture));
    const auto events = frame(saved).events;
    check(events.size() == 2);
    for (const auto& event : events) {
        const auto result = resolve_primitive_vertex(saved, std::get<CommandEvent>(event));
        check(result.address == entry && std::ranges::equal(result.words, shader));
    }

    auto reject = [&](std::string_view reason, auto modify) {
        auto c = saved;
        modify(c);
        auto draw = std::get<CommandEvent>(frame(c).events.at(0));
        try {
            resolve_primitive_vertex(c, draw);
        } catch (const Error& e) {
            if (e.reason != reason) throw;
            if (reason == "missing_primitive_end") {
                check(e.stage && std::string_view(e.stage) == "vertex");
                check(e.offset == 112 && e.word_address == entry + 448);
            }
            return;
        }
        throw std::runtime_error("invalid primitive registration accepted");
    };
    reject("unexpected_shader_fields", [](auto& c){ c.vertex = {0x7000, {1}}; });
    reject("missing_register", [&](auto& c){ put(c.resources[0], 8, 0xca); });
    reject("missing_primitive_header", [](auto& c){ c.resources[0].bytes[15] ^= 1; });
    reject("missing_primitive_header", [](auto& c){ c.resources[1].bytes[90] = 1; });
    reject("missing_primitive_header", [&](auto& c){ put(c.resources[1], 160, 9); });
    reject("missing_primitive_header", [&](auto& c){
        c.resources[1].bytes.resize(368);
        put(c.resources[1], 64, 368);
    });
    reject("missing_primitive_header", [&](auto& c){
        c.resources[2].bytes.resize(784);
        put(c.resources[1], 68, 784);
    });
    reject("ambiguous_primitive_header", [&](auto& c){
        c.resources.push_back(registration(header + 4096));
    });
    reject("invalid_primitive_code", [](auto& c){ c.resources[2].bytes.pop_back(); });
    reject("invalid_primitive_code", [&](auto& c){
        bind(c.resources[0], 0, base + 512);
        bind(c.resources[1], 152, base + 512);
    });
    reject("missing_primitive_end", [&](auto& c){ put(c.resources[2], 256 + 4*112, 0); });
}

void invalid() {
    for (unsigned i = 0; i < shader.size(); ++i) rejects(std::span(shader).first(i), i);
    std::vector<Word> extra(shader.begin(), shader.end());
    extra.push_back(0);
    rejects(extra, shader.size());
    auto bad = [&](unsigned pc, Word word, unsigned where) {
        auto copy = shader;
        copy[pc] = word;
        rejects(copy, where);
    };
    bad(2, 0x00080009, 1); // wrong primitive count bits
    bad(8, 0xbf900000, 8);
    bad(9, 0x80ea6bc0, 9); // different subtraction
    bad(12, 1, 11);
    bad(14, 0xbf8c3f70, 14); // wrong wait domain
    bad(18, 0xfa000004, 17);
    bad(22, shader[22] ^ 1, 21);
    bad(23, 0xf4240486, 23); // swapped descriptor
    bad(29, 0xbf8cc17f, 29);
    bad(32, 0x1001b, 31);
    bad(34, 0x3f0, 33);
    bad(37, 0xd4000000, 36);
    bad(40, 0x60007, 39);
    bad(46, 0xbf800000, 46);
    bad(48, 0xfff00000, 47);
    bad(52, 0x002a1105, 51); // reversed CNDMASK
    bad(55, 0xc000d, 54);
    bad(60, shader[60] ^ 0x2000, 60); // missing IDXEN
    bad(61, 0x6b000200, 83); // first load clobbers v5 before the second mask
    bad(67, 0xd6000000, 66);
    bad(75, 0xbf800000, 75);
    bad(80, 0xd0000, 79);
    bad(84, 0x00220b08, 83); // wrong predicate
    bad(93, 0x6b000404 ^ 0x10000, 92);
    bad(96, 0xbf8c3f72, 96);
    bad(97, shader[97] ^ 0x200, 97); // use height instead of width
    bad(100, shader[100] ^ 0x100, 100);
    bad(102, shader[102] ^ 1, 101);
    bad(104, shader[104] ^ 1, 103);
    bad(106, 0x10110100, 105); // wrong homogeneous coordinates
    bad(107, 0xbf8c3f71, 107);
    bad(109, 0x07060405, 108);
    bad(111, 0x00010302, 110); // reserved component
    bad(112, 0, 112);
}
}

int main(int argc, char** argv) try {
    if (argc == 2) {
        std::ifstream input(argv[1], std::ios::binary);
        for (auto word : shader)
            for (unsigned i = 0; i < 4; ++i)
                check(input.get() == int((word >> (8*i)) & 255));
        check(input.get() == EOF && input.eof());
    }
    valid();
    invalid();
    registered();
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
