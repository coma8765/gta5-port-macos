#pragma once

// Generated V_MOV, V_CMP and V_ADD triples. No guest program or runtime
// resource is needed to exercise the binding and arithmetic certificate.
static void float_loop_bounds() {
    using namespace ShaderRecompiler;
    auto triple = [](unsigned v, bool one, bool inclusive, unsigned add = 242) {
        std::vector<Word> code{0x7e000200u | (v << 17) | (one ? 242u : 249u)};
        if (!one) code.push_back(0x00960629u); // -s41
        code.push_back((inclusive ? 0x7c0c0029u : 0x7c080080u) | (v << 9));
        code.push_back(0x06000000u | (v << 17) | (v << 9) | add);
        code.push_back(0xbf810000u);
        RdnaProgram program;
        DecodeRdnaProgram(code,program);
        require(program.instructions.size() == 4);
        return program;
    };
    const auto left = triple(7,false,false), right = triple(9,true,true);
    const auto both = triple(11,false,true), unchanged = triple(7,false,false,128);
    ScalarMemory sm(0);
    std::vector<Read> reads;
    std::string args;
    Word data[8]{};
    data[0] = data[4] = 0x7f800000u;
    data[5] = 0x40000000u;
    Snapshot memory[]{ {0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}} };
    PixelRequest request;
    request.verified_draw = true;
    request.float_mode = 0;
    request.users = {0x2000,16u<<16,2,0x4dfac};
    request.memory = memory;
    sm.load(reads,args,true,0,40,2,16);
    auto capture = [&]{ return PixelFloatBound(41,sm,reads,request); };
    unsupported(capture);
    sm.wait();
    const auto saved = capture();
    sm.load(reads,args,true,0,42,2,24); // same slot, longer prefix
    sm.wait();
    auto maximum = [&](const PixelFloatBound& proof, const RdnaProgram& program) {
        const auto& i = program.instructions;
        return proof.maximum(i[0],i[1],i[2],sm,reads,request);
    };
    require(maximum(saved,left) == 2 && maximum(saved,right) == 2 && maximum(saved,both) == 5);
    auto interval = [&](unsigned dst, unsigned index, Word wait, Word mac,
                        Word skip = 0xbf860009, Word back = 0xbf82fff5,
                        Word bufferFlags = 0, Word imageFlags = 0) {
        const Word code[]{
            0x7e0e02f9,0x00960629,0x7c080e80,skip, // -s41, 0 > v7, exit
            0x060e0ef2,0x7e0c0f04, // increment, convert into v6
            0xe0002000,0x80000000u | bufferFlags | (dst << 8) | index,
            0xf0000108u | imageFlags,0x00020c00,wait,mac,back,0xbf810000};
        RdnaProgram program;
        DecodeRdnaProgram(code,program);
        const auto instructions = std::span(program.instructions);
        return PixelLoop::float_bound(instructions.subspan(1,instructions.size()-2),
                                      instructions.front(),capture(),sm,reads,request);
    };
    constexpr Word drain = 0xbf8c3f70, accumulate = 0x3e141906;
    const PixelReadPlan plan{reads,{}};
    auto rebound = [&](const PixelFloatPreflight& candidate) {
        return archive_graphics::bind(candidate,plan,request);
    };
    // Generated adjacent intervals. The first formatted result aliases
    // its index. Reuse that retired VGPR as the second seed. The bridge
    // issues in reverse order and is unconditional even for two skips.
    Word pair[]{
        0x7e0e02f9,0x00960629,0x7c080e80,0xbf860009,
        0x060e0ef2,0x7e0c0f04,0xe0002000,0x80010606,
        0xf0000108,0x00020c00,drain,accumulate,0xbf82fff5,
        0x7e0c02f2,0xf0000108,0x00020c00,0xe0002000,0x80010805,drain,0x3e141908,
        0x7c0c0c29,0xbf860009,0x060c0cf2,0x7e0a0f04,
        0xe0002000,0x80010805,0xf0000108,0x00020c00,drain,0x3e141908,0xbf82fff5,
        0xbf810000};
    RdnaProgram sequence;
    DecodeRdnaProgram(pair,sequence);
    const auto seq = std::span(sequence.instructions);
    require(seq.size() == 25 && seq[2].branchTarget == seq[10].programCounter &&
            seq[16].branchTarget == seq[24].programCounter);
    auto adjacent = [&](const PixelFloatBound& proof, const ScalarMemory& state, bool second) {
        return PixelLoop::float_bound(seq.subspan(second ? 15 : 1,9),
                                      seq[second ? 10 : 0],proof,state,reads,request);
    };
    const auto first = adjacent(saved,sm,false);
    const auto second = adjacent(saved,sm,true);
    require(rebound(first) == 2 && rebound(second) == 2);
    auto killed = sm;
    killed.invalidate(41);
    unsupported([&]{ adjacent(saved,killed,true); });
    unsupported([&]{ PixelLoop::float_bound(seq.subspan(15,9),seq[0],saved,sm,reads,request); });

    // Demand applies to an individual interval only. A stale skip must
    // fail before even trying to resolve a missing image descriptor.
    const auto image = sm.reference(seq[6].source1.reg,8);
    auto demand = [&] {
        const auto buffers = archive_graphics::bind(plan,request.users,request.memory);
        const auto words = descriptor<8>(image,plan,buffers,request.users);
        (void)resolve_image_load(words,request.memory);
    };
    auto guarded_image = [&](const PixelFloatPreflight& candidate) {
        if (rebound(candidate)) demand();
    };
    data[5] = 0x3f000000u;
    const auto half = capture();
    const auto half_left = adjacent(half,sm,false);
    const auto half_right = adjacent(half,sm,true);
    require(rebound(half_left) == 1 && !rebound(half_right));
    rejects("invalid_graphics_descriptor",[&]{ guarded_image(half_left); });
    guarded_image(half_right);
    request.users.resize(16); // present but invalid T#
    guarded_image(half_right);
    rejects("unsupported_image",[&]{ guarded_image(half_left); });
    request.users.resize(4);
    data[5] = 0;
    rejects("stale_loop_scalar",[&]{ guarded_image(half_right); });
    const auto zero = capture();
    guarded_image(adjacent(zero,sm,false));
    guarded_image(adjacent(zero,sm,true));
    // The intervening image and weight remain outstanding in issue order
    // until their own wait, independent of either loop's local drain.
    auto check = [](bool ok) { if (!ok) throw ScalarMemory::DataflowError(); };
    PixelInputs bridge(request);
    MetalStage out;
    std::string body;
    auto get = [&](unsigned r){ return bridge.get(r,check); };
    auto put = [&](unsigned r, std::string name){ bridge.put(r,name,check); };
    put(0,"x");
    put(1,"y");
    put(5,"index");
    bridge.image_load(seq[11],out,body,sm,get,put,check);
    bridge.buffer_load(seq[12],out,body,sm,get,put,check);
    require(out.samples.size() == 1 && out.samples.front().image == image &&
            out.buffers.size() == 1);
    rejects("invalid_graphics_descriptor",demand);
    bridge.wait(1);
    require(!get(12).empty());
    unsupported([&]{ get(8); });
    require(seq[13].rawWords[0] == drain);
    bridge.wait(0);
    require(!get(8).empty() && bridge.issued == bridge.retired);

    // The -x seed with an inclusive test enters once at zero.
    pair[2] = 0x7c0c0e29;
    RdnaProgram inclusive;
    DecodeRdnaProgram(pair,inclusive);
    const auto center = PixelLoop::float_bound(std::span(inclusive.instructions).subspan(1,9),
                                               inclusive.instructions.front(),zero,sm,reads,request);
    require(rebound(center) == 1);
    rejects("invalid_graphics_descriptor",[&]{ guarded_image(center); });
    data[5] = 0x40000000u;
    rejects("stale_loop_scalar",[&]{ guarded_image(center); });

    const auto active = interval(6,6,drain,accumulate);
    require(rebound(active) == 2 && rebound(interval(8,6,drain,accumulate)) == 2);
    unsupported([&]{ interval(6,6,drain,accumulate,0xbf860008); }); // exit into latch
    unsupported([&]{ interval(6,6,drain,accumulate,0xbf870009); }); // reversed polarity
    unsupported([&]{ interval(6,6,drain,accumulate,0xbf860009,0xbf82fff6); });
    // A TFE status DWORD after v6 would clobber the v7 induction value.
    unsupported([&]{ interval(6,6,drain,accumulate,0xbf860009,0xbf82fff5,1u<<23); });
    unsupported([&]{ interval(6,6,drain,accumulate,0xbf860009,0xbf82fff5,0,1u<<16); });
    unsupported([&]{ interval(7,6,drain,accumulate); }); // counter overwritten
    unsupported([&]{ interval(12,6,drain,accumulate); }); // image overwrites weight
    unsupported([&]{ interval(1,6,drain,accumulate); }); // pending coordinate
    unsupported([&]{ interval(6,8,drain,accumulate); });
    unsupported([&]{ interval(6,6,0xbf8c3f71,accumulate); });
    unsupported([&]{ interval(6,6,accumulate,drain); });
    unsupported([&]{ interval(6,6,drain,0x060e0ef2); });
    auto guarded = [&](const PixelFloatPreflight& candidate) {
        if (rebound(candidate))
            indexed_view(IndexedBuffer{{-1,0},4,1},{},request.memory);
    };
    data[5] = 0;
    const auto skipped = interval(6,6,drain,accumulate);
    guarded(skipped); // no eager binding of an invalid skipped view
    rejects("stale_loop_scalar",[&]{ guarded(active); });
    auto skip = [&]{ guarded(skipped); };
    data[4] = 7; // only the high word matters
    skip();
    for (Word changed : {0x80000000u,0x40000000u,0x4b800000u,0x7fc00000u}) {
        data[5] = changed;
        rejects("stale_loop_scalar",skip);
    }
    data[5] = 0;
    request.verified_draw = false;
    rejects("unverified_loop_draw",skip);
    request.verified_draw = true;
    request.float_mode.reset();
    rejects("invalid_loop_float_mode",skip);
    require(archive_graphics::bind(plan,request.users,request.memory).size() == 1);
    for (unsigned mode : {1u,2u,3u,16u,256u}) {
        request.float_mode = mode;
        rejects("invalid_loop_float_mode",skip);
    }
    unsupported(capture);
    request.float_mode = 0;
    for (auto& word : request.users) {
        word ^= 1;
        rejects("stale_loop_descriptor",skip);
        word ^= 1;
    }
    auto malformed = [&](auto change) {
        auto copy = reads;
        change(copy.front());
        rejects("invalid_loop_scalar_request",[&]{
            archive_graphics::bind(skipped,PixelReadPlan{copy,{}},request);
        });
    };
    malformed([](Read& r){ ++r.slot; });
    malformed([](Read& r){ r.sgpr = 2; });
    malformed([](Read& r){ r.offset = 0; });
    malformed([](Read& r){ r.bytes = 4; });
    malformed([](Read& r){ r.raw = true; });
    malformed([](Read& r){ r.parent = 0; });
    malformed([](Read& r){ r.parent_word = 1; });
    malformed([](Read& r){ r.soffset = {{{ScalarOffset::literal,0}}}; });
    malformed([](Read& r){ r.expected_zero_f32 = true; });
    rejects("invalid_loop_scalar_request",[&]{
        archive_graphics::bind(skipped,PixelReadPlan{},request);
    });
    auto conflicting = plan;
    conflicting.controls.push_back({{ScalarOffset::user,0},false});
    rejects("stale_scalar_predicate",[&]{ archive_graphics::bind(skipped,conflicting,request); });
    skip();
    data[5] = 0x40000000u;
    rejects("invalid_indexed_buffer",[&]{ guarded(active); });
    data[5] = 0x40400000u;
    rejects("stale_loop_scalar",[&]{ guarded(active); });
    data[5] = 0x40000000u;
    unsupported([&]{ maximum(saved,unchanged); });
    unsupported([&]{ saved.maximum(left.instructions[0],left.instructions[1],
                                   right.instructions[2],sm,reads,request); });
    unsupported([&]{ PixelFloatBound(40,sm,reads,request); });
    unsupported([&]{ PixelFloatBound(5,sm,reads,request); });
    auto stale = [&]{ maximum(saved,left); };
    request.verified_draw = false;
    unsupported(stale);
    request.verified_draw = true;
    request.float_mode.reset();
    unsupported(stale);
    request.float_mode = 1;
    unsupported(stale);
    request.float_mode = 0;
    request.users[2] = 1;
    rejects("buffer_bounds",stale);
    request.users[2] = 3;
    unsupported(stale);
    request.users[2] = 2;
    request.memory = {};
    rejects("missing_range",stale);
    Snapshot overlap[]{memory[0],memory[0]};
    request.memory = overlap;
    rejects("overlapping_snapshot",stale);
    request.memory = memory;
    reads[0].expected_zero_f32 = false;
    unsupported(stale);
    reads[0].expected_zero_f32.reset();
    reads[0].offset = 0;
    unsupported(stale);
    reads[0].offset = 16;
    data[5] = 0x40400000u; // same sign, different trip count
    unsupported(stale);
    for (auto bits : {0x7f800000u,0xff800000u,0x7fc00000u,0xff800001u,1u,0x807fffffu,0x007fffffu,0x4c000000u}) {
        data[5] = bits;
        for (auto p : {&left,&right,&both}) unsupported([&]{ maximum(capture(),*p); });
    }
    data[5] = 0x4b800000u;
    require(maximum(capture(),left) == 16777216);
    for (auto p : {&right,&both}) unsupported([&]{ maximum(capture(),*p); });
    data[5] = 0x4b7fffffu;
    require(maximum(capture(),right) == 16777215 && maximum(capture(),both) == 33554431);
    require(-33554432.f + 1.f == -33554432.f && 16777216.f + 1.f == 16777216.f);

    // Independent binary32 recurrence. Keep the entry value on zero trips
    // and carry the sum, but not the counter, across adjacent loops.
    auto run = [&](float x, unsigned l, unsigned r, unsigned b) {
        data[5] = std::bit_cast<Word>(x);
        const auto proof = capture();
        unsigned sum = 17;
        auto walk = [&](const RdnaProgram& code, float c, float limit, bool inclusive, unsigned expected) {
            const auto bound = maximum(proof,code);
            unsigned n = 0;
            while (inclusive ? c <= limit : c < limit) {
                require(n < bound);
                sum += 3 * ++n;
                c += 1.f;
            }
            require(n == expected);
        };
        walk(left,-x,0,false,l);
        walk(right,1,x,true,r);
        walk(both,-x,x,true,b);
        walk(left,-x,0,false,l);
        require(sum == 17 + 3*(2*l*(l+1)+r*(r+1)+b*(b+1))/2);
    };
    run(-1,0,0,0);
    run(0.f,0,0,1);
    run(-0.f,0,0,1);
    run(1,1,1,3);
    run(2.25f,3,2,5);
    run(std::bit_cast<float>(0x3f7fffffu),1,0,2);
    run(std::bit_cast<float>(0x3effffffu),1,0,1); // 1-x rounds to 0.5
    run(0.5f,1,0,2);
    data[5] = 0x40000000u;
    sm.load(reads,args,true,0,40,2,16);
    sm.wait();
    unsupported(stale); // identical bytes, new definition
    sm.invalidate(41);
    unsupported(capture);
}

