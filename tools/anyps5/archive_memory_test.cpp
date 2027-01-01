#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "archive_vector_memory_test.hpp"

using namespace ShaderRecompiler;

static void check_guarded_bindings() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("guarded read mismatch"); };
    // Generated guarded RAW + BUFFER and an inactive RAW branch.
    const Word active[]{0xbe8c247e, 0xbf880005, 0xf4080100, 0xfa000010, 0xbf8cc07f, 0xf4240202,
        0xfa000008, 0xbefe040c, 0xbf8cc07f, 0x7e000208, 0xf800180f, 0x0, 0xbf810000};
    const Word skipped[]{0x7e000280, 0xbe8c2480, 0xbf880002, 0xf4080100, 0xfa000010, 0xbefe040c,
        0xf800180f, 0x0, 0xbf810000};
    const auto off = pixel_msl(RdnaInstructionDecoder{}.Decode(skipped));
    require(off.reads.empty() && archive_graphics::bind(off.reads,{},{}).empty());
    const auto on = pixel_msl(RdnaInstructionDecoder{}.Decode(active));
    require(on.reads.size() == 2 && on.reads[1].parent == 0 && on.reads[1].bytes == 8);
    const Word user[]{0x1000,0};
    const Word table[]{0x2000,16u << 16,1,0x4dfac};
    const uint8_t first[8]{1}, second[8]{2};
    const Snapshot root{0x1010,{reinterpret_cast<const uint8_t*>(table),sizeof(table)}};
    for (auto data : {first,second}) {
        const Snapshot memory[]{root,{0x2008,{data,8}}};
        const auto bound = archive_graphics::bind(on.reads,user,memory);
        require(bound.size() == 2 && bound[1].data.data() == data && bound[1].data.size() == 8);
    }
    auto reject = [&](std::span<const Word> users, std::span<const Snapshot> memory) {
        try { (void)archive_graphics::bind(on.reads,users,memory); }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted incomplete request");
    };
    const Snapshot short_read[]{root,{0x2008,{first,7}}};
    const Snapshot complete[]{root,{0x2008,first}};
    reject({},complete);
    reject(std::span(user).first(1),complete);
    reject(user,{});
    reject(user,short_read);
    const Snapshot short_table[]{{0x1010,root.data.first(15)},{0x2008,first}};
    reject(user,short_table);
}

