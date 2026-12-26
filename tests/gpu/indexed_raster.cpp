#include "gpu/indexed_raster.hpp"
#include "gpu/indexed_post_depth.hpp"
#include "gpu/indexed_mesh.hpp"
#include "gpu/indexed_mesh_resources.hpp"

#include <map>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed raster mismatch");
}

using Bank = std::map<Word, Word>;
Bank context(Word size, bool cull) {
    const Word half = std::bit_cast<Word>(float(size) / 2);
    const Word corner = size | (size << 16);
    return {{0x0c,0}, {0x0d,corner}, {0x8e,15}, {0x8f,cull ? 0xffffffu : 15u},
            {0x94,0}, {0x95,corner}, {0xb4,0}, {0xb5,0x3f800000},
            {0x10f,half}, {0x110,half}, {0x111,half | 0x80000000u}, {0x112,half},
            {0x113,0x3f800000}, {0x114,0}, {0x1e0,0x20010001}, {0x200,0},
            {0x203,0x10}, {0x204,0x01080000}, {0x205,cull ? 0x242u : 0x240u},
            {0x207,0}, {0x292,2}, {0x2f8,0}};
}

IndexedDrawStep draw(const Bank& cx, Word topology = 4) {
    std::vector<uint8_t> bytes;
    for (auto [reg,value] : cx) {
        for (Word word : {reg,value})
            for (unsigned shift = 0; shift < 32; shift += 8)
                bytes.push_back(uint8_t(word >> shift));
    }
    const std::array<uint8_t,8> uc{0x42,2,0,0,uint8_t(topology),0,0,0};
    const std::array<Snapshot,2> snapshots{{{0x20000,bytes},{0x30000,uc}}};
    const std::array<Word,25> words{
        0xc0039f00,0x20000,0,0x80000000,Word(cx.size()), 0xc0036400,0x30000,0,0x80000000,1,
        0xc0002f00,1, 0xc0012600,0x40000,0, 0xc0001300,9, 0xc0017a00,0x20000243,0x400,
        0xc0033500,6,3,6,0};
    auto queue = CommandReducer{}.reduce_indexed({words,snapshots}, 0x10000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

void reject(const IndexedDrawStep& step, std::string_view why) {
    try { (void)indexed_raster(step, 256, 256); }
    catch (const Error& e) {
        check(why == e.reason && e.offset == 20);
        return;
    }
    throw std::runtime_error("accepted unsupported indexed state");
}

void mesh_resources(const IndexedDrawStep& draw) {
    CompiledModule m{};
    m.stage = CompiledStage::mesh;
    m.guest_entry = 0x455600;
    m.physical_addresses = true;
    m.physical_address_abi = 1;
    m.runtime_abi = 14;
    m.specialization = {{8237,0},{8238,UINT32_MAX}};
    m.memory_offset_dword = 12;
    m.shader_data_dwords = 13;
    for (Word i=4; i<16; ++i) m.shader_data_user_words.push_back(i);
    const auto users = merged_mesh_users(draw);
    m.push_constants.resize(52);
    std::memcpy(m.push_constants.data(),users.words.data()+4,48);
    using Role = CompiledBindingRole;
    auto binding = [&](Word slot, Role role, Word count) {
        CompiledBinding b{};
        b.binding = slot;
        b.kind = CompiledBindingKind::storage_buffer;
        b.role = role;
        b.count = count;
        m.bindings.push_back(b);
    };
    binding(0,Role::guest_buffers,4);
    binding(59,Role::bda_page_table,1);
    binding(60,Role::fault_buffer,1);
    binding(61,Role::flattened_srt,1);
    auto& storage = m.bindings[0];
    storage.buffer_written.resize(4);
    storage.buffer_atomic.resize(4);
    storage.buffer_extent = {4,32,8,8};
    storage.buffer_read_bound = {0,32,0,0};
    storage.guest_descriptor = {0,0,0,0,0x70000,0x100000,2,0,
                                 0x80000,0x100000,9,0x4022c,0x80000,0x100000,9,0x4022c};
    m.bindings[3].guest_descriptor = {0x105,0x305};
    std::array<Word,2> selectors{0x305,0x105};
    std::array<Word,4> descriptor{0x80000,0x100000,9,0x5204};
    std::array<uint8_t,32> direct{};
    std::array<uint8_t,144> vertices{};
    auto bytes = [](const auto& a) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    std::vector<Snapshot> memory{{0x70000,direct},{0x50000,bytes(selectors)},
                                 {0x60050,bytes(descriptor)},{0x80000,vertices}};
    // s[14:15] supplies the selectors. s[12:13] points at a V# table.
    std::array<Word,12> code{0xf4040407,0xfa000000,0xbf8cc07f,
        0x87149f11,0x8f158414,0xf4080606,21u<<25,
        0x87169f10,0x8f178416,0xf4080706,23u<<25,0xbf810000};
    const auto result = indexed_mesh_resources(m,draw,code,memory);
    check(result.buffers[0].empty() && result.buffers[1].data() == direct.data() &&
          result.buffers[2].data() == vertices.data() && result.buffers[3].data() == vertices.data() &&
          result.buffers[3].size() == vertices.size() && result.physical.size() == 2 &&
          result.physical[0].address == 0x50000 && result.physical[1].address == 0x60050);
    auto reject = [&](const CompiledModule& candidate,std::string_view why) {
        try { (void)indexed_mesh_resources(candidate,draw,code,memory); }
        catch (const Error& e) {
            check(e.offset == draw.indices.draw_offset && why == e.reason);
            return;
        }
        throw std::runtime_error("accepted invalid mesh binding");
    };
    auto bad = m;
    bad.physical_address_abi = 0;
    reject(bad,"unsupported_mesh_abi");
    bad = m;
    ++bad.guest_entry;
    reject(bad,"indexed_stage_entry_mismatch");
    bad = m;
    ++bad.push_constants[16];
    reject(bad,"indexed_push_user_mismatch");
    bad = m;
    bad.push_constants.back() = 1;
    reject(bad,"unsupported_indexed_memory_offset");
    bad = m;
    bad.bindings[1].binding = 60;
    reject(bad,"invalid_mesh_bindings");
    bad = m;
    bad.bindings[0].buffer_atomic[1] = true;
    reject(bad,"indexed_storage_write");
    bad = m;
    ++bad.bindings[0].guest_descriptor[12];
    reject(bad,"indexed_descriptor_mismatch");
    bad = m;
    std::ranges::reverse(bad.bindings[3].guest_descriptor);
    reject(bad,"invalid_mesh_selectors");
    // Distinct selectors must preserve the order of the two typed fetches.
    {
        auto separate = m;
        const std::array<Word,4> second{0x90000,0x100000,6,0x5204};
        const std::array<uint8_t,96> data{};
        selectors[0] = 0x302;
        separate.bindings[3].guest_descriptor[1] = selectors[0];
        separate.bindings[0].guest_descriptor[12] = second[0];
        separate.bindings[0].guest_descriptor[14] = second[2];
        memory.push_back({0x60020,bytes(second)});
        memory.push_back({0x90000,data});
        const auto split = indexed_mesh_resources(separate,draw,code,memory);
        check(split.buffers[2].data() == vertices.data() && split.buffers[3].data() == data.data() &&
              split.physical.size() == 3 && split.physical[2].address == 0x60020);
        memory.resize(4);
        selectors[0] = 0x305;
    }
    memory[3].data = memory[3].data.first(8);
    reject(m,"missing_range");
    memory[3].data = vertices;
    descriptor[3] = 0;
    reject(m,"indexed_descriptor_mismatch");
    descriptor[3] = 0x5204;
    code[2] = 0xbf810000;
    reject(m,"unsupported_mesh_reads");
}

void mesh_groups() {
    Bank cx{{0x2d5,0x2030},{0x1ff,70},{0x29b,2},{0x2ce,5},{0x2ab,7},{0x205,1u<<19}};
    Bank uc{{0x242,6},{0x25b,(12u<<9) | 13}};
    auto step = [&](Word pointer_slot = 0x82, std::span<const Word> extra = {}) {
        auto table = [](const Bank& bank) {
            std::vector<uint8_t> bytes;
            for (auto [reg,value] : bank)
                for (Word word : {reg,value})
                    for (unsigned shift=0; shift<32; shift+=8)
                        bytes.push_back(uint8_t(word>>shift));
            return bytes;
        };
        const auto context = table(cx), user = table(uc);
        const std::array<Snapshot,2> memory{{{0x20000,context},{0x30000,user}}};
        std::vector<Word> words{
            0xc0039f00,0x20000,0,0x80000000,Word(cx.size()),
            0xc0036400,0x30000,0,0x80000000,Word(uc.size()),
            0xc0027600,pointer_slot,0x10000,1,
            0xc0037600,0x8b,(11u<<19)|4u,71,83,
            0xc0002f00,2,0xc0017a00,0x20000243,0x400,0xc0012d00,6,2};
        if (!extra.empty()) words.insert(words.end()-8,extra.begin(),extra.end());
        auto queue = CommandReducer{}.reduce_indexed({words,memory},0x10000);
        return std::get<IndexedDrawStep>(queue.steps.at(0));
    };
    auto denied = [&](const IndexedDrawStep& draw, std::string_view why) {
        try { (void)indexed_mesh_plan(draw); }
        catch (const Error& e) {
            check(e.offset == draw.indices.draw_offset && why == e.reason);
            return;
        }
        throw std::runtime_error("accepted unsupported mesh plan");
    };
    auto change = [&](Bank& bank, Word reg, Word value, std::string_view why) {
        const Word original = bank.at(reg);
        bank[reg] = value;
        denied(step(),why);
        bank[reg] = original;
    };
    const auto users = merged_mesh_users(step());
    check(users.first_sgpr == 0 && users.words == std::vector<Word>({0x10000,1,0,0,0,0,0,0,71,83}));
    check(merged_mesh_users(step(0x80)).words[0] == 0);
    for (Word slot : {0x81u,0x83u}) {
        try { (void)merged_mesh_users(step(slot)); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "partial_mesh_pointer");
            continue;
        }
        throw std::runtime_error("partial mesh pointer accepted");
    }
    const auto strip = indexed_mesh_plan(step());
    check(strip.inputPrimitive == 6 && strip.primitivesPerGroup == 10 && strip.verticesPerGroup == 12 &&
          strip.maxVertices == 70 && strip.maxPrimitives == 39 && strip.threadsPerGroup == 128 &&
          strip.ldsSizeDwords == 1408 && strip.provokingVertex == 2 && strip.esgsItemSize == 7 &&
          strip.outputPrimitiveSize == 3 && strip.verticesPerPrimitive == 5);
    using Grid = std::array<Word,3>;
    constexpr Grid local{96,1,1};
    constexpr IndexedMeshLimits limits{5,2,2,16,96};
    auto denied_dispatch = [](const IndexedDrawStep& d, Grid size, IndexedMeshLimits cap,
                              std::string_view why) {
        try { (void)indexed_mesh_dispatch(d,size,cap); }
        catch (const Error& e) {
            check(e.offset == d.indices.draw_offset && why == e.reason);
            return;
        }
        throw std::runtime_error("accepted unsupported mesh dispatch");
    };
    denied_dispatch(step(),local,limits,"invalid_mesh_draw");
    uc[0x24a] = 17;
    uc[0x24b] = 1;
    denied_dispatch(step(),local,limits,"invalid_mesh_draw");
    uc.erase(0x24b);
    const std::array<Word,15> mesh_sh{
        0xc0027600,0xc8,0x4556,0,0xc0097600,0x8b,(11u<<19)|16u,
        0x70000,0x100000,2,0x4dfac,0x60000,0,0x50000,0};
    mesh_resources(step(0x82,mesh_sh));
    {
        cx[0x1ff] = 160;
        auto d = step();
        cx[0x1ff] = 70;
        check(indexed_mesh_plan(d).threadsPerGroup == 192);
        const auto single = indexed_mesh_dispatch(d,local,limits);
        check(single.groups == Grid{1,2,1} && single.local == local &&
              single.push_offset == 104 && single.push == std::array<Word,6>{6,17,0,0,0,0});
        for (auto bad : {Grid{0,1,1},Grid{96,2,1},Grid{1,1,UINT32_MAX}})
            denied_dispatch(d,bad,limits,"invalid_mesh_local_size");

        d.indices.count = 52; // 50 strip triangles fit exactly five groups
        check(indexed_mesh_dispatch(d,local,limits).groups == Grid{5,2,1});
        d.indices.count = 63; // 61 triangles need seven groups, padded to eight
        const auto split = indexed_mesh_dispatch(d,local,limits);
        check(split.groups == Grid{4,2,2} &&
              split.push == std::array<Word,6>{63,17,0,4u<<16,0,0});
        for (auto cap : {IndexedMeshLimits{0,2,2,16,96},IndexedMeshLimits{5,1,2,16,96},
                         IndexedMeshLimits{5,2,1,16,96},IndexedMeshLimits{5,2,2,15,96}})
            denied_dispatch(d,local,cap,"invalid_mesh_grid");
        // Even if X permits more groups, the packed stride is only 16 bits.
        d.indices.count = 131071u * 10 + 2;
        const auto wide = indexed_mesh_dispatch(d,local,{131070,2,3,UINT32_MAX,96});
        check(wide.groups == Grid{43691,2,3} && wide.push[3] == 43691u<<16);
    }
    auto invalid = step();
    invalid.indices.automatic = false;
    denied(invalid,"invalid_mesh_draw");
    invalid = step();
    invalid.indices.instances = UINT32_MAX;
    denied(invalid,"invalid_mesh_draw");
    for (Word stages : {0x2010u,0x2034u,0x82030u,0x80002030u})
        change(cx,0x2d5,stages,"unsupported_indexed_mesh_route");
    change(uc,0x242,2,"unsupported_topology");
    for (Word group : {3u,3u<<9,(2u<<9)|1})
        change(uc,0x25b,group,"invalid_mesh_subgroup");
    for (Word capacity : {0u,4u,257u}) change(cx,0x1ff,capacity,"invalid_mesh_subgroup");
    for (Word output : {2u,257u}) change(cx,0x2ce,output,"invalid_mesh_subgroup");
    change(cx,0x29b,0,"invalid_mesh_subgroup");
    change(cx,0x29b,3,"invalid_mesh_subgroup");
    for (Word item : {0u,5462u,0x40000001u}) change(cx,0x2ab,item,"invalid_mesh_subgroup");

    cx.erase(0x205);
    cx[0x2d5] |= 1u<<22;
    uc[0x242] = 4;
    // Merged GS uses the selected bytes, not the allocation base. Odd
    // u16 counts expose the final dword, with only three indices issued.
    for (Word width : {2u,4u}) {
        auto indexed = step();
        auto& p = indexed.indices;
        const Address address = 0x200100000ull;
        p = IndexedPacket{17,22,address,address+2*width,5,2,3,width,3*width,1};
        const auto u = merged_mesh_users(indexed);
        const Word bytes = width == 2 ? 8u : 12u;
        check(u.words == std::vector<Word>({0x10000,1,0,0,Word(p.address),2,bytes,0x31016fac,71,83}));
        const auto dispatch = indexed_mesh_dispatch(indexed,local,limits);
        check(dispatch.groups==Grid{1,1,1} &&
              dispatch.push==std::array<Word,6>{3,17,0,width,0,0});
        ++p.first;
        denied(indexed,"invalid_mesh_draw");
        --p.first;
        ++p.bytes;
        denied(indexed,"invalid_mesh_draw");
        --p.bytes;
        p.address += width;
        denied(indexed,"invalid_mesh_draw");
    }
    {
        std::vector<Word> sh{0xc0197600,0x8b,(11u<<19)|48u,
            0x80000,8u<<16,20,0x4022c,0x81000,16u<<16,1,0x4dfac,
            0x82000,16u<<16,1,0x4dfac,0x83000,16u<<16,1,0x4dfac,
            0x84000,16u<<16,1,0x4dfac,0x85000,0,0x86000,0,0xc0027600,0xc8,0x4556,0};
        auto d = step(0x82,sh);
        d.indices = IndexedPacket{17,22,0x70000,0x70000,3,0,3,2,6,1};
        auto users = merged_mesh_users(d);
        std::array<uint8_t,8> indices{0,0,1,0,2,0,0xff,0xff};
        std::array<uint8_t,160> vertex{};
        std::array<uint8_t,20> constants{};
        std::vector<Snapshot> memory{{0x70000,indices},{0x80000,vertex}};
        for (Word i=1; i<5; ++i) memory.push_back({0x80000+4096*i,constants});
        auto direct = [&] { return indexed_mesh_direct(d,users.words,memory); };
        const auto bound = direct();
        check(bound.views[0].size()==8 && bound.views[0].data()==indices.data() &&
              bound.views[1].size()==160 && bound.views[5].size()==16);
        std::vector<Word> loads;
        for (Word n : {0u,4u,8u,16u})
            loads.insert(loads.end(),{0xf400100f,0xfa000000u|n,0xbf8cc07f,0x876a9f40,
                0x8f6a846a,0xf408130e,0xd4000000,0xbf8cc07f});
        loads.push_back(0xbf810000);
        std::array<Word,5> selectors{64,96,32,99,1};
        std::array<Word,8> table{0x87000,64<<16,2,0x5204,0x88000,8<<16,2,0x5204};
        memory.push_back({0x85000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}});
        memory.push_back({0x86000,{reinterpret_cast<const uint8_t*>(selectors.data()),sizeof(selectors)}});
        memory.push_back({0x87000,vertex});
        memory.push_back({0x88000,constants});
        // EXECZ joins the hidden table loads without executing the
        // four selector chains on the fall-through side.
        loads[loads.size()-1]=0xbf8cc07f;
        loads.insert(loads.begin(),0xbf880000 | Word(loads.size()-1));
        loads.insert(loads.end(),{0xf40c0200,0xfa000000,0xf4080400,0xfa000020,0xbf810000});
        std::array<Word,12> hidden{0x89000,16<<16,1,0x4dfac,0x8a000,16<<16,1,0x4dfac,
                                   0x8b000,16<<16,1,0x4dfac};
        memory.insert(memory.begin()+2,{0x100010000ull,
            {reinterpret_cast<const uint8_t*>(hidden.data()),sizeof(hidden)}});
        auto hidden_budget=bound.remaining;
        check(indexed_mesh_hidden(loads,users.words,memory,hidden_budget)==hidden &&
              hidden_budget==bound.remaining-48);
        std::vector<Snapshot> physical;
        auto budget = bound.remaining;
        auto select = [&]{return indexed_mesh_selected(loads,users.words,memory,physical,budget);};
        const auto selected = select();
        check(selected.size()==4 && selected[0].bytes.size()==128 && selected[1].bytes.size()==128 &&
              selected[2].bytes.data()==vertex.data() && selected[3].bytes.data()==constants.data() &&
              physical.size()==6 && budget==bound.remaining-4*20-3*128-16);
        for (Word a : {0x89000u,0x8a000u,0x8b000u}) memory.push_back({a,constants});
        CompiledModule m{};
        m.stage = CompiledStage::mesh;
        m.guest_entry = 0x455600;
        m.physical_addresses = true;
        m.physical_address_abi = 1;
        m.runtime_abi = 14;
        m.specialization = {{8237,0},{8238,UINT32_MAX}};
        m.memory_offset_dword = 30;
        m.shader_data_dwords = 34;
        using Role = CompiledBindingRole;
        auto binding = [&](Word slot, Role role, Word count) {
            auto& b = m.bindings.emplace_back();
            b.binding = slot;
            b.kind = CompiledBindingKind::storage_buffer;
            b.role = role;
            b.count = count;
        };
        binding(0,Role::guest_buffers,13);
        binding(59,Role::bda_page_table,1);
        binding(60,Role::fault_buffer,1);
        binding(61,Role::flattened_srt,1);
        binding(62,Role::shader_data,1);
        auto& storage=m.bindings[0];
        storage.buffer_written.resize(13);
        storage.buffer_atomic.resize(13);
        storage.buffer_extent={4,8,12,16,12,12,4,16,8,8,8,8,4};
        storage.buffer_read_bound={0,8,12,16,0,0,4,0,0,0,8,8,4};
        storage.guest_descriptor={
            0x70000,0,8,0x31016fac,0x83000,16<<16,1,0,0x82000,16<<16,1,0,
            0x84000,16<<16,1,0,0x87000,64<<16,2,0x4dfac,0,0,0,0,
            0x81000,16<<16,1,0,0x87000,64<<16,2,0x4dfac,0x80000,8<<16,20,0x4022c,
            0,0,0,0,0x8a000,16<<16,1,0,0x8b000,16<<16,1,0,0x89000,16<<16,1,0};
        auto& flat=m.bindings[3].guest_descriptor;
        flat={64,0,32,0,0x8a000,16<<16,1,0x4dfac,0x8b000,16<<16,1,0x4dfac,
              0x89000,16<<16,1,0x4dfac};
        auto& spill=m.bindings[4].guest_descriptor;
        for (Word i=0; i<32; ++i) if (i<2 || i>=4) {
            m.shader_data_user_words.push_back(i);
            spill.push_back(users.words[i]);
        }
        spill.resize(34);
        std::vector<bool> active(13,true), flat_active(16,true);
        active[5]=active[9]=flat_active[1]=flat_active[3]=false;
        auto bind = [&] { return indexed_mesh_resources(m,d,loads,memory,active,flat_active); };
        const auto result=bind();
        check(result.buffers.size()==13 && result.buffers[0].data()==indices.data() &&
              result.buffers[4].size()==128 && result.buffers[7].size()==128 &&
              result.buffers[5].empty() && result.buffers[9].empty() &&
              result.buffers[12].size()==16 && result.physical.size()==6);
        auto deny_binding = [&](std::string_view reason) {
            try { (void)bind(); check(false); }
            catch (const Error& e) { check(reason==e.reason && e.offset==d.indices.draw_offset); }
        };
        active[5]=true;
        deny_binding("invalid_mesh_selectors");
        active[5]=false;
        storage.guest_descriptor[20]=1;
        deny_binding("invalid_mesh_activity");
        storage.guest_descriptor[20]=0;
        spill.back()=1;
        deny_binding("unsupported_indexed_memory_offset");
        spill.back()=0;
        flat[11]=0;
        deny_binding("invalid_mesh_hidden_descriptor");
        flat[11]=0x4dfac;
        storage.buffer_atomic[12]=true;
        deny_binding("indexed_storage_write");
        storage.buffer_atomic[12]=false;
        ++storage.guest_descriptor[48];
        deny_binding("indexed_descriptor_mismatch");
        --storage.guest_descriptor[48];
        memory.pop_back();
        deny_binding("missing_range");
        memory.pop_back();
        memory.pop_back();
        auto deny_selected = [&](std::string_view reason) {
            try { (void)select(); check(false); }
            catch (const Error& e) { check(reason==e.reason); }
        };
        table[3]=0;
        deny_selected("invalid_mesh_vertex_range");
        table[3]=0x5204;
        memory.pop_back();
        deny_selected("missing_range");
        budget=147;
        deny_selected("invalid_mesh_buffer_extent");
        auto reject = [&](std::string_view reason) {
            try { (void)direct(); check(false); }
            catch (const Error& e) { check(reason==e.reason); }
        };
        indices[4]=3; // guest base vertex is 17
        reject("invalid_mesh_index");
        indices[4]=2;
        memory[0].data = std::span(indices).first(6);
        reject("missing_range");
        memory[0].data = indices;
        users.words[15] = 0x4022c;
        reject("invalid_mesh_direct_descriptor");
        users.words[15] = 0x4dfac;
        users.words[14] = UINT32_MAX;
        reject("invalid_mesh_buffer_extent");
    }
    const auto list = indexed_mesh_plan(step());
    check(list.inputPrimitive == 4 && list.primitivesPerGroup == 4 && list.verticesPerGroup == 12 &&
          list.threadsPerGroup == 96 && list.provokingVertex == 0);
    auto list_draw = step();
    list_draw.indices.count = 15;
    check(indexed_mesh_dispatch(list_draw,local,limits).groups == Grid{2,2,1});
    cx[0x1ff] = 15;
    check(indexed_mesh_plan(step()).primitivesPerGroup == 3);
    uc[0x25b] = (12u<<9) | 2;
    cx[0x29b] = 1;
    const auto lines = indexed_mesh_plan(step());
    check(lines.primitivesPerGroup == 2 && lines.maxPrimitives == 15 && lines.outputPrimitiveSize == 2);
    cx.erase(0x2ce);
    denied(step(),"missing_indexed_register");
}