// Exercise the real formatted lowering and shared VM queue, independently
// of loop recognition. The image result retires after the formatted word.
static void float_loop_reads() {
    using namespace ShaderRecompiler;
    auto check = [](bool ok) { if (!ok) throw ScalarMemory::DataflowError(); };
    for (unsigned dst : {6u,8u}) {
        const Word code[]{0xe0002000u,0x80000006u | (dst << 8),
                          0xf0000108u,0x00020c00u,0xbf810000u};
        RdnaProgram program;
        DecodeRdnaProgram(code,program);
        PixelInputs inputs(PixelRequest{});
        ScalarMemory sm(0);
        MetalStage out;
        std::string body;
        auto get = [&](unsigned r){ return inputs.get(r,check); };
        auto put = [&](unsigned r, std::string name){ inputs.put(r,name,check); };
        put(6,"index");
        inputs.buffer_load(program.instructions.front(),out,body,sm,get,put,check);
        require(body.contains("index * shape0.x") && out.buffers.size() == 1);
        put(0,"x");
        put(1,"y");
        inputs.image_load(program.instructions[1],out,body,sm,get,put,check);
        unsupported([&]{ get(dst); });
        unsupported([&]{ get(12); });
        // A bypass cannot inherit the wait from the nonempty arm.
        auto bypass = inputs;
        bypass.guard(1,check);
        bypass.wait(0);
        bypass.guard(0,check);
        require(bypass.issued == bypass.retired+2);
        unsupported([&]{ bypass.get(dst,check); });
        unsupported([&]{ bypass.put(dst,"next seed",check); });
        unsupported([&]{ bypass.get(12,check); });
        bypass.wait(0);
        bypass.put(dst,"next seed",check);
        require(bypass.get(dst,check) == "next seed");
        inputs.wait(1);
        require(get(dst) == "word0_0");
        if (dst != 6) require(get(6) == "index");
        unsupported([&]{ get(12); });
        inputs.wait(0);
        require(get(12) == "as_type<uint>(texel8.x)" && inputs.issued == inputs.retired);
    }
}
