// Standalone CPU controls. Use the archive_vertex_test include and link flags.
#include "archive_vertex.hpp"
#include <algorithm>
#include <charconv>
#include <string_view>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

void reject(unsigned byte, auto run) {
    try { run(); }
    catch (const std::runtime_error& e) {
        std::string_view text(e.what());
        constexpr std::string_view marker = "at byte ";
        const auto at = text.find(marker);
        if (at == text.npos) throw;
        text.remove_prefix(at + marker.size());
        unsigned actual{};
        const auto [end, error] = std::from_chars(text.data(),text.data()+text.size(),actual);
        if (error == std::errc{} && actual == byte &&
            (end == text.data()+text.size() || *end == ' ')) return;
        throw;
    }
    throw std::runtime_error("expected rejection at byte " + std::to_string(byte));
}

constexpr Word vector_move(unsigned dst, unsigned src) {
    return 0x7e000300u | (dst << 17) | src;
}

void dynamic_range(Code code) {
    code.resize(14); // retain the allocation and connectivity prologue
    // M0 = loaded s12 & 7. Replacing s12 leaves the original index live.
    code.insert(code.end(),{0xf4280304,0xfa000000,0xbf8cc07f,0x870c870c,0xbefc030c,0xbe8c0380});
    const auto start = code.size();
    for (unsigned n = 248; n <= 255; ++n) code.push_back(vector_move(n,n == 255 ? 8 : 5));
    const auto read = code.size();
    // Alias the first candidate and export the result.
    code.insert(code.end(),{0x7ff087f8,0xf80008cf,0x08f808f8,0xbf810000});
    auto lower = [](const Code& words) {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
    };
    (void)lower(code);
    // Move the destination outside the range so that a pending v248
    // can fail only as a source, independently of the destination check.
    code[read] = 0x7e0c87f8;
    code[read+2] = 0x08060806;
    for (unsigned n : {248u,251u,255u}) {
        Code hole = code;
        hole[start+n-248] = 0xbf800000;
        reject(4*read,[&]{ lower(hole); });
        Code pending = code;
        pending.insert(pending.begin()+read,{0xe0002000,0x80020005u | (n << 8)});
        pending.insert(pending.begin()+read+3,0xbf8c3f70);
        reject(4*(read+2),[&]{ lower(pending); });
        std::swap(pending[read+2],pending[read+3]);
        (void)lower(pending);
    }
    ++code[read]; // base 249 plus seven would reach v256
    reject(4*read,[&]{ lower(code); });
}
}

int main() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    WordBuffer program{0x8000,{
        // Allocate and export connectivity, then enter the vertex body.
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0xbe98047e,0xbe9a047e, // save original and remaining EXEC
        0xf40c0304,0xfa000000,0xbf8cc07f, // load descriptor table
        0x93eaff10,0x1001a,0xbf066a80,0x7e0c0308,0x8594807e,
        0xd5010008,264u | (261u << 9) | (20u << 18), // selected ID
        0x7e0e0305,0x9391ff10,0xc000e,0xbf068012,0x850f130f,
        0x7e120281, // v9 = 1, second source for index 4
        0xe0002004,0x11030808,0xbf8c3f70, // overwrite v8 with loaded index
        0x34141081,0x7e1a050a,0x7da4140d, // shift, first lane into s13, compare
        0xbefc030d,0x7e108704,0x7e128705, // v8:9 = v[4:5 + M0]
        0x8a9a7e1a,0xbefe041a,0xbf85fff8,0xbefe0418,
        0xf80008cf,0x09080908,0xbf810000
    }};
    std::array<Word,2> users{0x1000,0};
    std::array<Word,8> table{0x2000,12u << 16,3,0x14204,4u << 14,0,0,0};
    std::array<Word,9> a{0,0,1,0,0,0x80000001,0,0,1};
    std::array<Word,9> b{0,0,2,0,0,2,0,0,2};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    const Snapshot memory[]{{0x1000,bytes(table)},{0x2000,bytes(a)},{0x3000,bytes(b)}};
    VertexState draw{program.address,users,memory,{},3};
    auto& code = program.words;
    dynamic_range(code);
    const auto original = code;
    auto translate = [&](const WordBuffer& input) {
        std::string source;
        draw.with_linked_pairs(input,[&](const MetalStage& stage, auto bound) {
            if (bound.size() != 1 || bound.front().data.data() != bytes(table).data())
                throw std::runtime_error("wrong descriptor table");
            source = stage.source;
        });
        if (source.empty()) throw std::runtime_error("missing draw");
        return source;
    };
    auto fails = [&](unsigned byte) {
        reject(byte,[&]{ translate(program); });
    };
    // Compare against ordinary direct moves from independently chosen
    // registers. Both programs lower the same producer and export.
    auto accept = [&](unsigned x, unsigned y, Code suffix = {}) {
        auto direct = program;
        auto& words = direct.words;
        words.resize(45);
        // Keep the producer, move and export PCs identical in both programs.
        std::fill(words.begin()+36,words.end(),0xbf800000u);
        words[39] = vector_move(8,x);
        words[40] = vector_move(9,y);
        words.insert(words.end(),suffix.begin(),suffix.end());
        words.insert(words.end(),original.end()-3,original.end());
        if (translate(program) != translate(direct))
            throw std::runtime_error("relative and direct moves disagree");
    };

    accept(6,7);
    table[0] = 0x3000;
    accept(8,9); // both destinations alias their own sources
    b[2] = 1; // same descriptor, first active record now disagrees
    fails(144);
    b[2] = b[5] = b[8] = 129; // shifted index 258 must not wrap to 2
    fails(148);
    table[0] = 0x2000;
    accept(6,7);

    code[40] = 0x7e128704; // both reads select v6
    accept(6,6);
    code = original;
    // A partial replacement invalidates the previously selected address.
    code.insert(code.begin()+32,{0x7d840a80,0xbe9c246a,vector_move(8,6),0xbefe041c});
    fails(160);
    // After restore, overwrite the producer but keep M0, then redefine
    // M0 explicitly. The two reads must choose different source words.
    auto suffix = [&](Code ops) {
        code = original;
        code.insert(code.begin()+45,ops.begin(),ops.end());
    };
    suffix({vector_move(10,8),0x7e1a050a,0xbefc030d,0x7e128705});
    fails(184); // overwritten shift is no longer uniform
    suffix({vector_move(10,8),0xbe8d0380,0x7e128705});
    accept(6,7,{vector_move(10,8),0xbe8d0380,vector_move(9,7)});
    suffix({0xbe8d0380,0xbefc030d,0x7e128705});
    accept(6,7,{0xbe8d0380,0xbf800000,vector_move(9,5)});
    suffix({vector_move(7,8),0x7e128705});
    accept(6,7,{vector_move(7,8),vector_move(9,7)});
    // Joined source versus a register defined on only one edge.
    suffix({0x7d840a80,0xbe98246a,vector_move(7,8),0xbefe0418,0x7e128705});
    accept(6,7,{0x7d840a80,0xbe98246a,vector_move(7,8),0xbefe0418,vector_move(9,7)});
    suffix({0x7d840a80,0xbe98246a,vector_move(11,8),0xbefe0418,0x7e128709});
    fails(196);
}
