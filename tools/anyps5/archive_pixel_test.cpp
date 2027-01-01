#include "archive_pixel.hpp"
#include <bit>
#include <cmath>
#include <cstdio>
#include <cfloat>
#include <source_location>
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

static void check(bool condition, std::source_location site = std::source_location::current()) {
    if (!condition)
        throw std::runtime_error("pixel translation mismatch at line " + std::to_string(site.line()));
}

static void reject(std::span<const uint32_t> code, unsigned mode) {
    try {
        pixel_msl(RdnaInstructionDecoder{}.Decode(code),mode);
    } catch (const std::invalid_argument&) { // malformed modifier rejected by decoder
        return;
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted unsupported pixel program");
}

// Inspect the generated requests and component routing without a device.
static void resource_reads() {
    auto translate = [](std::initializer_list<uint32_t> code) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    };
    auto stage = translate({0x7e080281,0x7e0a0281,0xf0000a08,4,0xbf8c3f70,
                            0xf800180f,0x01000100,0xbf810000});
    check(stage.samples.size() == 1 && stage.samples[0].load &&
          stage.samples[0].image == DescriptorRef{-1,0} && !stage.source.contains("sampler") &&
          stage.source.contains("all(xy8 < uint2(image0.get_width(), image0.get_height()))") &&
          stage.source.contains("image0.read(xy8, 0u)") &&
          stage.source.contains("uint4(as_type<uint>(texel8.y), as_type<uint>(texel8.w)"));

    // On a 2x2 texture with alpha rows [10,20], [30,40], UV=(.5,.5)
    // gathers 30,40,20,10. The offset (-1,+1) clamps all taps to 30.
    stage = translate({0x7e0602ff,0x013f,0x7e0802f0,0x7e0a02f0,
                       0xf15c0808,0x00400003,0xbf8c3f70,0xf800180f,0x03020100,0xbf810000});
    check(stage.samples.size() == 1 && stage.samples[0] == Sample{{-1,0},{-1,8}} &&
          stage.source.contains("uint2(r0, r0 >> 8u) & 63u) ^ 32u) - 32"));
    size_t pos = 0;
    for (auto corner : {"0,1","1,1","1,0","0,0"}) {
        auto tap = std::string("texel16Origin + int2(") + corner +
                   "), int2(0), texel16Size - 1)), 0u).w";
        pos = stage.source.find(tap,pos);
        check(pos != std::string::npos);
        pos += tap.size();
    }
    // Same physical image registers, different reaching definitions.
    stage = translate({0x7e0802f0,0x7e0a02f0,0xf40c1808,0xfa000020,0xf4081408,0xfa000050,
                       0xbf8cc07f,0xf09c0108,0x02980004,0xbf8c3f70,
                       0xf40c1808,0xfa000080,0xbf8cc07f,0xf09c0108,0x02980004,0xbf8c3f70,
                       0xf800180f,0,0xbf810000});
    check(stage.samples.size() == 2 && stage.samples[0] == Sample{{0,0},{1,0}} &&
          stage.samples[1] == Sample{{2,0},{1,0}});
    // A loaded V# and a direct user word must not alias either new slot.
    stage = translate({0xf4080208,0xfa000030,0xbf8cc07f,0x7e080200,
                       0xe030200c,0x80020404,0xbf8c3f70,0xf800180f,0x04040404,0xbf810000});
    check(stage.buffers.size() == 1 && stage.reads.size() == 1 && stage.user_words == 1);
    const auto& b = stage.buffers[0];
    check(b.descriptor == DescriptorRef{0,0} && b.extent == 16 && !b.formatted_words &&
          b.slot != b.shape_slot && stage.source.contains("r12 < shape0.y ? data0[r12 * shape0.x + 3u] : 0u"));
    for (auto slot : {b.slot,b.shape_slot})
        check(slot != stage.user_slot && slot != stage.reads[0].slot);
}

static void filtered_scalar_read() {
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f, reject_all = 0x85ea807e;
    // Independent s40 load followed by two position-dependent masks on
    // saved EXEC. Both empty edges skip the VCC load and its consumer.
    const std::vector<Word> code{
        0xf4200a00,0xfa0008f0,wait,
        0xbe98047e,0xbefe0a7e,0x7e000280,
        0x7d840480,0x8a986a18,0xbf84000d,0xbefe0a18,
        0x7d840680,0x8a986a18,0xbf840009,0xbefe0a18,
        0xf4201a80,0xfa0008e4,wait,0x7e00026a,0xbefe0418,
        0xf800180f,0,0xbf810000,0xbefe0480,0xf8001c00,0,0xbf810000};
    std::array<uint8_t,2304> data{};
    Snapshot memory{0x2000,data};
    const std::map<unsigned,Word> registers{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0x302},{0xa1b4,0x302},{0xa1b6,0},
        {0x2c0b,4u<<1},{0x2c0c,0x2000},{0x2c0d,16u<<16},{0x2c0e,144},{0x2c0f,0x4dfac}};
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (registers.contains(reg)) return registers.at(reg);
        return {};
    };
    auto request = draw_pixel_request(get,{});
    request.resources(get,{&memory,1});
    auto lower = [&](const auto& words) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(words),request);
    };
    const auto stage = lower(code);
    check(stage.reads.size() == 1 && stage.reads[0].offset == 2288);
    check(stage.source.contains("p44 = p28 &&") &&
          stage.source.contains("p44 ? b0[569] : 0u") &&
          stage.source.contains("if (!p44) discard_fragment();"));
    auto bind_stage = [&]{ return archive_graphics::bind(stage.reads,request.users,request.memory); };
    check(bind_stage().front().data.size() == 2292);
    auto invalid = [&](const auto& words) {
        try { lower(words); }
        catch (const std::runtime_error&) { return; }
        catch (const Error&) { return; }
        check(false);
    };
    auto stale = [&] {
        invalid(code);
        try { bind_stage(); check(false); }
        catch (const Error&) {}
    };
    request.verified_draw = false;
    invalid(code);
    request.verified_draw = true;
    request.users.pop_back();
    stale();
    request.users.push_back(0x4dfac);
    request.memory = {};
    stale();
    memory.data = std::span(data).first(2279);
    request.memory = {&memory,1};
    stale();
    memory.data = data;
    request.users[2] = 142;
    stale();
    request.users[2] = 144;
    request.users[0] += 16;
    stale();
    request.users[0] -= 16;
    const Snapshot overlap[]{memory,{0x2000+2276,std::span(data).subspan(2276,4)}};
    request.memory = overlap;
    stale();
    request.memory = {&memory,1};
    auto exact = code;
    exact[1] = 0xfa0008e4;
    memory.data = std::span(data).first(2280);
    check(lower(exact).reads.size() == 1);
    memory.data = std::span(data).first(2279);
    invalid(exact);
    memory.data = data;
    auto bad = code;
    bad[8] += 2;
    bad[12] += 2;
    bad.insert(bad.begin()+16,{0xd5410004,256 | 256<<9 | 256<<18});
    check(lower(bad).reads.size() == 1); // independent MAD before wait
    bad[17] = 106 | 256<<9 | 256<<18;
    invalid(bad); // MAD consumes pending VCC
    bad = code;
    request.users = {0x2000,16u<<16,144,0x4dfac,0x2000,16u<<16,144,0x4dfac};
    bad[14] = 0xf4201a82; // different root with identical descriptor bytes
    invalid(bad);
    bad = code;
    bad[1] = 0xfa00083c; // only 2112 bytes bound, even with a full snapshot
    invalid(bad);
    bad = code;
    bad[16] |= 0x100; // pending at use
    invalid(bad);
    bad = code;
    bad[14] = 0xf4200600; // overwrite filtered save
    invalid(bad);
    bad = code;
    bad.insert(bad.begin()+3,0xbe810380); // clobber a descriptor word
    invalid(bad);
    bad = code;
    bad.erase(bad.begin(),bad.begin()+3);
    invalid(bad);
    request.users.clear();
    request.memory = {};
    for (unsigned filter : {3u,7u}) {
        auto empty = bad;
        empty[filter] = reject_all;
        const auto skipped = lower(empty);
        check(skipped.reads.empty() && !skipped.source.contains("[[buffer("));
    }
}

static void uniform_scalar_branches() {
    using namespace ps5::gpu;
    using Code = std::vector<Word>;
    constexpr Word wait = 0xbf8cc07f, load = 0xf4200a00, raw = 0xf4080a04;
    const Code direct{
        load,0xfa000004,wait,             // s40 = buffer(s0)[1]
        0x7c0900f9,0x86860028,            // VCC = s40 > 0
        0xbea80381,0xbf860003,            // reuse s40, skip on VCCZ
        raw,0xfa000010,wait,              // s40:43 = *(s8:9 + 16)
        0x7e000228,0xf800180f,0,0xbf810000
    };
    Word descriptor[]{0x2000,16u<<16,1,0x4dfac};
    Word data[4]{};
    const std::array<uint8_t,16> payload{42};
    const Snapshot memory[]{
        {0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}},
        {0x3010,payload}};
    auto lower = [](const Code& code, const PixelRequest& request) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code),request);
    };
    auto invalid = [&](const Code& code, const PixelRequest& request, unsigned index) {
        try { lower(code,request); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte " + std::to_string(index*4))) throw;
            return;
        }
        throw std::runtime_error("accepted unproven pixel scalar path");
    };
    PixelRequest request;
    request.formats = 9;
    for (unsigned form : {0u,1u,2u}) {
        const bool indirect = form != 0, wide = form == 2;
        Code code = direct;
        if (indirect) {
            code[0] |= 16; // descriptor in s32:35
            code.insert(code.begin(),{0xf4080800,0xfa000000,wait});
        }
        if (wide) {
            code[3] = 0xf4280a10;
            code[4] = 0xfa000000;
            code[6] = 0x7c1a56f9; // 0 != s43
            code[7] = 0x86860080;
        }
        for (Word bits : {0u,0x80000000u,1u,0xbf800000u,0x7f800000u,0x7fc00000u}) {
            const auto x = std::bit_cast<float>(bits);
            const bool active = wide ? 0.f != x : x > 0.f;
            std::ranges::fill(data,active ? 0u : 0x3f800000u);
            data[wide ? 3 : 1] = bits;
            Word users[]{0x1000,0,0,0,0,0,0,0,active ? 0x3000u : 0u,0};
            if (!indirect) std::ranges::copy(descriptor,users);
            request.resources([&](Word reg) -> std::optional<Word> {
                if (reg == 0x2c0b) return 10u << 1;
                return users[reg-0x2c0c];
            },std::span(memory).first(active ? 3 : 2));
            auto ps = lower(code,request);
            const auto buffers = archive_graphics::bind(ps.reads,request.users,request.memory);
            check(ps.reads.size() == 1u+indirect+active && buffers.size() == ps.reads.size());
            const auto& predicate = ps.reads[indirect].predicate;
            check(predicate && predicate->expected == active && predicate->word == (wide ? 3 : 0));
            check(ps.source.contains("[[buffer(8)]]") == active &&
                  ps.source.contains(active ? "b8[0];" : "1u;"));
            if (active) check(buffers.back().data.data() == payload.data());
            data[wide ? 3 : 1] = active ? 0u : 1u;
            try { archive_graphics::bind(ps.reads,request.users,request.memory); check(false); }
            catch (const Error& e) { check(std::string_view(e.reason) == "stale_scalar_predicate"); }
        }
    }
    std::ranges::copy(descriptor,request.users.begin());
    request.users[8] = 0x3000;
    request.memory = memory;
    data[1] = 1;
    auto arm = direct;
    arm[2] |= 0x100;
    invalid(arm,request,3); // pending predicate
    arm = direct;
    arm[9] |= 0x100;
    invalid(arm,request,10); // pending surviving load
    for (Word reg : {106u,107u}) {
        arm = direct;
        arm[5] = 0xbe800381 | (reg << 16);
        invalid(arm,request,6);
    }
    arm = direct;
    arm[3] = 0x7c0850f9; // 0 > s40
    arm[4] = 0x86860080;
    invalid(arm,request,7);
    arm = direct;
    arm[4] |= 0x200000; // negated source
    invalid(arm,request,7);
    arm = direct;
    arm.insert(arm.begin()+6,{0x7c0900f9,0x86860028}); // VCC replaced using the new s40
    invalid(arm,request,9);
    arm = direct;
    arm.insert(arm.begin()+6,0xbe982480); // EXEC &= 0, scalar execution continues
    invalid(arm,request,8);
    arm = direct;
    arm.insert(arm.begin()+6,0xbf860004); // nested, same reaching comparison
    check(lower(arm,request).reads.size() == 2);
    data[1] = 0;
    check(lower(arm,request).reads.size() == 1);
    arm = direct;
    arm.insert(arm.begin()+6,{load,0xfa000004});
    invalid(arm,request,12); // skipped wait cannot retire earlier s40
    request.memory = {};
    invalid(direct,request,7);
}

static void scalar_bit_test() {
    using ps5::gpu::Word;
    using Code = std::vector<Word>;
    auto lower = [](const Code& code) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    };
    auto invalid = [&](const Code& code, unsigned pc) {
        try { lower(code); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " ")) throw;
            return;
        }
        throw std::runtime_error("accepted invalid scalar bit test");
    };

    // Independent inline encodings and bit positions, including 32, 64, -1 and -16.
    struct Case { Word encoding, bit; };
    for (auto [encoding,bit] : {Case{128,0}, Case{141,13}, Case{159,31}, Case{160,0},
                               Case{192,0}, Case{193,31}, Case{208,16}}) {
        for (Word value : {0u,8192u,0x80000001u,0xffffdfffu,0xffffffffu}) {
            // Overwrite s40 after the comparison. CSELECT must use the captured SCC.
            const auto stage = lower({0xbea803ff,value,0xbf0c0028u | (encoding << 8),0xbea80380,
                                      0x85298182,0x7e000229,0xf800180f,0,0xbf810000});
            const auto prefix = "bool p8 = (" + std::to_string(value) + "u & ";
            const auto pos = stage.source.find(prefix);
            check(pos != std::string::npos);
            const auto mask = std::stoul(stage.source.substr(pos+prefix.size()));
            check(mask == (1u << bit));
            check(stage.source.contains(prefix + std::to_string(mask) + "u) == 0u;") &&
                  stage.source.contains("uint p16 = p8 ? 2u : 1u;"));
            check(((value & mask) == 0) == (((value >> bit) & 1u) == 0));
        }
    }
    Code branch{0x7e000280,0xbf0c8d05,0xbf840001,0x7e000281,0xf800180f,0,0xbf810000};
    const auto stage = lower(branch);
    check(stage.user_words == 6 && !stage.specialized() &&
          stage.source.contains("bool p4 = (user_data[5] & 8192u) == 0u;") &&
          stage.source.contains("join16_0 = p4 ? r12 : r0;"));
    for (Word changed : {1u,0x100u,0x10000u}) {
        auto program = RdnaInstructionDecoder{}.Decode(branch);
        program.instructions[1].rawWords[0] ^= changed; // decoded operands or opcode disagree
        try { pixel_msl(program,9); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains("at byte 4 "));
            continue;
        }
        throw std::runtime_error("accepted conflicting scalar bit test encoding");
    }
    for (Word bad : {0xbf0c8d28u,0xbf0c8d6au,0xbf0c8d80u,0xbf0c0105u,0xbf0cf005u}) {
        branch[1] = bad; // undefined SGPR, VCC, inline word, register index, float index
        invalid(branch,4);
    }

    Code loaded{0xf4200a00,0xfa000004,0xbf8cc07f,0xbf0c8d28,
                0x85298182,0x7e000229,0xf800180f,0,0xbf810000};
    check(lower(loaded).source.contains("bool p12 = (b0[1] & 8192u) == 0u;"));
    loaded[2] |= 0x100;
    invalid(loaded,12);
    loaded.insert(loaded.begin(),0xbea80381); // pending load hides the old s40
    invalid(loaded,16);
}

