#include "archive_pixel_loop.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "archive_bindings.hpp"
#include "archive_pair_binding.hpp"
#include "archive_vertex.hpp"
#include "gpu/image_view.hpp"
#include "archive_sample_view_test.hpp"
#include <array>
#include <bit>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace archive_graphics;
using namespace ps5::gpu;

static void require(bool ok) {
    if (!ok) throw std::runtime_error("unexpected scalar binding");
}

static void unsupported(auto op) {
    try { op(); }
    catch (const ScalarMemory::DataflowError&) { return; }
    throw std::runtime_error("accepted unproven predicate or pending read");
}

static void rejects(std::string_view reason, auto op) {
    try { op(); }
    catch (const Error& e) { require(e.reason == reason); return; }
    throw std::runtime_error("accepted invalid conditional resource");
}

// Trace a pointer table -> nested table -> float4 V# -> two words.
// Supply only the exact active ranges, including a nonzero descriptor word.
static void indirect_loads() {
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    auto unsupported = [](auto op) {
        try { op(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid scalar flow");
    };
    sm.load(reads, args, false, 8, 12, 2, 16);
    unsupported([&]{ sm.read(12); });
    unsupported([&]{ sm.invalidate(13); });
    unsupported([&]{ sm.load(reads, args, false, 12, 20, 8, 48); });
    sm.wait();
    sm.load(reads, args, false, 12, 20, 8, 48);
    sm.wait();
    const auto image = sm.reference(20,8);
    const auto sampler = sm.reference(24,4);
    sm.load(reads, args, true, 24, 106, 2, 32);
    sm.wait();
    require(sm.read(107) == "b2[1]" && reads[2].parent_word == 4);
    sm.invalidate(25);
    unsupported([&]{ sm.load(reads, args, true, 24, 106, 2, 32); });
    require(!sm.direct(24,4) && sm.direct(8,2));
    const Word users[]{0x1000, 0x12};
    const Word table[]{0x2000, 0x12};
    const Word descriptors[]{0,0,0,0, 0x3000, 0x100012, 3, 0x4dfac};
    const uint8_t constants[]{0,1,2,3,4,5,6,7};
    const Snapshot memory[]{
        {0x1200001010, {reinterpret_cast<const uint8_t*>(table), sizeof(table)}},
        {0x1200002030, {reinterpret_cast<const uint8_t*>(descriptors), sizeof(descriptors)}},
        {0x1200003020, constants}};
    const auto result = archive_graphics::bind(reads, users, memory);
    require(result.size() == 3 && result[2].data.data() == constants && result[2].data.size() == 8);
    auto tex = descriptor<8>(image, reads, result, users);
    auto state = descriptor<4>(sampler, reads, result, users);
    require(std::ranges::equal(tex, descriptors) && std::ranges::equal(state, std::span(descriptors).last(4)));
    require(descriptor<4>(sm.reference(8,4), reads, result, descriptors)[3] == 0);
    unsupported([&]{ sm.reference(20,8); }); // overwritten component
    try {
        (void)descriptor<8>(sampler, reads, result, users);
        throw std::runtime_error("accepted descriptor across a load boundary");
    } catch (const Error& e) {
        require(std::string_view(e.reason) == "invalid_graphics_descriptor");
    }
    auto rejects = [&](std::string_view reason) {
        try { (void)archive_graphics::bind(reads, users, memory); }
        catch (const Error& e) { require(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid indirect binding");
    };
    reads[2].offset = 48;
    rejects("buffer_bounds");
    reads[2].offset = 0;
    rejects("missing_range");
    reads[2].parent_word = UINT32_MAX;
    rejects("invalid_scalar_parent");
    reads[2].parent_word = 4;
    reads[2].parent = 2;
    rejects("invalid_scalar_parent");
}

// A generated buffer with two records. The last word in the second
// record is valid. Never borrow a trailing word from adjacent memory.
static void indexed_loads() {
    const std::array<Word,8> data{1,2,3,4,5,6,7,8};
    const std::span bytes{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)};
    const Snapshot memory[]{{0x8000,bytes}};
    std::array<Word,4> words{0x8000,16u<<16,2,0x4dfac};
    IndexedBuffer request{{-1,0},16,4};
    const auto view = indexed_view(request,words,memory);
    require(view.records == 2 && view.stride == 16 && view.bytes.size() == 32);
    require(view.bytes[(view.records-1)*view.stride+12] == 8);
    auto reject = [&](std::string_view why, std::span<const Snapshot> snapshots) {
        try { (void)indexed_view(request,words,snapshots); }
        catch (const Error& e) { require(e.reason == why); return; }
        throw std::runtime_error("accepted invalid indexed view");
    };
    request.extent += 4;
    reject("buffer_bounds",memory);
    request.extent -= 4;
    for (auto lanes : {2u,3u}) {
        request.formatted_words = lanes;
        request.extent = 4*lanes;
        require(indexed_view(request,words,memory).records == 2);
        words[3] = 0x14204;
        reject("unsupported_buffer_control",memory);
        words[3] = 0x4dfac;
        request.formatted_offset = 4;
        reject("buffer_bounds",memory); // requested lanes fit but full float4 crosses the stride
        request.formatted_offset = 0;
    }
    request.extent = 16;
    request.formatted_words = 4;
    words[3] = 0x14204; // a single UINT cannot supply formatted XYZW
    reject("unsupported_buffer_control",memory);
    request.formatted_words = 1;
    require(indexed_view(request,words,memory).records == 2);
    words[3] = 0x4dfac;
    request.formatted_offset = 4;
    reject("buffer_bounds",memory);
    request.formatted_offset = 0;
    request.formatted_words = 0;
    reject("missing_range",{});
    const Snapshot overlap[]{memory[0],{0x801c,bytes.last(4)}};
    reject("overlapping_snapshot",overlap);
    words[2] = 3;
    reject("missing_range",memory);
    words[2] = UINT32_MAX;
    reject("buffer_bounds",memory);
    words[2] = 2;
    words[1] |= 0x80000000;
    reject("invalid_indexed_buffer",memory);
}

static void image_loads() {
    // Single-level 2x2 RGBA8, each row padded to 64 texels.
    std::array<uint8_t,512> data{};
    data[3] = 10; data[7] = 20; data[259] = 30; data[263] = 40;
    const Snapshot memory[]{{0x8000,data}};
    std::array<Word,8> image{0x80,0x43800000,0x80004000,0x90000fac,63};
    auto view = resolve_image_load(image,memory);
    require(view.width == 2 && view.height == 2 && view.row_bytes == 256);
    require(view.bytes[view.row_bytes+7] == 40);
    std::array<Word,4> sampler{0x92};
    require(resolve_image(image,sampler,memory).bytes.data() == view.bytes.data());
    sampler[0] ^= 1;
    try {
        (void)resolve_image(image,sampler,memory);
        throw std::runtime_error("accepted unsupported sampler");
    } catch (const Error& e) { require(std::string_view(e.reason) == "unsupported_sampler"); }
    image[3] ^= 1u << 28;
    try {
        (void)resolve_image_load(image,memory);
        throw std::runtime_error("accepted non-2D image");
    } catch (const Error& e) { require(std::string_view(e.reason) == "unsupported_image"); }
}

static void synthesized_descriptors() {
    using E = ScalarOffset;
    auto literal = [](Word x) { return E{{{E::literal,x}}}; };
    auto reject = [](auto op) {
        try { op(); }
        catch (const Error&) { return; }
        catch (const ScalarMemory::DataflowError&) { return; }
        throw std::runtime_error("invalid descriptor was accepted");
    };
    std::array<Word,12> words{0x2000,24u << 16,2,0x4dfac,0,0,0,0,0,0,0,0};
    std::array<Word,12> data{};
    data[1] = 11; data[7] = 22;
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    const Snapshot memory[]{{0x1000,bytes(words)},{0x2000,bytes(data)}};
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    sm.load(reads,args,false,8,12,4,0);
    reject([&]{ sm.composed(12); });
    sm.wait();
    const auto ctrl = sm.value(15);
    const E choose{{{E::user,2}}};
    const E offset{{{E::user,3}}};
    sm.define(15,E::three(E::select,choose,ctrl,literal(0x14204)));
    IndexedBuffer req{sm.composed(12),12,3};
    req.base_offset = offset;
    sm.invalidate(15);
    reject([&]{ sm.composed(12); });
    std::array<Word,4> users{0x1000,0,1,0};
    auto run = [&] {
        const auto bound = archive_graphics::bind(reads,users,memory);
        const auto desc = descriptor<4>(req.descriptor,reads,bound,users);
        return indexed_view(req,desc,memory,reads,bound,users);
    };
    require(run().address == 0x2000);
    users[3] = 4;
    const auto shifted = run();
    require(shifted.address == 0x2004 && shifted.bytes[0] == 11 && shifted.bytes[shifted.stride] == 22);
    users[2] = 0;
    reject(run);
    users[2] = 1;
    for (auto bad : {1u,12u,0xfffffffcu}) { users[3] = bad; reject(run); }
    users[3] = 8;
    require(run().bytes.size() == 40);
    words[3] = 0;
    reject(run);
    words[3] = 0x4dfac;
    require(run().address == 0x2008);
    const auto extract = E::three(E::extract_lo,literal(0x80000000u),literal(0x12345678u),literal((12u<<16)|28u));
    require(extract.resolve({},{}) == 0x788u);
    const auto high = E::three(E::extract_hi,literal(0x80000000u),literal(0x12345678u),literal(64u<<16));
    require(high.resolve({},{}) == 0x12345678u);

    // Partial, stale and invalid controls never borrow a prior binding.
    ScalarMemory sampler(0);
    for (unsigned n = 0; n < 3; ++n) sampler.define(40+n,literal(n ? 0 : 0x92));
    reject([&]{ sampler.composed(40,true); });
    sampler.define(43,literal(0));
    const auto ref = sampler.composed(40,true);
    require(descriptor<4>(ref,{},{},{}) == std::array<Word,4>{0x92,0,0,0});
    std::array<Word,4> loaded{0x92,0,0,0};
    const std::array<Read,1> source{Read{0,0,16,true}};
    const std::array<Bound,1> binding{Bound{0,bytes(loaded)}};
    const DescriptorRef indirect{0,0};
    require(descriptor<4>(indirect,source,binding,{}) == descriptor<4>(ref,{},{},{}));
    loaded[2] = 0x06000000;
    require(descriptor<4>(indirect,source,binding,{}) != descriptor<4>(ref,{},{},{}));
    reject([&]{ descriptor<4>(indirect,source,{},{}); });
    sampler.define(40,literal(1));
    require(descriptor<4>(ref,{},{},{})[0] == 0x92);
    require(descriptor<4>(sampler.composed(40,true),{},{},{})[0] == 1);
}

// Model only the host decision. The translator must prove uniform VCC and
// select the arm before issuing any of its loads.
static void conditional_raw_load() {
    std::array<Word,6> users{0x1000,16u<<16,1,0x4dfac,0x2000,0};
    std::array<Word,4> constants{};
    const std::array<uint8_t,4> raw{7,8,9,10};
    const Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(constants.data()),sizeof(constants)}},
        {0x2014,raw}};
    const auto only_source = std::span(memory).first(1);
    const auto no_pointer = std::span(users).first(4);
    // Independent expected outcomes for +0, -0, subnormal, normal,
    // infinity and both quiet and signaling NaNs.
    for (auto [bits, active] : std::initializer_list<std::pair<Word,bool>>{
            {0,true},{0x80000000,true},{1,false},{0x80000001,false},
            {0x3f800000,false},{0xff800000,false},{0x7fc00000,false},{0xff800001,false}}) {
        constants = {active ? 1u : 0u,0,bits,0};
        ScalarMemory sm(8);
        std::vector<Read> reads;
        std::string args;
        sm.load(reads,args,true,8,40,4,0);
        sm.load(reads,args,true,8,50,1,8);
        auto decide = [&]{ return sm.specialize_zero_f32(50,reads,no_pointer,only_source); };
        unsupported(decide);
        sm.wait();
        rejects("missing_range",[&]{ sm.specialize_zero_f32(50,reads,no_pointer,{}); });
        const Snapshot overlap[]{memory[0],memory[0]};
        rejects("overlapping_snapshot",[&]{ sm.specialize_zero_f32(50,reads,no_pointer,overlap); });
        unsupported([&]{ sm.specialize_zero_f32(50,std::span(reads).first(1),users,memory); });
        require(!reads[1].expected_zero_f32.has_value());
        const bool take = decide();
        require(take == active && reads[1].slot == reads[0].slot);
        auto malformed = reads;
        malformed[1].bytes = 8;
        rejects("invalid_scalar_predicate",[&]{ archive_graphics::bind(malformed,users,memory); });
        constants[2] = active ? 1 : 0;
        rejects("stale_scalar_predicate",decide);
        constants[2] = bits;
        sm.invalidate(50);
        unsupported(decide);
        const auto before = args;
        if (take) {
            sm.load(reads,args,false,12,52,1,20);
            unsupported([&]{ sm.read(52); });
            unsupported([&]{ sm.invalidate(52); });
            sm.wait();
            require(sm.read(52) == "b4[0]");
            rejects("missing_range",[&]{ archive_graphics::bind(reads,users,only_source); });
            rejects("invalid_scalar_descriptor_slot",[&]{ archive_graphics::bind(reads,no_pointer,memory); });
            const Snapshot partial[]{memory[0],{0x2014,std::span(raw).first(3)}};
            rejects("missing_range",[&]{ archive_graphics::bind(reads,users,partial); });
            const auto result = archive_graphics::bind(reads,users,memory);
            require(result.size() == 2 && result[1].slot == 4 &&
                    result[1].data.data() == raw.data() && result[1].data.size() == 4);
        } else {
            require(args == before && reads.size() == 2);
            unsupported([&]{ sm.read(52); });
            const auto result = archive_graphics::bind(reads,no_pointer,only_source);
            require(result.size() == 1 && result[0].slot == 0 && result[0].data.size() == 16);
        }
        users[4] = 3;
        auto invalid = [&]{ return archive_graphics::bind(reads,users,only_source); };
        if (active) rejects("invalid_scalar_pointer",invalid);
        else require(invalid().size() == 1);
        // Both directions must fail before inspecting the conditional pointer.
        constants[2] = active ? 1 : 0;
        rejects("stale_scalar_predicate",invalid);
        users[4] = 0x2000;
        unsupported([&]{ sm.specialize_zero_f32(40,reads,users,memory); });
        unsupported([&]{ sm.specialize_zero_f32(8,reads,users,memory); });
        if (active) unsupported([&]{ sm.specialize_zero_f32(52,reads,users,memory); });
    }
}

