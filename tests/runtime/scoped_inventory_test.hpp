#pragma once

// Generated register lists only. No submission is executed.
static void indexed_inventory_test(cpu::Engine& engine, const services::ScopedMap& mappings,
                                   const services::ScopedShader& shaders, uint32_t base) {
    services::ScopedVm vm;
    const auto commands = base + (6u << 20), lists = base + (7u << 20);
    const auto descriptor = base + 32768;
    auto make = [&](uint32_t count, uint32_t address, uint32_t pairs = 1, uint32_t step = 8) {
        gpu::SubmissionCapture root{gpu::Origin::live,1,7,0x7000,{commands,{}}};
        auto& words = root.commands.words;
        for (uint32_t i = 0; i < count; ++i)
            words.insert(words.end(),{0xc0036400,address+i*step,0,0x80000000,pairs});
        engine.write(commands,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        return root;
    };
    auto fails = [&](std::string_view reason, auto action) {
        try { action(); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == reason);
            return;
        }
        check(false);
    };
    auto capture = [&](const auto& root) {
        return IndexedLiveInventory::capture(engine,mappings,shaders,root,descriptor,vm,false);
    };
    {
        auto root = make(3,lists);
        auto& words = root.commands.words;
        words[6] = commands+4; // table aliases command words
        words[11] = commands+8;
        engine.write(commands,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        try { capture(root); check(false); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason)=="missing_indexed_dependency" && e.offset==5 &&
                  e.operation==words[5] && e.address==commands+4 && e.bytes==8);
        }
    }
    // The exception belongs to two operands in one decoded sequence, never
    // to the command address itself. Include a nonzero root packet offset.
    auto scratch = [&](uint32_t slot) {
        auto root = make(1,lists);
        auto& w = root.commands.words;
        const uint32_t label = commands + (uint32_t(w.size())+slot)*4;
        w.insert(w.end(),{
            0xc0081000,0,0,0,0,0,0,0,0,0,
            0xc0055000,0x40000000,0,0,label,0,4,
            0xc0064900,0x514,0x20000000,label,0,1,0,0,
            0xc0027904,0x342,0xc8010000,label,
            0xc0053c00,0x13,label,0,1,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000,
            0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103e0});
        return root;
    };
    auto observe = [&](const auto& root) {
        const auto& words = root.commands.words;
        engine.write(commands,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        return capture(root);
    };
    inventory_journal_test(engine,mappings,vm,base,lists,scratch(1),observe);
    for (auto slot : {1u,9u}) {
        auto root = scratch(slot);
        root.commands.words[5+slot] = 1;
        const auto inputs = observe(root);
        check(inputs.memory().size() == 1 && inputs.diagnostic().commands == root.commands);
        inputs.validate(engine);
    }
    for (auto slot : {0u,10u})
        fails("missing_indexed_dependency",[&] { observe(scratch(slot)); });
    for (auto pos : {2u,16u,20u,28u,33u,46u}) {
        auto bad = scratch(1);
        bad.commands.words[5+pos] ^= 1;
        fails("missing_indexed_dependency",[&] { observe(bad); });
    }
    auto bad = scratch(1);
    bad.commands.words.pop_back();
    fails("missing_indexed_dependency",[&] { observe(bad); });
    for (bool table : {false,true}) {
        auto alias = scratch(1);
        auto& w = alias.commands.words;
        const auto label = commands + 6*4;
        if (table) w.insert(w.end(),{0xc0036400,label,0,0x80000000,1});
        else w.insert(w.end(),{0xc0053c00,0x13,label,0,1,UINT32_MAX,0x19});
        fails("missing_indexed_dependency",[&] { observe(alias); });
    }
    constexpr uint32_t count = gpu::max_submission_resources + 1;
    const auto last = lists + (count-1)*8;
    const std::array<uint8_t,8> pair{1,0,0,0,42};
    engine.write(last,pair);
    const auto root = make(count,lists);
    auto diagnostic = root;
    ScopedResourceState queue;
    const auto extra = resource_detail::Snapshotter(engine,mappings,diagnostic,shaders,queue,nullptr)
                           .display_dependencies(vm,0,0);
    check(extra.missing.empty() && extra.overflow.size() == 1 && extra.overflow.front().address == last);
    const auto inventory = capture(root);
    using Source = IndexedOperand::Source;
    check(inventory.descriptor() == descriptor && inventory.mapping_generation() == mappings.generation());
    check(inventory.operands().size() == count && inventory.operands().contains({last,8,Source::register_table}));
    inventory.validate_owners(engine,mappings,vm,{});
    fails("stale_scoped_mapping",[&] { inventory.validate_owners(engine,services::ScopedMap{},vm,{}); });
    check(root.resources.empty() && inventory.memory().size() == count);
    check(inventory.diagnostic().resources.size() == gpu::max_submission_resources);
    check(gpu::encode_submission(inventory.diagnostic()) == gpu::encode_submission(diagnostic));
    check(std::ranges::equal(inventory.table(last,1),pair));
    check(std::ranges::equal(gpu::resource_range(last,8,inventory.memory()),pair));
    fails("invalid_indexed_table",[&] { inventory.table(last-8,2); });
    fails("invalid_indexed_table",[&] { inventory.table(last,SIZE_MAX); });
    fails("missing_range",[&] { gpu::resource_range(last-8,16,inventory.memory()); });
    fails("invalid_indexed_inventory",[&] { capture(diagnostic); });
    fails("agc_descriptor_alias",[&] {
        IndexedLiveInventory::capture(engine,mappings,shaders,root,last,vm,true);
    });
    inventory.validate(engine);
    engine.write(last,std::array<uint8_t,8>{});
    check(std::ranges::equal(inventory.table(last,1),pair));
    fails("stale_indexed_dependency",[&] { inventory.validate(engine); });
    engine.write(last,pair);
    engine.write(commands,pair);
    fails("stale_agc_commands",[&] { capture(root); });
    fails("stale_agc_commands",[&] { inventory.validate(engine); });
    fails("missing_indexed_dependency",[&] { capture(make(1,commands)); });
    fails("missing_indexed_dependency",[&] { capture(make(1,base+(16u<<20))); });
    // A repeated table and an ordinary 8-byte operand share bytes but
    // require two independent permission proofs, in either order.
    for (bool before : {true,false}) {
        auto mixed = make(2,lists,1,0);
        auto& words = mixed.commands.words;
        words.insert(before ? words.begin() : words.end(),{0xc0079300,0x10,lists,0,0,0,0,0,0});
        const auto inputs = observe(mixed);
        check(inputs.memory().size() == 1 && inputs.operands().size() == 2);
        check(inputs.operands().contains({lists,8,Source::mapping}));
        check(inputs.operands().contains({lists,8,Source::register_table}));
        inputs.validate_owners(engine,mappings,vm,{});
    }
    resource_detail::IndexedProvenance proof{descriptor,mappings.generation(),{}};
    for (size_t i = 0; i < gpu::max_submission_words; ++i)
        proof.record({lists+i,8,Source::mapping});
    proof.record({lists,8,Source::mapping});
    fails("indexed_operand_limit",[&] { proof.record({lists,8,Source::register_table}); });
    const auto full = capture(make(4096,lists));
    check(full.memory().size() == 4096 && full.table(lists+4095*8,1).size() == 8);
    fails("missing_indexed_dependency",[&] { capture(make(4097,lists)); });
    // Each use of the same cached list still consumes table scan budget.
    fails("capture_table_limit",[&] { capture(make(9,lists,0x3fff,0)); });

    // A single oversized dependency consumes no PS5S slot. Its data must
    // remain available without giving arbitrary bytes register-list status.
    auto large = make(1,lists);
    auto& w = large.commands.words;
    w.insert(w.end(),{0xc0055000,0,base,0,base,0,5u<<20});
    engine.write(commands,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
    const auto big = IndexedLiveInventory::capture(engine,mappings,shaders,large,lists+64,vm,true);
    check(big.diagnostic().resources.size() == 1 && big.memory().size() == 2);
    check(gpu::resource_range(base,5u<<20,big.memory()).size() == (5u<<20));
    fails("invalid_indexed_table",[&] { big.table(base,1); });
    submit_descriptor(engine,big);
    ScopedWriteSet journal(engine,mappings,big,big.descriptor(),&vm,{});
    journal_reject("scoped_write_input_alias",[&] { journal.stage(base+(5u<<20)-1,pair); });
}
