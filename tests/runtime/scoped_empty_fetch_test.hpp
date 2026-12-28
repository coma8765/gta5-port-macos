#pragma once

namespace {
void empty_fetch_test(cpu::Engine& engine, services::ScopedMap& mappings, auto make, auto write,
                      uint32_t slot, uint32_t base) {
    using W = uint32_t;
    const W header = base, code = base+512, child = base+768, sh = base+1024;
    constexpr W stale = 0x60000000, selectors = stale+64;
    constexpr W control = 0x12345678;
    // Generated primitive registration, zero inputs, empty direct user layout.
    std::array<uint8_t,208> h{};
    auto put = [&](size_t pos, auto v) { std::memcpy(h.data()+pos,&v,sizeof(v)); };
    put(0,0x34333231u);
    put(4,0x18u);
    put(8,128u-8);
    put(32,96u-32);
    put(64,W(h.size()));
    put(68,16u);
    h[90] = 2;
    h[92] = 4;
    const std::array<W,8> registers{0xc8,0,0xc9,0,0x8a,control,0x8b,0x30000};
    put(96,registers);
    put(128,184u-128);
    put(172,uint16_t{11});
    std::fill_n(h.begin()+184,22,0xff);
    write(header,h);
    write(code,0xbf810000u);
    services::ScopedShader registry;
    check(!registry.create(engine.memory(),slot,header,code,[](auto...){return true;}));
    auto live = registers;
    live[1] = code>>8;
    write(sh,live);
    // Both conditional paths are observed. Only the child replaces the
    // primitive stage. Its inherited pointer pairs must remain in SH.
    write(child,std::array<W,8>{0xc0036300,sh,0,0x80000000,4,0xc0012d00,3,2});
    auto input = make({0xc0047600,0x94,stale,0,selectors,0,
                       0xc0023f01,child,0,8});
    auto owned = [&](uint64_t at,size_t bytes,bool executable) {
        return executable ? at == code && bytes == 16 : at == header && bytes == h.size();
    };
    auto observe = [&](auto capture, auto owner) {
        ScopedResourceState state;
        auto result = resource_detail::Snapshotter(engine,mappings,capture,registry,state,nullptr,nullptr,owner)
                          .indexed_dependencies();
        check(result.overflow.empty());
        for (const auto& path : state.paths)
            check(path.sh.at(0x94)==stale && path.sh.at(0x96)==selectors);
        return std::pair{result.missing,capture.resources};
    };
    auto [missing,resources] = observe(input,owned);
    check(missing.empty());
    for (auto address : {header,code,child,sh})
        check(std::ranges::find(resources,address,&gpu::Resource::address)!=resources.end());
    // The complete inventory uses the same ownership proof as the bounded
    // observer. Without an owner it must still report the stale pointer.
    services::ScopedVm vm;
    const auto descriptor = base+32768;
    const auto& words = input.commands.words;
    engine.write(input.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    for (bool independent : {false,true}) {
        try {
            IndexedLiveInventory::capture(engine,mappings,registry,input,descriptor,vm,independent);
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason)=="missing_indexed_dependency" && e.address==stale);
        }
        const auto inventory = IndexedLiveInventory::capture(engine,mappings,registry,input,descriptor,
                                                             vm,independent,0,0,owned);
        check(inventory.diagnostic().resources==resources);
        check(inventory.table(sh,4).size()==sizeof(live));
        inventory.validate(engine);
        using Source = IndexedOperand::Source;
        check(inventory.operands().contains({header,h.size(),Source::shader_header}));
        check(inventory.operands().contains({code,16,Source::shader_code}));
        inventory.validate_owners(engine,mappings,vm,owned);
        submit_descriptor(engine,inventory);
        bool revoked = false;
        ScopedWriteSet journal(engine,mappings,inventory,descriptor,&vm,[&](auto a,auto n,bool code) {
            return !revoked && owned(a,n,code);
        });
        journal.stage(descriptor+16,std::array<uint8_t,4>{1});
        revoked = true;
        journal_reject("invalid_indexed_input_owner",[&] { journal.commit(); });
        for (bool deny_code : {true,false}) {
            try {
                inventory.validate_owners(engine,mappings,vm,[&](auto,auto,bool is_code) {
                    return is_code != deny_code;
                });
                check(false);
            } catch (const gpu::Error& e) {
                check(std::string_view(e.reason) == "invalid_indexed_input_owner");
                check(e.address == (deny_code ? code : header));
            }
        }
    }
    auto resource = *std::ranges::find(resources,header,&gpu::Resource::address);
    auto valid = [&] { return resource_detail::empty_primitive_fetch(resource,code>>8,0).has_value(); };
    check(valid());
    for (size_t pos : {80,120,124,168,172,174,184,204}) {
        resource.bytes[pos] ^= 1;
        check(!valid());
        resource.bytes[pos] ^= 1;
    }
    // Corrupt each relocated section pointer independently. Reject before
    // subtracting the base or reading section contents.
    for (size_t field : {8,32,128}) {
        const auto original = resource;
        for (uint64_t address : std::array<uint64_t,6>{0,header-8,header+97,header+200,
                                                        header+h.size(),UINT64_MAX}) {
            std::memcpy(resource.bytes.data()+field,&address,sizeof(address));
            check(!valid());
        }
        resource = original;
    }
    auto stale_reads = [&](const auto& gaps) {
        check(gaps.size()>=2 && gaps[gaps.size()-2].address==stale &&
              gaps[gaps.size()-2].bytes==32 && gaps.back().address==selectors && gaps.back().bytes==8);
    };
    stale_reads(observe(input,nullptr).first);
    auto inherited = input;
    inherited.commands.words.insert(inherited.commands.words.begin(),
                                    {0xc0047600,0x8c,stale,4u<<16,1,0x14204});
    check(observe(inherited,owned).first.empty());
    for (bool deny_code : {false,true})
        stale_reads(observe(input,[&](auto a,auto n,bool c){return c!=deny_code && owned(a,n,c);}).first);
    for (auto i : {3,5,7}) {
        auto changed = live;
        changed[i] ^= i==3 ? 0x10000u : 2u;
        write(sh,changed);
        stale_reads(observe(input,owned).first);
    }
    write(sh,live);
    auto next = input;
    next.commands.words.insert(next.commands.words.end(),{0xc0017600,0x8b,0x30018,0xc0012d00,3,2});
    stale_reads(observe(next,owned).first);
    auto pixel = input;
    pixel.commands.words.insert(pixel.commands.words.begin(),{0xc0047600,0xc,stale,4u<<16,1,0x14204});
    auto gaps = observe(pixel,owned).first;
    check(gaps.size()==1 && gaps[0].address==stale && gaps[0].bytes==4);
    write(header+184,uint16_t{0});
    gaps = observe(input,owned).first;
    check(gaps.size()==3 && gaps.front().address==header);
    stale_reads(gaps);
    write(header+184,uint16_t{0xffff});
    write(header+256,h);
    check(!registry.create(engine.memory(),slot,header+256,code,[](auto...){return true;}));
    stale_reads(observe(input,[](auto...){return true;}).first); // Ambiguous program pair.
}
}
