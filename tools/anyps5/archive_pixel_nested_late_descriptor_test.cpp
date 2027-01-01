#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using ps5::gpu::Word;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location line = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested descriptor mismatch at " + std::to_string(line.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned word, std::string_view why) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (message.contains("at byte " + std::to_string(4*word)) && message.contains(why)) return;
        throw;
    }
    throw std::runtime_error("accepted unproven nested descriptor");
}

constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
constexpr Word live = 126, empty = 128, varying = 106;

// Generate two distinct sample paths. The first uses an entry image and a
// late sampler. The second issues both descriptor reads before one drain.
struct Program {
    Code code;
    unsigned sampler, drain, sample, use, inner_restore;

    Program(bool pair, Word outer, Word inner, bool indexed) {
        const Word owner = pair ? 0xfa0000a0u : 0xfa000000u;
        code = {0x7e000280,0x7e020280}; // v0 and v1 survive both bypasses
        if (indexed) {
            code.insert(code.end(),{
                0xf408080e,owner,lgkm, // s32:35 from s28:29
                0xe0002000,0x80080200,vm,   // mandatory indexed view
                0x7c0804f2});                // VCC from v2
        }
        code.push_back(0xbe982400 | outer);
        const unsigned first = code.size();
        code.push_back(0xbf880000);
        if (indexed) {
            code.insert(code.end(),{
                0x4a060481,0xf408010e,owner,
                0x7d840481,0x7e080280,0x7e0a0280,lgkm,
                0xe0002000,0x80010603}); // guarded v6 still pending at the inner split
        } else code.push_back(0x7c0800f2);
        code.push_back(0xbe9a2400 | inner);
        const unsigned second = code.size();
        code.push_back(0xbf880000);
        sampler = code.size();
        if (pair) {
            code.insert(code.end(),{0xf408080e,0xfa000100,  // sampler s32:35
                                    0xf40c020e,0xfa000020}); // image s8:15
        } else code.insert(code.end(),{0xf408000e,0xfa000040}); // sampler s0:3
        drain = code.size();
        code.push_back(lgkm);
        sample = code.size();
        code.insert(code.end(),{pair ? 0xf09c0708u : 0xf09c0108u,
                                pair ? 0x01020800u : 0x00040800u,vm});
        use = code.size();
        code.push_back(pair ? 0x7e00030au : 0x7e000308u); // v0 = last sampled component
        inner_restore = code.size();
        code[second] |= inner_restore-second-1;
        code.push_back(0xbefe041a);
        if (indexed) code.insert(code.end(),{vm,0x7e020306}); // consume v6 on either inner path
        code[first] |= code.size()-first-1;
        code.insert(code.end(),{0xbefe0418,0xf800180f,0x01000100,0xbf810000});
    }
};

int main() {
    for (bool pair : {false,true}) {
        constexpr auto unknown = "unproven pixel scalar read path";
        const Program nested(pair,varying,varying,true);
        reject(nested.code,nested.sampler,unknown);
        const Program outer_only(pair,varying,live,true);
        reject(outer_only.code,outer_only.sampler,unknown);
        const Program inner_only(pair,live,varying,false);
        reject(inner_only.code,inner_only.sampler,unknown);

        const Program skip(pair,varying,empty,true);
        const auto bypass = lower(skip.code);
        check(bypass.reads.size() == 2 && bypass.buffers.size() == 1 && bypass.samples.empty());
        check(bypass.reads[0].slot == bypass.reads[1].slot && bypass.source.contains("join"));
        auto bad = skip.code;
        bad[skip.inner_restore+1] = vm | 1; // skipped inner VM wait cannot retire v6
        reject(bad,skip.inner_restore+2,"unsupported pixel operation");
        const auto outside = lower(Program(pair,empty,varying,true).code);
        check(outside.reads.size() == 1 && outside.buffers.size() == 1 && outside.samples.empty());

        // Only statically live arms may require these extra bytes.
        const Program active(pair,live,live,false);
        const auto stage = lower(active.code);
        check(stage.samples.size() == 1 && stage.reads.size() == (pair ? 2u : 1u));
        check(stage.samples[0].sampler == DescriptorRef{0,0});
        check(stage.samples[0].image == (pair ? DescriptorRef{1,0} : DescriptorRef{-1,16}));
        const auto& r = stage.reads.front();
        check(r.raw && r.parent == -1 && r.sgpr == 28 && r.bytes == 16 &&
              r.offset == (pair ? 256u : 64u));
        if (pair) {
            const auto& image = stage.reads.back();
            check(image.raw && image.parent == -1 && image.sgpr == 28 &&
                  image.offset == 32 && image.bytes == 32);
        }
        std::array<Word,30> users{};
        users[28] = 0x1000;
        std::array<uint8_t,16> sampler{};
        std::array<uint8_t,32> texture{};
        std::array<uint8_t,16> indexed{};
        ps5::gpu::Snapshot memory[]{{0x1000+bypass.reads.front().offset,indexed},
                                    {0x1000+r.offset,sampler},{0x1020,texture}};
        const auto mandatory = std::span(memory).first(1);
        check(archive_graphics::bind(bypass.reads,users,mandatory).size() == 1);
        check(archive_graphics::bind(outside.reads,users,mandatory).size() == 1);
        auto missing = [&](std::span<const ps5::gpu::Snapshot> snapshots) {
            try { archive_graphics::bind(stage.reads,users,snapshots); }
            catch (const ps5::gpu::Error& e) {
                check(std::string_view(e.reason) == "missing_range");
                return;
            }
            throw std::runtime_error("accepted incomplete nested span");
        };
        missing(mandatory);
        memory[1].data = std::span(sampler).first(15);
        missing(memory);
        memory[1].data = sampler;
        if (pair) {
            memory[2].data = std::span(texture).first(31);
            missing(memory);
            memory[2].data = texture;
        }
        check(archive_graphics::bind(stage.reads,users,memory).size() == stage.reads.size());
        bad = active.code;
        bad[active.drain] |= 0x100;
        reject(bad,active.sample,pair ? "image descriptor" : "sampler descriptor");
        bad = active.code;
        bad[active.use-1] |= 1;
        reject(bad,active.use,"unsupported pixel operation");
    }
}