static void indexed_bit_skip() {
    using namespace ps5::gpu;
    // Root -> pointer pair -> predicate word. A separate mandatory x4
    // supplies the descriptor. The skipped edge keeps v0's entry value.
    constexpr Word wait = 0xbf8cc07f;
    const std::vector<Word> code{
        0xf4040800,0xfa000008,0xf4080201,0xfa000010,wait,
        0xf4000a10,0xfa000004,wait,0x7e080281,0x7e000282,
        0xbf0c8528,0xbf840003,0xe0302008,0x80020004,0xbf8c3f70,
        0xf800180f,0,0xbf810000};
    Word pointer[]{0x2000,0}, value = 0;
    Word desc[]{0x4000,16u<<16,2,0x4dfac};
    Word data[]{1,2,3,4,5,6,77,8};
    auto bytes = [](auto& v) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&v),sizeof(v));
    };
    Snapshot memory[]{{0x1008,bytes(pointer)},{0x2004,bytes(value)},
                      {0x3010,bytes(desc)},{0x4000,bytes(data)}};
    PixelRequest request;
    request.formats = 9;
    request.users = {0x1000,0,0x3000,0};
    request.memory = memory;
    auto lower = [&](const auto& words) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto rejected = [](std::string_view reason, auto f) {
        try { f(); } catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid indexed guard evidence");
    };
    for (Word bits : {0u,31u,32u,33u,0xffffffdfu,0xffffffffu}) {
        value = bits;
        const bool skip = (bits >> 5) & 1;
        request.memory = std::span(memory).first(skip ? 3 : 4);
        const auto stage = lower(code);
        check(stage.specialized() && stage.buffers.size() == !skip);
        auto bind_stage = [&]{ return archive_graphics::bind(stage.reads,request.users,request.memory); };
        const auto bound = bind_stage();
        if (skip) {
            check(!stage.source.contains("data0") && stage.source.contains("uint4(r36, r36, r36, r36)"));
        } else {
            const auto& b = stage.buffers.front();
            check(b.descriptor == DescriptorRef{1,0} && b.extent == 12 &&
                  stage.source.contains("r32 < shape0.y ? data0[r32 * shape0.x + 2u] : 0u") &&
                  stage.source.contains("uint4(word48_0, word48_0, word48_0, word48_0)"));
            auto view = [&] {
                return indexed_view(b,descriptor<4>(b.descriptor,stage.reads,bound,request.users),request.memory);
            };
            const auto v = view();
            check(v.records == 2 && v.stride == 16 && v.bytes[v.stride+8] == 77);
            request.memory = std::span(memory).first(3);
            rejected("missing_range",view);
            request.memory = memory;
            memory[3].data = bytes(data).first(31);
            rejected("missing_range",view);
            memory[3].data = bytes(data);
            desc[1] = 8u<<16;
            rejected("buffer_bounds",view);
            desc[1] = 16u<<16;
        }
        value ^= 32;
        rejected("stale_scalar_predicate",bind_stage);
    }
    value = 0;
    request.memory = std::span(memory).first(1);
    rejected("missing_range",[&]{ lower(code); });
    request.memory = memory;
    memory[1].data = bytes(value).first(3);
    rejected("missing_range",[&]{ lower(code); });
    memory[1].data = bytes(value);
    const Snapshot overlap[]{memory[0],memory[1],memory[1]};
    request.memory = overlap;
    rejected("overlapping_snapshot",[&]{ lower(code); });
    request.memory = memory;
    auto quad = code;
    quad.insert(quad.begin()+8,{0xbe98047e,0xbefe0a7e});
    quad.insert(quad.end()-3,0xbefe0418);
    check(lower(quad).buffers.size() == 1);
    value = 32;
    check(lower(quad).buffers.empty());
    value = 0;
    auto invalid = [&](const auto& program, unsigned pc) {
        try { pixel_msl(program,request); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " "));
            return;
        }
        throw std::runtime_error("accepted invalid indexed bit skip");
    };
    auto decode = [](const auto& words){ return RdnaInstructionDecoder{}.Decode(words); };
    request.memory = {};
    invalid(decode(code),48);
    request.memory = memory;
    auto bad = decode(code);
    bad.instructions.at(9).source0.reg = 0;
    invalid(bad,48);
    auto changed = code;
    changed[13] ^= 1; // undefined index on the loaded edge
    invalid(decode(changed),48);
    value = 32;
    check(lower(changed).buffers.empty()); // no index read on bypass
    value = 0;
    changed = code;
    changed[11] += 1; // branch target disagrees with the decoded offset below
    bad = decode(changed);
    bad.instructions.at(8).branchTarget = 60;
    invalid(bad,44);
    changed = code;
    changed[14] |= 1; // pending result at the shared export
    invalid(decode(changed),60);
    changed = code;
    changed[7] |= 0x100; // pending guard
    invalid(decode(changed),40);
    changed = code;
    changed.insert(changed.begin()+11,0xbf070380); // intervening SCC writer
    invalid(decode(changed),52);
}

static void unsigned_scalar_skips() {
    using namespace ps5::gpu;
    using Code = std::vector<Word>;
    constexpr Word wait = 0xbf8cc07f, branch = 0xbf840003;
    const Word descriptor[]{0x2000,16u<<16,1,0x4dfac};
    Word words[4]{};
    const std::array<uint8_t,32> payload{42};
    Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}},
        {0x2000,{reinterpret_cast<const uint8_t*>(words),sizeof(words)}},
        {0x3010,payload}};
    PixelRequest request;
    request.formats = 9;
    auto lower = [&](const Code& code) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code),request);
    };
    auto invalid = [&](const Code& code, unsigned pc) {
        try { lower(code); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte " + std::to_string(pc))) throw;
            return;
        }
        throw std::runtime_error("accepted invalid unsigned skip");
    };
    // First define the result for the taken edge. The fallthrough loads
    // over it and a shared consumer observes exactly the surviving word.
    const Code arm{0xbea80381,branch,0xf40c0a04,0xfa000010,wait,
                   0x7e000228,0xf800180f,0,0xbf810000};
    for (unsigned form : {0u,1u,2u,3u}) {
        Code code;
        if (form == 0) code = {0xbf070580}; // 0 != user s5
        if (form == 1) code = {0xf4201a80,0xfa000004,wait,0xbf08806a}; // VCC low > 0
        if (form == 2) code = {0xf4241a80,0xfa000004,wait,0xbf076b80}; // 0 != VCC high
        if (form == 3) code = {0xf4080800,0xfa000000,wait,0xf4201a90,0xfa000004,
                               wait,0xbf076a80}; // indirect V#, 0 != VCC low
        const unsigned bytes = form == 2 ? 8 : form == 3 ? 16 : 32;
        const bool buffer = form == 1 || form == 2;
        auto selected = arm;
        if (buffer) {
            selected[2] = form == 1 ? 0xf42c0a04 : 0xf4240a04;
            selected[3] = 0xfa000000;
        } else if (form == 3) selected[2] = 0xf4080a04;
        code.insert(code.end(),selected.begin(),selected.end());
        for (Word value : {0u,1u,0x80000000u,0xffffffffu}) {
            const bool active = value != 0;
            request.users = {0x1000,0,0,0,0,value};
            if (form != 3) std::ranges::copy(descriptor,request.users.begin());
            std::ranges::fill(words,Word(!active));
            words[form == 2 ? 2 : 1] = value;
            request.memory = std::span(memory).first(form ? 2 : 0);
            const auto stage = lower(code);
            const auto copy = stage;
            check(copy.reads.data() != stage.reads.data() || stage.reads.empty());
            check(stage.specialized() && stage.reads.size() == (form != 0)+(form == 3)+unsigned(active));
            check(stage.source.contains(active ? " = b8[0];" : " = 1u;"));
            auto bind_stage = [&] { return archive_graphics::bind(copy.reads,request.users,request.memory); };
            if (active) {
                try { bind_stage(); check(false); } catch (const Error&) {}
                request.users.resize(8);
                if (buffer) request.users.insert(request.users.end(),{0x3010,16u<<16,2,0x4dfac});
                else request.users.insert(request.users.end(),{0x3000,0});
                request.memory = memory;
                memory[2].data = std::span(payload).first(bytes-1);
                try { bind_stage(); check(false); } catch (const Error&) {}
                memory[2].data = payload;
                const auto bound = bind_stage();
                check(bound.back().data.data() == payload.data() && bound.back().data.size() == bytes);
            } else check(bind_stage().size() == copy.reads.size());
            // The stale edge must fail before touching the old selected pointer.
            request.users.resize(6);
            if (!form) request.users[5] = !active;
            else words[form == 2 ? 2 : 1] = !active;
            try { bind_stage(); check(false); }
            catch (const Error& e) { check(std::string_view(e.reason) == "stale_scalar_predicate"); }
        }
    }
    // A bit test replaces the whole-word predicate. Even with user data
    // available, neither outcome authorizes speculative descriptor reads.
    Code replaced{0xbf070580,0xbf0c8d05};
    replaced.insert(replaced.end(),arm.begin(),arm.end());
    request.users = {0,0,0,0,0,1};
    invalid(replaced,16);
    request.users[5] = 8192;
    invalid(replaced,16);
    replaced.insert(replaced.begin()+2,0xbf070580);
    check(lower(replaced).reads.size() == 1); // new whole-word SCC reaches the branch
    request.users[5] = 0;
    check(lower(replaced).reads.empty());
    std::ranges::copy(descriptor,request.users.begin());
    words[1] = 1;
    Code code{0xf4201a80,0xfa000004,wait,0xbf08806a};
    code.insert(code.end(),arm.begin(),arm.end());
    auto bad = code;
    bad[2] |= 0x100;
    invalid(bad,12); // producer pending
    bad = code;
    bad[8] |= 0x100;
    invalid(bad,36); // selected result pending
    bad = code;
    bad[5] = 0xbf840001;
    invalid(bad,20); // target inside an instruction
    bad[5] = 0xbf84ffff;
    invalid(bad,20);
    bad = code;
    bad.insert(bad.begin()+3,0xbeea0480); // mask replaces both scalar words
    invalid(bad,16);
    bad = code;
    bad.insert(bad.begin()+4,0xbeea0480); // SCC already captured
    check(lower(bad).reads.size() == 2);
    bad = code;
    bad.insert(bad.begin()+4,0xbf078005); // a different, unresolved SCC writer
    request.users.resize(4);
    invalid(bad,28);
    request.memory = {};
    invalid(code,24);
    // A snapshot of just the issued DWORD proves control, but cannot
    // supply the direct buffer prefix required by the actual binding.
    words[1] = 0;
    Snapshot exact{0x2004,memory[1].data.subspan(4,4)};
    request.memory = {&exact,1};
    const auto skipped = lower(code);
    check(skipped.specialized() && skipped.reads.size() == 1);
    try { archive_graphics::bind(skipped.reads,request.users,request.memory); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
    Snapshot conflict[]{exact,memory[1]};
    request.memory = conflict;
    try { lower(code); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "overlapping_snapshot"); }
    request.memory = std::span(memory).first(2);
    bad = code;
    bad.insert(bad.begin()+5,{0xf4200b00,0xfa000000}); // s44 pending across skipped wait
    bad[11] = 0x7e00022c;
    invalid(bad,44);
    invalid({0xbf070580,branch,0xf40c0a04,0xfa000010,wait,0x7e000281,0xf800180f,0,0xbf810000},8);
}

static void mixed_pixel_controls() {
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f;
    Word descriptor[]{0x2000,16u<<16,1,0x4dfac};
    Word data[]{0,0x3f800000,0,1};
    const std::array<uint8_t,16> payload{42};
    const Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}},
        {0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
        {0x3010,payload}};
    PixelRequest request;
    request.formats = 9;
    request.users = {0x2000,16u<<16,1,0x4dfac,0,1,0,0,0x3000,0};
    request.memory = memory;
    // A floating vote guards the very load used by the SCC decision.
    // Reject the second specialization before probing that guarded word.
    const Word vote_first[]{
        0xf4200a00,0xfa000004,wait,0x7c0900f9,0x86860028,0xbf860003,
        0xf4241a80,0xfa000008,wait,0xbf076b80,0xbf840003,
        0xf4080a04,0xfa000010,wait,0x7e000228,0xf800180f,0,0xbf810000};
    try { pixel_msl(RdnaInstructionDecoder{}.Decode(vote_first),request); check(false); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains("unproven pixel scalar read path at byte 44")) throw;
    }

    // In the supported order SCC selects the descriptor for the float
    // predicate. Its child must remain untouched if either check fails.
    const Word scc_first[]{
        0xbf070580,0xbf840003,0xf4080800,0xfa000000,wait,
        0xf4200a10,0xfa000004,wait,0x7c0900f9,0x86860028,0xbf860003,
        0xf4080a04,0xfa000010,wait,0x7e000228,0xf800180f,0,0xbf810000};
    request.users[0] = 0x1000;
    request.users[1] = 0;
    const auto stage = pixel_msl(RdnaInstructionDecoder{}.Decode(scc_first),request);
    check(stage.reads.controls.size() == 1 && stage.reads.size() == 3 && stage.reads[1].predicate);
    auto bind_stage = [&]{ return archive_graphics::bind(stage.reads,request.users,request.memory); };
    check(bind_stage().back().data.data() == payload.data());
    auto fails = [&](std::string_view reason) {
        try { bind_stage(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == reason); }
    };
    request.users[5] = 0;
    request.users[0] = 0;
    request.memory = {};
    fails("stale_scalar_predicate");
    request.users[5] = 1;
    fails("invalid_scalar_pointer");
    request.users[0] = 0x1000;
    descriptor[3] = 0;
    request.memory = std::span(memory).first(1);
    fails("unsupported_buffer_control");
    descriptor[3] = 0x4dfac;
    request.memory = std::span(memory).first(2);
    data[1] = 0;
    fails("stale_scalar_predicate");
}