void dual_raster() {
    struct Attachment {
        BufferRange color, keys;
        Word width, height;
    };
    const std::array<Attachment,2> targets{{
        {{0x100000,1048576},{0x200000,4096},256,256},
        {{0x300000,524288},{0x400000,4096},256,256}
    }};
    auto cx = context(256,false);
    cx[0x2d5] = 0x02002000;
    cx[0x8e] = cx[0x8f] = 0xff;
    cx[0x1c5] = 0x49;
    cx[0x1e1] = 0x20010001;
    for (Word slot=0; slot<2; ++slot) {
        cx[0x318+15*slot] = Word(targets[slot].color.address >> 8);
        cx[0x325+15*slot] = Word(targets[slot].keys.address >> 8);
        cx[0x390+slot] = cx[0x3a8+slot] = 0;
        cx[0x31c+15*slot] = slot ? 0x10040730 : 0x10040738;
        cx[0x3b0+slot] = (255 << 14) | 255;
    }
    reject(draw(cx),"unsupported_color_mask");
    for (const auto& state : indexed_dual_raster(draw(cx),targets)) {
        check(state.write_mask == 15 && state.raster.blend_equations &&
              !state.raster.blend_equations->enabled && state.raster.scissor_width == 256);
    }
    const auto reject_pair = [&](const Bank& bank, const auto& pair, std::string_view why) {
        try { (void)indexed_dual_raster(draw(bank),pair); }
        catch (const Error& e) {
            check(why == e.reason && e.offset == 20);
            return;
        }
        throw std::runtime_error("accepted unsupported dual raster");
    };
    const auto bad = [&](Word reg, Word value, std::string_view why) {
        auto changed = cx;
        changed[reg] = value;
        reject_pair(changed,targets,why);
    };
    bad(0x8e,15,"unsupported_dual_color_mask");
    bad(0x8f,15,"unsupported_dual_color_mask");
    bad(0x1c5,0x44,"unsupported_dual_color_mask");
    bad(0x1e0,0x65010504,"unsupported_blend");
    bad(0x1e1,0x65010504,"unsupported_blend");
    bad(0x2d5,0x02002020,"unsupported_vertex_routing");
    bad(0x31c,0x10040730,"invalid_dual_attachment");
    bad(0x32b,0x10040738,"invalid_dual_attachment");
    bad(0x3b1,0,"invalid_dual_attachment");
    bad(0x2f8,1,"unsupported_multisampling");
    auto changed = targets;
    changed[1].keys.bytes = 0;
    reject_pair(cx,changed,"invalid_dual_attachment");
    changed = targets;
    changed[1].color = changed[0].color;
    reject_pair(cx,changed,"invalid_dual_attachment");
    changed = targets;
    changed[1].height = 128;
    reject_pair(cx,changed,"invalid_dual_attachment");
    cx.erase(0x1e1);
    reject_pair(cx,targets,"missing_indexed_register");
}

