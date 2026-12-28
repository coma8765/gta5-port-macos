#pragma once
#include "scoped_write_set.hpp"

namespace {
void journal_reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const gpu::Error& e) { check(reason == e.reason); return; }
    catch (const std::runtime_error& e) { check(reason == e.what()); return; }
    check(false);
}

void submit_descriptor(cpu::Engine& engine, const IndexedLiveInventory& inventory) {
    const auto& cmd = inventory.diagnostic().commands;
    const std::array<uint64_t,2> packet{cmd.address,cmd.words.size()};
    engine.write(inventory.descriptor(),std::bit_cast<std::array<uint8_t,16>>(packet));
}

void inventory_journal_test(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedVm& vm, uint32_t base, uint32_t lists, auto root, auto observe) {
    // Append enough independent operands to overflow the diagnostic count.
    auto& words = root.commands.words;
    for (uint32_t i = 1; i <= gpu::max_submission_resources; ++i)
        words.insert(words.end(),{0xc0036400,lists+16*i,0,0x80000000,1});
    const uint64_t last = lists + 16*gpu::max_submission_resources;
    const auto scratch = root.commands.address + 6*4;
    const uint64_t target = base+(4u<<20);
    const std::array<uint8_t,4> value{9,8,7,6}, zero{};
    engine.write(target,zero);
    engine.write(last,zero);
    const auto inventory = observe(root);
    check(inventory.memory().size() == gpu::max_submission_resources+1);
    const auto descriptor = inventory.descriptor();
    submit_descriptor(engine,inventory);
    auto bind = [&] { return ScopedWriteSet(engine,mappings,inventory,descriptor,&vm,{}); };
    auto read = [&](uint64_t address) {
        std::array<uint8_t,4> result;
        engine.read(address,result);
        return result;
    };
    journal_reject("invalid_scoped_write_submission",[&] {
        ScopedWriteSet journal(engine,mappings,inventory,descriptor+8,&vm,{});
    });
    journal_reject("stale_scoped_mapping",[&] {
        services::ScopedMap other;
        ScopedWriteSet journal(engine,other,inventory,descriptor,&vm,{});
    });
    for (uint64_t at : {uint64_t(lists),last-1,last+7,descriptor+13}) {
        auto journal = bind();
        journal.stage(target,value);
        journal_reject("scoped_write_input_alias",[&] { journal.stage(at,value); });
        journal_reject("closed_scoped_write_set",[&] { journal.commit(); });
        check(read(target) == zero);
    }
    {
        auto journal = bind();
        std::array<uint8_t,4> data{};
        journal_reject("scoped_write_input_alias",[&] { journal.read_wave_range(last,data,true); });
        journal_reject("scoped_write_input_alias",[&] { journal.stage_dense_image(lists,std::vector<uint8_t>(65536)); });
    }
    for (auto address : {uint64_t(lists),last}) {
        auto journal = bind();
        journal.stage_scratch(5,scratch,0);
        journal.stage_scratch(5,scratch,1);
        journal.stage(target,value);
        engine.write(address,value);
        journal_reject("stale_indexed_dependency",[&] { journal.commit(); });
        journal_reject("stale_indexed_dependency",[&] { bind(); });
        check(read(target) == zero && read(scratch) == zero);
        engine.write(address,zero);
    }
    for (unsigned offset : {0,8,12}) {
        auto journal = bind();
        journal.stage(target,value);
        engine.write(descriptor+offset,std::array<uint8_t,1>{uint8_t(offset == 12 ? 1 : 4)});
        journal_reject(offset == 12 ? "unsupported_dcb_flags" : "stale_indexed_descriptor",
                       [&] { journal.commit(); });
        check(read(target) == zero);
        submit_descriptor(engine,inventory);
    }
    {
        auto journal = bind();
        journal.stage(target,value);
        engine.write(scratch,value);
        journal_reject("stale_scoped_commands",[&] { journal.commit(); });
        check(read(target) == zero);
        engine.write(scratch,zero);
    }
    // Padding is unspecified. Superseded scratch and a distinct dense output
    // retain normal journal ordering, forwarding and atomic publication.
    auto journal = bind();
    engine.write(descriptor+13,std::array<uint8_t,3>{7,8,9});
    journal.stage_scratch(5,scratch,0);
    journal.stage_scratch(5,scratch,1);
    journal.stage(last+8,value);
    const std::vector<uint8_t> pixels(65536,7);
    journal.stage_dense_image(target,pixels);
    std::vector<uint8_t> forwarded(pixels.size());
    journal.read_ordered_image(target,forwarded);
    check(forwarded == pixels && read(target) == zero);
    journal.commit();
    check(read(last+8) == value && read(scratch)[0] == 1 && read(target)[0] == 7);
}
}