static void sampling() {
    // Generated e32 P1/P2 in v6:7. Export only G and A, packed twice.
    uint32_t uv[]{0xbefc030c,0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
                  0xf09c0a08,0x00400206,0xbf8c3f70,0x5e080702,
                  0xf8001c0f,0x404,0xbf810000};
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(uv),4);
    check(p.varyings[0] == 3 && !p.flat && p.m0 == 12 && p.samples.size() == 1 &&
          p.samples[0] == Sample{{-1,0},{-1,8}});
    check(p.source.contains("level(0.0f)") && p.source.contains("texel20.y") &&
          p.source.contains("texel20.w"));
    // NSA: the second coordinate register follows in a separate word.
    std::vector<uint32_t> nsa(std::begin(uv),std::end(uv));
    nsa[5] |= 2;
    nsa.insert(nsa.begin()+7,6); // use U for both components
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(nsa),4);
    check(!p.source.contains("in.attr0.y"));
    nsa[7] |= 256;
    reject(nsa,4);
    // Explicit LOD needs a defined third source register.
    std::vector<uint32_t> lod(std::begin(uv),std::end(uv));
    lod[5] = 0xf0900a08;
    reject(lod,4);
    lod.insert(lod.begin()+5,0x7e1002f2); // v8 = 1.0
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(lod),4);
    check(p.source.contains("level(as_type<float>(r20))"));

    // Fetch the image descriptor through a pointer in s16:17.
    std::vector<uint32_t> indirect(std::begin(uv),std::end(uv));
    indirect.insert(indirect.begin(),{0xf40c0008,0xfa000020,0xbf8cc07f});
    reject(indirect,4); // s16:17 cannot be user data with a 12-word bank
    indirect[3] = 0xbefc0312; // interpolation starts at s18
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(indirect),4);
    check(p.samples[0].image.load == 0 && p.samples[0].sampler.load == -1 && p.reads[0].raw &&
          p.reads[0].sgpr == 16 && p.reads[0].offset == 32 && p.reads[0].bytes == 32);
    indirect.erase(indirect.begin()+2); // unresolved image load
    reject(indirect,4);
    uv[3] ^= 256; // P2 must use the attribute channel from P1
    reject(uv,4);
    uv[3] ^= 256;
    uv[7] |= 1; // pending sample
    reject(uv,4);
    uv[7] ^= 1;
    uv[5] = 0xf0800a08; // implicit derivatives require WQM
    reject(uv,4);
    std::vector<uint32_t> quad(std::begin(uv),std::end(uv));
    quad.insert(quad.begin()+1,{0xbeea047e,0xbefe0a7e});
    quad.insert(quad.end()-3,0xbefe046a);
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(quad),4);
    check(p.source.contains("image0.sample") && !p.source.contains("level("));
    quad[1] = 0xbe9e047e; // save EXEC in s30:31 instead of VCC
    reject(quad,4); // wrong restore pair
    quad[quad.size()-4] = 0xbefe041e;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(quad),4).samples.size() == 1);
    quad.erase(quad.end()-4);
    reject(quad,4);

    uint32_t flat[]{0xbefc0300,0xc8020102,0xf800180f,0,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(flat),9);
    check(p.flat && p.varyings[0] == 2 && p.source.contains("in.attr0.y"));
    flat[1] ^= 2; // P10 is not a flat P0 fetch
    reject(flat,9);
}

static void multiple_samples() {
    // v2:3 hold screen coordinates. Read two images via the same indirect
    // sampler; consume the first before the second sample is retired.
    uint32_t code[]{
        0xf408080e,0xfa000010,0xbf8cc07f, // s_load_dwordx4 s[32:35], s[28:29], 16
        0x100c04f2,0x100e06f2,           // v6:7 = 1 * position.xy
        0xf09c0108,0x01000806,           // v8 = sample(... s0:7, s32:35).r
        0xf09c0208,0x01020906,           // v9 = sample(... s8:15, s32:35).g
        0xbf8c3f71,0x7e140308,           // vmcnt(1); v10 = v8
        0xbf8c3f70,0x3e141308,           // vmcnt(0); v10 += v8 * v9
        0x5e00150a,0xf8001c0f,0,0xbf810000
    };
    const auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),4);
    check(p.position && p.samples.size() == 2 && p.samples[0] == Sample{{-1,0},{0,0}} &&
          p.samples[1] == Sample{{-1,8},{0,0}} && p.source.contains("position.y") &&
          p.source.contains("image1.sample(state1") && p.source.contains("contract(off)"));
    // A pending image sample supersedes even a previously initialized v9.
    std::vector<uint32_t> overlap(std::begin(code),std::end(code));
    overlap.insert(overlap.begin()+7,0x7e1202f2);
    overlap.insert(overlap.begin()+11,{0xd541000a,264u | (262u << 9) | (265u << 18) | (21u << 27)});
    reject(overlap,4);
    overlap[10] = 0xbf8c3f70;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(overlap),4).samples.size() == 2);
    overlap[11] = 0xd557000a;
    overlap[12] = 242u | (265u << 9) | (128u << 18) | (2u << 29);
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(overlap),4).samples.size() == 2);
    overlap[10] = 0xbf8c3f71; // v9 is still pending
    reject(overlap,4);
    overlap[11] = 0x7e1448f9; // v10 = floor(v9) / 2
    overlap[12] = 0x0006c609;
    reject(overlap,4);
    overlap[10] = 0xbf8c3f70;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(overlap),4).samples.size() == 2);
    code[10] = 0x7e140309; // v9 remains pending
    reject(code,4);
}

static void floor_i32_mode() {
    // Only the FP32 input denormal bit controls preservation for this conversion.
    const uint32_t code[]{0x7e0202ff,0x807fffff,0x7e001b01,0xf800180f,0,0xbf810000};
    const auto program = RdnaInstructionDecoder{}.Decode(code);
    PixelRequest request;
    request.formats = 9;
    for (unsigned mode : {0u,0x10u,0x20u,0x30u,0xefu,0xffu}) {
        request.float_mode = mode;
        check(pixel_msl(program,request).source.contains(
            mode & 0x10u ? "rdna_floor_i32(r0, true)" : "rdna_floor_i32(r0, false)"));
    }
}

static void half_scale_floor() {
    // v5 is both a distinct source and, in the second run, the destination.
    uint32_t code[]{0x7e0a02ff,0,0x7e0048f9,0x0006c605,0xf800180f,0,0xbf810000};
    struct Case { float input, expected; };
    for (unsigned dst : {0u,5u}) {
        code[2] = 0x7e0048f9 | (dst << 17);
        code[5] = dst * 0x01010101u;
        for (Case t : {Case{1.75f,.5f}, Case{-.25f,-.5f}, Case{-1.25f,-1},
                       Case{0,0}, Case{-0.f,0}, Case{3,1.5f}, Case{-3,-1.5f},
                       Case{0x1.fffffep+0f,.5f}, Case{-0x1.000002p+1f,-1.5f},
                       Case{0x1p23f,0x1p22f}, Case{FLT_MAX,0x1.fffffep126f},
                       Case{INFINITY,INFINITY}, Case{-INFINITY,-INFINITY}, Case{NAN,NAN}}) {
            code[1] = std::bit_cast<uint32_t>(t.input);
            const auto program = RdnaInstructionDecoder{}.Decode(code);
            const auto* op = FindInstructionAtProgramCounter(program,8);
            check(op && op->op == RdnaOpcode::VFloorF32 && op->source0.reg == 5 &&
                  op->destination.reg == dst && op->destination.omod == 3);
            const float x = std::bit_cast<float>(code[1]);
            const float actual = x == 0 ? 0.f : std::ldexp(std::floor(x),-1);
            check(std::isnan(t.expected) ? std::isnan(actual) :
                  std::bit_cast<uint32_t>(actual) == std::bit_cast<uint32_t>(t.expected));
            const auto source = pixel_msl(program,9).source;
            check(source.contains("uint r0 = " + std::to_string(code[1]) + "u;") &&
                  source.contains("uint p8 = r0 & 0x7fffffffu;") &&
                  source.contains("uint r8 = p8 < 0x00800000u ? 0u : p8 > 0x7f800000u ? "
                                  "(r0 | 0x00400000u) : as_type<uint>((floor(as_type<float>(r0))) * 0.5f);") &&
                  source.contains("uint4(r8, r8, r8, r8)"));
        }
    }
    for (unsigned mode : {0x10u,0x20u,0x30u}) {
        PixelRequest request;
        request.formats = 9;
        request.float_mode = mode;
        try {
            pixel_msl(RdnaInstructionDecoder{}.Decode(code),request);
            check(false);
        } catch (const LoweringError&) {}
    }
    for (unsigned bit = 8; bit < 32; ++bit) {
        code[3] = 0x0006c605 ^ (1u << bit);
        reject(code,9);
    }
    code[3] = 0x00060605; // unscaled SDWA
    reject(code,9);
    code[3] = 0x0006c61f; // undefined v31
    reject(code,9);

    uint32_t plain[]{0x7e0002f2,0x7e004900,0xf800180f,0,0xbf810000};
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(plain),9).source.contains(
        "uint r4 = as_type<uint>(floor(as_type<float>(r0)));"));
}

static void median_negation() {
    constexpr uint32_t args = 242u | (256u << 9) | (128u << 18);
    constexpr uint32_t neg = 2u << 29;
    uint32_t code[]{0x7e0002ff,0,0xd5570000,args | neg,0xf800180f,0,0xbf810000};
    // Median of +1, -v0 and +0 with the destination reusing v0.
    for (float input : {-.5f,.5f,-1.f,0.f,-0.f,-INFINITY,INFINITY,NAN}) {
        code[1] = std::bit_cast<uint32_t>(input);
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
        check(source.contains("uint r0 = " + std::to_string(code[1]) + "u;") &&
              source.contains("uint r8 = med3_bits(1065353216u, (r0 ^ 0x80000000u), 0u);") &&
              source.contains("uint4(r8, r8, r8, r8)"));
    }
    for (unsigned flags = 1; flags < 256; flags <<= 1) {
        code[2] = 0xd5570000 | (flags << 8); // ABS, OP_SEL, reserved or CLAMP
        reject(code,9);
    }
    code[2] = 0xd5570000;
    for (unsigned mods = 1; mods < 32; ++mods) if (mods != 8) {
        code[3] = args | (mods << 27);
        reject(code,9);
    }
    for (auto operands : {128u | (256u << 9) | (242u << 18),
                          242u | (128u << 9) | (256u << 18),
                          242u | (287u << 9) | (128u << 18)}) {
        code[3] = operands | neg; // reordered sources or undefined v31
        reject(code,9);
    }
}

static void doubled_mad() {
    constexpr uint32_t regs = 256u | (257u << 9) | (258u << 18);
    constexpr uint32_t args = regs | (1u << 27) | (5u << 29);
    uint32_t code[]{0x7e0002ff,0,0x7e0202ff,0,0x7e0402ff,0,
                    0xd5410002,args,0xf800180f,0x02020202,0xbf810000};
    // Exact binary32 results, including a product rounding to one before
    // cancellation, and a cancellation that would overflow if scaled early.
    struct Case { float a,b,c,result; };
    for (Case t : {Case{.75f,-.5f,.125f,.5f}, Case{0,1,0,-0.f}, Case{-0.f,1,-0.f,0},
                   Case{0x1.000002p0f,0x1.fffffep-1f,-1,0},
                   Case{FLT_MAX,1,-FLT_MAX,0}, Case{FLT_MAX,1,0,-INFINITY},
                   Case{-INFINITY,1,1,INFINITY}, Case{INFINITY,0,0,NAN}, Case{1,2,NAN,NAN}}) {
        code[1] = std::bit_cast<uint32_t>(t.a);
        code[3] = std::bit_cast<uint32_t>(t.b);
        code[5] = std::bit_cast<uint32_t>(t.c);
        const auto program = RdnaInstructionDecoder{}.Decode(code);
        const auto* mad = FindInstructionAtProgramCounter(program,24);
        check(mad && mad->destination.reg == 2 && mad->destination.omod == 1);
        auto read = [&](const RdnaOperand& src) {
            check(src.reg < 3 && !src.absolute);
            float x = std::bit_cast<float>(code[2*src.reg+1]);
            return src.negate ? -x : x;
        };
        volatile float product = read(mad->source0) * read(mad->source1);
        const float actual = std::ldexp(product + read(mad->source2),mad->destination.omod);
        check(std::isnan(t.result) ? std::isnan(actual) :
              std::bit_cast<uint32_t>(actual) == std::bit_cast<uint32_t>(t.result));
        check(pixel_msl(program,9).source.contains(
            "r24 = as_type<uint>((-as_type<float>(r0) * as_type<float>(r8) + -as_type<float>(r16)) * 2.0f);"));
    }
    for (unsigned neg = 0; neg < 8; ++neg) if (neg != 5) {
        code[7] = regs | (1u << 27) | (neg << 29);
        reject(code,9);
    }
    for (auto bad : {args ^ (3u << 27), args ^ (2u << 27), args ^ (1u << 7)}) {
        code[7] = bad; // quadruple, half with NEG, undefined v128
        reject(code,9);
    }
    code[7] = args;
    for (auto bad : {0xd5410102u,0xd5410802u,0xd5418002u,0xd54b0002u}) {
        code[6] = bad; // ABS, OP_SEL, CLAMP, fused
        reject(code,9);
    }
}

static void arithmetic() {
    // GFX1010 generated e32 operands, then VOP3 abs -> negate -> clamp.
    uint32_t code[]{
        0x7e0002f2,0x7e0202f1,0x7e0402f0, // v0=1, v1=-.5, v2=.5
        0xd5418203,0x440a0300,             // v3 = saturate(v0 * -abs(v1) + v2)
        0x3e000501,0x56000501,             // MAC and fused MAC, old v0 destination
        0x40000501,0x3f000000,             // MADMK: literal is the multiplier
        0x5a000501,0x3f000000,             // FMAAK: literal is the addend
        0xf800180f,0x03020100,0xbf810000
    };
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    check(p.source.contains("saturate(as_type<float>(r0) * -abs(as_type<float>(r4)) + as_type<float>(r8))"));
    check(p.source.contains("as_type<float>(r4) * as_type<float>(r8) + as_type<float>(r0)"));
    check(p.source.contains("fma(as_type<float>(r4), as_type<float>(r8), as_type<float>(r20))"));
    check(p.source.contains("as_type<float>(r4) * as_type<float>(1056964608u) + as_type<float>(r8)"));
    check(p.source.contains("fma(as_type<float>(r4), as_type<float>(r8), as_type<float>(1056964608u))"));
    code[4] |= 1u << 27; // unimplemented output scale
    reject(code,9);
}