static void check_typed_offsets() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    using Code = std::vector<Word>;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("typed buffer offset mismatch");
    };
    auto translate = [](const Code& code) { return pixel_msl(RdnaInstructionDecoder{}.Decode(code)); };
    auto invalid = [&](const Code& code) {
        try { (void)translate(code); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unproven typed offset");
    };
    // A loaded descriptor, a scaled address split into index and low
    // nibble, and a plain copy into VADDR+1. VDATA overlaps both inputs.
    for (bool pair : {false,true}) {
        Code code{
            0xf408040e,0xfa000010,0xbf8cc07f, // s16:19 from s28:29
            0x7e080280,pair ? 0x160c08c0u : 0x340c0886u, // v6 = u24(v4)*64 or v4<<6
            0x360e0c8f,0x30080c84,0x4a080881,0x7e0a0307, // v7=v6&15, v4=(v6>>4)+1, v5=v7
            pair ? 0xea013008u : 0xea6a3000u,0x80040404,0xbf8c3f70,
            0xf800180f,pair ? 0x05040504u : 0x06060504u,0xbf810000
        };
        const auto stage = translate(code);
        const auto& request = stage.buffers.at(0);
        check(request.descriptor == DescriptorRef{0,0} && stage.buffers.size() == 1 &&
              stage.source.contains(pair ? "(r12 & 0xffffffu) * 64u" : "r12 << (6u & 31u)") &&
              stage.source.contains(pair ? "data0[r28 * shape0.x + 3u]" : "data0[r28 * shape0.x + 2u]"));
        std::array<Word,30> users{};
        users[28] = 0x1000;
        std::array<Word,4> table{0x2000,16u<<16,2,pair ? 0x40facu : 0x4dfacu};
        const std::array<uint8_t,32> data{};
        const Snapshot memory[]{{0x1010,{reinterpret_cast<const uint8_t*>(table.data()),16}},
                                {0x2000,data}};
        auto resolve = [&](std::span<const Snapshot> snapshots) {
            const auto bound = archive_graphics::bind(stage.reads,users,snapshots);
            const auto words = descriptor<4>(request.descriptor,stage.reads,bound,users);
            return indexed_view(request,words,snapshots);
        };
        check(resolve(memory).bytes.size() == 32);
        auto reject = [&](std::string_view why, std::span<const Snapshot> snapshots) {
            try { (void)resolve(snapshots); }
            catch (const Error& e) { check(e.reason == why); return; }
            throw std::runtime_error("accepted incompatible MTBUF view");
        };
        const Snapshot alias[]{memory[0],memory[1],{0x201c,std::span(data).last(4)}};
        reject("overlapping_snapshot",alias);
        const Snapshot short_view[]{memory[0],{0x2000,std::span(data).first(31)}};
        reject("missing_range",short_view);
        table[1] = 12u<<16;
        reject("buffer_bounds",memory);
        for (Word stride : {14u,0x4010u,0x8010u}) {
            table[1] = stride<<16;
            reject("invalid_indexed_buffer",memory);
        }
        table[1] = 16u<<16;
        for (Word control : {pair ? 0x4dfacu : 0x40facu,0x40fadu,0x4dfaeu,0x14204u}) {
            table[3] = control;
            reject("unsupported_buffer_control",memory);
        }
        auto direct = code;
        direct[5] = 0x360a0c8f; // mask directly into v5
        direct.erase(direct.begin()+8);
        check(translate(direct).buffers.size() == 1);
        for (auto [pos,value] : std::initializer_list<std::pair<unsigned,Word>>{
                 {2,0xbf800000}, // descriptor pending
                 {4,pair ? 0x160c08bfu : 0x340c0883u}, // different scale
                 {5,0x360e0cc0}, // mask can retain bit 6
                 {8,0x7e0a0281}, // overwrite the zero
                 {10,0x81040404}, // scalar offset
                 {11,0xbf8c3f71}}) { // result pending
            auto bad = code;
            bad[pos] = value;
            invalid(bad);
        }
        auto guarded = code;
        guarded.insert(guarded.begin()+12,0xbefe040c);
        guarded.insert(guarded.begin()+9,{0x7d840480,0xbe8c246a,0xbf880003});
        check(translate(guarded).source.contains("(p36) && r28 < shape0.y"));
        auto joined = code;
        joined.insert(joined.begin()+9,{0x7d840480,0xbe8c246a,0xbf880001,0x7e0a0281,0xbefe040c});
        invalid(joined); // v5 can be nonzero after the join
        auto stale = code;
        stale.insert(stale.begin()+9,{0xe0302000,0x80030504}); // pending replacement of v5
        invalid(stale);
    }
    // Same V# but different typed formats must never share validation.
    const auto mixed = translate({0x7e080281,0x7e0a0280,0xea013008,0x80030004,
                                  0xea692000,0x80030204,0xbf8c3f70,0xf800180f,0x03020100,0xbf810000});
    check(mixed.buffers.size() == 2 && mixed.buffers[0].typed == TypedFormat::float_xy &&
          mixed.buffers[1].typed == TypedFormat::float_xyzw);
}

static void check_pixel_writes() {
    using namespace archive_graphics;
    using ps5::gpu::Word;
    // The index and coordinates are identical across lanes. Neither a
    // returned atomic value nor an ignored result permits a read-only view.
    auto check = [](Word op, Word operands, std::string reason) {
        auto translate = [&](Word mask, Word index) {
            const Word code[]{
                0x7e000280,0x7e020281,0x7e040282,0x7e060283, // payload
                0x7e080200u | index,0x7e0a0280, // index or xy
                0x7d840480,mask,0xbf880002, // compare, save EXEC, branch if empty
                op,operands,0xbefe040c,0xbf8c3f70,0xf800180f,0x03020100,0xbf810000
            };
            return pixel_msl(RdnaInstructionDecoder{}.Decode(code));
        };
        // An EXECZ bypass does not even issue the instruction.
        const auto skipped = translate(0xbe8c2480,128);
        if (!skipped.buffers.empty() || !skipped.samples.empty())
            throw std::runtime_error("bound a skipped write");
        // EXEC and VCC masks, with zero or UINT_MAX as the index or X.
        for (Word mask : {0xbe8c247eu,0xbe8c246au}) for (Word index : {128u,193u}) {
            try { (void)translate(mask,index); }
            catch (const std::runtime_error& e) {
                if (e.what() == reason + " at byte 36") continue;
                throw;
            }
            throw std::runtime_error("accepted unproven pixel write");
        }
    };
    for (Word operands : {0x80030004u,0x80060004u,0x80190004u}) { // user descriptor or undefined s100
        check(0xe0c82000,operands,"unproven writable buffer and atomic ordering");
        check(0xe0c86000,operands,"unproven writable buffer and atomic ordering");
        check(0xe0102000,operands,"unproven writable formatted buffer and store ordering");
        check(0xe0102002,operands,"unproven writable formatted buffer and store ordering");
    }
    check(0xf0200f08,0x00020004,"unproven writable image and store ordering");
    check(0xf0200f08,0x00180004,"unproven writable image and store ordering");
}

