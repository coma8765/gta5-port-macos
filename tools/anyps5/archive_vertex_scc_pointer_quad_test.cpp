// Generated CPU controls for #2423. A mandatory descriptor and a distant
// count word do not make the intervening child bytes mandatory.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pointer quad mismatch at line " + std::to_string(at.line()));
}

MetalStage translate(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

void reject(const Code& code, unsigned pc) {
    try { (void)translate(code); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unproved pointer quad");
}

void exercise(Word count) {
    constexpr Word drain = 0xbf8cc07f;
    Code prefix{
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0xf4080410,0xfa000000,drain, // s16:19 from entry s32:33
        0xf4200008u | (count << 6),0xfa0001ac,drain,
        0xbf088000u | count,0x7e0c0305}; // unsigned count > 0, v6 = id
    const Code end{0xf80008cf,0x06060606,0xbf810000};
    auto conditional = [&](const Code& body) {
        auto code = prefix;
        code.push_back(0xbf840000u | Word(body.size()));
        code.insert(code.end(),body.begin(),body.end());
        code.insert(code.end(),end.begin(),end.end());
        return code;
    };
    auto bypass = translate(conditional({0x7e0c0308})); // v6 = inst on fallthrough
    check(bypass.reads.size() == 2 && bypass.reads[0].raw && bypass.reads[0].bytes == 16 &&
          bypass.reads[1].parent == 0 && bypass.reads[1].offset == 428 &&
          bypass.source.contains(" > 0u) ? r1 : r0"));

    Code arm{0xf4080d10,0xfa000000, // reload descriptor to s52:55
             0xf4280e0e,0xfa000710,0xf4300f0e,0xfa0005b0,drain,
             0xf430131a,0xfa0000a0,drain,0x7e0c024c}; // v6 = s76
    const unsigned start = 4*prefix.size();
    reject(conditional(arm),start+4);
    // The VCC-high count case has four indexed XYZ issues between
    // the branch and the raw reload. Require rejection at the reload.
    if (count == 107) {
        Code queued;
        for (unsigned j = 0; j < 4; ++j)
            queued.insert(queued.end(),{0xe0082000u,0x80070005u | ((32+3*j) << 8)});
        queued.insert(queued.end(),arm.begin(),arm.end());
        reject(conditional(queued),start+36);
    }
    // Same reads on a straight line are valid after both LGKM drains.
    auto code = prefix;
    code.insert(code.end(),arm.begin(),arm.end());
    code.insert(code.end(),end.begin(),end.end());
    auto stage = translate(code);
    const auto& reads = stage.reads;
    check(reads.size() == 6 && reads[2].raw && reads[2].sgpr == 24 &&
          reads[2].offset == 0 && reads[2].bytes == 16 &&
          reads[3].prefix() && reads[3].offset == 1808 && reads[3].bytes == 16 &&
          reads[4].prefix() && reads[4].offset == 1456 && reads[4].bytes == 64 &&
          reads[5].parent == 2 && reads[5].offset == 160 && reads[5].bytes == 64);
    for (unsigned index : {6u,9u}) {
        auto pending = code;
        pending[prefix.size()+index] = 0xbf8c3f70; // VM only
        reject(pending,start+4*(index+1));
    }

    std::array<Word,26> users{};
    users[20] = 0x1000;
    users[21] = 16u << 16;
    users[22] = 114;
    users[23] = 0x4dfac;
    users[24] = 0x2000;
    const Word descriptor[]{0x3000,16u << 16,27,0x4dfac};
    const Word zero{};
    std::array<uint8_t,1824> direct{};
    std::array<uint8_t,64> child{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(&x),sizeof(x));
    };
    Snapshot memory[]{{0x2000,bytes(descriptor)},{0x3000+428,bytes(zero)},
                      {0x1000,direct},{0x3000+160,child}};
    check(archive_graphics::bind(bypass.reads,users,std::span(memory).first(2)).size() == 2);
    (void)archive_graphics::bind(reads,users,memory);
    // Even including the common suffix, the direct prefix ends at 1120 + 16.
    // Child requests are separate spans, not a prefix ending at the count.
    auto common = bypass.reads;
    common.push_back({20,1120,16,false,-1,0,reads[3].slot});
    common.push_back({24,0,64,false,0,0,10});
    common.push_back({24,76,4,false,0,0,11});
    constexpr unsigned limit = 1120 + 16;
    Snapshot sparse[]{memory[0],memory[1],{0x1000,std::span(direct).first(limit)},
                      {0x3000,child},{0x3000+76,bytes(zero)}};
    const auto bound = archive_graphics::bind(common,users,sparse);
    check(std::ranges::any_of(bound,[&](const Bound& b) {
        return b.slot == reads[3].slot && b.data.size() == limit;
    }));
    auto short_prefix = std::to_array(sparse);
    short_prefix[2].data = std::span(direct).first(limit-1);
    try {
        (void)archive_graphics::bind(common,users,short_prefix);
        throw std::runtime_error("accepted truncated common prefix");
    } catch (const Error& e) {
        check(std::string_view(e.reason) == "missing_range" && e.address == 0x1000+1120 && e.bytes == 16);
    }
    for (unsigned n : {3u,4u,5u}) {
        auto requests = common;
        auto extra = reads[n];
        if (n == 5) {
            extra.parent = 0; // same descriptor, still no child coverage
            extra.slot = 12;
        }
        requests.push_back(extra);
        try { (void)archive_graphics::bind(requests,users,sparse); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range" &&
                  e.address == (n == 5 ? 0x3000 : 0x1000)+extra.offset && e.bytes == extra.bytes);
            continue;
        }
        throw std::runtime_error("bypass supplied a conditional range");
    }
    for (unsigned index : {0u,1u,2u,3u}) {
        auto shortened = std::to_array(memory);
        shortened[index].data = shortened[index].data.first(memory[index].data.size()-1);
        try { (void)archive_graphics::bind(reads,users,shortened); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range");
            continue;
        }
        throw std::runtime_error("accepted short scalar range");
    }
}
}

int main() {
    exercise(8);
    exercise(107);
}