static void float_forms() {
    // llvm-mc gfx1010: SGPR literal, DWORD SDWA, e64 MAC, unary ops, MIN3.
    uint32_t code[]{
        0xbe9403ff,0x3e800000,0x7e0802f2,
        0x080a08f9,0x06862614,0x7e0c4ef9,0x00260604,0x7e0e4b06,
        0xd51f0004,0x42020f06,0x7e100b07,0x7e124908,0x7e144108,
        0xd551000b,0x04261104,0x7e18550b,0x7e1a670b,0x7e1c5d0b,
        0xf800180f,0x0e0d0c05,0xbf810000
    };
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    for (auto text : {"saturate(as_type<float>(1048576000u) - as_type<float>(r8))",
                      "log2(abs(", "exp2(", " * -as_type<float>(r28) + as_type<float>(r8)",
                      "float(as_type<int>(", " - floor(", "fmin(fmin(", "1.0f / ", "sqrt(", "rsqrt("})
        check(p.source.contains(text));
    code[4] ^= 2u << 16; // SDWA word selection, not whole DWORD
    reject(code,9);
    code[4] ^= 2u << 16;
    code[9] |= 1u << 31; // unsupported accumulator negate
    reject(code,9);
}

static void min3_negation() {
    // V_MIN3_F32 v5, v4, v5, v6. Preserve qNaN and both zero signs
    // through the float bitcasts and read the old v5 before replacing it.
    constexpr uint32_t sources = 260u | (261u << 9) | (262u << 18);
    uint32_t code[]{0x7e0802ff,0x7fc00000,0x7e0a02ff,0,0x7e0c02ff,0x80000000,
                    0xd5510005,sources,0xf800180f,0x05050505,0xbf810000};
    for (unsigned neg = 0; neg < 8; ++neg) {
        code[7] = sources | (neg << 29);
        const auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
        check(p.source.contains("uint r0 = 2143289344u;") && p.source.contains("uint r8 = 0u;") &&
              p.source.contains("uint r16 = 2147483648u;") && p.source.contains("uint4(r24, r24, r24, r24)"));
        auto arg = [&](unsigned index) {
            return std::string(neg & (1u << index) ? "-" : "") +
                   "as_type<float>(r" + std::to_string(8*index) + ")";
        };
        check(p.source.contains("uint r24 = as_type<uint>(fmin(fmin(" + arg(0) + ", " +
                                arg(1) + "), " + arg(2) + "));"));
    }
    code[6] |= 0x200u;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source.contains(
        "fmin(fmin(-as_type<float>(r0), -abs(as_type<float>(r8))), -as_type<float>(r16))"));

    for (auto first : {0xd5510805u,0xd5518005u,0xd5540005u}) {
        code[6] = first; // OP_SEL, clamp, negated MAX3
        reject(code,9);
    }
    code[6] = 0xd5510005;
    code[7] |= 1u << 27; // OMOD
    reject(code,9);
    for (unsigned shift : {0u,9u,18u}) {
        for (unsigned invalid : {128u,287u}) { // inline constant or undefined v31
            code[7] = (sources & ~(511u << shift)) | (invalid << shift) | (7u << 29);
            reject(code,9);
        }
    }
}

static void scaled_arithmetic() {
    // gfx1010 e32 SIN/COS, full-width SDWA MUL and e64 MAX3.
    uint32_t code[]{0xbf800000,0x7e006b02,0x7e026d03,0x100002f9,0x0606e600,
                    0xd5540000,0x040a0300,0xf800180f,0,0xbf810000};
    for (auto scale : {"0.5f","4.0f","2.0f"}) {
        auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
        check(p.source.contains("sinpi(2.0f * ") && p.source.contains("cospi(2.0f * ") &&
              p.source.contains("fmax(fmax(") &&
              p.source.contains(std::string("saturate((as_type<float>(r4) * as_type<float>(r8)) * ") + scale + ")"));
        code[4] -= 1u << 14;
    }
    code[0] |= 0x10; // reserved NOP bits
    reject(code,9);
}

static void scalar_and_vector_bits() {
    // Independently generated scalar constants and bit operations.
    uint32_t code[]{
        0xbe840381, 0xb005ffff, 0x92069788, 0xbe870b81, 0x8f088382,
        0x7e000204, 0x7e020205, 0x7e040206, 0x7e060207,
        0x36000008, 0x4a020281, 0xd54a0002, 0x040a0101,
        0xd5690003, 0x00020683, 0xf800180f, 0x03020100, 0xbf810000
    };
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code), 9);
    check(p.source.contains("= 1u;") && p.source.contains("= 4294967295u;") &&
          p.source.contains("= 2139095040u;") && p.source.contains("reverse_bits(1u)") &&
          p.source.contains("16u & r20") && p.source.contains("1u + r24") &&
          p.source.contains(" & ") && p.source.contains(" | (~") && p.source.contains("3u * r32"));
    code[0] = 0xbefc0381; // M0 is not a writable literal SGPR
    reject(code,9);
    code[0] = 0xbe840381;
    code[11] |= 0x8000; // VOP3 clamp on a bit operation
    reject(code,9);
    uint32_t pending[]{0xf4280100,0xfa000010,0xbe840380,0xbf8cc07f,0x7e000204,
                       0xf800180f,0,0xbf810000};
    reject(pending,9);
}

static void conversions() {
    uint32_t code[]{
        0x7e0002f2, 0x7e024700, 0x7e040f01, 0x7e061101, 0x7e080d02,
        0x7e0a4504, 0x7e0c42f9, 0x00160605, 0xd5570000, 0x040a0300,
        0xf800180f, 0x03020100, 0xbf810000
    };
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    check(p.source.contains("rint(") && p.source.contains("4294967296.0f ? 0xffffffffu") &&
          p.source.contains("isnan(") && p.source.contains("0x80000000u") &&
          p.source.contains("0x7fffffffu") && p.source.contains("float(r8)") &&
          p.source.contains("ceil(") && p.source.contains("trunc(-as_type<float>(") &&
          p.source.contains("med3_bits(r0, r4, r8)"));
    code[7] ^= 1u << 16; // partial SDWA source
    reject(code,9);
}

static void literal_xor() {
    // v1 = literal ^ v0, then overwrite v0 and consume v1 in place.
    uint32_t code[]{0x7e0002ff,0,0x3a0200ff,0,0x7e000280,0x3a0202ff,0xffffffff,
                    0xf800180f,0x01010101,0xbf810000};
    struct Case { uint32_t input, literal, expected; };
    for (Case c : {Case{0,0,0}, Case{0xffffffff,0xffffffff,0},
                   Case{0x80000000,0,0x80000000}, Case{0x3f800000,0x80000000,0xbf800000},
                   Case{0x7fc12345,0xffffffff,0x803edcba}, Case{0x80000000,0x7fa12345,0xffa12345}}) {
        code[1] = c.input;
        code[3] = c.literal;
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
        const auto start = source.find("uint r0 = ");
        check(start != std::string::npos);
        unsigned input, literal, mask;
        int end = 0;
        check(std::sscanf(source.c_str()+start,
            "uint r0 = %uu; uint r8 = %uu ^ r0; uint r16 = 0u; uint r20 = %uu ^ r8;%n",
            &input,&literal,&mask,&end) == 3 && end > 0);
        check(input == c.input && literal == c.literal && (input ^ literal) == c.expected &&
              (input ^ literal ^ mask) == ~c.expected);
    }

    auto conflict = [&](auto mutate) {
        auto program = RdnaInstructionDecoder{}.Decode(code);
        mutate(program.instructions.at(1));
        try { pixel_msl(program,9); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    conflict([](auto& i){ i.wordCount = 1; });
    conflict([](auto& i){ i.sourceCount = 3; });
    conflict([](auto& i){ i.opcodeId = 0x1c; });
    conflict([](auto& i){ i.rawWords[0] ^= 1; });
    conflict([](auto& i){ i.rawWords[0] ^= 1u << 9; });
    conflict([](auto& i){ i.rawWords[0] ^= 1u << 17; });
    conflict([](auto& i){ i.rawWords[0] ^= 1u << 25; });
    conflict([](auto& i){ i.rawWords[1] ^= 1; });
    conflict([](auto& i){ i.source0.absolute = true; });
    conflict([](auto& i){ i.source1.negate = true; });
    conflict([](auto& i){ i.destination.clamp = true; });
    conflict([](auto& i){ i.source2.kind = RdnaOperandKind::VccLo; });
    conflict([](auto& i){ i.destination2.kind = RdnaOperandKind::VccHi; });
    conflict([](auto& i){ i.source0.kind = RdnaOperandKind::VccLo; });
    code[2] |= 31u << 9;
    reject(code,9); // undefined v31

    // A literal neither consumes nor overwrites the live comparison.
    uint32_t live[]{0x7e0002f2,0x7c0600f0,0x3a0000ff,1,0x02020080,
                    0xf800180f,0x01010101,0xbf810000};
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(live),9).source.contains("(p4) ? r8 : 0u;"));

    uint32_t pending[]{0x7e080281,0x7e0a0281,0x7e000280,0xf0000108,4,0xbf8c3f71,
                       0x3a0000ff,0x80000000,0xbf8c3f70,0xf800180f,0,0xbf810000};
    reject(pending,9); // old v0 superseded by the outstanding image load
    pending[5] = 0xbf8c3f70;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(pending),9).source.contains("2147483648u ^ "));
}

