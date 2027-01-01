#pragma once

#include "scoped_dcc_sample.hpp"
#include "scoped_array_stream_test.hpp"

namespace {
void declared_fetch_test(cpu::Engine& engine, services::ScopedMap& mappings, auto make, auto write,
                         uint32_t slot, uint32_t base, uint32_t boundary) {
    using W = uint32_t;
    constexpr W unmapped = 0x50000000;
    const W vh = base + 0x1000, ph = vh+256, vc = vh+512, pc = vc+256;
    const W index = base+1024, table = index+64, metadata = table+64, stream = metadata+64;
    const W buffers = stream+1024, image = base+65536;
    services::ScopedShader registry;
    const W eh=base+3072, ec=eh+256;
    auto create = [&](bool vertex, W attributes, W descriptors, bool extended=false) {
        // Generated, unrelocated metadata. The fetch pairs follow three
        // direct V#s. Reverse their order to test the declared offsets.
        std::array<uint8_t,224> h{};
        auto put = [&](size_t pos, auto v) { std::memcpy(h.data()+pos,&v,sizeof(v)); };
        put(0,0x34333231u);
        put(4,0x18u);
        put(8,112u-8);
        put(32,96u-32);
        put(64,W(h.size()));
        put(68,16u);
        h[90] = vertex ? 2 : 1;
        h[92] = 2;
        put(96,vertex ? 0xc8u : 8u);
        put(104,vertex ? 0xc9u : 9u);
        put(112,168u-112);
        put(120,192u-120);
        put(156,uint16_t{11});
        put(158,uint16_t(vertex ? 3 : 2));
        std::fill_n(h.begin()+168,22,0xff);
        if (vertex) {
            put(48,208u-48);
            put(80,2u);
            put(184,uint16_t(descriptors));
            put(188,uint16_t(attributes));
            put(192,std::array<uint16_t,3>{0x8000,0x8004,0x8008});
            h[208]=1;
            h[212]=0;
        } else {
            // One direct T# at 0, V# at 8 and S# at 12.
            put(136,196u-136);
            put(162,uint16_t{1});
            put(194,uint16_t{0x8008});
            put(196,uint16_t{12});
        }
        if (extended) {
            put(152,uint16_t{12});
            put(178,uint16_t{16}); // direct resource 5, EUD pointer pair
            put(158,uint16_t{4});
            put(196,std::array<uint16_t,2>{32,0x8028});
            put(136,200u-136);
            put(200,uint16_t{12});
        }
        const W header = vertex ? vh : extended ? eh : ph, code = vertex ? vc : extended ? ec : pc;
        write(header,h);
        write(code,0xbf810000u);
        check(!registry.create(engine.memory(),slot,header,code,[](auto...){return true;}));
    };
    create(true,12,14);
    create(false,0,0);
    write(index,std::array<W,3>{0,1,2});
    write(metadata,std::array<W,2>{2,2});
    write(table+32,std::array<W,4>{stream,16u<<16,5,0x5204});
    auto input = make({0xc0027600,0xc8,vc>>8,0,
                       0xc0017600,0x8b,16u<<1,
                       0xc0107600,0x8c,buffers,16u<<16,3,0x5204,
                       buffers+64,4u<<16,4,0x1d22c,buffers+128,4u<<16,8,0x39fac,
                       metadata,0,table,0,
                       0xc0027600,8,pc>>8,0,0xc0017600,0xb,16u<<1,
                       0xc0087600,0xc,image>>8,56u<<20,32,0x90900f2e,0,0x700000,0,0,
                       0xc0047600,0x14,buffers,16u<<16,3,0x5204,
                       0xc0047600,0x18,0x92,0xfff000,0x06500000,0,
                       0xc0017a00,0x10000242,4,0xc0017900,0x24a,1,
                       0xc0012600,index,0,0xc0017a00,0x20000243,0x401,
                       0xc0033500,3,0,3,0});
    auto observe = [&](auto capture, gpu::Address missing = 0, size_t bytes = 0,
                       const services::ScopedVm* vm = nullptr) {
        ScopedResourceState state;
        auto extra = resource_detail::Snapshotter(engine,mappings,capture,registry,state,nullptr)
                         .indexed_dependencies(0,0,vm);
        check(extra.overflow.empty() && extra.missing.size() == (missing ? 1 : 0));
        if (missing) check(extra.missing.front().address == missing);
        if (bytes) check(extra.missing.front().bytes == bytes);
        return capture.resources;
    };
    auto has = [](const auto& resources, W at, size_t bytes) {
        const auto it = std::ranges::find(resources,at,&gpu::Resource::address);
        return it != resources.end() && it->bytes.size() == bytes;
    };
    {
        auto pairs=input;
        auto& w=pairs.commands.words;
        w[14]=8u<<16;
        w[16]=0x4022c;
        check(has(observe(pairs),buffers+64,32));
        w[13]+=2;
        observe(pairs,buffers+66,32);
    }
    // Packed array layers have independent Standard64KB padding. Even
    // two 1x1 layers require two tiles, and an oversized array must fail
    // at the consuming draw before reading an unbounded guest allocation.
    {
        auto array=input;
        auto& w=array.commands.words;
        w[35]=50u<<20;
        w[36]=0;
        w[37]=0xd0900fac;
        w[38]=1;
        check(has(observe(array),image,2*65536));
        array_stream_test(engine,mappings,registry,array,base,image);
        auto fails=[&](std::string_view reason,size_t size) {
            try { (void)observe(array); check(false); }
            catch (const gpu::Error& e) {
                check(e.reason==reason && e.offset==w.size()-5 && e.address==image && e.bytes==size);
            }
        };
        w[40]=1;
        fails("invalid_indexed_standard_input",0);
        w[40]=0;
        w[36]=(128u<<14)|32; // 129x129 occupies four tiles per layer.
        w[38]=512;
        fails("indexed_sample_array_budget",513*4*65536);
        w[38]=2048;
        fails("invalid_indexed_standard_input",0);
        w[35]=1u<<20;
        w[36]=(64u<<14)|16; // 65x65, three partially covered blocks.
        w[37]=0x90500204;
        w[38]=0;
        check(has(observe(array),image,4*4096));
        std::vector<uint8_t> tile(4*4096,0xee);
        tile[0]=1;
        tile[4095]=2;
        tile[4096]=3;
        tile[8192]=4;
        tile[12288]=5;
        const std::span<const W,8> view(w.data()+34,8);
        size_t seen=0;
        gpu::for_each_indexed_r8(view,tile,0,[&](W x,W y,uint8_t value) {
            ++seen;
            const auto expected=x==0 && y==0 ? 1 : x==63 && y==63 ? 2 :
                x==64 && y==0 ? 3 : x==0 && y==64 ? 4 : x==64 && y==64 ? 5 : 0xee;
            check(value==expected);
        });
        check(seen==65*65);
        tile.pop_back();
        try { gpu::for_each_indexed_r8(view,tile,0,[](auto...){});check(false); }
        catch (const gpu::Error& e) { check(std::string_view(e.reason)=="invalid_indexed_r8_input"); }
        w[38]=1;
        fails("invalid_indexed_standard_input",0);
    }
    auto resources = observe(input);
    check(has(resources,vh,224));
    auto h = *std::ranges::find(resources,vh,&gpu::Resource::address);
    auto valid = [&] { return gpu::indexed_fetch_layout(h,0xc8,vc>>8,0).has_value(); };
    check(valid());
    h.bytes[184] = 8; // Fetch pointer overlaps the third direct buffer.
    check(!valid());
    h.bytes[184] = 14;
    h.bytes[188] = 14; // Fetch pointers overlap one another.
    check(!valid());
    h.bytes[188] = 12;
    h.bytes[211] = 2; // Unsupported static input.
    check(!valid());
    h.bytes[211] = 0;
    h.bytes.resize(196); // Truncated Sharp table.
    check(!valid());
    check(has(resources,buffers,48) && has(resources,buffers+64,16) && has(resources,buffers+128,32));
    check(has(resources,metadata,8) && has(resources,table+32,16) && has(resources,stream+16,48));
    check(has(resources,image,2*65536));
    {
        services::ScopedVm vm;
        auto sample = input;
        auto& words = sample.commands.words;
        words[37] = 0x91b00fac;
        check(has(observe(sample,0,0,&vm),image,2*65536)); // Ordinary tiled RGBA8.

        const W color = boundary - (7u<<20), keys = color + (4u<<20);
        const std::array<W,8> packed{color>>8,0xc3200000,0xffc0ff,0x91b00fac,
                                     0,0x700000,0x6b0000,keys>>16};
        std::ranges::copy(packed,words.begin()+34);
        auto expected = resources;
        std::erase_if(expected,[&](const auto& r) { return r.address == image; });
        check(observe(sample,0,0,&vm) == expected); // Only the sampled planes stay outside PS5S.
        observe(sample,color,4);
        auto full = sample;
        const auto ranges = capture_resources(engine,mappings,full,registry);
        check(ranges.missing.size() == 1 && ranges.missing.front().address == color &&
              ranges.missing.front().bytes == 4);

        auto invalid = [&](size_t at, W value, W address, size_t bytes) {
            auto changed = sample;
            changed.commands.words[at] = value;
            observe(changed,address,bytes,&vm);
        };
        invalid(34,unmapped>>8,unmapped,4u<<20);
        invalid(41,unmapped>>16,unmapped,16384);
        // The last mapping holds only the first tile or first key page.
        invalid(34,boundary>>8,boundary,4u<<20);
        auto partial = sample;
        partial.commands.words[40] |= 0xf0000000;
        partial.commands.words[41] = boundary>>16;
        observe(partial,boundary+0xf000,16384,&vm);
        invalid(40,0x6b0001,color,4); // Unsupported DCC control.
        invalid(41,color>>16,color,4); // Metadata aliases color.
        invalid(52,0x05000000,color,4); // Nearest sampler.
        invalid(31,15u<<1,color,4); // Sampler exceeds the live user bank.
        invalid(28,1u<<16,color,4); // Unverified pixel program.

        // A split color plane requires whole GPU-readable tiles and one
        // reservation covering both planes, even with an unused gap.
        constexpr auto start = services::ScopedVm::base;
        constexpr size_t size = 4u<<20, tile = 65536, page = services::ScopedVm::page;
        constexpr auto meta = start+size+tile;
        auto reserve = [&](services::ScopedVm& owner, uint64_t at, size_t n) {
            write(slot,at);
            check(!owner.reserve(engine.memory(),slot,n,0x10,page));
        };
        reserve(vm,start,size+2*tile);
        auto map = [&](uint64_t at, size_t n, W protection = 0x32) {
            write(slot,at);
            check(!mappings.map(engine,{.rdi=slot,.rsi=n,.rdx=protection,.rcx=0x10,.r8=(32u<<20)+at-start},
                                [&](auto a,auto bytes) { return vm.contains(a,bytes); },
                                [](auto,auto) { return true; }));
        };
        words[34] = W(start>>8);
        words[41] = W(meta>>16);
        map(meta,page);
        map(start+tile,size-tile);
        observe(sample,start,size,&vm); // Missing first tile.
        map(start,tile);
        check(observe(sample,0,0,&vm) == expected);
        services::ScopedVm separate;
        reserve(separate,start,size);
        reserve(separate,meta,tile);
        observe(sample,start,size,&separate);
        // The key plane ends 4 KiB into the next mapping.
        words[40] |= 0x10000000;
        observe(sample,meta+4096,page,&vm);
        map(meta+page,page);
        // Feed the classifier's captured resources and the same T# to
        // the ordered owner. Leave the gap between planes unmapped.
        auto classified = sample;
        classified.resources = observe(sample,0,0,&vm);
        check(classified.resources == expected);
        engine.write(sample.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        engine.write(meta+4096,std::vector<uint8_t>(page,0x10));
        write(start+tile,0x12345678u);
        const std::span<const W,8> descriptor(words.data()+34,8);
        ScopedWriteSet journal(engine,mappings,classified,slot,&vm);
        ScopedDccSamples samples;
        const auto pixels = samples.load(descriptor,journal);
        check(pixels.size()==size && pixels[tile+252]==0x78 && pixels[tile+255]==0x12);
        journal.commit();
        auto rejected = sample;
        ScopedResourceState state;
        const auto missing = resource_detail::Snapshotter(engine,mappings,rejected,registry,state,nullptr)
                                 .indexed_dependencies(0,0,&separate).missing;
        check(missing.size()==2 && missing[0].address==start && missing[0].bytes==size &&
              missing[1].address==meta+4096 && missing[1].bytes==page);
        ScopedWriteSet disjoint(engine,mappings,classified,slot,&separate);
        try { samples.load(descriptor,disjoint); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what())=="invalid_scoped_image_input"); }
        map(meta+2*page,page,2); // CPU-only tail.
        words[40] += 0x40000000;
        observe(sample,meta+page+4096,page,&vm);
    }
    auto scalar = input;
    scalar.commands.words[44] = buffers+256;
    scalar.commands.words[46] = 19;
    scalar.commands.words[47] = 0x4dfac;
    check(has(observe(scalar),buffers+256,304));
    auto split = input;
    split.commands.words[17] = boundary-16;
    check(has(observe(split),boundary-16,32));
    split.commands.words.insert(split.commands.words.end(),{0xc0079300,0x10,boundary-4,0,0,0,0,0,0});
    observe(split,boundary-4);
    write(table+32,std::array<W,4>{boundary-32,16u<<16,5,0x5204});
    check(has(observe(input),boundary-16,48));
    write(table+32,std::array<W,4>{stream,16u<<16,5,0x5204});
    write(metadata,std::array<W,2>{2|(1u<<26),2|(1u<<26)});
    auto instanced = input;
    instanced.commands.words.insert(instanced.commands.words.end()-5,{0xc0002f00,2});
    check(has(observe(instanced),stream,32));
    write(metadata,std::array<W,2>{2,2});
    auto shorter = input;
    shorter.commands.words[6] = 15u<<1;
    check(!has(observe(shorter),metadata,8));
    auto wrong_pair = input;
    wrong_pair.commands.words[3] = 1u<<16;
    auto ignored = observe(wrong_pair);
    check(!has(ignored,metadata,8) && !has(ignored,buffers+128,32));
    auto bad = input;
    bad.commands.words[17] = unmapped;
    observe(bad,unmapped);
    bad = input;
    bad.commands.words[40] = 1;
    observe(bad,image);
    auto truncated = input;
    truncated.commands.words[31] = 7u<<1;
    check(!has(observe(truncated),image,2*65536));
    {
        // Extended offsets start at 32, independent of the 18 active SGPRs.
        // Keep the direct image and the table image in separate banks.
        create(false,0,0,true);
        services::ScopedVm vm;
        auto frame=input;
        auto& w=frame.commands.words;
        constexpr W extOffset=3584;
        const W eud=base+extOffset, second=image+2*65536;
        w[27]=ec>>8;
        w[31]=18u<<1;
        w.insert(w.begin()+54,{0xc0027600,0x1c,eud,0});
        write(eud,std::array<W,12>{second>>8,1u<<20,0,0x90500204,0,0x700000,0,0,
                                   buffers+256,16u<<16,2,0x4dfac});
        const auto captured=observe(frame,0,0,&vm);
        check(has(captured,eud,48) && has(captured,second,4096) && has(captured,image,2*65536) &&
              has(captured,buffers+256,32));
        {
            // The EUD contains a packed, compressed sampled image. The
            // metadata and the padded color allocation are separate inputs.
            constexpr W color_bytes=4*65536;
            const W keys=second+color_bytes;
            std::array<W,8> packed{second>>8,(50u<<20)|(3u<<30),(255u<<14)|63,
                                   0x91b00fac,0,0x700000,0x6b0000,keys>>16};
            write(eud,packed);
            const auto images=observe(frame,0,0,&vm);
            check(has(images,second,color_bytes) && has(images,keys,4096) && has(images,eud,48));
            write(eud+28,unmapped>>16);
            observe(frame,unmapped,4096,&vm);
            write(eud+28,second>>16);
            journal_reject("invalid_dcc_range",[&]{observe(frame,0,0,&vm);});
            write(eud+28,keys>>16);
            write(eud+24,0x6b0001u);
            journal_reject("unsupported_packed_dcc_image",[&]{observe(frame,0,0,&vm);});
            write(eud,std::array<W,8>{second>>8,1u<<20,0,0x90500204,0,0x700000,0,0});
        }
        check(has(captured,eh,224));
        auto header=*std::ranges::find(captured,eh,&gpu::Resource::address);
        check(!gpu::indexed_fetch_layout(header,8,ec>>8,0));
        auto parse=[&]{ return gpu::indexed_capture_layout(header,8,ec>>8,0); };
        check(parse() && parse()->extended.direct_images[0] && parse()->extended.direct_buffers[8]);
        auto reject=[&](size_t at,uint8_t value) {
            const auto prior=header.bytes[at];
            header.bytes[at]=value;
            check(!parse());
            header.bytes[at]=prior;
        };
        reject(178,12); // pointer overlaps sampler
        reject(178,17);
        reject(178,32);
        reject(152,16); // undeclared tail
        reject(152,8);
        reject(154,1); // unsupported SRT
        reject(196,28); // descriptor straddles banks
        reject(198,36); // overlapping extended declarations
        w[56]=unmapped;
        observe(frame,unmapped,48,&vm);
        auto invalid=[&] {
            try { (void)observe(frame,0,0,&vm); check(false); }
            catch(const gpu::Error& e) { check(std::string_view(e.reason)=="invalid_indexed_extended_pointer"); }
        };
        w[56]=eud+2;
        invalid();
        w[56]=eud;
        w[31]=17u<<1;
        invalid();
        w[31]=18u<<1;
        w[57]=1u<<16;
        invalid();
        w[57]=0;
        w[49]=0x24; // missing direct sampler
        try { (void)observe(frame,0,0,&vm); check(false); }
        catch (const gpu::Error& e) { check(std::string_view(e.reason)=="invalid_indexed_extended_bank"); }
        w[49]=0x18;
        w[35]=50u<<20;
        w[36]=(128u<<14)|32;
        w[37]=0xd0900fac;
        w[38]=512;
        try { (void)observe(frame,0,0,&vm); check(false); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason)=="indexed_sample_array_budget" && e.bytes==513*4*65536 &&
                  e.offset==w.size()-5);
        }
    }
    write(vh+184,uint16_t{12});
    check(!has(observe(input,vh),metadata,8));
}
}