void post_depth() {
    auto make = [](Word control) {
        auto cx = context(64,false);
        const bool d16 = control == 0x16 || control == 0x46;
        const bool strip = control == 0x701;
        cx[2] = 0;
        cx[7] = 63 | (63<<16);
        cx[0x10] = d16 ? 0x80000181 : 0xa0000183;
        cx[0x11] = d16 ? 0x20000180 : 0x20000181;
        cx[0x12] = cx[0x14] = 0x500;
        cx[0x13] = cx[0x15] = 0x600;
        cx[0x1a] = cx[0x1b] = cx[0x1c] = cx[0x1d] = 0;
        cx[5] = 0x700;
        cx[0x1e] = 0;
        cx[0x200] = control;
        cx[0x2d5] = 0x02002000;
        cx[0x10b] = strip ? 0x333 : 0x30;
        cx[0x10c] = strip ? 0x01ffff00 : 0x01f0ff80;
        cx[0x318] = 0x1000;
        cx[0x390] = 0;
        cx[0x31b] = 0;
        cx[0x31c] = d16 ? 0x40730 : 0x10040730;
        cx[0x31d] = 0;
        cx[0x31e] = d16 ? 0x48 : 0x180028;
        cx[0x323] = cx[0x324] = 0;
        cx[0x325] = 0x2000;
        cx[0x3a8] = 0;
        cx[0x3b0] = (63<<14)|63;
        cx[0x3b8] = 0x4dc6c000;
        cx[0x8e] = strip ? 0 : control == 0x46 ? 12 : 15;
        cx[0x8f] = control == 0x763 ? 0xffff : 15;
        cx[0x1c5] = control == 0x763 ? 0x4444 : 4;
        if (control == 0x763) cx[0x1e0] = 0x65000101;
        return cx;
    };
    auto step = [](const Bank& cx) {
        if (cx.at(0x200) != 0x701) return draw(cx);
        auto d = draw(cx,6);
        d.indices = {.draw_offset=20,.next_offset=23,.count=4,.automatic=true};
        return d;
    };
    auto bad = [&](const Bank& cx,std::string_view why) {
        try { (void)indexed_post_depth_raster(step(cx),64,64); }
        catch (const Error& e) { check(why == e.reason && e.offset == 20); return; }
        throw std::runtime_error("invalid post depth accepted");
    };
    std::vector<uint8_t> depth(65536,0x45), stencil(65536,0x3b), htile(32768);
    const Word expanded = 0xfffc000f;
    for (size_t i=0; i<htile.size(); i+=4) std::memcpy(htile.data()+i,&expanded,4);
    const std::array memory{Snapshot{0x50000,depth},Snapshot{0x60000,stencil},Snapshot{0x70000,htile}};
    for (Word control : {0x701,0x763,0x16,0x46}) {
        const auto cx = make(control);
        const auto d = step(cx);
        reject(d,"unsupported_depth_stencil");
        check(indexed_post_depth_route(d));
        const auto layout = indexed_post_depth_layout(d);
        const auto raster = indexed_post_depth_raster(d,64,64);
        check(raster.write_mask == cx.at(0x8e));
        check(indexed_post_depth_readable(layout,memory[0]) == (control == 0x701 || control == 0x763));
        check(!indexed_post_depth_readable(layout,memory[1]));
        check(!indexed_post_depth_readable(layout,memory[2]));
        check(!indexed_post_depth_readable(layout,{0x50000,std::span(depth).first(32)}));
        const auto planes = indexed_post_depth_writes(d);
        check(planes.size()==1 && planes[0].bytes==65536);
        const auto src = indexed_post_depth_snapshot(d,memory);
        auto rows = indexed_depth_decode(layout,src);
        if (control == 0x701 || control == 0x763) {
            check(!layout.write_depth && layout.write_stencil && planes.front().address == 0x60000);
            const auto pass = indexed_depth_test(layout,true,1,0,0x3b);
            check(pass.passed && !pass.write_depth && pass.stencil == (control == 0x701 ? 0 : 0x8b));
            if (control == 0x763) {
                const auto fail = indexed_depth_test(layout,true,0,1,0x3b);
                check(!fail.passed && fail.stencil==0x3b);
            }
            rows.stencil.front() = pass.stencil;
            auto out = indexed_depth_writeback(layout,src,{},rows.stencil);
            check(out.depth.empty() && out.htile.empty() && out.stencil.front()==pass.stencil &&
                  out.stencil.back()==0x3b);
        } else {
            check(layout.element==2 && layout.write_depth && !layout.write_stencil &&
                  planes.front().address == 0x50000);
            check(indexed_depth_test(layout,true,0,1,0).write_depth == (control==0x16));
            rows.depth.front() = 0;
            auto out = indexed_depth_writeback(layout,src,rows.depth,{});
            check(out.depth.front()==0 && out.depth.back()==0x45 && out.htile.empty() && out.stencil.empty());
        }
        auto other = cx;
        other[0x3b0] += 1;
        bad(other,"indexed_geometry_dimensions");
        other = cx;
        other[0x318] = 0x500;
        bad(other,"indexed_geometry_alias");
        other = cx;
        other[0x8e] = 1;
        bad(other,"unsupported_color_mask");
    }
    auto cx = make(0x763);
    cx[0x1e0] = 0x65000504;
    cx[0x10c] = 0x01f0ff00;
    check(indexed_post_depth_raster(step(cx),64,64).raster.blend_equations->color.source == BlendFactor::source_alpha);
    cx[0x10c] ^= 1;
    bad(cx,"unsupported_post_stencil");
    cx = make(0x763);
    cx[0x10] = 0x80000180;
    bad(cx,"unsupported_indexed_depth_layout");
    cx = make(0x16);
    cx[0x12] = cx[0x14] = 0x400;
    bad(cx,"indexed_index_alias");
}