static void vector_xor() {
    uint32_t vectors[]{0x7e000281,0x3a000100,0xf800180f,0,0xbf810000};
    const auto same = pixel_msl(RdnaInstructionDecoder{}.Decode(vectors),9).source;
    check(same.contains("uint r4 = r0 ^ r0;") && same.contains("uint4(r4, r4, r4, r4)"));

    // Export the result with a fresh destination or either input overwritten.
    uint32_t code[]{0x7e0002ff,0,0x7e0202ff,0,0x3a000300,0xf800180f,0,0xbf810000};
    struct Case { uint32_t x, y, expected; };
    for (Case c : {Case{0,0,0}, Case{0xffffffff,0,0xffffffff},
                   Case{0x80000000,0xffffffff,0x7fffffff}, Case{0x7fc12345,0x80000000,0xffc12345},
                   Case{0x7fa12345,0x7fc12345,0x00600000}}) {
        code[1] = c.x;
        code[3] = c.y;
        for (unsigned dst : {0u,1u,2u}) {
            code[4] = 0x3a000300 | (dst << 17);
            code[6] = dst * 0x01010101;
            const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
            const auto start = source.find("uint r0 = ");
            check(start != std::string::npos);
            unsigned x, y;
            int end = 0;
            check(std::sscanf(source.c_str()+start,
                "uint r0 = %uu; uint r8 = %uu; uint r16 = r0 ^ r8;%n",&x,&y,&end) == 2 && end > 0);
            check(x == c.x && y == c.y && (x ^ y) == c.expected &&
                  source.contains("uint4(r16, r16, r16, r16)"));
        }
    }

    auto conflict = [&](auto mutate) {
        auto program = RdnaInstructionDecoder{}.Decode(code);
        mutate(program.instructions.at(2));
        try { pixel_msl(program,9); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    conflict([](auto& i){ i.wordCount = 2; });
    conflict([](auto& i){ i.rawWords[0] ^= 256; });
    conflict([](auto& i){ i.source0.reg = 1; });
    conflict([](auto& i){ i.source1.reg = 0; });
    conflict([](auto& i){ i.source0.absolute = true; });
    conflict([](auto& i){ i.source1.negate = true; });
    conflict([](auto& i){ i.destination.clamp = true; });
    for (auto word : {0x3a04031fu,0x3a043f00u,0x3a040280u}) {
        code[4] = word; // undefined v31 on either side, or inline zero
        reject(code,9);
    }

    // An outstanding image load supersedes v0 even when the old value was defined.
    uint32_t pending[]{0x7e080281,0x7e0a0281,0x7e000280,0xf0000108,4,0xbf8c3f71,
                       0,0xf800180f,0,0xbf810000};
    for (auto word : {0x3a000900u,0x3a000104u}) {
        pending[6] = word;
        pending[5] = 0xbf8c3f71;
        reject(pending,9);
        pending[5] = 0xbf8c3f70;
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(pending),9).source;
        check(source.contains(word == 0x3a000900u ? "uint r24 = as_type<uint>(texel12.x) ^ r0;"
                                                  : "uint r24 = r0 ^ as_type<uint>(texel12.x);"));
    }
}

static void pixel_predicates() {
    uint32_t code[]{0x7e0002f2, 0x7c0600f0, 0x02020080, 0xf800180f, 0x01010101, 0xbf810000};
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    auto check_choice = [](const auto& source) {
        check(source.contains("bool p4 = rdna_compare(1056964608u, r0, 3u);") &&
              source.contains("(p4) ? r0 : 0u;"));
    };
    check_choice(p.source);
    std::vector<uint32_t> named{0x7e0002f2,0x7c0600f9,0x068684f0,
                                0xd5010001,0x00120080,0xf800180f,0x01010101,0xbf810000};
    check_choice(pixel_msl(RdnaInstructionDecoder{}.Decode(named),9).source);
    named.insert(named.begin()+3, 0xbe850380); // overwrite high mask word
    reject(named,9);
    code[1] = 0xbf800000; // undefined VCC
    reject(code,9);
}

static void quad_and_volume() {
    uint32_t code[]{
        0xbeea047e,0xbefe0a7e,0x7e0002f2,0x7e0202fa,0xff08f500,
        0x080202fa,0xff08a000,0xd5540502,0x04020301,
        0xf09c0110,0x00400000,0xbf8c3f70,0xbefe046a,0xf800180f,0,0xbf810000
    };
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    check(p.samples.size() == 1 && p.samples[0].volume && p.source.contains("texture3d<float>") &&
          p.source.contains("float3(") && p.source.contains("thread_index_in_quadgroup") &&
          p.source.contains("quad_shuffle(r8") && p.source.contains("fmax(fmax(abs("));
    code[4] ^= 1u << 24; // disabled bank
    reject(code,9);
    code[4] ^= 1u << 24;
    code[9] = 0xf0900110; // explicit LOD additionally needs v3
    reject(code,9);
}

static void user_data() {
    uint32_t code[]{0xf4280100,0xfa000010,0xbf8cc07f,0x7e000201,0xf800180f,0,0xbf810000};
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    check(p.user_words == 2 && p.reads.size() == 1 && p.user_slot != p.reads[0].slot &&
          p.source.contains("user_data[1]"));
    code[3] = 0x7e000220; // s32 is outside the direct user bank
    reject(code,9);
    code[3] = 0x7e000204; // s4 has been loaded
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
    check(!p.user_words && p.source.contains("b0[4]"));
    uint32_t interp[]{0xbefc0320,0x7e00021f,0xf800180f,0,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(interp),9);
    check(p.m0 == 32 && p.user_words == 32);
    interp[0] = 0xbefc031f; // s31 holds system data
    reject(interp,9);
}

static void pixel_pc() {
    const uint32_t unrelated[]{0x80000000,0x7e000280,0xf800180f,0,0xbf810000};
    reject(unrelated,9);
    const uint32_t code[]{0xbe801f00,0x800000ff,256,0x82010180,
        0xf4000300,0xfa000000,0xbf8cc07f,0x7e00020c,0xf800180f,0,0xbf810000};
    reject(code,9);
    const auto program = RdnaInstructionDecoder{}.Decode(code);
    std::array<uint32_t,130> allocation{};
    std::copy_n(code,std::size(code),allocation.begin()+64);
    allocation.back() = 42;
    for (uint64_t entry : {0x200001000ull,0xffffff00ull}) {
        const ps5::gpu::Snapshot memory[]{{entry-256,
            {reinterpret_cast<const uint8_t*>(allocation.data()),sizeof(allocation)}}};
        PixelRequest request{.formats=9,.memory=memory,.base=entry};
        const auto stage = pixel_msl(program,request);
        const auto bound = archive_graphics::bind(stage.reads,{},memory);
        check(bound.size() == 1 && bound.front().data[0] == 42);
        auto invalid = [&] {
            try { pixel_msl(program,request); }
            catch (const std::runtime_error&) { return; }
            check(false);
        };
        request.base -= 256;
        invalid();
        request.base = entry;
        const ps5::gpu::Snapshot truncated{entry-256,memory[0].data.first(sizeof(allocation)-1)};
        request.memory = {&truncated,1};
        invalid();
    }
}

// A generated WQM loop with a separate pre-loop copy. At the first
// split, v0 != 0 finishes successfully. Otherwise a float comparison
// removes the lane or it advances. Only successful lanes write 7.
static void carried_intersection() {
    using Code = std::vector<uint32_t>;
    const auto sop = [](unsigned op, unsigned dst, unsigned a, unsigned b) {
        return 0x80000000u | (op<<23) | (dst<<16) | (b<<8) | a;
    };
    const Code base{
        0x7e000280,0xbe88047e,0xbefe0a7e,0xbe8a047e,0xbe8c047e,0xbe860380,
        0xbf880011,0xbf048306,sop(11,106,126,128),sop(23,4,106,126),0xbeea0404,
        sop(15,12,12,4),sop(15,126,126,4),0xbf86000a,
        0x7e000206,0x7da40080,0xbf880007,0x7c020080,
        sop(21,126,126,106),sop(2,6,6,129),sop(21,12,12,106),0xbf880002,
        0x7e020280,0xbf82ffee,0xbefe040c,0x7e000287,0xbefe040a,0xbefe0408,
        0xf800180f,0,0xbf810000
    };
    auto code = base;
    for (unsigned width : {32u,64u}) for (unsigned limit : {0u,1u,3u}) {
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        code[7] = 0xbf048006 | limit<<8;
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(code),request).source;
        check(source.contains("if (mask24 >= " + std::to_string(limit) + "u)"));
        check(source.contains("if (0u != r56)") && source.contains("mask24Kept = true;"));
        check(source.contains("if (p68)") && source.contains("++mask24;"));
        check(source.contains("mask24Kept ? r100 : mask24v0"));
    }
    // A helper and its covered neighbor may take different exits. Keep
    // the decision local to the position input and join before WQM ends.
    code = base;
    code[14] = 0x7e000302;
    const auto varying = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
    check(varying.contains("r56 = as_type<uint>(position.x)") &&
          varying.contains("mask24Kept ? r100 : mask24v0"));
    code[2] = 0xbf800000; // missing WQM
    reject(code,9);

    // A varying split leaves nonzero lanes in the retained set. Of those,
    // only value 4 writes 7. A helper may be the sole match, or EXEC may
    // be empty. Only returning lanes overwrite the source at the latch.
    code = base;
    code[14] = 0x7e000302;
    code[22] = 0x7e000280;
    code.insert(code.begin()+25,{0x7da40084,0xbf880002,0xbf8cc07f});
    const auto retained = code;
    for (unsigned width : {32u,64u}) {
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(code),request).source;
        check(source.contains("bool p100 = mask24Kept && (4u == mask24v0);"));
        check(source.contains("join116_0_100 = p100 ? r112 : mask24v0;"));
        check(source.contains("join116_0 = mask24Kept ? join116_0_100 : mask24v0;"));
    }
    // Reuse the restored whole-quad pair for a second split. The retained
    // write replaces v0 only on the matching lanes. Both arms alias v0.
    auto neq = retained;
    neq[28] = 0x7e0002ff;
    neq.insert(neq.begin()+29,0);
    ++neq[26];
    neq.insert(neq.begin()+31,{0x7c3a0080,0xbf880001,0x7e000285,
                               0x8afe7e0a,0xbf880001,0x7e000289,0xbefe040a});
    for (unsigned width : {32u,64u}) for (uint32_t bits :
         {0u,0x80000000u,0x3f800000u,0xc0000000u,0x7f800000u,0xff800000u,0x7fc12345u,0xffc12345u}) {
        neq[29] = bits;
        const auto program = RdnaInstructionDecoder{}.Decode(neq);
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        check(at(124) && at(124)->op == RdnaOpcode::VCmpxNeqF32 && at(124)->source0.value == 0 &&
              at(124)->source1.reg == 0 && at(128)->branchTarget == 136 && at(140)->branchTarget == 148);
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(program,request).source;
        check(source.contains("join120_0_100 = p100 ? r112 : mask24v0;") &&
              source.contains("join120_0 = mask24Kept ? join120_0_100 : mask24v0;") &&
              source.contains("bool p124 = rdna_compare(0u, join120_0, 13u);") &&
              source.contains("join148_0 = !p124 ? r144 : r132;"));

        // Form both EXEC masks from the decoded condition bits. Compare
        // with native IEEE inequality, retaining helper results until the
        // original coverage mask is restored. Include helper-only matches.
        const uint64_t wave = ~0ull >> (64-width);
        for (uint64_t covered : {0ull,1ull,0x5555555555555555ull,~0ull}) {
            covered &= wave;
            uint64_t quad = 0, first = 0, expected = 0;
            for (unsigned lane = 0; lane < width; ++lane) {
                const auto bit = 1ull << lane;
                if (!(covered & (15ull << (lane & ~3u)))) continue;
                quad |= bit;
                const auto value = lane % 4 == 0 ? 0u : at(112)->source0.value;
                const auto magnitude = value & 0x7fffffffu;
                const auto relation = magnitude > 0x7f800000u ? 8u : !magnitude ? 2u : value >> 31 ? 4u : 1u;
                if (at(124)->opcodeId & relation) first |= bit;
                if (lane % 4 && std::bit_cast<float>(bits) != 0.f) expected |= bit;
            }
            const auto second = quad & ~first;
            check(first == expected && (first | second) == quad);
            for (unsigned lane = 0; lane < width; ++lane) {
                const auto bit = 1ull << lane;
                const auto result = first & bit ? at(132)->source0.value :
                                    second & bit ? at(144)->source0.value : 0u;
                check(result == (!(quad & bit) ? 0u : expected & bit ? 5u : 9u));
            }
            check(((first | second) & covered) == covered);
        }
    }
    // A mandatory word at byte 28 binds [0,32). In the first arm
    // s[32:35] can reuse [16,32) without another binding or wave vote.
    auto guarded = neq;
    guarded[32] += 3;
    guarded.insert(guarded.begin()+33,{0xf4280800,0xfa000010,0xbf8cc07f});
    guarded.insert(guarded.begin(),{0xf4200a00,0xfa00001c,0xbf8cc07f});
    for (unsigned width : {32u,64u}) for (unsigned n = 0; n < 4; ++n) {
        guarded[32] = std::array{0u,0x80000000u,0x7fc12345u,0x3f800000u}[n];
        guarded[39] = 0x7e000220 + n;
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto stage = pixel_msl(RdnaInstructionDecoder{}.Decode(guarded),request);
        check(stage.reads.size() == 1 && stage.reads[0].offset == 28 && stage.reads[0].bytes == 4);
        check(stage.source.contains("bool p136 = rdna_compare(0u, join132_0, 13u);"));
        const auto name = "p144_" + std::to_string(n);
        check(stage.source.contains(name + " = p136 ? b0[" + std::to_string(4+n) + "] : 0u;"));
        check(stage.source.contains("r156 = " + name + ";") &&
              stage.source.contains("join172_0 = !p136 ? r168 : r156;"));
        const uint32_t users[]{0x2000,16u<<16,2,0x4dfac};
        std::array<uint8_t,32> data{};
        const uint32_t expected = 0x12345678u+n;
        std::memcpy(data.data()+16+4*n,&expected,4);
        const ps5::gpu::Snapshot memory{0x2000,data};
        const auto bound = archive_graphics::bind(stage.reads,users,{&memory,1});
        check(bound.size() == 1 && bound.front().data.size() == 32);
        uint32_t actual;
        std::memcpy(&actual,bound.front().data.data()+16+4*n,4);
        check(actual == expected);
        // A snapshot of the mandatory word alone cannot supply the prefix.
        const ps5::gpu::Snapshot tail{0x201c,std::span(data).last(4)};
        try { archive_graphics::bind(stage.reads,users,{&tail,1}); check(false); }
        catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        const ps5::gpu::Snapshot conflict[]{memory,{0x2010,std::span(data).subspan(16,4)}};
        try { archive_graphics::bind(stage.reads,users,conflict); check(false); }
        catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "overlapping_snapshot"); }
    }
    // The x4's third word is shared by the active lanes only. Three
    // moves initialize the bypass before VCCZ skips a replacement of v0.
    auto vote = guarded;
    vote[35] += 6;
    vote.erase(vote.begin()+39);
    vote.insert(vote.begin()+39,{0x7c0900f9,0x86860022,0x7e000280,0x7e020280,
                                 0x7e040280,0xbf860001,0x7e000285});
    const auto voted = RdnaInstructionDecoder{}.Decode(vote);
    auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(voted,pc); };
    check(at(140)->branchTarget == 184 && at(156)->source0.reg == 34 &&
          at(176)->branchTarget == 184 && at(188)->branchTarget == 196);
    for (unsigned width : {32u,64u}) {
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto stage = pixel_msl(voted,request);
        check(stage.reads.size() == 1 &&
              stage.source.contains("p144_2 = p136 ? b0[6] : 0u;") &&
              stage.source.contains("bool p156 = rdna_compare(p144_2, 0u, 4u);") &&
              stage.source.contains("join184_0_176 = p156 ? r180 : r164;") &&
              stage.source.contains("join196_0 = !p136 ? r192 : join184_0_176;"));
        const uint64_t wave = ~0ull >> (64-width);
        for (uint32_t bits : {0u,0x80000000u,0x3f800000u,0xbf800000u,0x7f800000u,0x7fc12345u}) {
            const uint32_t users[]{0x2000,16u<<16,2,0x4dfac};
            std::array<uint8_t,32> data{};
            std::memcpy(data.data()+24,&bits,4);
            const ps5::gpu::Snapshot memory{0x2000,data};
            const auto bound = archive_graphics::bind(stage.reads,users,{&memory,1});
            uint32_t word;
            std::memcpy(&word,bound.at(0).data.data()+24,4);
            // Form the guest ballot independently of the emitted guarded
            // word. With lane zero covered, 0xe selects only its helpers.
            for (uint64_t active : {0ull,14ull,0x5555555555555555ull,~0ull}) {
                active &= wave;
                const uint64_t vcc = std::bit_cast<float>(bits) > 0.f ? active : 0;
                for (unsigned lane = 0; lane < width; ++lane) {
                    const bool live = active & (1ull << lane);
                    const unsigned expected = !live ? 9 : vcc ? 5 : 0;
                    const auto local = live ? word : 0u;
                    const bool positive = local > 0 && local <= 0x7f800000u;
                    const auto inner = positive ? at(180)->source0.value : at(164)->source0.value;
                    check((live ? inner : at(192)->source0.value) == expected);
                }
            }
        }
    }
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
             {37,0xfa000014}, {38,0xbf8cc17f}, {40,0x86860028}, // missing range, partial wait, unrelated source
             {40,0x86960022}, {42,0xbeea0380}, {43,0x7c020080}, // modifier, clobber, replacement compare
             {44,0xbf860002}, {44,0xbf870001}, {45,0xbea00380}}) { // crossing, wrong sense, scalar effect
        code = vote;
        code[index] = word;
        reject(code,9);
    }
    // Replace VCC with a literal, then overlap an independent multiply
    // with a second covered x4. Keep one instruction between the joins.
    auto nested_read = vote;
    nested_read[35] += 7;
    nested_read[44] += 6;
    nested_read.erase(nested_read.begin()+45);
    nested_read.insert(nested_read.begin()+45,{0xbeea03ff,0x40000000,0xf4280c00,0xfa000000,
                                               0x1002006a,0xbf8cc07f,0x7e000230,0x7e020300});
    for (unsigned width : {32u,64u}) for (unsigned n = 0; n < 4; ++n) {
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        nested_read[51] = 0x7e000230+n;
        const auto stage = pixel_msl(RdnaInstructionDecoder{}.Decode(nested_read),request);
        const auto name = "p188_" + std::to_string(n);
        check(stage.reads.size() == 1 && stage.reads.front().offset == 28 &&
              stage.source.contains(name + " = (p136) && (p156) ? b0[" + std::to_string(n) + "] : 0u;") &&
              stage.source.contains("r204 = " + name + ";") &&
              stage.source.contains("join208_0_176 = p156 ? r204 : r164;") &&
              stage.source.contains("join224_0 = !p136 ? r220 : join208_0_176;"));
        const uint32_t users[]{0x2000,16u<<16,2,0x4dfac};
        std::array<uint32_t,8> words{11,22,33,44};
        for (uint32_t bits : {0u,0x80000000u,0x3f800000u,0x7fc12345u}) {
            words[6] = bits;
            std::array<uint8_t,32> data{};
            std::memcpy(data.data(),words.data(),data.size());
            const ps5::gpu::Snapshot memory{0x2000,data};
            const ps5::gpu::Snapshot short_range{0x2004,std::span(data).subspan(4)};
            try { archive_graphics::bind(stage.reads,users,{&short_range,1}); check(false); }
            catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); }
            const auto bound = archive_graphics::bind(stage.reads,users,{&memory,1});
            uint32_t payload, comparison;
            std::memcpy(&payload,bound.at(0).data.data()+4*n,4);
            std::memcpy(&comparison,bound.at(0).data.data()+24,4);
            for (uint64_t mask : {0ull,14ull,0x5555555555555555ull,~0ull}) {
                mask &= ~0ull >> (64-width);
                const bool issue = mask && std::bit_cast<float>(bits) > 0.f;
                for (unsigned lane = 0; lane < width; ++lane) {
                    const bool live = mask & (1ull << lane);
                    const bool local = live && comparison && comparison <= 0x7f800000u;
                    check((live ? (local ? payload : 0) : 9) == (!live ? 9 : issue ? words[n] : 0));
                }
            }
        }
        code = nested_read;
        code[49] = 0x10020030+n; // early consumer of each pending word
        reject(code,9);
    }
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
             {47,0xf4280c08}, {48,0xfa000014}, {48,0xfa000001}, // different descriptor, short, unaligned
             {48,0x02000000}, {47,0xf4280200}, // dynamic offset, saved mask
             {49,0xbeb00380}, {49,0xbeea0380}, {49,0xbf820001}, // scalar effects or branch
             {50,0xbf8cc17f}, {50,0x1002006a}, {44,0xbf860005}, // partial, absent, wait at join
             {52,0x7e020230}, {52,0x7e02026a}, {55,0x7e000230}}) { // escaped load or VCC
        code = nested_read;
        code[index] = word;
        reject(code,9);
    }
    // The vector MAD may overlap the nested read, but cannot retire it.
    code = nested_read;
    ++code[35];
    ++code[44];
    code[49] = 0xd5410002;
    code.insert(code.begin()+50,256u | (257u << 9) | (258u << 18) | (21u << 27));
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).reads.size() == 1);
    code[51] = 0xbf8cc17f;
    reject(code,9);
    code[51] = 0xbf8cc07f;
    code[50] = (code[50] & ~511u) | 48u;
    reject(code,9);
    code[49] = 0xd5570002;
    code[50] = 242u | (258u << 9) | (128u << 18) | (2u << 29);
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).reads.size() == 1);
    code[51] = 0xbf8cc17f; // median cannot retire the nested scalar load
    reject(code,9);
    code[49] = 0x7e0448f9; // floor may overlap the same load under both guards
    code[50] = 0x0006c602;
    reject(code,9);
    code[51] = 0xbf8cc07f;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).reads.size() == 1);
    code = nested_read;
    code.insert(code.begin()+57,0x7e000230); // after outer EXEC restoration
    reject(code,9);
    code = nested_read;
    code[35] += 2;
    code[44] += 2;
    code.insert(code.begin()+50,{0xf4280c00,0xfa000000}); // overlapping pending x4
    reject(code,9);
    // A literal may reuse VCC after the branch. Neither the previous
    // mask nor the conditional literal is available at the inner join.
    code = vote;
    code[35] += 3;
    code[44] += 2;
    code.insert(code.begin()+45,{0xbeea03ff,0x40000000});
    code.insert(code.begin()+48,0x7e020300);
    const auto scratch = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
    check(scratch.contains("join192_0_176 = p156 ? r188 : r164;") &&
          scratch.contains("r192 = join192_0_176;"));
    code[48] = 0x7e02026a;
    reject(code,9);
    code[48] = 0xbf860001;
    reject(code,9);
    code = vote;
    code[35]++;
    code[44]++;
    code[45] = 0xf4280c00;
    code.insert(code.begin()+46,0xfa000010); // even a covered nested read needs an issue proof
    reject(code,9);
    code = vote;
    code[45] = 0x7e100285;
    code[35]++;
    code.insert(code.begin()+46,0x7e000308); // v8 undefined on VCCZ bypass
    reject(code,9);
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
             {1,0xfa000018}, {0,0xf4200a08}, // short prefix or different descriptor
             {0,0xf4200000}, // clobber descriptor after taking the address
             {2,0xbf800000}, {35,0xbf880003}, {41,0xbf880002}, // pending or wrong targets
             {36,0xf4280200}, {37,0xfa000014}, {37,0xfa000011}, // saved pair, bounds, alignment
             {37,0x02000010}, {38,0xbf8cc17f}, {38,0x7e000220}, // dynamic offset, partial or late wait
             {42,0x7e000220}}) { // alternate arm cannot see a first-arm definition
        code = guarded;
        code[index] = word;
        reject(code,9);
    }
    code = guarded;
    code.insert(code.begin()+44,0x7e000223); // nor can the joined suffix
    reject(code,9);
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
             {31,0x7c3a0081}, {31,0x7c3a0100}, {31,0x7c3a0480}, // nonzero, vector lhs, missing VGPR
             {32,0xbf880002}, {32,0xbf890001}, {34,0x8afe7e08}, // wrong edge or coverage pair
             {35,0xbf880002}, {37,0xbefe0408}, {37,0xbf800000},
             {33,0xbe8a0380}, {33,0xbe8b0380}, {36,0xbe8a0380}, {36,0xbe8b0380}}) {
        code = neq;
        code[index] = word;
        reject(code,9);
    }
    code = neq;
    code[38] = 0xbefe040a; // quad restore cannot replace the original coverage restore
    reject(code,9);
    code = neq;
    code[32] += 2;
    code.insert(code.begin()+33,{0xf4200b00,0xfa000010}); // scalar issue on an unresolved edge
    reject(code,9);
    code = neq;
    code[28] = 0x7e1002ff;
    code[31] = 0x7c3a1080; // v8 has no definition on the retained bypass
    reject(code,9);
    code = neq;
    code.insert(code.begin()+31,0xbf800000); // no longer adjacent to the join
    reject(code,9);
    code = neq;
    code.insert(code.begin()+6,{0xf4200b00,0xfa000010});
    reject(code,9); // outstanding scalar read
    // Capture sqrt in a different VGPR before overwriting the latest
    // definition in place. Only the selected lanes may expose the result.
    auto rsq = retained;
    rsq.erase(rsq.begin()+28);
    rsq.insert(rsq.begin()+28,{0x7e0002ff,0,0x7e026700,0x7e005d00});
    rsq[26] += 3;
    for (unsigned width : {32u,64u}) for (auto [bits,expected] :
         std::initializer_list<std::pair<uint32_t,uint32_t>>{
             {0x40800000,0x3f000000},{0x3e800000,0x40000000},
             {0,0x7f800000},{0x80000000,0xff800000},{0x7f800000,0},
             {0xbf800000,0x7fc00000},{0x7fc01234,0x7fc00000}}) {
        rsq[29] = bits;
        const auto program = RdnaInstructionDecoder{}.Decode(rsq);
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(program,request).source;
        check(source.contains("bool p100 = mask24Kept && (4u == mask24v0);") &&
              source.contains("uint r112 = " + std::to_string(bits) + "u;") &&
              source.contains("r120 = as_type<uint>(sqrt(as_type<float>(r112)));") &&
              source.contains("r124 = as_type<uint>(rsqrt(as_type<float>(r112)));") &&
              source.contains("join128_0_100 = p100 ? r124 : mask24v0;") &&
              source.contains("join128_0 = mask24Kept ? join128_0_100 : mask24v0;"));

        // Host reference for the decoded MOV and RSQ under EXEC. Lane 1
        // can be the only matching helper. Ignore NaN payloads on writes.
        const auto* mov = FindInstructionAtProgramCounter(program,112);
        const auto* op = FindInstructionAtProgramCounter(program,124);
        check(mov && op && op->op == RdnaOpcode::VRsqF32 &&
              op->source0.reg == mov->destination.reg && op->destination.reg == 0);
        for (uint64_t mask : {0ull,2ull,5ull,~0ull}) for (unsigned lane = 0; lane < width; ++lane) {
            const bool selected = (mask >> lane) & 1;
            const uint32_t old = selected ? 4u : (lane & 1 ? 7u : 0u);
            uint32_t value = old;
            if (old && old == program.instructions.at(25).source0.value) {
                const float x = std::bit_cast<float>(mov->source0.value);
                value = std::bit_cast<uint32_t>(1.0f / std::sqrt(x));
            }
            if (selected && expected == 0x7fc00000) check(std::isnan(std::bit_cast<float>(value)));
            else check(value == (selected ? expected : old));
        }
    }
    for (auto word : {0x7e025d00u,0x7e005d01u,0x7e005c80u,0x7e105d08u}) {
        code = rsq;
        code[31] = word; // different destination, different source, inline, undefined
        reject(code,9);
    }
    code = retained;
    code[28] = 0x7e005d00; // only a carried definition
    reject(code,9);
    code = rsq;
    code.insert(code.begin()+6,{0xf4200b00,0xfa000010});
    reject(code,9); // pending load at retained entry
    code = rsq;
    code[28] = 0x7e0602ff;
    code[30] = 0x7e026703;
    code[31] = 0x7e065d03;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source.contains(
        "r124 = as_type<uint>(rsqrt(as_type<float>(r112)));"));
    code[35] = 0x03030303;
    reject(code,9); // v3 has no definition on the bypass
    auto reject_rsq = [&](auto mutate) {
        auto conflict = RdnaInstructionDecoder{}.Decode(rsq);
        auto& op = conflict.instructions.at(30);
        check(op.op == RdnaOpcode::VRsqF32);
        mutate(op);
        try { pixel_msl(conflict,9); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    reject_rsq([](auto& op){ op.rawWords[0] ^= 1; });
    reject_rsq([](auto& op){ op.source0.absolute = true; });
    reject_rsq([](auto& op){ op.destination.clamp = true; });
    reject_rsq([](auto& op){ op.source0.dpp = true; });

    // SQRT remains live across the in-place RSQ. VCC belongs only to
    // the selected lanes and must not change either VGPR join.
    auto lt = rsq;
    lt.insert(lt.begin()+32,0x7c020280); // 0 < v1
    ++lt[26];
    for (unsigned width : {32u,64u}) {
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(RdnaInstructionDecoder{}.Decode(lt),request).source;
        check(source.contains("r120 = as_type<uint>(sqrt(as_type<float>(r112)));") &&
              source.contains("bool p128 = rdna_compare(0u, r120, 1u);") &&
              source.contains("join132_0_100 = p100 ? r124 : mask24v0;") &&
              source.contains("join132_0 = mask24Kept ? join132_0_100 : mask24v0;"));

        // Overwrite v0 twice. Compare the decoded condition-bit result
        // with native ordered <, including an empty set and helper-only EXEC.
        auto literal = retained;
        literal.insert(literal.begin()+29,{0x7e0002ff,0,0x7c020080});
        literal[26] += 3;
        for (uint32_t bits : {0xbf800000u,0x3f800000u,0u,0x80000000u,
                              0xff800000u,0x7f800000u,0x7fc01234u,0xffc01234u}) {
            literal[30] = bits;
            const auto program = RdnaInstructionDecoder{}.Decode(literal);
            const auto* cmp = FindInstructionAtProgramCounter(program,124);
            check(cmp && cmp->destination.kind == RdnaOperandKind::VccLo &&
                  cmp->source0.value == 0 && cmp->source1.reg == 0);
            const auto msl = pixel_msl(program,request).source;
            check(msl.contains("uint r116 = " + std::to_string(bits) + "u;") &&
                  msl.contains("bool p124 = rdna_compare(0u, r116, 1u);"));
            const auto magnitude = bits & 0x7fffffffu;
            const unsigned relation = magnitude > 0x7f800000u ? 8 : !magnitude ? 2 :
                                      bits >> 31 ? 4 : 1;
            for (unsigned active : {0u,2u,5u,15u}) {
                uint64_t vcc = 0;
                for (unsigned lane = 0; lane < width; ++lane)
                    if ((active & (1ull << lane)) && (cmp->opcodeId & relation))
                        vcc |= 1ull << lane;
                check(vcc == (0.f < std::bit_cast<float>(bits) ? active : 0u));
            }
        }
    }
    for (auto word : {0x7c020480u,0x7c021080u,0x7c020281u,0x7c020300u,0x7c040280u}) {
        code = lt;
        code[32] = word; // position, undefined, nonzero, VGPR left, other condition
        reject(code,9);
    }
    code = retained;
    code[28] = 0x7c020080; // carried v0 alone does not cover helpers
    reject(code,9);
    code = lt;
    code.insert(code.begin()+6,{0xf4200b00,0xfa000010});
    reject(code,9);
    // Compare v0, overwrite it, then select in place. Read the saved
    // comparison and the latest payload, including its sign and NaN bits.
    auto select = retained;
    select.erase(select.begin()+28);
    select.insert(select.begin()+28,{0x7e0002ff,0,0x7c020080,0x7e0002ff,0,0x02000080});
    select[26] += 5;
    for (unsigned width : {32u,64u}) for (auto fallback : {0u,0xbf800000u})
    for (auto test : {0x3f800000u,0xbf800000u,0x7fc01234u})
    for (auto payload : {0x80000000u,0xffc01234u,0x12345678u}) {
        select[29] = test;
        select[32] = payload;
        select[33] = fallback ? 0x020000f3 : 0x02000080;
        const auto program = RdnaInstructionDecoder{}.Decode(select);
        const auto* seed = FindInstructionAtProgramCounter(program,112);
        const auto* cmp = FindInstructionAtProgramCounter(program,120);
        const auto* write = FindInstructionAtProgramCounter(program,124);
        const auto* op = FindInstructionAtProgramCounter(program,132);
        check(seed && write && seed->source0.value == test && write->source0.value == payload);
        check(cmp && op && cmp->source1.reg == 0 && op->source1.reg == 0 &&
              op->destination.reg == 0 && op->source0.value == fallback);
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(program,request).source;
        check(source.contains("bool p120 = rdna_compare(0u, r112, 1u);") &&
              source.contains("uint r124 = " + std::to_string(payload) + "u;") &&
              source.contains("uint r132 = (p120) ? r124 : " + std::to_string(fallback) + "u;") &&
              source.contains("join136_0_100 = p100 ? r132 : mask24v0;") &&
              source.contains("join136_0 = mask24Kept ? join136_0_100 : mask24v0;"));

        // Reference EXEC includes a helper-only case and high wave64 lanes.
        // Compare decoded bit selection against native ordered comparison.
        for (uint64_t active : {0ull,2ull,0x5555555555555555ull,~0ull})
        for (unsigned lane = 0; lane < width; ++lane) {
            const bool match = (active >> lane) & 1;
            const uint32_t old = match ? 4 : lane & 1 ? 7 : 0;
            const auto bits = seed->source0.value;
            const unsigned relation = (bits & 0x7fffffffu) > 0x7f800000u ? 8 : bits >> 31 ? 4 : 1;
            const uint32_t mask = (cmp->opcodeId & relation) ? ~0u : 0;
            const auto result = (write->source0.value & mask) | (op->source0.value & ~mask);
            const auto inner = old == program.instructions.at(25).source0.value ? result : old;
            const auto restored = old ? inner : old;
            check(restored == (match ? (0.f < std::bit_cast<float>(test) ? payload : fallback) : old));
        }
    }
    code = lt;
    code.insert(code.begin()+33,{0x10000101,0x10020100,0x10000101,0x02020080,0x02000080,0x020202f3});
    code[26] += 6;
    const auto chain = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
    check(chain.contains("r144 = (p128) ? r140 : 0u;") &&
          chain.contains("r148 = (p128) ? r140 : 0u;") &&
          chain.contains("r152 = (p128) ? r144 : 3212836864u;"));
    for (auto word : {0x02000081u,0x020000f2u,0x02000100u,0x02000280u,0x02000480u}) {
        code = select;
        code[33] = word; // unproved inline, VGPR fallback, undefined or carried source
        reject(code,9);
    }
    for (auto word : {0xbeea0380u,0xbeeb0380u}) {
        code = select;
        code.insert(code.begin()+33,word); // clobber either VCC half
        ++code[26];
        reject(code,9);
    }
    code = select;
    code[30] = 0x7e000280; // no local predicate
    reject(code,9);
    code = select;
    code.insert(code.begin()+6,{0xf4200b00,0xfa000010});
    reject(code,9);
    code = select;
    code[33] = 0x02060080;
    code[37] = 0x03030303; // missing bypass definition for v3
    reject(code,9);
    code = select;
    code.insert(code.begin()+35,0x02000080); // predicate escape after selection
    reject(code,9);
    auto reject_select = [&](auto mutate) {
        auto conflict = RdnaInstructionDecoder{}.Decode(select);
        auto& op = conflict.instructions.at(31);
        check(op.op == RdnaOpcode::VCndmaskB32);
        mutate(op);
        try { pixel_msl(conflict,9); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    reject_select([](auto& op){ op.rawWords[0] ^= 512; });
    reject_select([](auto& op){ op.source0.value = 0; });
    reject_select([](auto& op){ op.source1.negate = true; });
    reject_select([](auto& op){ op.destination.clamp = true; });
    reject_select([](auto& op){ op.sourceCount = 3; });
    reject_select([](auto& op){ op.source2.kind = RdnaOperandKind::VccLo; });
    reject_select([](auto& op){ op.destination2.kind = RdnaOperandKind::VccLo; });
    reject_select([](auto& op){ op.source0.dpp = true; });
    reject_select([](auto& op){ op.opcodeId = 2; });
    code = select;
    code.insert(code.begin()+33,0x7c020080); // fresh VCC replaces the first comparison
    ++code[26];
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source.contains("r136 = (p132) ? r124 :"));
    code = lt;
    code.insert(code.begin()+34,0x02000080); // VCC cannot escape the WQM join
    reject(code,9);
    code.insert(code.begin()+34,0x7c020080); // fresh comparison after restore
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source.contains("(p136) ?"));
    auto reject_lt = [&](auto mutate) {
        auto program = RdnaInstructionDecoder{}.Decode(lt);
        auto& op = program.instructions.at(31);
        check(op.op == RdnaOpcode::VCmpLtF32);
        mutate(op);
        try { pixel_msl(program,9); }
        catch (const std::runtime_error&) { return; }
        check(false);
    };
    reject_lt([](auto& op){ op.rawWords[0] ^= 512; });
    reject_lt([](auto& op){ op.opcodeId = 2; });
    reject_lt([](auto& op){ op.source1.negate = true; });
    reject_lt([](auto& op){ op.destination = {RdnaOperandKind::ScalarRegister,0,0,10}; });

    // The retained comparison selects lanes with v0 == 4. Accumulate
    // one per inner trip and two per outer trip, including after CMP.
    auto pair = retained;
    pair.erase(pair.begin()+27,pair.begin()+29);
    pair.insert(pair.begin()+27,{
        0xbe840380,0xbeeb0380,0xbe850387,sop(2,107,107,129),
        0xbf04836b,0x060000f2,0xbf85fffb,
        sop(2,4,4,129),0xbf048204,0x060000f4,0xbf85fff6});
    pair[26] += 9;

    code = pair;
    code[32] = 0x7e005d00; // still excluded inside the counted loop
    reject(code,9);

    // Write s5 in the outer loop and s7 in the inner loop. A second
    // pair under the same guard reads both after redefining v0.
    auto literals = pair;
    literals.insert(literals.begin()+28,{0xbe8503ff,0x40000000}); // 2
    literals[31] = 0xbe8703ff;
    literals.insert(literals.begin()+32,0x40400000); // 3
    literals[36] = 0xbf85fffa; // inner to 31
    literals[40] = 0xbf85fff3; // outer to 28
    literals.insert(literals.begin()+41,{
        0xbe840380,0xbeeb0380,0x060000f2,0x42000005,0x3f800000,
        sop(2,107,107,129),0xbf04826b,0xbf85fffa,
        0x42000007,0x3f800000,sop(2,4,4,129),0xbf048204,0xbf85fff4});
    literals[26] += 16;
    for (unsigned width : {32u,64u}) for (auto [rows,cols] :
         {std::pair{0u,1u}, {1u,0u}, {2u,3u}, {3u,2u}, {8u,8u}, {64u,1u}}) {
        auto fixture = pair;
        fixture[31] = 0xbf04806b | cols<<8;
        fixture[35] = 0xbf048004 | rows<<8;
        const auto program = RdnaInstructionDecoder{}.Decode(fixture);
        PixelRequest request;
        request.formats = 9;
        request.wave_size = width;
        const auto source = pixel_msl(program,request).source;
        size_t cursor = 0;
        auto next = [&](const std::string& fragment) {
            cursor = source.find(fragment,cursor);
            check(cursor != std::string::npos);
            cursor += fragment.size();
        };
        next("bool p100 = mask24Kept && (4u == mask24v0);");
        next("uint loop112 = 0u;");
        next("uint loop112v0 = mask24v0;");
        next("for (;;) {");
        next("uint loop116 = 0u;");
        next("uint loop116v0 = loop112v0;");
        next("for (;;) {");
        next("s120 = loop116 + 1u;");
        next("p124 = as_type<int>(s120) < as_type<int>(" + std::to_string(cols) + "u);");
        next("r128 = as_type<uint>(as_type<float>(1065353216u) + as_type<float>(loop116v0));");
        next("loop116v0 = r128;");
        next("loop116 = s120;");
        next("if (!(p124)) break;");
        next("s136 = loop112 + 1u;");
        next("p140 = as_type<int>(s136) < as_type<int>(" + std::to_string(rows) + "u);");
        next("r144 = as_type<uint>(as_type<float>(1073741824u) + as_type<float>(loop116v0));");
        next("loop112v0 = r144;");
        next("loop112 = s136;");
        next("if (!(p140)) break;");
        next("join152_0_100 = p100 ? loop112v0 : mask24v0;");
        next("join152_0 = mask24Kept ? join152_0_100 : mask24v0;");

        auto extended = literals;
        extended[34] = fixture[31];
        extended[38] = fixture[35];
        const auto extra = RdnaInstructionDecoder{}.Decode(extended);
        const auto emitted = pixel_msl(extra,request).source;
        check(emitted.contains("loop168v0 = loop112v0;") &&
              emitted.contains("loop172v0 = loop168v0;") &&
              emitted.contains("r172 = as_type<uint>(as_type<float>(1065353216u) + as_type<float>(loop172v0));") &&
              emitted.contains("r176 = as_type<uint>(as_type<float>(1073741824u) * as_type<float>(r172) + as_type<float>(1065353216u));") &&
              emitted.contains("loop172v0 = r176;") &&
              emitted.contains("r196 = as_type<uint>(as_type<float>(1077936128u) * as_type<float>(loop172v0) + as_type<float>(1065353216u));") &&
              emitted.contains("loop168v0 = r196;") &&
              emitted.contains("join216_0_100 = p100 ? loop168v0 : mask24v0;") &&
              emitted.contains("join216_0 = mask24Kept ? join216_0_100 : mask24v0;"));

        // Execute the decoded fixtures as waves independently of PixelLoop.
        // Lane 0 is covered, lanes 1..3 are its WQM helpers. Check every
        // lane against the closed form for the two emitted post-tests.
        using O = RdnaOpcode;
        for (const auto* wave : {&program,&extra}) for (uint64_t matches : {0ull,2ull,5ull,~0ull}) {
            std::array<float,64> values{};
            uint64_t active = 0;
            for (unsigned lane = 0; lane < width; ++lane) {
                // Nonmatching lanes either left the retained set or kept
                // a different value. Both must preserve their old bits.
                const unsigned bits = ((matches >> lane) & 1) ? 4u : (lane & 1 ? 7u : 0u);
                values[lane] = std::bit_cast<float>(bits);
                if (bits && bits == wave->instructions.at(25).source0.value)
                    active |= uint64_t{1} << lane;
            }
            const auto before = values;
            std::array<int,108> scalar{};
            bool scc = false;
            unsigned budget = 10000;
            const unsigned end = wave->instructions.at(26).branchTarget;
            for (unsigned pc = active ? 108 : end; pc != end;) {
                const auto* op = FindInstructionAtProgramCounter(*wave,pc);
                check(op && budget--);
                pc += 4*op->wordCount;
                switch (op->op) {
                case O::SMovB32: scalar.at(PixelPredicates::physical(op->destination)) = op->source0.value; break;
                case O::SAddI32:
                    scalar.at(PixelPredicates::physical(op->destination)) =
                        scalar.at(PixelPredicates::physical(op->source0)) + int(op->source1.value);
                    break;
                case O::SCmpLtI32:
                    scc = scalar.at(PixelPredicates::physical(op->source0)) < int(op->source1.value);
                    break;
                case O::SCbranchScc1: if (scc) pc = op->branchTarget; break;
                case O::VMadakF32: {
                    const float x = std::bit_cast<float>(scalar.at(op->source0.reg));
                    const float z = std::bit_cast<float>(op->source2.value);
                    check(op->source1.reg == 0 && op->destination.reg == 0);
                    for (unsigned lane = 0; lane < width; ++lane)
                        if ((active >> lane) & 1) values[lane] = x * values[lane] + z;
                    break;
                }
                case O::VAddF32:
                    for (unsigned lane = 0; lane < width; ++lane)
                        if ((active >> lane) & 1) values[lane] += std::bit_cast<float>(op->source0.value);
                    break;
                default: check(false);
                }
            }
            float expected = std::max(1u,rows) * (std::max(1u,cols)+2);
            // Two trips of x -> 3*(2*(2*x+3)+3)+1.
            if (wave == &extra) expected = 144*expected + 364;
            for (unsigned lane = 0; lane < width; ++lane)
                check(values[lane] == (((matches >> lane) & 1) ? expected : before[lane]));
        }
    }
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {27,0xbe840381}, {28,0xbeeb0381}, // nonzero seeds
        {30,sop(2,107,107,130)}, {31,0xbf04046b}, // step and dynamic bound
        {32,sop(2,5,5,129)}, {36,sop(2,5,5,129)}, // stale SCC
        {33,0xbf85fffa}, {37,0xbf85fff7}, {37,0xbf85fff5}, // conflicting entries
        {29,sop(2,4,4,129)}, {29,0xbf8cc07f}, {32,0x06000ef2}}) {
        auto bad = pair;
        bad[index] = word;
        reject(bad,9);
    }
    auto bad = literals;
    bad[31] = 0xbe8503ff; // conflicting inner definition
    bad[49] = 0x42000005; // only read the multiply-defined word
    reject(bad,9);
    bad = literals;
    bad[43] = sop(2,5,5,129); // stale seed cannot enter the new pair
    reject(bad,9);
    bad = literals;
    bad[44] = 0x42000e05; // undefined v7 despite a valid scalar
    reject(bad,9);
    bad = literals;
    bad.insert(bad.begin()+55,{0x42000005,0x3f800000}); // beyond EXEC restore
    reject(bad,9);
    bad = pair;
    bad[27] = 0xbe8403ff;
    bad.insert(bad.begin()+28,0x7fffffffu); // first signed increment would overflow
    ++bad[26];
    reject(bad,9);
    bad = pair;
    bad.insert(bad.begin()+38,0x7e000205); // scratch escapes the outer latch
    ++bad[26];
    reject(bad,9);
    bad = pair;
    bad.insert(bad.begin()+6,{0xf4200b00,0xfa000010});
    reject(bad,9); // unretired scalar load

    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {24,0xbefe040a},{25,0x7da40284},{25,0x7da40006},{25,0x7c020080},
        {26,0xbf880001},{26,0xbf860002},{26,0xbf840002},{26,0xbf800000},
        {27,0xbe8b0380},{27,0xbefe040a},{27,0xbefe0a7e},{27,0xbf860001},
        {27,0x7da40084},{29,0xbefe040c},{29,0xbefe0408},{30,0xbefe040a}}) {
        code = retained;
        code[index] = word;
        reject(code,9);
    }
    code = retained;
    code.insert(code.begin()+27,{0xf4280100,0xfa000010});
    code[26] += 2;
    reject(code,9); // scalar memory cannot depend on one lane's decision

    code = retained;
    code[14] = 0x7e040302; // split now reads a pre-WQM definition
    reject(code,9);
    code = retained;
    code.insert(code.begin()+6,{0xf4200b00,0xfa000010});
    reject(code,9); // a skipped wait cannot retire an incoming scalar load
    code = retained;
    code[27] = 0xbe840387;
    code[28] = 0x7e000204;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source.contains("uint r112 = 7u;"));
    code.insert(code.begin()+30,0x7e000204);
    reject(code,9); // the skipped scalar write cannot escape the restore
    for (auto branch : {0xbf840001u,0xbf860001u}) {
        code = retained;
        code[27] = 0xbf048380;
        code.insert(code.begin()+30,{branch,0x7e000280});
        reject(code,9);
    }

    // Unknown seed, changed pair, broken return, bypassed update, missing
    // restores, unresolved vote and a scalar read skipped at the limit.
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {5,0xbe860301},{7,0xbf048305},{8,sop(11,106,4,128)},{9,sop(23,12,106,126)},
        {10,0xbeea0406},{11,sop(15,12,10,4)},{12,sop(15,126,126,6)},
        {13,0xbf860001},{14,0xbe8d0380},{16,0xbf880001},{17,0x7e000280},
        {18,sop(21,126,126,4)},{19,sop(2,6,6,128)},{20,sop(21,12,10,106)},
        {21,0xbf880001},{22,0x7e020206},{23,0xbf82ffef},{24,0xbefe040a},{26,0xbefe0408},
        {25,0x7e000204},{25,0x7e000206},{25,0x7e00026a}}) {
        code = base;
        code[index] = word;
        reject(code,9);
    }
    for (auto branch : {0xbf840001u,0xbf860001u}) {
        code = base;
        code.insert(code.begin()+28,{branch,0x7e000280});
        reject(code,9); // no post-loop SCC or VCC vote
    }
    code = base;
    code.insert(code.begin()+14,{0xf4280100,0xfa000010,0xbf8cc07f});
    code[6] += 3;
    code[13] += 3;
    code[26] -= 3;
    reject(code,9); // a real scalar read on the disputed edge

    // Include both post-tested scalar loops and an entry drain. A back
    // edge to the test instead of the step would spin even with EXEC=0.
    code = base;
    code.insert(code.begin()+14,{0xbf8cc07f,0xbe840380,0xbeea0380,0x7e00026a,
        sop(2,106,106,129),0xbf04826a,0xbf85fffc,sop(2,4,4,129),0xbf048304,0xbf85fff8});
    code[6] += 10;
    code[13] += 10;
    code[33] -= 10;
    const auto nested = pixel_msl(RdnaInstructionDecoder{}.Decode(code),9).source;
    check(nested.contains("loop64 = 0u") && nested.contains("loop68 = 0u"));
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {7,0xbf048006},{15,0xbe840381},{18,sop(2,106,106,128)},
        {19,0xbf04046a},{20,0xbf85fffe},{22,0xbf04836a},{23,0xbf85fff9}}) {
        auto bad = code;
        bad[index] = word;
        reject(bad,9);
    }
}