// Model VCCZ fallthrough with a nonempty EXEC. No branch outcome is
// inferred from the shader alone. Compare against host IEEE operations.
static void predicate_words() {
    using enum ScalarCompare;
    for (auto op : {zero_neq_src,src_gt_zero}) {
        const bool wide = op == zero_neq_src;
        for (bool indirect : {false,true}) {
            if (wide && !indirect) continue;
            for (Word bits : {0u,0x80000000u,1u,0x80000001u,0x007fffffu,0x3f800000u,
                              0xbf800000u,0x7f800000u,0xff800000u,0x7fc00000u,0xff800001u}) {
                const float x = std::bit_cast<float>(bits);
                const bool expected = wide ? 0.0f != x : x > 0.0f;
                const Word opposite = expected ? 0u : 0x3f800000u;
                const Word descriptor[]{0x2000,16u<<16,2,0x4dfac};
                const Word pointer[]{0x1000,0};
                const auto users = indirect ? std::span<const Word>(pointer) :
                                              std::span<const Word>(descriptor);
                Word data[]{opposite,opposite,opposite,opposite,opposite,opposite,opposite,opposite};
                const unsigned selected = wide ? 7 : 1;
                data[selected] = bits;
                const Snapshot memory[]{
                    {0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
                    {0x1010,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}}};
                ScalarMemory sm(0);
                std::vector<Read> reads;
                std::string args;
                const unsigned base = indirect ? 32 : 0;
                if (indirect) {
                    sm.load(reads,args,false,0,base,4,16);
                    unsupported([&]{ sm.load(reads,args,true,base,40,1,4); });
                    sm.wait();
                }
                // Reuse an exact indirect slot or a larger direct prefix.
                const unsigned count = wide ? 4 : 1;
                const unsigned offset = wide ? 16 : 4;
                sm.load(reads,args,true,base,48,indirect ? count : 8,indirect ? offset : 0);
                sm.load(reads,args,true,base,40,count,offset);
                const unsigned reg = wide ? 43 : 40;
                auto decide = [&]{ return sm.specialize_compare_f32(op,reg,reads,users,memory); };
                unsupported(decide);
                sm.wait();
                if (wide) unsupported([&]{ sm.specialize_compare_f32(op,42,reads,users,memory); });
                unsupported([&]{ sm.specialize_compare_f32(wide ? src_gt_zero : zero_neq_src,
                                                            reg,reads,users,memory); });
                require(!reads.back().predicate && reads.back().slot == reads[reads.size()-2].slot);
                require(decide() == expected);
                sm.invalidate(reg);
                unsupported(decide);
                if (indirect) sm.invalidate(base);
                // Neither the conditional pointer nor its range is supplied.
                if (expected) sm.load(reads,args,false,8,52,4,32);
                auto bind_now = [&]{ return archive_graphics::bind(reads,users,memory); };
                if (expected) rejects("invalid_scalar_descriptor_slot",bind_now);
                else require(bind_now().size() == (indirect ? 2 : 1));
                data[selected] = opposite;
                rejects("stale_scalar_predicate",bind_now);
            }
        }
    }
}