void postprocess() {
    auto cx = context(256,false);
    cx[0x1c5] = 4;
    for (Word info : {0xa828u,0x40730u}) {
        cx[0x31c] = info;
        const Word mask = info == 0xa828 ? 7 : 12;
        cx[0x8e] = mask;
        const auto state = indexed_raster(draw(cx),256,256);
        check(state.write_mask == mask && !state.raster.blend_equations->enabled);
        auto bad = cx;
        bad[0x1c5] = 9;
        reject(draw(bad),"unsupported_color_mask");
        bad = cx;
        bad[0x8e] = 15-mask;
        reject(draw(bad),"unsupported_color_mask");
        bad = cx;
        bad[0x1e0] = 0x65000504;
        reject(draw(bad),"unsupported_blend");
        bad = cx;
        bad[0x200] = 0x46;
        reject(draw(bad),"unsupported_depth_stencil");
    }
    cx[0x31c] = 0x10040730;
    cx[0x8e] = 15;
    cx[0x1e0] = 0x64000401;
    const auto full = indexed_raster(draw(cx),256,256);
    const auto& eq = *full.raster.blend_equations;
    check(full.write_mask == 15 && eq.enabled &&
          eq.color == BlendEquation{BlendFactor::one,BlendFactor::source_alpha,BlendOperation::add} &&
          eq.alpha == BlendEquation{BlendFactor::zero,BlendFactor::source_alpha,BlendOperation::add});
    cx[0x8e] = 7;
    reject(draw(cx),"unsupported_blend");
    cx[0x1e0] = 0x60010008;
    cx[0x8f] = 0xffff;
    cx[0x1c5] = 0x4444;
    const auto rgb = indexed_raster(draw(cx),256,256);
    const auto& mul = *rgb.raster.blend_equations;
    check(rgb.write_mask == 7 && mul.enabled && mul.alpha == BlendEquation{} &&
          mul.color == BlendEquation{BlendFactor::destination_color,BlendFactor::zero,BlendOperation::add});
    auto bad = cx;
    bad[0x1e0] = 0x60010009;
    reject(draw(bad),"unsupported_blend");
    bad = cx;
    bad[0x8e] = 15;
    reject(draw(bad),"unsupported_blend");
    bad = cx;
    bad[0x1c5] = 0x4449;
    reject(draw(bad),"unsupported_blend");
}