static void pixel_exports() {
    constexpr uint32_t mov = 0x7e0002f2, zero = 0x7e020280, end = 0xbf810000;
    constexpr unsigned rgba = (14 << 2) | (7 << 8), rg = (5 << 2) | (7 << 8);
    auto draw = [](unsigned mode, unsigned slot, unsigned shader, unsigned target, unsigned info) {
        const std::map<unsigned,unsigned> regs{
            {0xa1c5,mode},{0xa08f,shader << (4*slot)},{0xa08e,target << (4*slot)},
            {0xa31c+15*slot,info},{0xa318+15*slot,1},{0xa390+slot,0},{0xa3b0+slot,0},
            {0xa1b3,0},{0xa1b4,0},{0xa1b6,0}};
        return draw_pixel_request([&](unsigned reg) -> std::optional<unsigned> {
            if (regs.contains(reg)) return regs.at(reg);
            return {};
        },{});
    };
    auto lower = [](const auto& words, const PixelRequest& request = {}) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto fails = [&](const auto& words, const PixelRequest& request, std::string_view why) {
        try { lower(words,request); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains(why));
            return;
        }
        throw std::runtime_error("unexpected pixel export");
    };

    // MRTZ consumes the first VM flag but no SPI color nibble. Capture
    // depth before overwriting v0 with the reaching half conversion.
    uint32_t depth[]{mov,0xf8001081,0xffffff00,0x5e000100,0xf8000c0f,0,end};
    auto stage = lower(depth);
    check(stage.formats == 4 && stage.write_mask == 15 &&
          stage.source.contains("float depth [[depth(any)]]") &&
          stage.source.contains("out.depth = as_type<float>(r0);") &&
          stage.source.contains("out.color0 = float4(float2(as_type<half2>(r12)") &&
          stage.source.find("out.depth =") < stage.source.find("uint r12 ="));
    const auto half = draw(4,0,15,15,rgba);
    fails(depth,half,"render state for depth");
    for (auto exp : {0xf8001083u,0xf8001481u,0xf8001881u,0xf8000081u,0xf8001890u}) {
        depth[1] = exp;
        fails(depth,{},"at byte 4");
    }
    depth[1] = 0xf8001081;
    depth[2] = 7;
    fails(depth,{},"undefined v7");
    depth[2] = 0;
    depth[4] |= 0x1000;
    fails(depth,{},"flags");
    const uint32_t repeat[]{mov,0xf8001081,0,0xf8000081,0,0xf800080f,0,end};
    fails(repeat,{},"target or mask at byte 12");
    const uint32_t depth_store[]{mov,0xf8001081,0,0xe0102000,0x80020404,0xf800080f,0,end};
    fails(depth_store,{},"at byte 12");

    const uint32_t ambiguous[]{zero,0xf8001c0f,0x101,end};
    const auto norm = draw(5,0,15,15,12 << 2);
    fails(ambiguous,{},"packed export");
    check(lower(ambiguous,half).source.contains("as_type<half2>"));
    check(lower(ambiguous,norm).source.contains("as_type<ushort2>"));
    const uint32_t typed[]{mov,0x5e000100,zero,0xf8001c0f,0x100,end};
    check(lower(typed).formats == 4);
    PixelRequest layout;
    layout.linked = true;
    layout.formats = 4;
    check(lower(typed,layout).formats == 4);
    layout.verified_draw = true;
    fails(typed,layout,"missing pixel render state");
    layout.verified_draw = false;
    layout.formats.reset();
    fails(typed,layout,"missing pixel render state");
    fails(depth,layout,"render state for depth");
    PixelRequest orphan;
    orphan.color_info[0] = rgba;
    fails(typed,orphan,"missing pixel render state");
    fails(typed,norm,"packing/format mismatch");
    const uint32_t store[]{zero,0xf8001c0f,0x101,0xe0102000,0x80020404,end};
    fails(store,half,"at byte 12");

    // The second source is G or A. Alternate RG16 stores A in lane Y
    // of physical slot 3 even though the shader exports to MRT0.
    const uint32_t partial[]{mov,zero,0xf8001803,0xffff0100,end};
    fails(partial,{},"partial export");
    stage = lower(partial,draw(2,0,3,3,rg));
    check(stage.write_mask == 3 && stage.source.contains("uint4(r0, r4, 0u, 0u)"));
    auto alpha = draw(3,3,9,8,rg | (1 << 11));
    stage = lower(partial,alpha);
    check(stage.formats == 3 && stage.write_mask == 0x2000 &&
          stage.source.contains("color3 [[color(3)]]") &&
          stage.source.contains("uint4(r0, 0u, 0u, r4)).xwzw;"));
    const uint32_t red[]{mov,0xf8001801,0xffffff00,end};
    check(lower(red,draw(1,0,1,1,4 << 2 | 7 << 8)).write_mask == 1);
    fails(partial,draw(1,0,1,1,rgba),"channel mask");
    fails(partial,draw(3,3,9,8,rg),"destination channels");
    fails(partial,draw(3,3,3,3,rg),"masks disagree");
    fails(partial,draw(3,3,9,0,rgba),"disabled pixel export");
    fails(partial,draw(3,3,9,8,rg | (2 << 11)),"destination format");
    for (auto field : {&PixelRequest::formats,&PixelRequest::shader_mask,&PixelRequest::target_mask}) {
        auto incomplete = half;
        (incomplete.*field).reset();
        fails(typed,incomplete,"missing pixel render state");
    }
    alpha.color_info[0] = alpha.color_info[3];
    alpha.color_info[3].reset();
    fails(partial,alpha,"missing pixel destination format");
}

