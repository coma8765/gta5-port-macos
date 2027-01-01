#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("indexed filter mismatch at " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static Code program(Word vote) {
    // Synthetic prefix. Keep the output initialized before the filter.
    Code code{0xbefc0310,0xbe98047e,0xbefe0a7e,0x7e180280};
    code.resize(12,0x7e080281);
    code.insert(code.end(),{
        0x7d840480,vote,0x8a986a18,0xbf840000,0xbefe0a18,
        0xc81a0402,                       // flat P0 -> v6
        0xd569000b,0x00020ca3,            // v11 = mul_lo(35,v6)
        0x7e120280,0x7e140280,
        0x4a0e169a,0x4a0c1694,            // v7 = v11+26, v6 = v11+20
        0xe030200c,0x80020c07,            // 96: v12 <- s[8:11][v7] + 12 bytes
        0xe03c2004,0x80020606,            // second issue, same view
        0xbf8c3f71,0x7e1a030c,            // vmcnt(1), consume v12
        0xbf8c3f70,0xbefe0418,0xf800180f,0x0c0c0c0c,0xbf810000});
    code[15] += code.size()-16;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    return code;
}

static void reject(const Code& code, unsigned pc, const PixelRequest& request = {}) {
    try { pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " "));
        return;
    }
    throw std::runtime_error("accepted unverified indexed read");
}

static void invalid(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const Error& e) {
        check(reason == e.reason);
        return;
    }
    throw std::runtime_error("accepted invalid indexed view");
}

int main() {
    const auto varying = program(0x7c080680); // 0 > position.y
    reject(varying,96);
    auto bad_target = varying;
    --bad_target[15]; // lands on the live endpgm, not the disabled export setup
    reject(bad_target,56);

    // EXEC & ~EXEC takes SCC0. Even an absent descriptor is harmless.
    auto empty = program(0x85ea807e);
    const auto skipped = lower(empty);
    check(skipped.buffers.empty() && skipped.reads.empty() && !skipped.user_words &&
          !skipped.source.contains("data0") && !skipped.source.contains("word96") &&
          skipped.source.contains("if (!p56) discard_fragment()") &&
          skipped.source.contains("uint4(r12, r12, r12, r12)"));

    // Remove the filter and its disabled exit, preserving all operand PCs.
    auto direct = varying;
    std::fill(direct.begin()+12,direct.begin()+17,0x7e080281);
    direct.resize(direct.size()-4);
    const auto stage = lower(direct);
    check(stage.buffers.size() == 1 && stage.reads.empty());
    const auto& buffer = stage.buffers.front();
    check(buffer.descriptor == DescriptorRef{-1,8} && buffer.extent == 16 &&
          !buffer.base_offset && !buffer.formatted_words);
    check(stage.source.contains("uint r72 = 35u * as_type<uint>(in.attr1.x);") &&
          stage.source.contains("uint r88 = 26u + r72;") &&
          stage.source.contains("uint word96_0 = r88 < shape0.y ? data0[r88 * shape0.x + 3u] : 0u;") &&
          stage.source.contains("uint r116 = word96_0;"));
    auto clobbered = direct;
    clobbered[20] = 0xbe8a0380; // s10 no longer belongs to the entry descriptor
    reject(clobbered,96);
    auto early = direct;
    early[28] = 0xbf8c3f72; // neither issue retired
    reject(early,116);
    early[28] = 0xbf8c3f71;
    early[29] = 0x7e1a0306; // second issue still pending
    reject(early,116);

    Word data[]{1,2,3,41,5,6,7,83};
    const auto bytes = std::span(reinterpret_cast<const uint8_t*>(data),sizeof(data));
    Snapshot memory[]{{0x4000,bytes}};
    PixelRequest request;
    request.formats = 9;
    request.users = {0x2000,16u<<16,2,0x4dfac,0,0,0,0,0x4000,16u<<16,2,0x4dfac};
    request.memory = memory;
    auto view = [&] {
        return indexed_view(buffer,descriptor<4>(buffer.descriptor,stage.reads,{},request.users),request.memory);
    };
    const auto bound = view();
    check(bound.address == 0x4000 && bound.stride == 16 && bound.records == 2 &&
          bound.bytes.size() == sizeof(data));
    // Independent expected indices for the unsigned operations checked above.
    // Both multiply and add can wrap before the record count comparison.
    struct Case { Word input, index, value; };
    for (auto [input,index,value] : {Case{0xe2be2be2u,0,41}, Case{0x6db6db6du,1,83},
                                   Case{0xf8af8af8u,2,0}, Case{0,26,0}, Case{0xffffffffu,0xfffffff7u,0}}) {
        auto literal = direct;
        literal[16] = 0x7e0c02ff; // two-word v_mov_b32 v6, literal
        literal[17] = input;
        const auto emitted = lower(literal);
        check(emitted.source.contains("uint r64 = " + std::to_string(input) + "u;") &&
              emitted.source.contains("uint r72 = 35u * r64;") &&
              emitted.source.contains("uint r88 = 26u + r72;") &&
              emitted.source.contains("word96_0 = r88 < shape0.y ? data0[r88 * shape0.x + 3u] : 0u;"));
        const Word actual = 35u*input + 26u;
        check(actual == index);
        Word word = 0;
        if (actual < bound.records)
            std::memcpy(&word,bound.bytes.data()+actual*bound.stride+12,sizeof(word));
        check(word == value);
    }

    // A valid snapshot alone does not make this a mandatory view.
    reject(varying,96,request);
    memory[0].data = bytes.first(31);
    invalid("missing_range",view);
    memory[0].data = bytes;
    request.users[9] = 12u<<16;
    invalid("buffer_bounds",view);
    request.users[9] = 16u<<16;
    request.users[10] = 0;
    invalid("buffer_bounds",view);
    request.users[10] = 0x10000000u; // 4 GiB cannot fit the checked extent
    invalid("buffer_bounds",view);
    request.users[10] = 2;
    request.users[8] = 0x2000;
    invalid("missing_range",view);
    request.users.resize(11);
    invalid("invalid_graphics_descriptor",view);
}