static void check_masked_writes() {
    using namespace archive_graphics;
    using ps5::gpu::Word;
    // No EXECZ branch. v0 is both the exported payload and atomic
    // destination. An empty mask must leave its reaching definition intact.
    auto translate = [](Word mask, Word op, Word operands, Word restore = 0xbefe040c) {
        const Word code[]{
            0x7e000281,0x7e020282,0x7e040283,0x7e060284,
            0x7e080280,0x7e0a0280,0x7d840480,
            mask,op,operands,restore,0xf800180f,0x03020100,0xbf810000
        };
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code));
    };
    auto reject = [&](Word mask, Word op, Word operands, Word restore = 0xbefe040c) {
        try { (void)translate(mask,op,operands,restore); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unproven straight-line write");
    };
    constexpr Word empty = 0xbe8c2480;
    const auto reference = translate(empty,0xbf800000,0xbf800000);
    auto check = [&](Word op, Word operands) {
        const auto stage = translate(empty,op,operands);
        if (stage.source != reference.source || !stage.buffers.empty() ||
            !stage.samples.empty() || !stage.reads.empty() || stage.user_words)
            throw std::runtime_error("masked write changed the pixel stage");
        reject(0xbe8c247e,op,operands); // incoming EXEC
        reject(0xbe8c246a,op,operands); // VCC
        reject(empty,op,operands,0xbefe040e); // wrong restore pair
    };
    check(0xe0102000,0x80030004);
    check(0xe0c86000,0x80060004);
    check(0xe0102000,0x80000004);
    check(0xe0c82000,0x80000004);
    check(0xe0c86000,0x80000000); // address aliases returned value
    check(0xf0200f08,0x00020004);
    reject(empty,0xe0102002,0x80000004); // nonzero byte offset
    reject(empty,0xe0c86000,0x81000004); // nonzero scalar offset
    reject(empty,0xf0200708,0x00020004); // partial channels

    // A suppressed store cannot authorize a subsequent write to the
    // same binding after EXEC is restored, even across a full VM wait.
    const Word ordered[]{
        0x7e000281,0x7e080280,empty,0xe0102000,0x80000004,
        0xbefe040c,0xbf8c3f70,0xe0c86000,0x80000004,
        0xf800180f,0,0xbf810000
    };
    try { (void)pixel_msl(RdnaInstructionDecoder{}.Decode(ordered)); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) == "unproven writable buffer and atomic ordering at byte 28") return;
        throw;
    }
    throw std::runtime_error("masked store authorized an active atomic");
}