static void draw_lane_width() {
    using Word = uint32_t;
    using Code = std::vector<Word>;
    std::map<unsigned,Word> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c08,16},{0x2c09,0}};
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto accepts = [](const PixelRequest& request, const Code& code) {
        const auto program = RdnaInstructionDecoder{}.Decode(code);
        try { pixel_msl(program,request); }
        catch (const std::runtime_error&) { return false; }
        return true;
    };
    // EXEC_HI and EXEC_LO in v8 lanes 1 and 0, restored through s10:11.
    const Code pair{0xd7610008,0x1027f,0x7e000280,0xd7610008,0x1007e,
                    0xd760000a,0x10108,0xd760000b,0x10308,0xbefe040a,0xf800180f,0,0xbf810000};
    auto lane = [](unsigned n) -> Code {
        return {0xd7610008,0x10081+(n<<9),0xd7600006,0x10108+(n<<9),
                0x7e000206,0xf800180f,0,0xbf810000};
    };
    auto draw = draw_pixel_request(get,{});
    constexpr uint64_t entry = 0x1000;
    const ps5::gpu::Snapshot memory[]{{entry,
        {reinterpret_cast<const uint8_t*>(pair.data()),pair.size()*sizeof(Word)}}};
    draw.resources(get,memory);
    const auto program = RdnaInstructionDecoder{}.Decode(pair);
    check(!pixel_lane_width(draw,program)); // no verified registration
    draw.base = entry+256;
    check(!pixel_lane_width(draw,program));
    draw.base = entry;
    check(pixel_lane_width(draw,program) == 64 && accepts(draw,pair));
    check(!pixel_lane_width(draw,RdnaInstructionDecoder{}.Decode(lane(32))));
    for (auto [reg,value] : {std::pair{0xa1b6u,0x8000u},{0x2c08u,17u},{0x2c09u,1u}}) {
        const auto old = regs.at(reg);
        regs[reg] = value;
        for (bool missing : {false,true}) {
            if (missing) regs.erase(reg);
            auto stale = draw;
            stale.resources(get,memory);
            stale.base = entry;
            check(!stale.wave_size && !accepts(stale,pair) && !accepts(stale,lane(32)));
            check(accepts(stale,lane(31)));
        }
        regs[reg] = old;
    }
    for (unsigned width : {0u,32u,64u}) {
        if (width) regs[0xa1b6] = width == 32 ? 0x8000 : 0;
        else regs.erase(0xa1b6);
        auto request = width ? draw_pixel_request(get,{}) : pixel_request(get,{});
        auto bind_code = [&](const Code& code) {
            const ps5::gpu::Snapshot snapshot{entry,
                {reinterpret_cast<const uint8_t*>(code.data()),code.size()*sizeof(Word)}};
            auto bound = request;
            bound.resources(get,{&snapshot,1});
            bound.base = entry;
            check(pixel_lane_width(bound,RdnaInstructionDecoder{}.Decode(code)) == width);
            return accepts(bound,code);
        };
        check(bind_code(pair) == (width == 64));
        for (unsigned n : {0u,31u,32u,63u})
            check(bind_code(lane(n)) == (n < 32 || width == 64));
    }
    const auto fixture = pixel_request(get,{});
    check(accepts(fixture,pair));
    for (auto [index,word] : {std::pair{1,0x1027eu}, // low without high
            {2,0x7e100280u}, // full write to v8
            {4,0x10281u}, // overwrite the high lane
            {7,0xd760000du}, // mismatched SGPR pair
            {8,0x10508u}}) { // wrong high lane
        auto bad = pair;
        bad[index] = word;
        check(!accepts(fixture,bad));
    }
}

