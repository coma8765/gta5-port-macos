#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("VCC formatted X mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto at = "at byte " + std::to_string(pc);
        if (message.ends_with(at) || message.contains(at+" ")) return;
        throw;
    }
    throw std::runtime_error("accepted unproven formatted X");
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    Code code{0xf4200906,0xfa000000,lgkm, // s36 from direct s12:15
              0xbe9e047e,0xbefe0a7e,0x7c0900f9,0x86860024,
              0x7e0c0280,0x7e0a0280,0xbf860000};
    auto arm = [&](unsigned base) {
        // Scalar quads go to s0:7 and s16:23 respectively. Form a
        // dynamic index from the high child word and the two MADs.
        code.insert(code.end(),{
            0x7e1402f2,0xf408000e|(base<<6),0xfa000030,lgkm,
            0xf4280100|(base<<6)|(base>>1),0xfa000000,lgkm,
            0xd5418007,0x001a0c04+base+(base<<18),
            0xd5418008,0x001c0b05+(base<<9)+(base<<18),
            0xf4241a80|(base>>1),0xfa000040,lgkm,
            0xd5410009,107u|(264u<<9)|(263u<<18),0x7e160f09});
        const unsigned load = code.size();
        code.insert(code.end(),{0xe0002000,0x80060b0b,vm,0x7c1d00f9,0x8606000b});
        return load;
    };
    const unsigned a = arm(0);
    const unsigned jump = code.size();
    code.push_back(0xbf820000);
    code[9] += code.size()-10;
    const unsigned b = arm(16);
    const unsigned join = code.size();
    code[jump] += join-jump-1;
    code.insert(code.end(),{0xbefe041e,0xf800180f,0x0b0b0b0b,0xbf810000});
    const auto stage = lower(code);
    check(stage.buffers.size() == 1);
    const auto& view = stage.buffers[0];
    check(view.descriptor == DescriptorRef{-1,24} && view.formatted_words == 1 &&
          !view.formatted_offset && !view.base_offset && view.extent == 4 && view.typed == TypedFormat::none);
    check(stage.source.contains("word108_0 = (p20) && r104 < shape0.y ? data0[r104 * shape0.x + 0u] : 0u;") &&
          stage.source.contains("word200_0 = (!p20) && r196 < shape0.y ? data0[r196 * shape0.x + 0u] : 0u;") &&
          stage.source.contains("rdna_compare(word108_0, 0u, 14u)") &&
          stage.source.contains("rdna_compare(word200_0, 0u, 14u)") &&
          stage.source.contains("join220_11 = !p20 ? word200_0 : word108_0;"));

    // The compare consumes the waited word without killing it. A later
    // round still sees that word, then a new v11 definition wins at join.
    auto later = code;
    for (unsigned end : {join,jump})
        later.insert(later.begin()+end,{0x7e0e470b,0x7e160307});
    later[9] += 2;
    later[jump+2] += 2;
    const auto extended = lower(later);
    check(extended.source.contains("rint(as_type<float>(word108_0))") &&
          extended.source.contains("rint(as_type<float>(word208_0))") &&
          extended.source.contains("join236_11 = !p20 ? r232 : r132"));

    for (unsigned x : {a,b}) {
        for (auto [offset,value] : std::initializer_list<std::pair<int,Word>>{
            {-2,106u|(264u<<9)|(263u<<18)}, // wrong half of the scalar pair
            {-2,107u|(263u<<9)|(264u<<18)}, // changed index operands on one route
            {-1,0x7e140f09}, // no conversion into v11
            {-1,0x7e160f07}, // v7 is live, but does not hold the final MAD result
            {0,0xe0002004}, {0,0xe0042000}, // displacement, XY
            {1,0x80020b0b}, {1,0x80060a0b}, {1,0x80060b0a}, {1,0x00060b0b},
            {2,vm+1}, {2,lgkm}, {2,0x7e00030b}, {4,0x8606000a}}) {
            auto bad = code;
            bad[x+offset] = value;
            reject(bad,a*4);
        }
    }
    // Corrupt just the encoding after decode. The peer must be checked
    // before the first load can claim the common view.
    for (unsigned index : {b-1,b,b+3}) {
        auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
        for (auto& op : program.instructions)
            if (op.programCounter == index*4) op.rawWords[index == b-1 ? 0 : 1] ^= 1;
        try { (void)pixel_msl(program); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte "+std::to_string(a*4))) throw;
            continue;
        }
        throw std::runtime_error("accepted stale peer source");
    }
    for (bool alternate : {false,true}) {
        auto branch = code;
        const unsigned end = alternate ? join : jump;
        branch.insert(branch.begin()+end,0xbf880000); // extra EXECZ before the route ends
        branch[alternate ? jump : 9]++;
        reject(branch,end*4);
    }
    auto bad = code;
    bad[b-13] = 0xf4280608; // the second quad would overwrite the entry view
    reject(bad,a*4);
    bad = code;
    bad.insert(bad.begin()+jump,{0xf4240980,0xfa000088,lgkm});
    bad[9] += 3;
    reject(bad,jump*4); // no coverage for a later child

    PixelRequest request;
    request.users.resize(30);
    request.users[12] = 0x1000;
    request.users[13] = 16u<<16;
    request.users[14] = 1;
    request.users[15] = 0x4dfac;
    request.users[24] = 0x4000;
    request.users[25] = 4u<<16;
    request.users[26] = 3;
    request.users[27] = 0x14204;
    request.users[28] = 0x2000;
    std::array<Word,1> vote{};
    std::array<Word,4> parent{0x3000,16u<<16,5,0x4dfac}, quad{};
    std::array<Word,2> pair{};
    std::array<uint8_t,12> records{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    Snapshot memory[]{{0x1000,bytes(vote)},{0x2030,bytes(parent)},{0x3000,bytes(quad)},
                      {0x3040,bytes(pair)},{0x4000,records}};
    request.memory = memory;
    auto resolve = [&](const auto& plan) {
        const auto bound = archive_graphics::bind(plan.reads,request.users,request.memory);
        const auto& buffer = plan.buffers.at(0);
        const auto words = descriptor<4>(buffer.descriptor,plan.reads,bound,request.users);
        return indexed_view(buffer,words,request.memory);
    };
    auto invalid = [&](const auto& plan, std::string_view why) {
        try { resolve(plan); }
        catch (const Error& e) { check(std::string_view(e.reason) == why); return; }
        throw std::runtime_error("accepted invalid formatted view");
    };
    const auto resolved = resolve(stage);
    check(resolved.bytes.data() == records.data() && resolved.records == 3 && resolved.stride == 4);
    memory[4].data = std::span(records).first(11);
    invalid(stage,"missing_range");
    memory[4].data = records;
    request.users[27] = 0x40fac;
    invalid(stage,"unsupported_buffer_control");
    request.users[27] = 0x4dfac;
    invalid(stage,"buffer_bounds"); // X still needs a complete RGBA record
    request.users[27] = 0x14204;
    request.users[26] = 0;
    invalid(stage,"buffer_bounds");
    request.users[26] = 0x40000000;
    invalid(stage,"buffer_bounds");
    request.users[26] = 3;
    request.users[24] += 4;
    invalid(stage,"missing_range");
    request.users[24] -= 4;

    // Specialization must not touch the skipped route's absent s8:11.
    for (bool first : {false,true}) {
        auto fixed = code;
        fixed[(first ? b : a)+1] = 0x80020b0b;
        vote[0] = first ? 0x3f800000 : 0;
        const auto selected = lower(fixed,request);
        check(selected.buffers.size() == 1 && selected.buffers[0].descriptor == DescriptorRef{-1,24});
        check(selected.source.contains(first ? "word108_0" : "word200_0") &&
              !selected.source.contains(first ? "word200_0" : "word108_0"));
        check(resolve(selected).bytes.data() == records.data());
        vote[0] ^= 0x3f800000;
        invalid(selected,"stale_scalar_predicate");
        invalid(lower(fixed,request),"invalid_indexed_buffer"); // the missing view is now live
    }
}