static void predicate_evidence() {
    using enum ScalarCompare;
    ScalarMemory sm(0);
    std::vector<Read> reads;
    std::string args;
    const Word users[]{0x1000,0,0x3000,0};
    Word descriptor[]{0x2000,16u<<16,2,0x4dfac};
    Word data[]{0,0,0,1};
    const Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}},
        {0x2010,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
        {0x3000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}}};
    sm.load(reads,args,false,0,32,4,0);
    sm.wait();
    unsupported([&]{ sm.specialize_compare_f32(zero_neq_src,35,reads,users,memory); });
    sm.load(reads,args,true,32,40,4,16);
    sm.wait();
    auto decide = [&](std::span<const Snapshot> snapshots) {
        return sm.specialize_compare_f32(zero_neq_src,43,reads,users,snapshots);
    };
    rejects("missing_range",[&]{ decide(std::span(memory).subspan(1)); });
    const Snapshot overlap[]{memory[0],memory[1],{0x201c,memory[1].data.last(4)}};
    rejects("overlapping_snapshot",[&]{ decide(overlap); });
    descriptor[2] = 1;
    rejects("buffer_bounds",[&]{ decide(memory); });
    descriptor[2] = 2;
    require(!reads.back().predicate && decide(memory));
    auto bind_now = [&]{ return archive_graphics::bind(reads,users,memory); };
    reads[1].soffset = {{{ScalarOffset::literal,0}}};
    rejects("invalid_scalar_predicate",bind_now);
    reads[1].soffset = {};
    reads[0].soffset = {{{ScalarOffset::literal,0}}};
    rejects("invalid_scalar_predicate",bind_now);
    reads[0].soffset = {};
    reads[1].predicate->word = UINT32_MAX;
    rejects("invalid_scalar_predicate",bind_now);
    reads[1].predicate->word = 3;
    reads[1].parent = 1;
    rejects("invalid_scalar_predicate",bind_now);
    reads[1].parent = 0;
    reads[1].parent_word = UINT32_MAX;
    rejects("invalid_scalar_predicate",bind_now);
    reads[1].parent_word = 0;
    reads[1].offset = UINT32_MAX-3;
    rejects("scalar_offset_overflow",bind_now);
    reads[1].offset = 16;
    sm.load(reads,args,false,2,52,4,0);
    require(bind_now().size() == 3);
    const auto partial = std::span(memory).first(2);
    rejects("missing_range",[&]{ archive_graphics::bind(reads,users,partial); });
    descriptor[3] ^= 1;
    rejects("unsupported_buffer_control",bind_now);
    descriptor[3] ^= 1;
    descriptor[0] = 0x4000;
    rejects("missing_range",bind_now);
    descriptor[0] = 0x2000;
    data[3] = 0;
    rejects("stale_scalar_predicate",[&]{ decide(partial); });
    rejects("stale_scalar_predicate",[&]{ archive_graphics::bind(reads,users,partial); });
}