void r8_mask() {
    auto cx = context(512,false);
    cx[0x31c] = 0x8004;
    cx[0x31e] = 0x48;
    cx[0x3b8] = 0x4dc00000;
    for (Word mask : {15u,1u}) {
        cx[0x8e] = mask;
        for (Word shader : {15u,1u}) {
            cx[0x8f] = shader;
            const auto state = indexed_raster(draw(cx),512,512);
            check(state.write_mask == 1 && !state.raster.blend_equations->enabled);
        }
    }
    cx[0x8f] = 14;
    reject(draw(cx), "unsupported_color_mask");
    cx[0x8f] = 15;
    cx[0x8e] = 14;
    reject(draw(cx), "unsupported_color_mask");
    cx[0x8e] = 1;
    cx[0x31c] = 0x8828;
    reject(draw(cx), "unsupported_color_mask");
}

void rg16_mask() {
    auto cx = context(256,false);
    cx[0x8e] = 3;
    cx[0x8f] = 3;
    reject(draw(cx), "unsupported_color_mask"); // No CB_COLOR0_INFO.
    for (Word info : {0x8828u,0x40730u,0x40715u}) {
        cx[0x31c] = info;
        reject(draw(cx), "unsupported_color_mask");
    }
    cx[0x31c] = 0x40714;
    for (Word shader : {3u,0xfffff3u,15u}) {
        cx[0x8f] = shader;
        const auto state = indexed_raster(draw(cx),256,256);
        check(state.write_mask == 3 && !state.cull_back);
    }
    for (Word shader : {0u,1u,0xfffff2u}) {
        cx[0x8f] = shader;
        reject(draw(cx), "unsupported_color_mask");
    }
    cx[0x8f] = 3;
    for (Word mask : {1u,2u,7u,0x33u}) {
        cx[0x8e] = mask;
        reject(draw(cx), "unsupported_color_mask");
    }
    cx[0x8e] = 15;
    check(indexed_raster(draw(cx),256,256).write_mask == 3);
    cx[0x31c] = 0x8828;
    reject(draw(cx), "unsupported_color_mask");
}
}

