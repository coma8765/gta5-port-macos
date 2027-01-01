#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested VCC save mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, unsigned word, std::string_view why = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto site = "at byte " + std::to_string(word*4);
        if (message.contains(why) && (message.ends_with(site) || message.contains(site+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe nested VCC arm");
}

struct Route { unsigned load, save, restore; };

int main() {
    constexpr Word wait = 0xbf8cc07f, vm = 0xbf8c3f70;
    Code code{0xf4200906,0xfa000000,wait,0xbe9e047e,0xbefe0a7e,
              0x7c0900f9,0x86860024,0x7e0c0280,0x7e0a0280,0xbf860000};
    auto route = [&](unsigned base) {
        code.insert(code.end(),{
            0x7e1402f2,0xf408000e|(base<<6),0xfa000030,wait,
            0xf4280100|(base<<6)|(base>>1),0xfa000000,wait,
            0xd5418007,0x001a0c04+base+(base<<18),
            0xd5418008,0x001c0b05+(base<<9)+(base<<18),
            0xf4241a80|(base>>1),0xfa000040,wait,
            0xd5410009,107u|(264u<<9)|(263u<<18),0x7e160f09});
        const unsigned x = code.size();
        const unsigned pair = base+4;
        code.insert(code.end(),{0xe0002000,0x80060b0b,vm,0x7c1d00f9,0x8606000b,
                               0xbe80246au|(pair<<16),0xbf880001,
                               0x7e140308, // active lanes replace v10, others keep 1.0
                               0xbefe0400u|pair,
                               0x7e0e470b, // v7 = round(v11) after EXEC restore
                               0x7e160307}); // kill the X definition
        return Route{x,x+5,x+8};
    };
    const auto a = route(0);
    const unsigned jump = code.size();
    code.push_back(0xbf820000);
    code[9] += code.size()-10;
    const auto b = route(16);
    const unsigned join = code.size();
    code[jump] += join-jump-1;
    code.insert(code.end(),{0xbefe041e,0xf800180f,0x0b0a0b0a,0xbf810000});
    const auto stage = lower(code);
    check(stage.reads.size() == 7 && stage.buffers.size() == 1 &&
          stage.buffers[0].descriptor == DescriptorRef{-1,24});
    const auto& src = stage.source;
    check(src.contains("p120 = rdna_compare(word108_0, 0u, 14u)") &&
          src.contains("p236 = rdna_compare(word224_0, 0u, 14u)") &&
          src.contains("join140_10_128 = p120 ? r136 : r40;") &&
          src.contains("join256_10_244 = p236 ? r252 : r156;") &&
          src.contains("join268_10 = !p20 ? join256_10_244 : join140_10_128;"));
    check(src.contains("r144 = as_type<uint>(rint(as_type<float>(word108_0)))") &&
          src.contains("r260 = as_type<uint>(rint(as_type<float>(word224_0)))") &&
          src.contains("r148 = r144;") && src.contains("r264 = r260;") &&
          src.contains("join268_11 = !p20 ? r264 : r148;"));

    for (auto r : {a,b}) {
        auto bad = code;
        bad[r.load-1] = 0x7e160f07; // live v7 bypasses the index MAD
        reject(bad,a.load);
        bad = code;
        bad[r.load+2] = vm+1;
        reject(bad,a.load); // no VM drain on one edge
        bad = code;
        bad[r.load+4] = 0x8606000a;
        reject(bad,a.load); // compare the wrong result
        bad = code;
        bad[r.save] ^= 0x100000; // swap the saved pairs, even with a matching restore
        bad[r.restore] ^= 16;
        reject(bad,a.save);
        bad = code;
        bad[r.restore] ^= 16;
        reject(bad,a.save);
        bad = code;
        ++bad[r.save+1]; // bypass the restore
        reject(bad,a.save);
        bad = code;
        bad[r.save] = (bad[r.save] & ~255u) | 0x7e; // stale EXEC in place of VCC
        reject(bad,a.save);
        const unsigned pair = r.save == a.save ? 4 : 20;
        bad = code;
        bad[r.save+2] = 0xbe800380u | (pair<<16); // clobber the live save
        reject(bad,r.save+2);
        bad = code;
        bad[r.save+2] = 0x7e160308; // overwrite the X before its later round
        reject(bad,r.save+2);
        bad = code;
        bad[r.restore+1] = 0x7e0e0200u | pair; // cannot resurrect the previous quad
        reject(bad,r.restore+1,"scalar dataflow");
    }

    // A skipped EXECZ arm may omit the entire parent, even when each
    // VCC route has a syntactically identical nested request.
    auto guarded = [&](bool first, Code payload) {
        Code result = code;
        const auto start = (first ? a : b).save;
        result[first ? 9 : jump] += payload.size();
        result[start+1] += payload.size();
        result.insert(result.begin()+start+2,payload.begin(),payload.end());
        return result;
    };
    for (bool first : {false,true}) {
        const auto r = first ? a : b;
        const Word base = first ? 0 : 16;
        const auto raw = 0xf408000eu | (base<<6);
        constexpr auto unknown = "unproven pixel scalar read path";
        for (auto offset : {0x20u,0x30u})
            reject(guarded(first,{raw,0xfa000000u+offset,wait}),r.save+2,unknown);
        reject(guarded(first,{0xf4241a80u|(base>>1),first ? 0xfa000168u : 0xfa000088u,wait}),r.save+2);
        reject(guarded(first,{0xe0002000,0x80060b0b,vm}),r.save+2);
    }

    auto both = guarded(false,{0xf408040e,0xfa000020,wait});
    both[9] += 3;
    both[a.save+1] += 3;
    both.insert(both.begin()+a.save+2,{0xf408000e,0xfa000020,wait});
    reject(both,a.save+2,"unproven pixel scalar read path");

    // Fix the outer vote with a bound word. A missing nested descriptor
    // on the bypass must not be added to the selected route's inputs.
    std::array<Word,1> vote{};
    std::array<Word,4> parent{0x3000,16u<<16,5,0x4dfac}, quad{};
    std::array<Word,2> pair{};
    std::array<uint8_t,4> record{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    Snapshot memory[]{{0x1000,bytes(vote)},{0x2030,bytes(parent)},{0x3000,bytes(quad)},
                      {0x3040,bytes(pair)},{0x4000,record}};
    PixelRequest request;
    request.users.resize(30);
    request.users[12] = 0x1000;
    request.users[13] = 16u<<16;
    request.users[14] = 1;
    request.users[15] = 0x4dfac;
    request.users[24] = 0x4000;
    request.users[25] = 4u<<16;
    request.users[26] = 1;
    request.users[27] = 0x14204;
    request.users[28] = 0x2000;
    request.memory = memory;
    for (bool first : {false,true}) {
        vote[0] = first ? 0x3f800000 : 0;
        const auto selected = lower(guarded(!first,{0xf408000e,0xfa000020,wait}),request);
        check(selected.reads.size() == 4 && selected.buffers.size() == 1 &&
              selected.reads[1].offset == 0x30 && selected.reads[2].parent == 1 &&
              selected.reads[3].parent == 1);
        const auto bound = archive_graphics::bind(selected.reads,request.users,memory);
        check(bound.size() == 4);
        const auto& view = selected.buffers.front();
        const auto words = descriptor<4>(view.descriptor,selected.reads,bound,request.users);
        check(indexed_view(view,words,memory).bytes.data() == record.data());
        check(selected.source.contains(first ? "rint(as_type<float>(word108_0))" :
                                               "rint(as_type<float>(word236_0))"));
    }
}