#include "archive_pixel_float_loop_test.hpp"
#include "archive_nested_pair_test.hpp"

// A generated standalone SAVEEXEC/EXECZ arm. The unconditional x4 is
// s[36:37]+80. A separate direct V# at s24 binds a prefix through +100.
// Inside the arm, reload the x4, then consume both VCC words at +88.
static void linked_pair_translation() {
    constexpr Word wait = 0xbf8cc07f;
    WordBuffer vertex{0x4000,{
        0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1,
        0xf4080c12,0xfa000050,wait,0xf4200d0c,0xfa000060,wait,
        0x7c020a80,0xbe96246a,0xbf88000d,0x20000a80,
        0xf4080f12,0xfa000050,0x10040b08,0x3e040b08,wait,
        0xf4241a9e,0xfa000058,0x10040b08,0x3e040b08,wait,
        0x7e0a026a,0x7e10026b,0xbefe0416,0xf80008cf,0x08050805,0xbf810000}};
    auto& code = vertex.words;
    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<Word,4> desc{0x2000,0x100000,7,0x4dfac};
    std::ranges::copy(desc,users.begin()+16);
    std::array<Word,28> data{};
    data[22] = 37;
    data[23] = 53;
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    // Match replay: the program allocation is separate from resources.
    Snapshot memory[]{{0x1050,bytes(desc)},{0x2000,bytes(data)}};
    const VertexState draw{.base=0x4000,.users=users,.memory=memory,.vertex_count=3};
    unsigned calls = 0;
    auto run = [&] {
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage, std::span<const Bound> buffers) {
            const std::string_view source = stage.source;
            require(stage.reads.size() == 2 && stage.reads[1].offset == 96 && stage.reads[1].bytes == 4);
            ++calls;
            require(buffers.size() == 2 && buffers[0].slot == 16 && buffers[1].slot == 28);
            require(buffers[0].data.size() == 100 && buffers[0].data.data() == bytes(data).data());
            require(buffers[1].data.size() == 16 && buffers[1].data.data() == bytes(desc).data());
            // Both dereferences stay under the varying predicate, including
            // on empty and mixed EXEC. The bypass must never read either.
            for (unsigned j : {22u,23u}) {
                const auto use = "b16[" + std::to_string(j) + "]";
                const auto guarded = "(rdna_compare(0u, id, 1u)) ? " + use + " : 0u";
                require(source.contains(guarded) && source.find(use) == source.rfind(use));
            }
        });
    };
    auto reject_lowering = [&](auto op, std::string_view message) {
        try { op(); }
        catch (const std::runtime_error& e) {
            require(std::string_view(e.what()).contains(message));
            return;
        }
        throw std::runtime_error("accepted unchecked vertex pair");
    };
    // The general stage-returning API has no proof lifetime contract.
    reject_lowering([&]{ vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw); },
                    "unconditional x2 coverage");
    run();
    desc[2] = 8;
    rejects("missing_pair_binding",run);
    desc[2] = 7;
    memory[1].data = bytes(data).first(96); // pair present, mandatory prefix incomplete
    rejects("missing_range",run);
    memory[1].data = bytes(data);
    code[18] = 0xfa000058; // prefix ends after the first word
    rejects("missing_pair_binding",run);
    code[18] = 0xfa000060;
    vertex.address += 256;
    rejects("invalid_pair_draw",run);
    vertex.address = draw.base;
    memory[1].address = draw.base-4;
    rejects("ambiguous_pair_program",run);
    memory[1].address = 0x2000;
    code[33] = 0xbf8c0070;
    reject_lowering(run,"unsupported vertex dataflow");
    code[33] = wait;
    code[36] = 0xbefe0414;
    reject_lowering(run,"unsupported vertex dataflow");
    code[36] = 0xbefe0416;
    run();
    require(calls == 2);

    // Same entry, different mandatory slot and pair immediate. A cached
    // translation would still name b16 and start at word 22.
    std::ranges::copy(desc,users.begin()+20);
    code[17] = 0xf4200d0e;
    code[30] = 0xfa000054;
    draw.with_linked_pairs(vertex,[&](const MetalStage& stage, std::span<const Bound> buffers) {
        const std::string_view source = stage.source;
        ++calls;
        require(buffers.size() == 2 && buffers[0].slot == 20 && !source.contains("b16["));
        require(source.contains("? b20[21] : 0u") && source.contains("? b20[22] : 0u"));
    });
    require(calls == 3);

    // Existing static x2 coverage does not depend on the new proof.
    // Even a program alias in the resource map must not invoke it.
    code[17] = 0xf4240d18;
    code[18] = code[30] = 0xfa000058;
    const Snapshot shared[]{memory[0],memory[1],{draw.base,bytes(data)}};
    auto prior = draw;
    prior.memory = shared;
    const auto original = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),prior);
    prior.with_linked_pairs(vertex,[&](const MetalStage& stage, std::span<const Bound> buffers) {
        ++calls;
        require(stage.source == original.source && stage.varyings == original.varyings);
        require(buffers.size() == 2 && buffers[0].data.size() == 8);
    });
    require(calls == 4);
}

