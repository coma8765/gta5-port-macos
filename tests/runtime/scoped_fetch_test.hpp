#pragma once

namespace {
void declared_fetch_test(cpu::Engine& engine, services::ScopedMap& mappings, auto make, auto write,
                         uint32_t slot, uint32_t base, uint32_t boundary) {
    using W = uint32_t;
    constexpr W unmapped = 0x50000000;
    const W vh = base + 0x1000, ph = vh+256, vc = vh+512, pc = vc+256;
    const W index = base+1024, table = index+64, metadata = table+64, stream = metadata+64;
    const W buffers = stream+1024, image = base+65536;
    services::ScopedShader registry;
    auto create = [&](bool vertex, W attributes, W descriptors) {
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
        } else put(194,uint16_t{0x8008});
        const W header = vertex ? vh : ph, code = vertex ? vc : pc;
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
                       0xc0027600,8,pc>>8,0,0xc0017600,0xb,12u<<1,
                       0xc0087600,0xc,image>>8,56u<<20,32,0x90900f2e,0,0x700000,0,0,
                       0xc0047600,0x14,buffers,16u<<16,3,0x5204,
                       0xc0017a00,0x10000242,4,0xc0017900,0x24a,1,
                       0xc0012600,index,0,0xc0017a00,0x20000243,0x401,
                       0xc0033500,3,0,3,0});
    auto observe = [&](auto capture, W missing = 0) {
        ScopedResourceState state;
        auto extra = resource_detail::Snapshotter(engine,mappings,capture,registry,state,nullptr)
                         .indexed_dependencies();
        check(extra.overflow.empty() && extra.missing.size() == (missing ? 1 : 0));
        if (missing) check(extra.missing.front().address == missing);
        return capture.resources;
    };
    auto has = [](const auto& resources, W at, size_t bytes) {
        const auto it = std::ranges::find(resources,at,&gpu::Resource::address);
        return it != resources.end() && it->bytes.size() == bytes;
    };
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
    write(vh+184,uint16_t{12});
    check(!has(observe(input,vh),metadata,8));
}
}