static void check_pixel_writeback() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    auto reject = [](auto operation) {
        try { operation(); }
        catch (const Error&) { return; }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid output draw");
    };
    SubmissionCapture capture{};
    capture.origin = Origin::generated;
    capture.fragment = {0x20000,{0,0}};
    capture.resources.push_back({0x50002,{0,0,0,0}});
    for (Address base : {0u,1u,0x20004u,0x50000u,0x50004u})
        reject([&] { PixelWriteback invalid(capture,base,OutputKind::counter); });
    reject([&] { PixelWriteback invalid(capture,1ull << 48,OutputKind::counter); });
    capture.origin = Origin::live;
    reject([&] { PixelWriteback invalid(capture,0x70000,OutputKind::counter); });
    capture.origin = Origin::generated;
    PixelWriteback counter(capture,0x70000,OutputKind::counter);
    PixelRequest request;
    request.linked = true;
    request.formats = 9;
    request.users = {0x70000,4 << 16,1,0x1014fac};
    std::vector<Word> code{0x7e0002ff,0x01000000,0x7e080280,0xe0c86000,0x80000004,
                           0xbf8c3f70,0xf800180f,0,0xbf810000};
    auto translate = [&] { return pixel_msl(RdnaInstructionDecoder{}.Decode(code),request,&counter); };
    const auto source = translate().source;
    if (!source.contains("device atomic_uint* counter [[buffer(0)]]") ||
        !source.contains("if (!simd_is_helper_thread()) old_count = atomic_fetch_add_explicit(counter, r0, memory_order_relaxed)") ||
        !source.contains("uint4(old_count, old_count, old_count, old_count)"))
        throw std::runtime_error("missing ordered counter return");
    reject([&] { (void)pixel_msl(RdnaInstructionDecoder{}.Decode(code),request); });
    auto invalid = [&](Word& word, Word replacement) {
        const auto original = std::exchange(word,replacement);
        reject(translate);
        word = original;
    };
    // Relocating the descriptor must not change the emitted operation.
    const auto descriptor = request.users;
    auto groups = [&](Word& operands, auto generate) {
        const auto expected = generate();
        for (unsigned base = 0; base < 32; base += 4) {
            operands = 0x80000004u | ((base / 4) << 16);
            request.users.assign(32,0);
            std::ranges::copy(descriptor,request.users.begin()+base);
            if (generate() != expected) throw std::runtime_error("changed output after relocation");
            // A valid descriptor elsewhere cannot rescue the selected group.
            std::ranges::copy(descriptor,request.users.begin()+(base ^ 4));
            request.users[base] += 4;
            reject(generate);
            request.users[base] -= 4;
            request.users.resize(base+3);
            reject(generate);
        }
        operands = 0x80000004;
        request.users = descriptor;
    };
    groups(code[4],[&] { return translate().source; });
    request.users.insert(request.users.begin(),24,0);
    code[4] = 0x80060004;
    invalid(request.users[25],8 << 16);
    invalid(request.users[26],2);
    invalid(request.users[27],0x4dfac);
    invalid(code[4],0x81060004); // nonzero scalar offset
    invalid(code[4],0x80260004); // reserved bit
    invalid(code[4],0x80060704); // undefined payload
    invalid(code[4],0x80060007); // undefined index
    invalid(code[5],0xbf8c3f71); // vmcnt(1)
    request.users = descriptor;
    code[4] = 0x80000004;
    invalid(request.users[0],0x70004);
    invalid(request.users[1],8 << 16);
    invalid(request.users[2],2);
    invalid(request.users[3],0x4dfac);
    invalid(code[2],0x7e080281); // nonzero record
    invalid(code[2],0xbe8c2480); // EXEC change
    invalid(code[3],0xe0c86004); // offset
    invalid(code[4],0x80010004); // different SGPR binding
    invalid(code[5],0xbf8c3f71); // vmcnt(1)
    code[3] = 0xe0c82000;
    code.erase(code.begin()+5);
    const auto ignored = translate().source;
    if (ignored.contains("old_count") || !ignored.contains("uint4(r0, r0, r0, r0)") ||
        !ignored.contains("if (!simd_is_helper_thread()) atomic_fetch_add_explicit"))
        throw std::runtime_error("counter clobbered the addend");
    groups(code[4],[&] { return translate().source; });
    invalid(code[3],0xe0c86000); // returned add without a wait
    code.insert(code.begin()+5,{0xe0c82000,0x80000004});
    reject(translate);
    request.users.insert(request.users.end(),descriptor.begin(),descriptor.end());
    code[6] = 0x80010004;
    reject(translate); // a second group aliasing the same output is still a second writer
    request.users = descriptor;

    capture.resources = {{0x700ff,{0}}}; // last byte of padded row
    reject([&] { PixelWriteback invalid(capture,0x70000,OutputKind::image); });
    capture.resources.clear();
    reject([&] { PixelWriteback invalid(capture,0x70004,OutputKind::image); });
    capture.origin = Origin::live;
    reject([&] { PixelWriteback invalid(capture,0x70000,OutputKind::image); });
    capture.origin = Origin::generated;
    PixelWriteback buffer(capture,0x70000,OutputKind::buffer);
    PixelWriteback image(capture,0x70000,OutputKind::image);
    code = {0x7e0002f2,0x7e020280,0x7e040280,0x7e0602f2,0x7e080280,0x7e0a0280,
            0xe0102000,0x80000004,0xf800180f,0x03020100,0xbf810000};
    auto store = [&](const PixelWriteback& output) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(code),request,&output).source;
    };
    const auto word = store(buffer);
    if (!word.contains("device uint* destination [[buffer(0)]]") ||
        !word.contains("if (!simd_is_helper_thread()) destination[0] = r0;"))
        throw std::runtime_error("incorrect formatted store");
    groups(code[7],[&] { return store(buffer); });
    reject(translate); // a counter cannot authorize a formatted store
    code[4] = 0x7e080281;
    reject([&] { store(buffer); });
    code[4] = 0x7e080280;
    code[6] = 0xf0200f08;
    code[7] = 4;
    reject([&] { store(buffer); });
    request.users = {0x700,56u << 20,1u << 31,0x90000fac,63,0,0,0};
    auto texture = [&] { return store(image); };
    const auto rgba = texture();
    if (!rgba.contains("texture2d<float, access::write> destination [[texture(0)]]") ||
        !rgba.contains("if (!simd_is_helper_thread()) destination.write(as_type<float4>(uint4(r0, r4, r8, r12)), uint2(r16, r20));"))
        throw std::runtime_error("incorrect image store");
    reject([&] { (void)pixel_msl(RdnaInstructionDecoder{}.Decode(code),request); });
    auto bad_image = [&](Word& word, Word replacement) {
        const auto original = std::exchange(word,replacement);
        reject(texture);
        word = original;
    };
    bad_image(request.users[0],0x701);
    bad_image(request.users[1],57u << 20); // format
    bad_image(request.users[1],(56u << 20) | (1u << 30)); // width
    bad_image(request.users[2],(1u << 31) | (1u << 14)); // height
    bad_image(request.users[3],0x90000f2e); // channel order
    bad_image(request.users[4],127); // pitch
    bad_image(code[0],0x7e0002f0); // ambiguous rounding of 0.5
    bad_image(code[4],0x7e080281); // X
    bad_image(code[5],0x7e0a0281); // Y
    bad_image(code[6],0xf0200708); // partial mask
    bad_image(code[7],0x00010004); // wrong T#
    const auto view = request.users;
    for (unsigned base = 0; base <= 24; base += 4) {
        request.users.assign(32,0);
        std::ranges::copy(view,request.users.begin()+base);
        code[7] = ((base / 4) << 16) | 4;
        if (texture() != rgba) throw std::runtime_error("image relocation changed store");
        std::ranges::copy(view,request.users.begin()+(base < 8 ? 16 : 0));
        bad_image(request.users[base],0x701); // valid view elsewhere
        request.users.resize(base+7);
        reject(texture);
    }
    request.users = view;
    request.users.resize(32);
    code[7] = 4;
    bad_image(code[7],0x00070004); // T# crosses bank end
    bad_image(code[7],0x00200004); // sampler
    bad_image(code[7],0x40000004); // A16
    bad_image(code[7],0x80000004); // D16
    request.users.resize(33);
    reject(texture);
    request.users = view;
    request.users.resize(12); // adjacent user buffer words are not the T#
    bad_image(request.users[5],1);
    bad_image(request.users[7],1);
    bad_image(code[4],0xbe8c2480); // EXEC change
    bad_image(code[7],0x0000fd04); // payload crosses VGPR bank
    bad_image(code[7],0x000000ff); // missing Y
    // Simulate the center of texel (0,0). Convert before reusing v2:3 for BA.
    code = {0x7e0402f0,0x7e0602f0,0x7e081102,0x7e0a1103,
            0x7e0002f2,0x7e020280,0x7e040280,0x7e0602f2,
            0xf0200f08,4,0xf800180f,0x03020100,0xbf810000};
    const auto converted = texture();
    if (!converted.contains("uint4(r16, r20, r24, r28)), uint2(r8, r12)") ||
        !converted.contains("as_type<uint>(int("))
        throw std::runtime_error("incorrect converted image coordinates");
    bad_image(code[0],0x7e0402f2); // X = 1
    bad_image(code[1],0x7e0602f3); // Y = -1
    bad_image(code[2],0x7e081107); // unknown source
    bad_image(code[9],0x00000003); // Y is zero but X is now alpha
    code.insert(code.begin()+8,0x7e0a02f2); // clobber Y
    reject(texture);
    code.erase(code.begin()+8);
    code.insert(code.begin()+3,{0xf4280304,0xfa000000,0xbf8cc07f}); // extra read even with wait
    reject(texture);
    code.erase(code.begin()+3,code.begin()+6);
    request.users.insert(request.users.begin()+8,view.begin(),view.end());
    code.insert(code.begin()+10,{0xf0200f08,0x00020004});
    reject(texture);
}