// Generate both the raw reload source and a direct user V# with an
// independently mandatory prefix. The pair lies before its logical read.
static void guarded_pair_bindings() {
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    sm.load(reads,args,false,8,20,4,16);
    sm.wait();
    sm.load(reads,args,true,12,24,1,24);
    sm.wait();
    std::array<Word,8> users{0x1000,0,0,0, 0x2000,0x100000,2,0x4dfac};
    std::array<Word,4> desc{0x2000,0x100000,2,0x4dfac};
    std::array<Word,8> data{1,2,3,4,5,6,7,8};
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    Snapshot memory[]{{0x1010,bytes(desc)},{0x2000,bytes(data)}};
    struct Draw {
        Address base;
        unsigned vertex_count;
        std::span<const Word> users;
        std::span<const Snapshot> memory, fixture;
    } draw{0x4000,3,users,memory,{}};
    const unsigned both[]{0,1};
    auto prove = [&](const PairBinding* prior = nullptr) {
        return bind_guarded_pair(draw,reads,both,0,16,prior);
    };
    const auto proof = prove();
    require(proof.read == 1 && proof.slot == 4 && proof.word == 4 && proof.table == 0x1010);
    auto consume = [&](PairBinding p, Word lo, Word hi) {
        const auto bound = archive_graphics::bind(reads,draw.users,draw.memory);
        const auto b = std::ranges::find(bound,p.slot,&Bound::slot);
        require(b != bound.end() && b->data.size() >= p.word*4+8);
        Word pair[2];
        std::memcpy(pair,b->data.data()+p.word*4,8);
        require(pair[0] == lo && pair[1] == hi);
    };
    consume(proof,5,6);
    // A private arm has no snapshot at this pointer. Proving the
    // mandatory pair must not attempt to resolve that arm.
    reads.push_back({0,256,4,true,-1,0,2});
    require(prove(&proof) == proof);
    reads.pop_back();
    // No retained payload or span. Same logical binding, new storage.
    {
        const std::array<Word,8> next{8,7,6,5,4,3,2,1};
        memory[1].data = bytes(next);
        consume(prove(&proof),4,3);
        memory[1].data = bytes(data);
    }
    reads[1].slot = 3;
    rejects("stale_pair_binding",[&]{ prove(&proof); });
    reads[1].slot = 4;
    reads[0].slot = 2;
    rejects("stale_pair_binding",[&]{ prove(&proof); });
    reads[0].slot = 0;
    users[0] = 0x1100;
    memory[0].address = 0x1110;
    rejects("stale_pair_binding",[&]{ prove(&proof); });
    users[0] = 0x1000;
    memory[0].address = 0x1010;
    desc[2] = 3; // same address, different full V#
    rejects("missing_pair_binding",[&]{ prove(&proof); });
    desc[2] = 2;
    desc[0] = users[4] = memory[1].address = 0x3000;
    rejects("stale_pair_binding",[&]{ prove(&proof); });
    consume(prove(),5,6);
    desc[0] = users[4] = memory[1].address = 0x2000;
    draw.fixture = memory;
    rejects("invalid_pair_draw",[&]{ prove(); });
    draw.fixture = {};
    draw.vertex_count = 0;
    rejects("invalid_pair_draw",[&]{ prove(); });
    draw.vertex_count = 3;
    rejects("missing_pair_binding",[&]{ bind_guarded_pair(draw,reads,std::span(both).first(1),0,16); });
    rejects("invalid_pair_draw",[&]{ bind_guarded_pair(draw,reads,both,0,UINT32_MAX-3); });
    rejects("buffer_bounds",[&]{ bind_guarded_pair(draw,reads,both,0,28); });
    rejects("unaligned_buffer",[&]{ bind_guarded_pair(draw,reads,both,0,14); });
    desc[0] = 0xfffffff0;
    desc[1] = 0x10ffff;
    rejects("buffer_overflow",[&]{ prove(); });
    desc[0] = 0x2000;
    desc[1] = 0x100000;
    Snapshot split[]{memory[0],{0x2000,bytes(data).first(20)},{0x2014,bytes(data).subspan(20)}};
    draw.memory = split;
    rejects("missing_range",[&]{ prove(); });
    split[1] = memory[1];
    rejects("overlapping_snapshot",[&]{ prove(); });
    draw.memory = memory;
    require(prove(&proof) == proof);

    // A nonmandatory request sharing the slot cannot extend the proof.
    const unsigned all[]{0,1,2};
    reads.push_back(reads[1]);
    reads[1].offset = 16;
    rejects("missing_pair_binding",[&]{ prove(); });
    require(bind_guarded_pair(draw,reads,all,0,16).read == 2);
    reads.pop_back();

    // The same descriptor through an indirect slot has no prefix.
    reads[1] = {0,12,16,false,0,0,1};
    auto indirect = prove();
    require(indirect.word == 1 && indirect.slot == 1);
    consume(indirect,5,6);
    reads[1].offset = 16;
    reads[1].bytes = 8;
    require(prove().word == 0);
    const auto exact = prove();
    reads[1].offset = 20;
    rejects("stale_pair_binding",[&]{ bind_guarded_pair(draw,reads,both,0,20,&exact); });
    reads[1].offset = 16;
    reads.push_back({0,12,16,false,0,0,2});
    rejects("ambiguous_pair_binding",[&]{ bind_guarded_pair(draw,reads,all,0,16); });
    reads[1].bytes = 4;
    reads[2] = {0,20,4,false,0,0,2};
    auto missing = [&]{ bind_guarded_pair(draw,reads,all,0,16); };
    rejects("missing_pair_binding",missing); // two adjacent slots
    reads[1].offset = 12;
    reads[2].offset = 24;
    rejects("missing_pair_binding",missing); // full snapshot, gap between requests
}

