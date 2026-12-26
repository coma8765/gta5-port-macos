#include "gpu/indexed_stage_resources.hpp"

#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
using Words = std::vector<Word>;
constexpr Address base = 0x2100000000ull;
constexpr Word high = (16u << 16) | Word(base >> 32);

void check(bool condition) {
    if (!condition) throw std::runtime_error("indexed stage resource assertion");
}

IndexedDrawStep draw_for(const Words& users, bool vertex) {
    Words words{0xc0027600, vertex ? 0xc8u : 8u, 0x4455, 0x64000000,
                0xc0007600 | (Word(users.size()+1) << 16), vertex ? 0x8bu : 0x0bu,
                Word(users.size() * 2)};
    words.insert(words.end(), users.begin(), users.end());
    words.insert(words.end(), {0xc0002f00,1,0xc0012600,0x8000,0,0xc0001300,3,
        0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
    const auto queue = CommandReducer{}.reduce_indexed({words, {}}, 0x2000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

CompiledModule module_for(const Words& users, Word count, bool vertex) {
    CompiledModule m{};
    m.stage = vertex ? CompiledStage::vertex : CompiledStage::fragment;
    m.guest_entry = 0x445500;
    m.runtime_abi = 14;
    m.memory_offset_dword = Word(users.size());
    m.shader_data_dwords = m.memory_offset_dword + (count + 3) / 4;
    for (Word i = 0; i < users.size(); ++i) m.shader_data_user_words.push_back(i);
    m.push_constants.resize(m.shader_data_dwords * 4);
    std::memcpy(m.push_constants.data(), users.data(), users.size() * 4);
    auto& b = m.bindings.emplace_back();
    b.binding = vertex ? 0 : 65;
    b.kind = CompiledBindingKind::storage_buffer;
    b.role = CompiledBindingRole::guest_buffers;
    b.count = count;
    b.guest_descriptor.assign(users.begin(), users.begin() + 4 * count);
    b.buffer_extent.resize(count, 16);
    b.buffer_read_bound.resize(count);
    b.buffer_written.resize(count);
    b.buffer_atomic.resize(count);
    return m;
}

void reject(const CompiledModule& module, const IndexedDrawStep& draw, std::span<const Snapshot> memory,
            std::string_view reason, const IndexedPixelLayout* layout = nullptr,
            std::span<const std::array<Word,4>> derived = {}) {
    try {
        (void)resolve_indexed_stage_resources(module, draw, memory, layout, derived);
    } catch (const Error& e) {
        check(e.reason == reason && e.offset == draw.indices.draw_offset);
        return;
    }
    throw std::runtime_error("accepted invalid indexed stage resources");
}

void storage() {
    Words users;
    for (Word i = 0; i < 5; ++i)
        users.insert(users.end(), {i * 64, high, 4, 0x4dfac});
    auto module = module_for(users, 5, true);
    module.bindings.front().guest_descriptor[3] = 0; // compacted float4 scalar load
    module.bindings.front().buffer_read_bound[0] = 16;
    const auto draw = draw_for(users, true);
    std::array<uint8_t, 320> bytes{};
    const std::array memory{Snapshot{base, bytes}};
    const auto all = resolve_indexed_stage_resources(module, draw, memory);
    check(all.buffers.size() == 5 && all.images.empty() && all.samplers.empty());
    for (size_t i = 0; i < 5; ++i) {
        const auto& v = all.buffers.at(i);
        check(v.address == base + i * 64 && v.stride == 16 && v.records == 4 &&
              v.bytes.size() == 64 && v.bytes.data() == bytes.data() + i * 64);
    }
    const std::array short_snapshot{Snapshot{base, std::span(bytes).first(319)}};
    reject(module, draw, short_snapshot, "missing_range");
    const std::array overlap{memory.front(), Snapshot{base+20, std::span(bytes).first(1)}};
    reject(module, draw, overlap, "overlapping_snapshot");
    auto invalid = [&](auto change, std::string_view reason) {
        auto candidate = module;
        change(candidate, candidate.bindings.front());
        reject(candidate, draw, memory, reason);
    };
    invalid([](auto& m,auto&){ ++m.runtime_abi; }, "unsupported_indexed_stage_abi");
    invalid([](auto& m,auto&){ ++m.guest_entry; }, "indexed_stage_entry_mismatch");
    invalid([](auto& m,auto&){ m.push_constants[0] ^= 4; }, "indexed_push_user_mismatch");
    invalid([](auto& m,auto&){ m.shader_data_user_words[3] = 2; }, "indexed_push_user_mismatch");
    invalid([](auto& m,auto&){ ++m.memory_offset_dword; }, "invalid_indexed_push_layout");
    invalid([](auto& m,auto&){ m.push_constants[84] = 4; }, "unsupported_indexed_memory_offset");
    invalid([](auto&,auto& b){ b.buffer_written[4] = true; }, "indexed_storage_write");
    invalid([](auto&,auto& b){ b.buffer_atomic[1] = true; }, "indexed_storage_write");
    invalid([](auto&,auto& b){ b.buffer_extent[1] = 68; }, "invalid_indexed_storage_extent");
    invalid([](auto&,auto& b){ b.buffer_read_bound[0] = 12; }, "invalid_indexed_storage_extent");
    invalid([](auto&,auto& b){ b.buffer_extent.pop_back(); }, "invalid_indexed_storage_layout");
    invalid([](auto&,auto& b){ b.guest_descriptor[4] = 0; }, "indexed_descriptor_mismatch");
    invalid([](auto&,auto& b){ b.guest_descriptor[7] ^= 1; }, "indexed_descriptor_mismatch");
    invalid([](auto& m,auto& b){ auto other = b; m.bindings.push_back(other); }, "invalid_indexed_storage_layout");
}

void sampling() {
    Words users{0, high, 2, 0x5204, 0x40000, 0x3800000, 0, 0x90900fac, 0, 0x700000, 0, 0,
                0x92, 0xfff000, 0x05000000, 0};
    const auto draw = draw_for(users, false);
    auto m = module_for(users, 1, false);
    auto& image = m.bindings.emplace_back();
    image.binding = 68;
    image.role = CompiledBindingRole::guest_images;
    image.kind = CompiledBindingKind::sampled_image;
    image.count = 1;
    image.image_shape = 1;
    image.image_samplers = {1};
    image.guest_descriptor.assign(users.begin()+4, users.begin()+12);
    auto& sampler = m.bindings.emplace_back();
    sampler.binding = 122;
    sampler.role = CompiledBindingRole::guest_samplers;
    sampler.kind = CompiledBindingKind::sampler;
    sampler.count = 1;
    sampler.guest_descriptor.assign(users.begin()+12, users.end());
    std::array<uint8_t, 32> backing{};
    const std::array memory{Snapshot{base, backing}};
    auto resolved = resolve_indexed_stage_resources(m, draw, memory);
    check(resolved.buffers.size() == 1 && resolved.images.size() == 1 && resolved.samplers.size() == 1);
    check(std::ranges::equal(resolved.images.front(), m.bindings[1].guest_descriptor));
    check(std::ranges::equal(resolved.samplers.front(), m.bindings[2].guest_descriptor));
    auto array_users = users;
    array_users[7] = 0xd0100fac;
    auto array_module = module_for(array_users, 1, false);
    array_module.bindings = m.bindings;
    array_module.bindings[1].guest_descriptor[3] = array_users[7];
    reject(array_module,draw_for(array_users,false),memory,"invalid_indexed_image_layout");
    auto bad = m;
    bad.bindings[1].guest_descriptor[7] = 1;
    reject(bad, draw, memory, "indexed_descriptor_mismatch");
    bad = m;
    bad.bindings[2].guest_descriptor[0] ^= 4;
    reject(bad, draw, memory, "indexed_descriptor_mismatch");
    bad = m;
    bad.bindings[1].image_samplers = {2};
    reject(bad, draw, memory, "invalid_indexed_image_sampler");
    bad = m;
    bad.bindings[0].guest_descriptor[3] = 0;
    reject(bad, draw, memory, "indexed_descriptor_mismatch");
    m.bindings.pop_back();
    reject(m, draw, memory, "missing_indexed_sampling_pair");
}

void extended_sampling() {
    // Direct array, unfiltered 2D input, sampler, and a pointer above 4 GiB.
    constexpr Address table = base+4096;
    const Words users{0x51000,50u<<20,0,0xd0100fac,0,0x700000,0,0,
                      0x52000,56u<<20,0,0x90100fac,0,0x700000,0,0,
                      0x92,0xfff000,0x5000000,0, Word(table),Word(table>>32)};
    const auto draw = draw_for(users,false);
    const IndexedPixelLayout layout{20,28,{16,20},{0,8},{24},{},{0,8},{16}};
    // Identical values in separate declared slots must independently bind.
    const std::array<Word,28> eud{
        0x53000,56u<<20,0,0x90100fac,0,0x700000,0,0,
        0x53000,56u<<20,0,0x90100fac,0,0x700000,0,0,
        0,high,2,0x4dfac, 32,high,4,0x4dfac, 0x92,0xfff000,0x5000000,0};
    const auto bytes = std::bit_cast<std::array<uint8_t,sizeof(eud)>>(eud);
    const std::array<uint8_t,96> data{};
    const std::array memory{Snapshot{table,bytes}, Snapshot{base,data}};
    const std::array<std::array<Word,4>,1> derived{{{0x92,0xfff000,0x5500000,0}}};
    auto module = module_for(users,2,false);
    module.bindings.front().guest_descriptor = {32,high,4,0, 0,high,2,0x4dfac};
    // Deliberately reflect the array binding first. Metal receives 68 then 69.
    auto& array = module.bindings.emplace_back();
    array.binding = 69;
    array.kind = CompiledBindingKind::sampled_image;
    array.role = CompiledBindingRole::guest_images;
    array.count = 1;
    array.image_shape = 2;
    array.image_samplers = {4};
    array.guest_descriptor.assign(users.begin(),users.begin()+8);
    auto& images = module.bindings.emplace_back();
    images.binding = 68;
    images.kind = CompiledBindingKind::sampled_image;
    images.role = CompiledBindingRole::guest_images;
    images.count = 3;
    images.image_shape = 1;
    images.image_samplers = {0,1,2};
    images.guest_descriptor.assign(users.begin()+8,users.begin()+16);
    images.guest_descriptor.insert(images.guest_descriptor.end(),eud.begin(),eud.begin()+16);
    auto& samplers = module.bindings.emplace_back();
    samplers.binding = 122;
    samplers.kind = CompiledBindingKind::sampler;
    samplers.role = CompiledBindingRole::guest_samplers;
    samplers.count = 3;
    auto& values = samplers.guest_descriptor;
    values.assign(users.begin()+16,users.begin()+20);
    values.insert(values.end(),eud.begin()+24,eud.end());
    values.insert(values.end(),derived.front().begin(),derived.front().end());

    const auto resolved = resolve_indexed_stage_resources(module,draw,memory,&layout,derived);
    check(resolved.images.size() == 4 && resolved.images[0][0] == users[8] &&
          resolved.images[1] == resolved.images[2] && resolved.images[1][0] == eud[0] &&
          resolved.images[3][0] == users[0]);
    check(resolved.samplers.size() == 3 && resolved.samplers[0] == resolved.samplers[1] &&
          resolved.samplers[2] == derived.front());
    check(resolved.buffers.size() == 2 && resolved.buffers[0].address == base+32 &&
          resolved.buffers[0].bytes.size() == 64 && resolved.buffers[1].address == base &&
          resolved.buffers[1].bytes.size() == 32);

    // Many sites using one constant still prove only one reflected entry.
    std::array<std::array<Word,4>,9> sites{};
    sites.fill(derived.front());
    check(resolve_indexed_stage_resources(module,draw,memory,&layout,sites).samplers == resolved.samplers);
    auto duplicate = module;
    std::copy_n(derived.front().begin(),4,duplicate.bindings.back().guest_descriptor.begin());
    reject(duplicate,draw,memory,"indexed_descriptor_mismatch",&layout,sites);

    auto full = module;
    auto& eight = full.bindings.back();
    eight.count = 8;
    eight.guest_descriptor.clear();
    for (Word i = 0; i < eight.count; ++i) {
        sites[i][0] += i;
        eight.guest_descriptor.insert(eight.guest_descriptor.end(),sites[i].begin(),sites[i].end());
    }
    full.bindings[2].image_samplers[1] = 0xf9;
    const auto bound = resolve_indexed_stage_resources(full,draw,memory,&layout,sites);
    check(std::ranges::equal(bound.samplers,std::span(sites).first(8)));
    sites.back()[0] += 8;
    reject(full,draw,memory,"invalid_indexed_sampler_layout",&layout,sites);

    auto invalid = [&](auto change, std::string_view reason) {
        auto m = module;
        auto l = layout;
        change(m,l);
        reject(m,draw,memory,reason,&l,derived);
    };
    invalid([](auto&, auto& l){ l.pointer = 21; }, "invalid_indexed_pixel_layout");
    invalid([](auto&, auto& l){ l.words = 27; }, "invalid_indexed_pixel_layout");
    invalid([](auto&, auto& l){ l.buffers[1] = 24; }, "invalid_indexed_pixel_layout");
    invalid([](auto&, auto& l){ l.direct_samplers[0] = 18; }, "invalid_indexed_pixel_layout");
    invalid([](auto&, auto& l){ l.images.pop_back(); }, "indexed_descriptor_mismatch");
    invalid([](auto&, auto& l){ l.direct_images.pop_back(); }, "indexed_descriptor_mismatch");
    invalid([](auto&, auto& l){ l.samplers.clear(); }, "indexed_descriptor_mismatch");
    invalid([](auto&, auto& l){ l.buffers.pop_back(); }, "indexed_descriptor_mismatch");
    invalid([](auto& m, auto&){ m.push_constants[80] ^= 1; }, "indexed_push_user_mismatch");
    invalid([](auto& m, auto&){ m.bindings[1].count = 2; }, "invalid_indexed_image_layout");
    invalid([](auto& m, auto&){ m.bindings[1].image_shape = 1; }, "invalid_indexed_image_layout");
    invalid([](auto& m, auto&){ m.bindings[1].image_samplers[0] = 0; }, "invalid_indexed_image_sampler");
    invalid([](auto& m, auto&){ m.bindings[2].image_samplers[0] = 8; }, "invalid_indexed_image_sampler");
    invalid([](auto& m, auto&){
        auto& d = m.bindings[3].guest_descriptor;
        std::copy_n(d.begin()+8,4,d.begin());
    }, "indexed_descriptor_mismatch");
    reject(module,draw,memory,"indexed_descriptor_mismatch",&layout); // No shader-derived proof.
    auto short_table = memory;
    short_table[0].data = short_table[0].data.first(bytes.size()-1);
    reject(module,draw,short_table,"missing_range",&layout,derived);
    const std::array overlap{memory[0],memory[1],Snapshot{table+4,std::span(bytes).first(4)}};
    reject(module,draw,overlap,"overlapping_snapshot",&layout,derived);
}
}

int main() {
    storage();
    sampling();
    extended_sampling();
}