static void check_multisample_loads() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("incorrect multisample load");
    };
    auto decode = [](std::initializer_list<Word> words) {
        return RdnaInstructionDecoder{}.Decode(std::span(words)).instructions.at(0);
    };
    ScalarMemory sm(0);
    const auto op = decode({0xf0000a30, 4, 0xbf810000});
    const auto load = VectorMemory::multisample_load(op,sm,check);
    check(load.x_reg == 4 && load.y_reg == 5 && load.sample_reg == 6);
    const auto nsa = VectorMemory::multisample_load(
        decode({0xf0000532, 4, 0x0907, 0xbf810000}),sm,check);
    check(nsa.x_reg == 4 && nsa.y_reg == 7 && nsa.sample_reg == 9);

    // A 65x65 view spans four complete 64 KiB blocks. Independent offsets
    // from the R64KB_X bit equation, including Y's XOR into fragment bit 0.
    MultisampleSurface view{0x10000,65,65,4,4};
    std::array<Word,8> user{0x100,0x03800000,0x00100010,0xe1b20fac,0,0x20,0,0};
    std::vector<uint8_t> bytes(4*65536);
    bytes[0x24+1] = 51;
    bytes[0x24+3] = 255;
    bytes[0x38c00] = 102;
    bytes[0x38c02] = 204;
    const Snapshot memory[]{{view.base,bytes}};
    std::array<Word,10> regs{};
    regs[4] = 1;
    regs[5] = 2;
    auto get = [&](unsigned reg) { return regs.at(reg); };
    auto read = [&] { return load.read(user,view,memory,get); };
    view.identity_mapping = true;
    check(read() == std::vector<float>{0.2f,1.0f});
    regs[4] = regs[7] = 64;
    regs[9] = 3;
    check(nsa.read(user,view,memory,get) == std::vector<float>{0.4f,0.8f});

    auto reject = [&](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid multisample view");
    };
    view.identity_mapping = false;
    reject("unsupported_multisample_view",read);
    view.identity_mapping = true;
    for (auto reg : {4,5,6}) {
        const auto saved = regs[reg];
        regs[reg] = reg == 6 ? 4 : 65;
        reject("invalid_multisample_index",read);
        regs[reg] = saved;
    }
    reject("invalid_graphics_descriptor",[&] {
        load.read(std::span(user).first(7),view,memory,get);
    });
    // Stale base, format, width, non-MSAA, array, tile, fragment count,
    // array base, MAX_MIP, and compression/metadata words.
    for (auto [word,mask] : {std::pair{0,0x300u}, {1,1u<<20}, {2,1u}, {3,0x70000000u},
                             {3,1u<<28}, {3,1u<<20}, {3,1u<<16}, {4,1u<<16}, {5,16u},
                             {6,1u}, {7,1u}}) {
        user[word] ^= mask;
        reject("unsupported_multisample_view",read);
        user[word] ^= mask;
    }
    for (auto count : {&view.samples,&view.fragments}) {
        *count = 2;
        reject("unsupported_multisample_view",read);
        *count = 4;
    }
    reject("missing_range",[&] { load.read(user,view,{},get); });
    const Snapshot short_view[]{{view.base,std::span(bytes).first(bytes.size()-1)}};
    reject("missing_range",[&] { load.read(user,view,short_view,get); });
    const Snapshot alias[]{memory[0],short_view[0]};
    reject("overlapping_snapshot",[&] { load.read(user,view,alias,get); });

    auto invalid = [&](auto instruction) {
        try { VectorMemory::multisample_load(instruction,sm,check); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid multisample instruction");
    };
    invalid(decode({0xf0000a38,4,0xbf810000})); // array has a fourth operand
    auto malformed = op;
    malformed.imageDmask = 0;
    invalid(malformed);
    malformed = op;
    malformed.source0.reg = 254; // selector past v255
    invalid(malformed);
    invalid(decode({0xf0000a32,4,0x010907,0xbf810000})); // nonzero NSA padding
    sm.invalidate(7);
    invalid(op);
}

int main() {
    check_multisample_loads();
    check_typed_offsets();
    check_pixel_writeback();
    check_pixel_writes();
    check_masked_writes();
    check_guarded_bindings();
    return archive_graphics::check_vector_bindings();
}