// Both skips must work with the mandatory word alone. The selected
// path needs all four bytes of the adjacent word.
static void nested_vcc_word() {
    std::vector<Read> reads{{22,0,4,true}, {16,64,16}, {16,32,16}, {22,4,4,true}};
    reads.back().slot = 0;
    VertexVccRead target{0,vertex_direct_vcc | 1,4,4,2};
    target.select_word(reads,std::array{0u,1u},require);
    uint32_t user[24]{}, data[20]{}, raw[]{17, 31};
    user[16] = 0x1000;
    user[17] = 16u << 16;
    user[18] = 5;
    user[19] = 0x4dfac;
    user[22] = 0x2000;
    auto run = [&](unsigned outer, unsigned inner, unsigned bytes, unsigned want) {
        data[16] = outer;
        data[9] = inner;
        Snapshot mem[]{{0x1000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
                       {0x2000,{reinterpret_cast<const uint8_t*>(raw),bytes}}};
        try {
            auto buffers = archive_graphics::bind(reads,user,mem);
            require(want && !buffers.empty() && buffers.front().slot == 0 && buffers.front().data.size() == 4);
            Word actual;
            std::memcpy(&actual,buffers.front().data.data(),sizeof(actual));
            require(actual == want);
        } catch (const ps5::gpu::Error& e) {
            require(!want && std::string_view(e.reason) == "missing_range" && e.address == 0x2004 && e.bytes == 4);
        }
    };
    for (auto zero : {0u,0x80000000u,0x7fc00001u,0xff800001u,0xbf800000u})
        for (auto pos : {1u,0x3f800000u,0x7f800000u}) {
            run(pos,pos,4,17);
            run(zero,zero,4,17);
            run(zero,pos,7,0);
            run(zero,pos,8,31);
        }
}

// Generated TABLE_BASE and nested VCCZ arm from test_vertex_vcc_direct.
// The bypass can use the original entry even with no second table present.
static void nested_vcc_table() {
    const Word code[]{
        0x8710ff03u,0x000000ffu,0x9391ff03u,0x00080008u,0x8f128c11u,0x887c1012u,
        0xbf900009u,0x819211c0u,0x90fe12c1u,0xf8000941u,0x00000000u,0xbf8cff0fu,
        0x819210c0u,0x90fe12c1u,0xf4000d0fu,0xfa000000u,0xbf8cc07fu,0x876b9f34u,
        0x8f6a846bu,0xf4080e0eu,0xd4000000u,0xbf8cc07fu,0xf4280c0cu,0xfa000040u,
        0xbf8cc07fu,0x7c0900f9u,0x86860030u,0xbf860003u,0x7e0a0281u,0x7e100282u,
        0xbf82001du,0xf428010cu,0xfa000020u,0xbf8cc07fu,0x7c0900f9u,0x86860005u,
        0x7c0900f9u,0x86868406u,0x7c0900f9u,0x86868607u,0xbf860012u,0xf400010fu,
        0xfa000004u,0xbf8cc07fu,0x9385ff04u,0x000c000eu,0x93eaff04u,0x0001001au,
        0x876b9f04u,0xbf066a80u,0x8580807eu,0x8f6a846bu,0xd5010000u,0x00020b08u,
        0xf408000eu,0xd4000000u,0xbf8cc07fu,0x7e0a0203u,0xbf820001u,0x7e0a0283u,
        0xf80008cfu,0x08050805u,0xbf810000u};
    auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    Word users[24]{}, votes[20]{}, raw[]{2, 31}, old[]{1,2,3,4}, next[]{5,6,7,8};
    users[16] = 0x1000;
    users[17] = 16u << 16;
    users[18] = 5;
    users[19] = 0x4dfac;
    users[20] = 0x2000;
    users[22] = 0x3000;
    auto run = [&](Word outer, Word inner, unsigned bytes, Word expected) {
        votes[16] = outer;
        votes[9] = inner;
        Snapshot mem[]{{0x1000,{reinterpret_cast<const uint8_t*>(votes),sizeof(votes)}},
                       {0x3000,{reinterpret_cast<const uint8_t*>(raw),bytes ? 8u : 4u}},
                       {0x2020,{reinterpret_cast<const uint8_t*>(old),16}},
                       {0x21f0,{reinterpret_cast<const uint8_t*>(next),bytes}}};
        try {
            auto buffers = archive_graphics::bind(stage.reads,users,mem);
            auto b = std::ranges::find(buffers,stage.reads.back().slot,&Bound::slot);
            require(expected && b != buffers.end() && b->data.size() == 16);
            Word last;
            std::memcpy(&last,b->data.data()+12,4);
            require(last == expected);
        } catch (const Error& e) {
            require(!expected && std::string_view(e.reason) == "missing_range" &&
                   e.address == 0x21f0 && e.bytes == 16);
        }
    };
    run(1,1,0,4);
    run(0,0,0,4);
    run(0,1,15,0);
    run(0,1,16,8);
    raw[1] = 2;
    run(0,1,16,4);
}

int main() try {
    nested_vcc_table();
    nested_vcc_word();
    guarded_pair_bindings();
    linked_pair_translation();
    nested_pair_translation();
    float_loop_bounds();
    float_loop_reads();
    predicate_words();
    predicate_evidence();
    conditional_raw_load();
    synthesized_descriptors();
    image_loads();
    indexed_loads();
    check_pixel_bindings();
    indirect_loads();
    constexpr Address base = 0x1200001000;
    constexpr std::array<Word, 8> users{0x1000, 0x100012, 8, 0x4dfac,
                                       0x1040, 0x100012, 4, 0x4dfac};
    std::array<uint8_t, 132> data{};
    std::array memory{Snapshot{base-4, data}};
    require(archive_graphics::bind(std::span<const Read>{}, {}, {}).empty());
    const Read reads[]{{4, 0, 64}, {0, 12, 16}, {0, 4, 4}, {0, 8, 8}, {4, 0, 32}};
    const auto bound = archive_graphics::bind(reads, users, memory);
    require(bound.size() == 2);
    require(bound[0].slot == 0 && bound[0].data.data() == data.data()+4 && bound[0].data.size() == 28);
    require(bound[1].slot == 4 && bound[1].data.data() == data.data()+68 && bound[1].data.size() == 64);
    auto rejects = [](Read read, std::span<const Word> u, std::span<const Snapshot> m, std::string_view why) {
        try {
            (void)archive_graphics::bind({&read, 1}, u, m);
        } catch (const Error& e) {
            require(e.reason == why);
            return;
        }
        throw std::runtime_error("accepted invalid binding");
    };
    rejects({UINT32_MAX-1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    const Word null_ptr[]{0,0};
    const Word high_ptr[]{0,0x10000};
    rejects({0,0,4,true}, null_ptr, memory, "invalid_scalar_pointer");
    rejects({0,0,4,true}, high_ptr, memory, "buffer_overflow");
    const Read collision[]{{0,0,4},{4,0,4,false,-1,0,0}};
    try {
        (void)archive_graphics::bind(collision, users, memory);
        throw std::runtime_error("accepted overlapping Metal slots");
    } catch (const Error& e) {
        require(std::string_view(e.reason) == "scalar_slot_conflict");
    }
    rejects({1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    rejects({4,0,4}, std::span(users).first(7), memory, "invalid_scalar_descriptor_slot");
    rejects({0,0,12}, users, memory, "invalid_scalar_load_width");
    rejects({0,3,4}, users, memory, "unaligned_buffer");
    rejects({0,UINT32_MAX-3,4}, users, memory, "buffer_bounds");
    rejects({4,60,8}, users, memory, "buffer_bounds");
    auto bad = users;
    bad[3] ^= 1;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_control");
    bad = users;
    bad[1] |= 0x80000000;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_stride");
    bad[0] = 0xfffffffc;
    bad[1] = 0x10ffff;
    rejects({0,0,4}, bad, memory, "buffer_overflow");
    std::array partial{Snapshot{base+4, std::span(data).first(4)}};
    rejects({0,4,4}, users, partial, "missing_range");
    std::array overlap{partial[0], memory[0]};
    rejects({0,4,4}, users, overlap, "overlapping_snapshot");
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