#include "archive_pixel_abs_exec_test.hpp"
#include "archive_pixel_export_binding_test.hpp"

int main() {
    literal_xor();
    vector_xor();
    pixel_abs_exec();
    draw_lane_width();
    pixel_exports();
    archive_graphics::check_pixel_export_binding();
    carried_intersection();
    pixel_pc();
    resource_reads();
    filtered_scalar_read();
    uniform_scalar_branches();
    scalar_bit_test();
    indexed_bit_skip();
    unsigned_scalar_skips();
    mixed_pixel_controls();
    user_data();
    scalar_and_vector_bits();
    conversions();
    pixel_predicates();
    quad_and_volume();
    scaled_arithmetic();
    doubled_mad();
    median_negation();
    floor_i32_mode();
    half_scale_floor();
    float_forms();
    min3_negation();
    arithmetic();
    multiple_samples();
    sampling();
    // Generated GFX10 v_mov_b32 v3, literal, v_bfrev_b32 v4, 5.
    uint32_t packed[]{0x7e0602ff,0x40003800,0x7e087085,0xf8001c0f,0x403,0xbf810000};
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(packed),4);
    check(p.reads.empty() && p.source.contains("reverse_bits(5u)") &&
          p.source.contains("as_type<half2>(r8)"));
    reject(packed,9);
    packed[4] = 0x503; // undefined register
    reject(packed,4);
    packed[4] = 0x403;
    packed[3] ^= 1;
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(packed),4).write_mask == 14);
    packed[3] ^= 0x1000;
    reject(packed,4);

    uint32_t direct[]{0x7e0602f2,0xf800180f,0x03030303,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(direct),9);
    check(p.reads.empty() && p.source.contains("uint4(r0, r0, r0, r0)"));
    reject(direct,4);

    uint32_t hint[]{0xbfa00001,0x7e0602f2,0xf800180f,0x03030303,0xbf810000};
    for (unsigned n = 1; n <= 3; ++n) {
        hint[0] = 0xbfa00000 | n;
        p = pixel_msl(RdnaInstructionDecoder{}.Decode(hint),9);
        check(p.source.contains("uint4(r4, r4, r4, r4)"));
    }
    hint[0] |= 0x8000;
    reject(hint,9);
    hint[0] = 0xbfa00003;
    hint[1] = 0x7e060107; // unsupported VOP1 after a valid prefetch
    try {
        pixel_msl(RdnaInstructionDecoder{}.Decode(hint),9);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).contains("byte 4 (RDNA op "));
    }

    // Load packed pairs into VCC, then move to VGPRs for export.
    uint32_t vcc[]{0xf4241a80,0xfa000000,0xbf8cc07f,0x7e00026a,0x7e02026b,
                   0xf8001c0f,0x100,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(vcc),4);
    check(p.reads.size() == 1 && p.reads[0].bytes == 8 && p.source.contains("b0[1]"));

    // s_buffer_load_dwordx4 s[4:7], s[0:3], 16 followed by two PKRTZ.
    uint32_t loads[]{0xf4280100,0xfa000010,0xbf8cc07f,0xd52f0002,0xa04,
                     0xd52f0003,0xe06,0xf8001c0f,0x302,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(loads),4);
    check(p.reads.size() == 1 && p.reads[0].sgpr == 0 && p.reads[0].offset == 16 &&
          p.reads[0].bytes == 16 && p.source.contains("pack_rtz(b0[7])"));
    loads[2] |= 0x100; // lgkmcnt(1) leaves the load pending
    reject(loads,4);
    loads[2] ^= 0x100;
    loads[0] |= 0x20000; // reserved SMEM encoding bit
    reject(loads,4);
    loads[0] ^= 0x20000;
    loads[3] |= 0x8000; // clamp
    reject(loads,4);
}