int main() {
    postprocess();
    post_depth();
    mesh_groups();
    dual_raster();
    r8_mask();
    rg16_mask();
    {
        auto shape = context(256,false);
        shape[0x2d5] = 0x2010;
        auto strip = draw(shape,6);
        reject(strip,"unsupported_topology"); // No indexed primitive restart contract.
        strip.indices = {.draw_offset=20,.next_offset=23,.count=4,.instances=5,.automatic=true};
        const auto raster = indexed_raster(strip,256,256).raster;
        check(raster.topology == PrimitiveTopology::triangle_strip && raster.vertex_count == 4);
        strip.indices.count = 2;
        reject(strip,"unsupported_draw");
        strip.indices.count = generic_vertex_budget+1;
        reject(strip,"unsupported_draw");
        shape[0x2d5] |= 0x20;
        auto geometry = draw(shape,6);
        geometry.indices = {.draw_offset=20,.next_offset=23,.count=4,.automatic=true};
        reject(geometry,"unsupported_indexed_mesh_route");
        auto outside = context(512,false);
        outside[0x2d5] = 0x2010;
        auto clipped = draw(outside,6);
        clipped.indices = {.draw_offset=20,.next_offset=23,.count=4,.automatic=true};
        reject(clipped,"unsupported_viewport");
    }
    {
        auto half = context(256,false);
        half[0x31c] = 0x10040730;
        half[0x8e] = 7;
        half[0x1e0] = 0x61010101;
        half[0xb5] = 0;
        const auto result = indexed_raster(draw(half),256,256);
        const auto& eq = result.raster.blend_equations;
        check(result.write_mask == 7 && eq && eq->enabled &&
              eq->color == BlendEquation{BlendFactor::one,BlendFactor::one,BlendOperation::add});
        half[0x8e] = 15;
        const auto all = indexed_raster(draw(half),256,256);
        check(all.write_mask == 15 && all.raster.blend_equations->alpha == eq->color);
        half[0x1e0] = 0x60010401;
        reject(draw(half),"unsupported_blend");
        half[0x8e] = 7;
        const auto weighted = indexed_raster(draw(half),256,256);
        check(weighted.write_mask == 7 && weighted.raster.blend_equations->color ==
              BlendEquation{BlendFactor::one,BlendFactor::source_alpha,BlendOperation::add});
        half[0x1e0] = 0x61010101;
        half[0xb5] = 0xbf800000;
        reject(draw(half),"unsupported_viewport");
        half[0xb5] = 0;
        half[0x1e0] = 0x61010121;
        reject(draw(half),"unsupported_blend");
        half[0x1e0] = 0x61010101;
        half[0x8e] = 0x17;
        reject(draw(half),"unsupported_color_mask");
    }
    for (Word size : {1024u, 256u}) {
        const bool cull = size == 256;
        const auto state = indexed_raster(draw(context(size,cull)), size, size);
        const auto& r = state.raster;
        check(!r.x && !r.y && r.width == size && r.height == size);
        check(!r.left && !r.top && r.scissor_width == size && r.scissor_height == size);
        check(r.vertex_count == 6 && r.first_vertex == 0 && r.topology == PrimitiveTopology::triangle_list);
        check(r.blend_equations && !r.blend_equations->enabled && state.write_mask == 15);
        check(!state.front_clockwise && state.cull_back == cull);
    }
    auto cx = context(256,true);
    auto extra_exports = cx;
    extra_exports[0x8f] = 0xff;
    extra_exports[0x1c5] = 0x49;
    check(indexed_raster(draw(extra_exports),256,256).write_mask == 15);
    auto coverage = cx;
    coverage[0x1e0] = 0x61070504;
    const auto blended = indexed_raster(draw(coverage), 256, 256);
    const auto& equations = blended.raster.blend_equations;
    check(equations && equations->enabled && blended.write_mask == 15);
    check(equations->color == BlendEquation{BlendFactor::source_alpha,
                                            BlendFactor::one_minus_source_alpha, BlendOperation::add});
    check(equations->alpha == BlendEquation{BlendFactor::one_minus_destination_alpha,
                                            BlendFactor::one, BlendOperation::add});
    cx[0x205] |= 4;
    cx[0xc] = 0x00040001;
    cx[0x81] = 0x80010006;
    cx[0x91] = 0x00e000ff;
    cx[0x95] = 0x01000080;
    const auto state = indexed_raster(draw(cx), 256, 256);
    const auto& r = state.raster;
    check(state.front_clockwise && state.cull_back);
    check(r.left == 6 && r.top == 4 && r.scissor_width == 122 && r.scissor_height == 220);
    reject(draw(cx,2), "unsupported_topology");
    auto bad = [&](Word reg, Word value, std::string_view why) {
        auto changed = cx;
        changed[reg] = value;
        reject(draw(changed), why);
    };
    bad(0x200,2,"unsupported_depth_stencil");
    bad(0x203,0x11,"unsupported_depth_stencil");
    bad(0x205,0x241,"unsupported_raster_mode");
    bad(0x205,0xa40,"unsupported_raster_mode");
    bad(0x204,0,"unsupported_clip_control");
    bad(0x2f8,1,"unsupported_multisampling");
    bad(0x30e,0,"unsupported_sample_mask");
    coverage[0x1e0] = 0x65010504;
    const auto over = indexed_raster(draw(coverage), 256, 256);
    const auto& source = over.raster.blend_equations;
    check(source && source->enabled && source->color == equations->color);
    check(source->alpha == BlendEquation{BlendFactor::one,
                                          BlendFactor::one_minus_source_alpha, BlendOperation::add});
    bad(0x1e0,0x65020504,"unsupported_blend");
    bad(0x1e0,0x61070501,"unsupported_blend"); // Premultiplied source RGB.
    bad(0x1e0,0x61270504,"unsupported_blend"); // Subtract alpha.
    bad(0x1e0,0x41070504,"unsupported_blend"); // Shared RGB/alpha factors.
    bad(0x1e0,0x6107051f,"unsupported_blend"); // Reserved factor.
    bad(0x202,0,"unsupported_color_control");
    bad(0x8e,0xff,"unsupported_color_mask");
    bad(0x8f,0xfffffe,"unsupported_color_mask");
    bad(0x80,1,"unsupported_window_offset");
    bad(0x91,0x00010001,"unsupported_scissor");
    bad(0x94,0x8000,"unsupported_scissor");
    bad(0x111,0x7fc00000,"unsupported_viewport");
    bad(0x110,0x43800000,"unsupported_viewport");
    bad(0x113,0,"unsupported_viewport");
    cx.erase(0x200);
    reject(draw(cx),"missing_indexed_register");
}
