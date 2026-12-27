#include "gpu/indexed_stage_resources.hpp"
#include "gpu/indexed_sampled_volume.hpp"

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

enum class Mesh { none, automatic_strip, indexed_list };

IndexedDrawStep draw_for(const Words& users, bool vertex, Mesh mesh = Mesh::none) {
    Words words{0xc0027600, vertex ? 0xc8u : 8u, 0x4455, 0x64000000,
                0xc0007600 | (Word(users.size()+1) << 16), vertex ? 0x8bu : 0x0bu,
                users.size() == 32 ? 1u<<27 : Word(users.size() * 2)};
    words.insert(words.end(), users.begin(), users.end());
    auto append_indices = [&] {
        words.insert(words.end(), {0xc0002f00,1,0xc0012600,0x8000,0,0xc0001300,3,
            0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
    };
    if (mesh != Mesh::none) {
        const bool indexed = mesh == Mesh::indexed_list;
        const Word cx[]{0x1ff,96,0x29b,2,0x2ab,4,0x2ce,3,0x2d5,0x2030};
        const Word uc[]{0x242,indexed ? 4u : 6u,0x25b,(32u<<9)|32};
        const std::array memory{
            Snapshot{0x20000,{reinterpret_cast<const uint8_t*>(cx),sizeof(cx)}},
            Snapshot{0x30000,{reinterpret_cast<const uint8_t*>(uc),sizeof(uc)}}};
        words.insert(words.end(),{0xc0039f00,0x20000,0,0x80000000,5,
            0xc0036400,0x30000,0,0x80000000,2,0xc0017600,0x8b,8u<<19});
        if (indexed) append_indices();
        else
            words.insert(words.end(),{0xc0002f00,2,0xc0017a00,0x20000243,0x400,0xc0012d00,4,2});
        const auto queue = CommandReducer{}.reduce_indexed({words,memory},0x2000);
        return std::get<IndexedDrawStep>(queue.steps.at(0));
    }
    append_indices();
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
            std::string_view reason, const IndexedDescriptorLayout* layout = nullptr,
            std::span<const std::array<Word,4>> derived = {},
            const std::vector<bool>& image_active = {}, const std::vector<bool>& sampler_active = {},
            const std::vector<bool>& buffer_active = {}) {
    try {
        (void)resolve_indexed_stage_resources(module, draw, memory, layout, derived, image_active, sampler_active, buffer_active);
    } catch (const Error& e) {
        check(e.reason == reason && e.offset == draw.indices.draw_offset);
        return;
    }
    throw std::runtime_error("accepted invalid indexed stage resources");
}

void procedural_vertex(bool small) {
    Words users{0x410000,71u<<20,0,0x90900fac,0,0x700000,0,0,0,high,3,0x4dfac};
    if (small) {
        users[1] |= 3u<<30;
        users[2] = 0x10c01d;
        users[3] = 0x90500fac;
    }
    auto draw = draw_for(users,true);
    auto m = module_for(users,1,true);
    m.bindings[0].guest_descriptor = {0,high,3,0};
    m.bindings[0].buffer_extent = m.bindings[0].buffer_read_bound = {36};
    auto& image = m.bindings.emplace_back();
    image.binding = 3;
    image.role = CompiledBindingRole::guest_images;
    image.kind = CompiledBindingKind::sampled_image;
    image.image_shape = image.count = 1;
    image.image_samplers = {0};
    image.guest_descriptor.assign(users.begin(),users.begin()+8);
    IndexedDescriptorLayout layout{0xffff,0,{},{},{}};
    layout.procedural = true;
    layout.direct_buffers = {8};
    layout.direct_images = {0};
    const std::vector<uint8_t> bytes(48,0x72);
    const std::array memory{Snapshot{base,bytes}};
    const auto resources = resolve_indexed_stage_resources(m,draw,memory,&layout);
    check(resources.buffers.size()==1 && resources.buffers[0].bytes.size()==48 &&
          resources.images.size()==1 && resources.images[0][3]==users[3] &&
          resources.samplers.empty() && resources.eud.empty());
    auto bad = layout;
    bad.direct_buffers = {12};
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&bad);
    auto copy = m;
    copy.bindings[0].guest_descriptor[3] = 0x4dfac;
    reject(copy,draw,memory,"invalid_indexed_vertex_layout",&layout);
    copy = m;
    copy.bindings[1].guest_descriptor[0] ^= 1;
    reject(copy,draw,memory,"indexed_descriptor_mismatch",&layout);
    users[11] ^= 1;
    reject(m,draw_for(users,true),memory,"invalid_indexed_vertex_layout",&layout);
    const std::array short_data{Snapshot{base,std::span(bytes).first(36)}};
    reject(m,draw,short_data,"missing_range",&layout);
    draw.indices.automatic = true;
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&layout);
}

void direct_vertex_fetch() {
    for (Word n : {1u,2u}) {
        Words users{0x410000,77u<<20,0,0x91b00fac,0,0x700000,0,0,0,high,3,0x4dfac};
        if (n==2) users.insert(users.end(),{48,high,1,0x4dfac});
        auto m = module_for(users,n,true);
        users.insert(users.end(),{0x8000,0,0xa000,0}); // Pointers omitted from the push payload.
        m.vertex_attributes.resize(2);
        auto& storage = m.bindings.front();
        storage.guest_descriptor.assign(users.begin()+8,users.end()-4);
        for (Word i=0; i<n; ++i) storage.guest_descriptor[4*i+3]=0;
        auto& image = m.bindings.emplace_back();
        image.binding = 3;
        image.role = CompiledBindingRole::guest_images;
        image.kind = CompiledBindingKind::sampled_image;
        image.image_shape = image.count = 1;
        image.image_samplers = {0};
        image.guest_descriptor.assign(users.begin(),users.begin()+8);
        IndexedDescriptorLayout layout{0xffff,0,{},{},{}};
        layout.direct_fetch = true;
        layout.direct_buffers = {8};
        if (n==2) layout.direct_buffers.push_back(12);
        layout.direct_images = {0};
        std::array<uint8_t,64> bytes{};
        const std::array memory{Snapshot{base,bytes}};
        const auto draw = draw_for(users,true);
        const auto views = resolve_indexed_stage_resources(m,draw,memory,&layout);
        check(views.buffers.size()==n && views.buffers[0].bytes.size()==48 &&
              views.images.size()==1 && views.images[0][3]==0x91b00fac &&
              views.samplers.empty() && views.eud.empty());
        reject(m,draw,memory,"unsupported_indexed_binding");
        auto malformed = layout;
        malformed.direct_buffers.front() = 4;
        reject(m,draw,memory,"invalid_indexed_vertex_layout",&malformed);
        auto other = m;
        other.bindings[1].guest_descriptor[0]++;
        reject(other,draw,memory,"indexed_descriptor_mismatch",&layout);
        users[3] ^= 1;
        reject(m,draw_for(users,true),memory,"invalid_indexed_vertex_layout",&layout);
    }
}

void direct_pixel_fetch() {
    // One direct T# followed by a scalar V#. No SRT, EUD or sampler.
    constexpr Address header = 0x100010000;
    std::array<uint8_t,184> h{};
    auto put = [&](size_t pos, auto value) {
        std::memcpy(h.data()+pos,&value,sizeof(value));
    };
    h[90] = 1;
    put(8,header+96);
    put(96,header+152);
    put(104,header+176);
    put(128,header+178);
    put(140,uint16_t{11});
    put(142,uint16_t{1});
    put(148,uint16_t{1});
    std::fill_n(h.begin()+152,22,0xff);
    put(178,uint16_t{0x8008});
    const auto layout = captured_pixel_layout(header,h);
    check(layout && !layout->words && layout->pointer==0xffff && !indexed_pixel_layout(header,h) &&
          layout->direct_images==Words{0} && layout->direct_buffers==Words{8});
    const Words users{0x410000,56u<<20,0,0x91b00f2e,0,0x700000,0,0,0,high,4,0x4dfac};
    const auto draw = draw_for(users,false);
    auto module = module_for(users,1,false);
    module.bindings[0].guest_descriptor = {0,high,4,0};
    module.bindings[0].buffer_extent = module.bindings[0].buffer_read_bound = {60};
    auto& image = module.bindings.emplace_back();
    image.binding = 68;
    image.role = CompiledBindingRole::guest_images;
    image.kind = CompiledBindingKind::sampled_image;
    image.image_shape = image.count = 1;
    image.image_samplers = {0};
    image.guest_descriptor.assign(users.begin(),users.begin()+8);
    std::array<uint8_t,64> bytes{};
    const std::array memory{Snapshot{base,bytes}};
    const auto views = resolve_indexed_stage_resources(module,draw,memory,&*layout);
    check(views.images.size()==1 && std::ranges::equal(views.images[0],image.guest_descriptor) &&
          views.buffers.size()==1 && views.buffers[0].bytes.data()==bytes.data() &&
          views.samplers.empty() && views.eud.empty());
    reject(module,draw,memory,"invalid_indexed_image_sampler");
    auto bad = *layout;
    bad.pointer = 0;
    reject(module,draw,memory,"invalid_indexed_pixel_layout",&bad);
    bad = *layout;
    bad.direct_buffers[0] = 4;
    reject(module,draw,memory,"invalid_indexed_pixel_layout",&bad);
    bad = *layout;
    bad.direct_images.clear();
    reject(module,draw,memory,"invalid_indexed_pixel_layout",&bad);
    image.image_samplers[0] = 1;
    reject(module,draw,memory,"missing_indexed_sampling_pair",&*layout);
    image.image_samplers[0] = 0;
    image.guest_descriptor[0]++;
    reject(module,draw,memory,"indexed_descriptor_mismatch",&*layout);
}

void wide_mesh_fragment() {
    // A 4-dword user block and seven packed memory-offset words. Static
    // extents are not evidence of live reads from the 24 inactive slots.
    const Words users{8,high,36,0x4dfac};
    const auto draw = draw_for(users,false,Mesh::automatic_strip);
    auto module = module_for(users,1,false);
    module.specialization = {{8237,0}};
    module.shader_data_dwords = 11;
    module.push_constants.resize(44);
    auto& b = module.bindings.front();
    b.count = 25;
    b.guest_descriptor = {8,high,36,0};
    b.guest_descriptor.resize(4*b.count);
    b.buffer_extent.resize(b.count,12);
    b.buffer_read_bound.resize(b.count);
    b.buffer_extent[0] = b.buffer_read_bound[0] = 568;
    b.buffer_written.resize(b.count);
    b.buffer_atomic.resize(b.count);
    std::vector<bool> active(b.count,false);
    active.front() = true;
    std::array<uint8_t,576> bytes{};
    const std::array memory{Snapshot{base+8,bytes}};
    const auto views = resolve_indexed_stage_resources(module,draw,memory,nullptr,{},{},{},active);
    check(views.buffers.size()==25 && views.buffers[0].bytes.data()==bytes.data() &&
          views.buffers[0].bytes.size()==bytes.size());
    for (size_t i=1; i<views.buffers.size(); ++i)
        check(!views.buffers[i].address && views.buffers[i].bytes.empty());
    reject(module,draw,memory,"invalid_indexed_binding_count");
    auto ordinary = module;
    ordinary.specialization.clear();
    reject(ordinary,draw_for(users,false),memory,"invalid_indexed_binding_count",nullptr,{},{},{},active);
    auto invalid = [&](std::string_view why) {
        reject(module,draw,memory,why,nullptr,{},{},{},active);
    };
    active.pop_back();
    invalid("invalid_indexed_stage_activity");
    active.push_back(true);
    invalid("invalid_indexed_scalar_stride");
    active.back() = false;
    active.front() = false;
    invalid("invalid_indexed_stage_activity");
    active.front() = true;
    b.buffer_read_bound.back() = 12;
    invalid("invalid_indexed_stage_activity");
    b.buffer_read_bound.back() = 0;
    b.guest_descriptor.back() = 1;
    invalid("invalid_indexed_stage_activity");
    b.guest_descriptor.back() = 0;
    b.buffer_atomic.back() = true;
    invalid("indexed_storage_write");
    b.buffer_atomic.back() = false;
    for (Word count : {9,24,30}) {
        b.count = count;
        invalid("invalid_indexed_binding_count");
    }
}

void inactive_buffer() {
    const Words users{0,high,1,0x4dfac,16,high,1,0x4dfac};
    std::array<uint8_t,16> bytes{};
    const std::array memory{Snapshot{base,bytes}};
    for (bool vertex : {false,true}) {
        auto m = module_for(users,2,vertex);
        const auto draw = draw_for(users,vertex);
        auto& b = m.bindings.front();
        std::fill_n(b.guest_descriptor.begin()+4,4,0);
        b.buffer_extent[1] = 8;
        const std::vector<bool> active{true,false};
        const auto views = resolve_indexed_stage_resources(m,draw,memory,nullptr,{},{},{},active);
        check(views.buffers.size()==2 && views.buffers[0].bytes.data()==bytes.data() &&
              views.buffers[1].bytes.empty() && !views.buffers[1].address);
        reject(m,draw,memory,"invalid_indexed_scalar_stride");
        reject(m,draw,memory,"invalid_indexed_stage_activity",nullptr,{},{},{},{true});
        reject(m,draw,memory,"invalid_indexed_stage_activity",nullptr,{},{},{},{false,true});
        b.buffer_read_bound[1] = 8;
        reject(m,draw,memory,"invalid_indexed_stage_activity",nullptr,{},{},{},active);
        b.buffer_read_bound[1] = 0;
        b.buffer_written[1] = true;
        reject(m,draw,memory,"indexed_storage_write",nullptr,{},{},{},active);
    }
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
    reject(module,draw,memory,"invalid_indexed_stage_activity",nullptr,{},{true},{true});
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

void vertex_table() {
    // Generated stage with array fetches, an extended V# group and two
    // trailing fetch pointers. Header indices are relative to the user bank.
    constexpr Address table = base + 4096;
    constexpr Word count = 11;
    Words users;
    for (Word i = 0; i < 3; ++i)
        users.insert(users.end(), {0x61000 + i*256, 7u<<20, 0, 0xd0900204, 0, 0x700000, 0, 0});
    users.insert(users.end(), {Word(table), Word(table>>32)});
    auto m = module_for(users, 0, true);
    users.insert(users.end(), {0x1000, 1, 0x2000, 1});
    const auto draw = draw_for(users, true);
    Words eud{0x65000, 7u<<20, 0, 0xd0900204, 0, 0x700000, 0, 0};
    IndexedDescriptorLayout layout{24, 8+count*4, {}, {0}, {}, {}, {0,8,16}, {}};
    for (Word i = 0; i < count; ++i) {
        layout.buffers.push_back(Word(eud.size()));
        eud.insert(eud.end(), {32*i, high, 2, 0x4dfac});
    }
    auto& storage = m.bindings.front();
    storage.count = count;
    storage.guest_descriptor.assign(eud.begin()+8,eud.end());
    storage.guest_descriptor[3] = 0; // Reflected scalar load.
    storage.buffer_extent.assign(count,16);
    storage.buffer_read_bound.resize(count);
    storage.buffer_written.resize(count);
    storage.buffer_atomic.resize(count);
    m.shader_data_dwords += (count+3)/4;
    m.push_constants.resize(m.shader_data_dwords*4);
    auto& images = m.bindings.emplace_back();
    images.binding = 4;
    images.role = CompiledBindingRole::guest_images;
    images.kind = CompiledBindingKind::sampled_image;
    images.image_shape = 2;
    images.count = 4;
    images.image_samplers.assign(4,0);
    images.guest_descriptor.assign(eud.begin(),eud.begin()+8);
    images.guest_descriptor.insert(images.guest_descriptor.end(),users.begin(),users.begin()+24);
    std::array<uint8_t, count*32> bytes{};
    const std::array memory{Snapshot{table,{reinterpret_cast<const uint8_t*>(eud.data()),eud.size()*4}},
                            Snapshot{base,bytes}};
    const auto resolved = resolve_indexed_stage_resources(m,draw,memory,&layout);
    check(resolved.buffers.size() == count && resolved.images.size() == 4 && resolved.samplers.empty());
    for (Word i = 0; i < count; ++i)
        check(resolved.buffers[i].bytes.data() == bytes.data()+32*i && resolved.buffers[i].bytes.size() == 32);
    for (Word i = 0; i < 4; ++i)
        check(resolved.images[i][0] == (i ? users[(i-1)*8] : eud[0]));

    check(resolved.eud.empty());
    auto raw = m;
    auto& flat = raw.bindings.emplace_back();
    flat.kind = CompiledBindingKind::storage_buffer;
    flat.role = CompiledBindingRole::flattened_srt;
    flat.count = 1;
    flat.binding = 61;
    flat.guest_descriptor.assign(eud.begin()+8,eud.end());
    flat.guest_descriptor.insert(flat.guest_descriptor.end(),eud.begin(),eud.begin()+8);
    const auto view = resolve_indexed_stage_resources(raw,draw,memory,&layout).eud;
    check(view.size() == eud.size()*4 && !std::memcmp(view.data(),flat.guest_descriptor.data(),view.size()));
    flat.binding = 126;
    reject(raw,draw,memory,"invalid_indexed_flattened_srt",&layout);
    flat.binding = 61;
    flat.guest_descriptor[4] = flat.guest_descriptor[0];
    reject(raw,draw,memory,"indexed_flattened_srt_mismatch",&layout);
    flat.guest_descriptor = eud;
    std::rotate(flat.guest_descriptor.begin(),flat.guest_descriptor.begin()+4,flat.guest_descriptor.end());
    reject(raw,draw,memory,"indexed_flattened_srt_mismatch",&layout);
    flat.guest_descriptor.pop_back();
    reject(raw,draw,memory,"invalid_indexed_flattened_srt",&layout);

    // Reflection may list array bindings before 2D. Preserve the stage ABI
    // order regardless of reflection order and consume each Sharp only once.
    auto mixed = m;
    mixed.bindings.back().count = 3;
    mixed.bindings.back().image_samplers.pop_back();
    mixed.bindings.back().guest_descriptor.erase(mixed.bindings.back().guest_descriptor.begin(),
                                                  mixed.bindings.back().guest_descriptor.begin()+8);
    auto& image = mixed.bindings.emplace_back();
    image.binding = 3;
    image.role = CompiledBindingRole::guest_images;
    image.kind = CompiledBindingKind::sampled_image;
    image.image_shape = image.count = 1;
    image.image_samplers = {0};
    eud[3] = 0x90900204;
    image.guest_descriptor.assign(eud.begin(),eud.begin()+8);
    const auto ordered = resolve_indexed_stage_resources(mixed,draw,memory,&layout);
    check(ordered.images.size() == 4 && ordered.images[0][0] == eud[0] && ordered.images[1][0] == users[0]);
    reject(m,draw,memory,"indexed_descriptor_mismatch",&layout);
    eud[3] = 0xd0900204;
    reject(m,draw,memory,"invalid_indexed_binding_count");
    reject(m,draw,memory,"invalid_indexed_stage_activity",&layout,{},{true,true,true,true},{});
    auto bad = layout;
    bad.pointer = 23;
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&bad);
    bad = layout;
    bad.rw_buffers.push_back(8);
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&bad);
    bad = layout;
    bad.direct_images.back() = 17; // aliases the EUD pointer
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&bad);
    bad = layout;
    bad.images.clear();
    reject(m,draw,memory,"indexed_descriptor_mismatch",&bad);
    bad = layout;
    bad.pointer = 26; // fetch words are absent from the reflected payload
    reject(m,draw,memory,"invalid_indexed_vertex_layout",&bad);
    auto short_table = memory;
    short_table[0].data = memory[0].data.first(memory[0].data.size()-1);
    reject(m,draw,short_table,"missing_range",&layout);
    auto broken = m;
    broken.bindings.back().binding = 7;
    broken.bindings.back().image_shape = 4;
    reject(broken,draw,memory,"invalid_indexed_image_layout",&layout);
    broken = m;
    broken.bindings.back().binding = 69;
    reject(broken,draw,memory,"invalid_indexed_image_layout",&layout);
    broken = m;
    broken.bindings.front().buffer_atomic.back() = true;
    reject(broken,draw,memory,"indexed_storage_write",&layout);
    broken = m;
    broken.bindings.front().guest_descriptor[4] = 0;
    reject(broken,draw,memory,"indexed_descriptor_mismatch",&layout);
    broken = m;
    broken.bindings.back().image_samplers[0] = 1;
    reject(broken,draw,memory,"missing_indexed_sampling_pair",&layout);
    auto& sampler = broken.bindings.emplace_back();
    sampler.binding = 57;
    sampler.role = CompiledBindingRole::guest_samplers;
    sampler.kind = CompiledBindingKind::sampler;
    sampler.count = 1;
    const std::array<Word,4> constant{0x92,0xfff000,0x05000000,0};
    sampler.guest_descriptor.assign(constant.begin(),constant.end());
    reject(broken,draw,memory,"indexed_descriptor_mismatch",&layout);
    const auto sampled = resolve_indexed_stage_resources(broken,draw,memory,&layout,{&constant,1});
    check(sampled.samplers.size() == 1 && sampled.samplers.front() == constant);
}

void halfword_records() {
    const Words users{Word(base + 512),Word(base >> 32)};
    const auto draw = draw_for(users,true);
    const IndexedDescriptorLayout layout{0,4,{0},{},{}};
    const std::array<uint8_t,8> bytes{0,1,2,3,4,5,6,7};
    for (Word control : {0xb204u, 0xd204u}) {
        auto m = module_for(users,0,true);
        m.push_constants.resize(12);
        m.shader_data_dwords = 3;
        auto& b = m.bindings.front();
        b.count = 1;
        b.guest_descriptor = {0,(2u<<16) | Word(base>>32),3,control};
        b.buffer_extent = {4};
        b.buffer_read_bound = {0};
        b.buffer_atomic = b.buffer_written = {false};
        const std::array memory{Snapshot{base+512,{reinterpret_cast<const uint8_t*>(b.guest_descriptor.data()),16}},
                                Snapshot{base,bytes}};
        auto result = resolve_indexed_stage_resources(m,draw,memory,&layout);
        const auto& v = result.buffers.at(0);
        check(v.records == 3 && v.stride == 2 && v.bytes.size() == 6 && v.bytes.back() == 5);
        auto short_view = memory;
        short_view[1].data = std::span(bytes).first(5);
        reject(m,draw,short_view,"missing_range",&layout);
        b.buffer_read_bound[0] = 4;
        reject(m,draw,memory,"invalid_indexed_storage_extent",&layout);
        b.buffer_read_bound[0] = 0;
        b.guest_descriptor[0] = 2;
        reject(m,draw,memory,"invalid_indexed_storage_extent",&layout);
        b.guest_descriptor[0] = 0;
        b.guest_descriptor[2] = 4;
        b.buffer_extent[0] = 8;
        reject(m,draw,memory,"invalid_indexed_storage_extent",&layout);
        b.buffer_extent[0] = 4;
        reject(m,draw,memory,"invalid_indexed_storage_extent",&layout);
        b.guest_descriptor[2] = 3;
        m.stage = CompiledStage::fragment;
        b.binding = 65;
        reject(m,draw_for(users,false),memory,"invalid_indexed_storage_extent",&layout);
        m.stage = CompiledStage::vertex;
        b.binding = 0;
        b.guest_descriptor[3] ^= 1;
        reject(m,draw,memory,"invalid_indexed_storage_extent",&layout);
    }
}

void fragment_payloads() {
    // A complete 32-word user bank leaves no room for the offset dword.
    Words users(32);
    users[1] = high;
    users[2] = 1;
    users[3] = 0x4dfac;
    const auto draw = draw_for(users,false);
    auto m = module_for(users,1,false);
    m.push_constants.clear();
    auto& data = m.bindings.emplace_back();
    data.kind = CompiledBindingKind::storage_buffer;
    data.role = CompiledBindingRole::shader_data;
    data.count = 1;
    data.binding = 127;
    data.guest_descriptor = users;
    data.guest_descriptor.push_back(0);
    std::array<uint8_t,16> bytes{};
    const std::array memory{Snapshot{base,bytes}};
    check(resolve_indexed_stage_resources(m,draw,memory).buffers.size() == 1);
    data.guest_descriptor.back() = 1;
    reject(m,draw,memory,"unsupported_indexed_memory_offset");
    data.guest_descriptor.back() = 0;
    data.guest_descriptor[31] = 1;
    reject(m,draw,memory,"indexed_push_user_mismatch");

    const Words ptr{Word(base),Word(base>>32)};
    const auto ps = draw_for(ptr,false);
    auto raw = module_for(ptr,0,false);
    auto& flat = raw.bindings.front();
    flat.binding = 126;
    flat.count = 1;
    flat.role = CompiledBindingRole::flattened_srt;
    flat.guest_descriptor.assign(4,0);
    const IndexedDescriptorLayout layout{0,4,{0},{},{}};
    check(resolve_indexed_stage_resources(raw,ps,memory,&layout).eud.size() == bytes.size());
    bytes.back() = 1;
    reject(raw,ps,memory,"indexed_flattened_srt_mismatch",&layout);
    flat.binding = 61;
    reject(raw,ps,memory,"invalid_indexed_flattened_srt",&layout);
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

    // A packed float cube uses the fragment array binding, with six faces
    // and nine levels of DCC backing. Generate matching SH and reflection
    // for each variation so malformed layouts reach the layout validator.
    constexpr Address color = 0x140000000ull, keys = color + 0x400000;
    constexpr std::array<Word,8> cube{
        Word(color >> 8), (3u << 30) | (36u << 20), (255u << 14) | (255u >> 2),
        0xb1b803ac, 5, 0x700080, 0x6b0000, Word(keys >> 16)};
    auto cube_binding = [&](const auto& sharp, Word binding, std::string_view error) {
        auto inputs = users;
        std::copy(sharp.begin(), sharp.end(), inputs.begin()+4);
        auto pixel = module_for(inputs, 1, false);
        pixel.bindings = m.bindings;
        auto& view = pixel.bindings[1];
        view.binding = binding;
        view.image_shape = binding == 69 ? 2 : 1;
        view.guest_descriptor.assign(sharp.begin(), sharp.end());
        const auto step = draw_for(inputs, false);
        if (!error.empty()) {
            reject(pixel, step, memory, error);
            return;
        }
        const auto result = resolve_indexed_stage_resources(pixel, step, memory);
        check(result.images.size() == 1 && result.images.front() == sharp &&
              result.samplers == resolved.samplers);
    };
    cube_binding(cube, 69, {});
    cube_binding(cube, 68, "invalid_indexed_image_layout");
    for (const auto word : {1, 2, 4, 5, 6}) {
        auto invalid = cube;
        invalid[word] ^= word == 1 ? 1u << 20 : 1u;
        cube_binding(invalid, 69, "unsupported_indexed_cube_layout");
    }
    auto wrong_control = cube;
    wrong_control[3] ^= 1;
    cube_binding(wrong_control, 69, "invalid_indexed_image_layout");
    auto alias = cube;
    alias[7] = Word(color >> 16);
    cube_binding(alias, 69, "invalid_dcc_range");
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

void unsigned_fetch() {
    // Direct R32_FLOAT and R8_UINT Z_X views. Reflection order differs
    // from the compact Metal texture order. Both are fetch-only.
    const Words users{0x51000,22u<<20,0,0x91800204,0,0x700000,0,0,
                      0x52000, 5u<<20,0,0x91800204,0,0x700000,0,0,
                      Word(base),Word(base>>32)};
    const auto draw = draw_for(users,false);
    const IndexedPixelLayout layout{16,4,{},{},{},{},{0,8},{}};
    const std::array<uint8_t,16> table{};
    const std::array memory{Snapshot{base,table}};
    auto m = module_for(users,0,false);
    m.bindings.clear();
    for (Word slot : {75u,68u}) {
        auto& b = m.bindings.emplace_back();
        b.binding = slot;
        b.kind = CompiledBindingKind::sampled_image;
        b.role = CompiledBindingRole::guest_images;
        b.count = 1;
        b.image_shape = 1;
        b.image_samplers = {0};
        const auto first = users.begin() + (slot == 75 ? 8 : 0);
        b.guest_descriptor.assign(first,first+8);
    }
    const auto r = resolve_indexed_stage_resources(m,draw,memory,&layout,{},{true,true},{});
    check(r.images.size() == 2 && r.samplers.empty());
    check(std::ranges::equal(r.images[0],m.bindings[1].guest_descriptor));
    check(std::ranges::equal(r.images[1],m.bindings[0].guest_descriptor));
    reject(m,draw,memory,"invalid_indexed_stage_activity",&layout,{},{true},{});
    reject(m,draw,memory,"invalid_indexed_stage_activity",&layout,{},{true,false},{});
    reject(m,draw,memory,"invalid_indexed_image_sampler"); // Float fetch still needs layout.
    auto bad = m;
    bad.bindings.front().binding = 76;
    reject(bad,draw,memory,"invalid_indexed_image_layout",&layout);
    bad = m;
    bad.bindings.front().image_shape = 2;
    reject(bad,draw,memory,"invalid_indexed_image_layout",&layout);
    bad = m;
    bad.bindings.push_back(m.bindings.front());
    reject(bad,draw,memory,"invalid_indexed_image_layout",&layout);
    bad = m;
    bad.bindings.front().image_samplers = {1};
    reject(bad,draw,memory,"missing_indexed_sampling_pair",&layout);
    bad = m;
    bad.bindings.front().guest_descriptor[0] += 256;
    reject(bad,draw,memory,"indexed_descriptor_mismatch",&layout);
    for (size_t i : {0u,1u}) {
        bad = m;
        bad.bindings = {m.bindings[i]};
        bad.bindings.front().binding = m.bindings[1-i].binding;
        reject(bad,draw,memory,"invalid_indexed_image_layout",&layout);
    }
    m.bindings.pop_back();
    check(resolve_indexed_stage_resources(m,draw,{}).images.size() == 1);
    auto malformed = users;
    malformed[11] = 0x90000204;
    bad = module_for(malformed,0,false);
    bad.bindings = m.bindings;
    bad.bindings.front().guest_descriptor[3] = malformed[11];
    reject(bad,draw_for(malformed,false),{},"unsupported_indexed_data_image");
}

void volume_binding() {
    // The descriptor table and shader-data binding have independent order.
    const Words users{0,high,1,0x4dfac,
        0x10000,0xc4700000,0xc000,0xa1b00fac,1,0x700000,0x6b0000,0x102,
        0x20000,0xc4700000,0xc000,0xa1b00fac,1,0x700000,0x6b0000,0x202,
        0x92,0xfff000,0x06500000,0,0x92,0xfff000,0x06500000,0};
    auto module = module_for(users,1,false);
    module.bindings.front().guest_descriptor[3] = 0;
    module.specialization = {{8237,0}};
    module.push_constants.clear();
    auto& data = module.bindings.emplace_back();
    data.kind = CompiledBindingKind::storage_buffer;
    data.role = CompiledBindingRole::shader_data;
    data.binding = 127;
    data.count = 1;
    data.guest_descriptor = users;
    data.guest_descriptor.push_back(0);
    auto& images = module.bindings.emplace_back();
    images.kind = CompiledBindingKind::sampled_image;
    images.role = CompiledBindingRole::guest_images;
    images.binding = 72;
    images.count = 2;
    images.image_shape = 4;
    images.image_samplers = {1,2};
    images.guest_descriptor.assign(users.begin()+12,users.begin()+20);
    images.guest_descriptor.insert(images.guest_descriptor.end(),users.begin()+4,users.begin()+12);
    auto& samplers = module.bindings.emplace_back();
    samplers.kind = CompiledBindingKind::sampler;
    samplers.role = CompiledBindingRole::guest_samplers;
    samplers.binding = 122;
    samplers.count = 2;
    samplers.guest_descriptor.assign(users.begin()+20,users.end());
    const auto draw = draw_for(users,false,Mesh::automatic_strip);
    std::array<uint8_t,16> backing{};
    const std::array memory{Snapshot{base,backing}};
    const auto resolved = resolve_indexed_stage_resources(module,draw,memory);
    check(resolved.images.size() == 2 && resolved.images[0][0] == users[12] &&
          resolved.images[1][0] == users[4] && resolved.samplers.size() == 2 &&
          resolved.buffers.size() == 1 && resolved.buffers[0].bytes.data() == backing.data());
    reject(module,draw_for(users,false),memory,"unsupported_indexed_stage_abi");
    // The indexed mesh fragment can spill a short shader-data block
    // without a MeshLayerBase specialization. Neither an automatic strip
    // nor an ordinary indexed draw proves that ABI.
    const auto indexed = draw_for(users,false,Mesh::indexed_list);
    auto pixel = module;
    pixel.specialization.clear();
    check(!indexed.indices.automatic && pixel.shader_data_dwords <= 32);
    const auto bound = resolve_indexed_stage_resources(pixel,indexed,memory);
    check(bound.images == resolved.images && bound.samplers == resolved.samplers &&
          bound.buffers.size()==1 && bound.buffers.front().bytes.data()==backing.data());
    reject(pixel,draw,memory,"invalid_indexed_shader_data");
    reject(pixel,draw_for(users,false),memory,"invalid_indexed_shader_data");
    auto forged = indexed;
    ++forged.indices.first;
    reject(pixel,forged,memory,"invalid_mesh_draw");
    pixel.specialization = {{8237,1}};
    reject(pixel,indexed,memory,"unsupported_indexed_stage_abi");
    pixel.specialization = {{8238,0}};
    reject(pixel,indexed,memory,"unsupported_indexed_stage_abi");

    auto invalid = [&](auto change, std::string_view why) {
        auto bad = module;
        change(bad);
        reject(bad,draw,memory,why);
    };
    invalid([](auto& m){ m.specialization[0].value = 1; }, "unsupported_indexed_stage_abi");
    invalid([](auto& m){ m.specialization[0].id++; }, "unsupported_indexed_stage_abi");
    invalid([](auto& m){ m.bindings[1].guest_descriptor[0]++; }, "indexed_push_user_mismatch");
    invalid([](auto& m){ m.bindings[1].guest_descriptor.back()++; }, "unsupported_indexed_memory_offset");
    invalid([](auto& m){ m.push_constants.resize(4); }, "invalid_indexed_shader_data");
    invalid([](auto& m){ m.bindings[2].image_shape = 2; }, "invalid_indexed_image_layout");
    invalid([](auto& m){ m.bindings[2].image_samplers[0] = 4; }, "invalid_indexed_image_sampler");
    invalid([](auto& m){ m.bindings[2].guest_descriptor[7]++; }, "indexed_descriptor_mismatch");

    // A push-backed fragment can mix a 2D sample and a volume. Sort by
    // binding number even when reflection lists the volume first.
    auto mixed = users;
    mixed[7] = 0x90900fac;
    auto plain = module_for(mixed,1,false);
    plain.bindings.push_back(module.bindings[2]);
    plain.bindings.back().count = 1;
    plain.bindings.back().guest_descriptor.resize(8);
    plain.bindings.back().image_samplers = {2};
    auto two_d = plain.bindings.back();
    two_d.binding = 68;
    two_d.image_shape = 1;
    two_d.guest_descriptor.assign(mixed.begin()+4,mixed.begin()+12);
    two_d.image_samplers = {1};
    plain.bindings.push_back(two_d);
    plain.bindings.push_back(module.bindings[3]);
    const auto ordered = resolve_indexed_stage_resources(plain,draw_for(mixed,false),memory);
    check(ordered.images.size() == 2 && ordered.images[0][0] == mixed[4] && ordered.images[1][0] == mixed[12]);
    auto inactive_volume = plain;
    std::fill_n(inactive_volume.bindings[1].guest_descriptor.begin(),8,0);
    reject(inactive_volume,draw_for(mixed,false),memory,"invalid_indexed_stage_activity",
           nullptr,{},{true,false},{true,true});
    plain.bindings[2].binding = 72;
    plain.bindings[2].image_shape = 4;
    plain.bindings.erase(plain.bindings.begin()+1);
    reject(plain,draw_for(mixed,false),memory,"invalid_indexed_image_layout");
}

void volume_bytes() {
    const auto slice = color_tiles(0x1000000,4,65,TiledPixelFormat::rgba16_float);
    check(indexed_volume_offset(slice,0,64,0) == 65536+2048 &&
          indexed_volume_offset(slice,0,64,1) == slice.size+65536 &&
          indexed_volume_offset(slice,0,0,14) == 14*slice.size+0x700);
    // 4 x 4 x 2 active texels in two separately tiled, padded slices.
    std::array<Word,8> d{0x10000,0xc4700000,0xc000,0xa1b00fac,1,0x700000,0x6b0000,0x102};
    std::vector<uint8_t> color(2*65536), keys(512,0xff);
    const std::array memory{Snapshot{0x1000000,color},Snapshot{0x1020000,keys}};
    color[8] = 19;
    color[65536+2048] = 27;
    color[65536+2048+8] = 41;
    const auto volume = indexed_sampled_volume(d,memory);
    check(volume.format == IndexedSampledVolume::Format::rgba16_float && volume.row_bytes() == 32 &&
          volume.width == 4 && volume.height == 4 && volume.depth == 2 &&
          volume.linear.size() == 256 && volume.linear[8] == 19 &&
          volume.linear[128] == 27 && volume.linear[136] == 41);
    std::ranges::fill(keys,0x10);
    check(indexed_sampled_volume(d,memory).linear[136] == 27);
    std::ranges::fill(keys,0x40);
    const auto clear = indexed_sampled_volume(d,memory);
    check(clear.linear[1] == 0 && clear.linear[7] == 0x3c && clear.linear[255] == 0x3c);
    auto invalid = [&](auto views, std::string_view reason) {
        try { (void)indexed_sampled_volume(d,views); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid sampled volume");
    };
    keys.back() = 0xff;
    invalid(memory,"mixed_dcc_keys");
    std::ranges::fill(keys,0x20);
    invalid(memory,"unsupported_dcc_key");
    invalid(std::span(memory).first(1),"missing_range");
    auto truncated = memory;
    truncated[0].data = truncated[0].data.first(65536);
    invalid(truncated,"missing_range");
    d[3] = 0x91b00fac;
    invalid(memory,"unsupported_rgba16_volume");
}

void sampled_unit_volume() {
    constexpr Address address = 0x133456700000ull;
    const std::array<Word,8> image{Word(address>>8),(56u<<20)|Word(address>>40),
                                   0,0xa0500f2e,0,0x700000,0,0};
    std::array<uint8_t,4096> tile{7,19,201,127};
    tile.back() = 0xee;
    const std::array memory{Snapshot{address,tile}};
    const auto sample = indexed_sampled_volume(image,memory);
    check(sample.width == 1 && sample.height == 1 && sample.depth == 1 && sample.row_bytes() == 4 &&
          sample.format == IndexedSampledVolume::Format::rgba8_unorm &&
          sample.linear == std::vector<uint8_t>{201,19,7,127});
    auto reject = [&](auto d, auto snapshots, std::string_view why) {
        try { (void)indexed_sampled_volume(d,snapshots); }
        catch (const Error& e) { check(e.reason == why); return; }
        throw std::runtime_error("accepted unverified unit volume");
    };
    reject(image,std::array{Snapshot{address,std::span(tile).first(4095)}},"missing_range");
    reject(image,std::array{memory[0],Snapshot{address+2048,std::span(tile).last(1)}},"overlapping_snapshot");
    for (size_t i : {1,2,4,5,6,7}) {
        auto bad = image;
        bad[i] ^= i == 1 ? 1u<<20 : 1u;
        reject(bad,memory,"unsupported_unit_bgra_volume");
    }
    auto shifted = image;
    ++shifted[0];
    reject(shifted,memory,"invalid_unit_bgra_volume_base");
}

void sampled_linear_bgra_volume() {
    constexpr Address address = 0x133456700100ull;
    const std::array<Word,8> d{Word(address>>8),(3u<<30)|(56u<<20)|Word(address>>40),
                               (15u<<14)|3,0xa0000f2e,15,0x700000,0,0};
    std::vector<uint8_t> bytes(65536,0xcc), expected;
    for (uint8_t z=0; z<16; ++z)
        for (uint8_t y=0; y<16; ++y)
            for (uint8_t x=0; x<16; ++x) {
                const std::array<uint8_t,4> texel{x,y,z,241};
                std::ranges::copy(texel,bytes.begin()+4096*z+256*y+4*x);
                expected.insert(expected.end(),{z,y,x,241});
            }
    const std::array memory{Snapshot{address,bytes}};
    const auto sample = indexed_sampled_volume(d,memory);
    check(sample.width == 16 && sample.height == 16 && sample.depth == 16 &&
          sample.format == IndexedSampledVolume::Format::rgba8_unorm &&
          sample.row_bytes() == 64 && sample.linear == expected);
    auto reject = [&](auto image, auto snapshots, std::string_view why) {
        try { (void)indexed_sampled_volume(image,snapshots); }
        catch (const Error& e) { check(e.reason == why); return; }
        throw std::runtime_error("accepted invalid linear volume");
    };
    reject(d,std::array{Snapshot{address,std::span(bytes).first(65535)}},"missing_range");
    reject(d,std::array{memory[0],Snapshot{address+4096,std::span(bytes).first(4)}},"overlapping_snapshot");
    for (auto [index,bit] : std::array<std::pair<int,Word>,7>{{
             {1,1u<<20},{2,1u<<12},{4,1u<<13},{5,1},{6,1},{7,1},{4,1u<<11}}}) {
        auto bad = d;
        bad[index] ^= bit;
        reject(bad,memory,"unsupported_linear_bgra_volume");
    }
    auto big = d;
    big[2] = (2047u<<14)|511;
    reject(big,memory,"unsupported_linear_bgra_volume");
    auto wide = d;
    wide[1] &= 0x3fffffffu;
    wide[2] = (1u<<14)|16; // 65 x 2 x 3, two 256-byte pitch units.
    wide[4] = 2;
    const auto view = indexed_bgra_volume(wide);
    check(view.width == 65 && view.pitch == 512 && view.storage.bytes == 3072);
}

void sampled_r16_volume() {
    // Eight padded 32^3 blocks. Write independent coordinates from the
    // two-byte thick equation, including one active texel in the last block.
    constexpr size_t block = 65536;
    std::array<Word,8> d{Word(base>>8),13u<<20,(32u<<14)|8,0xa0900204,32,0x700000,0,0};
    std::vector<uint8_t> bytes(8*block,0xdd);
    auto put = [&](size_t at, uint16_t bits) { std::memcpy(bytes.data()+at,&bits,2); };
    put(0,0x8000);
    put(2,0x3c00);
    put(4,0x7e12);
    put(8,0x0001);
    put(block,0x4000);
    put(2*block,0xbc00);
    put(4*block,0x7c00);
    put(7*block,0x1234);
    const std::array memory{Snapshot{base,bytes}};
    const auto volume = indexed_sampled_volume(d,memory);
    check(volume.format == IndexedSampledVolume::Format::r16_float &&
          volume.width == 33 && volume.height == 33 && volume.depth == 33 &&
          volume.row_bytes() == 66 && volume.linear.size() == 33*33*33*2);
    auto at = [&](size_t x, size_t y, size_t z) {
        uint16_t bits{};
        std::memcpy(&bits,volume.linear.data()+2*((z*33+y)*33+x),2);
        return bits;
    };
    check(at(0,0,0)==0x8000 && at(1,0,0)==0x3c00 && at(0,0,1)==0x7e12 &&
          at(0,1,0)==1 && at(32,0,0)==0x4000 && at(0,32,0)==0xbc00 &&
          at(0,0,32)==0x7c00 && at(32,32,32)==0x1234);
    auto invalid = [&](auto views, std::string_view reason) {
        try { (void)indexed_sampled_volume(d,views); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("invalid R16 sampled volume accepted");
    };
    auto short_view = memory;
    short_view[0].data = short_view[0].data.first(bytes.size()-1);
    invalid(short_view,"missing_range");
    invalid(std::array{memory[0],Snapshot{base+2,std::span(bytes).first(2)}},"overlapping_snapshot");
    d[1] = 11u<<20;
    invalid(memory,"unsupported_scoped_volume_layout");
    d[1] = 13u<<20;
    d[4] = 2048;
    invalid(memory,"unsupported_r16_volume");
    d[4] = 2047;
    d[2] = (1023u<<14)|255;
    invalid(memory,"unsupported_r16_volume");
}

void sampled_thin_r16_volume() {
    // SW_64KB_R_X 257x129x3. Each thin slice has four padded blocks.
    // Independent byte positions from TextureSwizzleEquations.hpp (27,2).
    constexpr size_t block = 65536;
    std::array<Word,8> d{Word(base>>8),13u<<20,(128u<<14)|64,0xa1b00204,2,0x700000,0,0};
    std::vector<uint8_t> bytes(12*block,0xdd);
    auto put = [&](size_t at, uint16_t bits) { std::memcpy(bytes.data()+at,&bits,2); };
    put(0,0x8000);
    put(2,0x3c00);
    put(16,0x0001);
    put(384,0x7e12);
    put(block,0xbc00);
    put(2*block,0x7c00);
    put(4*block+2048,0x4000);
    put(11*block+1024,0x1234);
    const std::array memory{Snapshot{base,bytes}};
    const auto volume = indexed_sampled_volume(d,memory);
    check(volume.format == IndexedSampledVolume::Format::r16_float &&
          volume.width == 257 && volume.height == 129 && volume.depth == 3 &&
          volume.row_bytes() == 514 && volume.linear.size() == 257*129*3*2);
    auto at = [&](size_t x, size_t y, size_t z) {
        uint16_t bits{};
        std::memcpy(&bits,volume.linear.data()+2*((z*129+y)*257+x),2);
        return bits;
    };
    check(at(0,0,0)==0x8000 && at(1,0,0)==0x3c00 && at(0,1,0)==1 &&
          at(8,0,0)==0x7e12 && at(256,0,0)==0xbc00 && at(0,128,0)==0x7c00 &&
          at(0,0,1)==0x4000 && at(256,128,2)==0x1234);
    auto invalid = [&](auto views, std::string_view reason) {
        try { (void)indexed_sampled_volume(d,views); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("invalid thin R16 sampled volume accepted");
    };
    auto truncated = memory;
    truncated[0].data = truncated[0].data.first(bytes.size()-1);
    invalid(truncated,"missing_range");
    invalid(std::array{memory[0],Snapshot{base+2,std::span(bytes).first(2)}},"overlapping_snapshot");
    d[1] = 11u<<20;
    invalid(memory,"unsupported_indexed_r16_volume");
    d[1] = 13u<<20;
    d[6] = 1;
    invalid(memory,"unsupported_indexed_r16_volume");
    d[6] = 0;
    d[4] = 2047;
    invalid(memory,"unsupported_r16_volume");
}

void extended_arrays() {
    constexpr Address table = base+4096;
    const Words users{0x52000,56u<<20,0,0x90100fac,0,0x700000,0,0,
                      0x92,0xfff000,0x5000000,0,Word(table),Word(table>>32)};
    const auto draw = draw_for(users,false);
    for (Word count : {2u,18u,32u}) {
        const Word words = count == 18 ? 176 : count*8;
        IndexedPixelLayout layout{12,words,{},{},{},{},{0},{8}};
        Words eud(words);
        auto module = module_for(users,0,false);
        module.bindings.clear();
        auto& arrays = module.bindings.emplace_back();
        arrays.binding = 69;
        arrays.kind = CompiledBindingKind::sampled_image;
        arrays.role = CompiledBindingRole::guest_images;
        arrays.count = count;
        arrays.image_shape = 2;
        arrays.image_samplers.assign(count,1);
        for (Word i=0; i<count; ++i) {
            const Word offset = i*8;
            layout.images.push_back(offset);
            const std::array<Word,8> image{0x53000+i*256,7u<<20,0,0xd0900204,0,0x700000,0,0};
            std::copy(image.begin(),image.end(),eud.begin()+offset);
            arrays.guest_descriptor.insert(arrays.guest_descriptor.end(),image.begin(),image.end());
        }
        auto& images = module.bindings.emplace_back();
        images.binding = 68;
        images.kind = CompiledBindingKind::sampled_image;
        images.role = CompiledBindingRole::guest_images;
        images.count = 1;
        images.image_shape = 1;
        images.image_samplers = {0};
        images.guest_descriptor.assign(users.begin(),users.begin()+8);
        auto& sampler = module.bindings.emplace_back();
        sampler.binding = 122;
        sampler.kind = CompiledBindingKind::sampler;
        sampler.role = CompiledBindingRole::guest_samplers;
        sampler.count = 1;
        sampler.guest_descriptor.assign(users.begin()+8,users.begin()+12);
        const std::array memory{Snapshot{table,{reinterpret_cast<const uint8_t*>(eud.data()),words*4}}};
        const auto resolved = resolve_indexed_stage_resources(module,draw,memory,&layout);
        check(resolved.images.size()==count+1 && resolved.images[0][0]==users[0]);
        for (Word i=0; i<count; ++i) check(resolved.images[i+1][0]==eud[i*8]);

        auto bad = layout;
        bad.images.pop_back();
        reject(module,draw,memory,"indexed_descriptor_mismatch",&bad);
        bad.images.push_back(1);
        reject(module,draw,memory,"invalid_indexed_pixel_layout",&bad);
        auto broken = module;
        auto& array = broken.bindings.front();
        array.image_samplers.back() = 0;
        check(resolve_indexed_stage_resources(broken,draw,memory,&layout).images == resolved.images);
        array.image_samplers.back() = 2;
        reject(broken,draw,memory,"invalid_indexed_image_sampler",&layout);
        array.image_samplers.back() = 1;
        array.guest_descriptor[(count-1)*8] = eud[0];
        reject(broken,draw,memory,"indexed_descriptor_mismatch",&layout);
        array.count = 33;
        reject(broken,draw,memory,"invalid_indexed_binding_count",&layout);
        if (count == 2) reject(module,draw,memory,"invalid_indexed_image_layout");
    }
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

    // The first 2D image and sampler are inactive. Their slots still precede
    // the live descriptors, including the array reflected before binding 68.
    auto sparse = module;
    sparse.bindings[1].image_samplers = {8};
    sparse.bindings[2].image_samplers = {1,2,4};
    std::fill_n(sparse.bindings[2].guest_descriptor.begin(),8,0);
    auto& sparse_samplers = sparse.bindings[3];
    ++sparse_samplers.count;
    sparse_samplers.guest_descriptor.insert(sparse_samplers.guest_descriptor.begin(),4,0);
    const std::vector<bool> active{false,true,true,true};
    const auto live = resolve_indexed_stage_resources(sparse,draw,memory,&layout,derived,active,active);
    check(live.images.size()==4 && live.images.front()==std::array<Word,8>{} &&
          std::equal(live.images.begin()+1,live.images.end(),resolved.images.begin()+1));
    check(live.samplers.size()==4 && live.samplers.front()==std::array<Word,4>{} &&
          std::equal(live.samplers.begin()+1,live.samplers.end(),resolved.samplers.begin()));
    check(live.buffers.size()==2 && live.buffers.front().address==base+32);
    reject(sparse,draw,memory,"indexed_descriptor_mismatch",&layout,derived);
    reject(sparse,draw,memory,"invalid_indexed_stage_activity",&layout,derived,active,{});
    reject(sparse,draw,memory,"invalid_indexed_stage_activity",&layout,derived,{},active);
    reject(sparse,draw,memory,"invalid_indexed_stage_activity",&layout,derived,{false,true},active);
    reject(sparse,draw,memory,"invalid_indexed_stage_activity",&layout,derived,active,{false,true});
    auto bad = sparse;
    bad.bindings[2].guest_descriptor[7] = 1;
    reject(bad,draw,memory,"invalid_indexed_stage_activity",&layout,derived,active,active);
    bad = sparse;
    bad.bindings[3].guest_descriptor[3] = 1;
    reject(bad,draw,memory,"invalid_indexed_stage_activity",&layout,derived,active,active);
    bad = sparse;
    bad.bindings[2].image_samplers[1] |= 1;
    reject(bad,draw,memory,"invalid_indexed_image_sampler",&layout,derived,active,active);
    bad = sparse;
    std::fill_n(bad.bindings[1].guest_descriptor.begin(),8,0);
    const auto unused = resolve_indexed_stage_resources(bad,draw,memory,&layout,derived,
                                                          {false,true,true,false},active);
    check(unused.images.back()==std::array<Word,8>{});
    reject(bad,draw,memory,"indexed_descriptor_mismatch",&layout,derived,active,active);
    bad.bindings[1].guest_descriptor[7] = 1;
    reject(bad,draw,memory,"invalid_indexed_stage_activity",&layout,derived,{false,true,true,false},active);
    bad = sparse;
    bad.bindings[0].guest_descriptor[0] ^= 4;
    reject(bad,draw,memory,"indexed_descriptor_mismatch",&layout,derived,active,active);
    reject(sparse,draw,memory,"indexed_descriptor_mismatch",&layout,{},active,active);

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

    // Extended sampler banks can use all Metal slots. The plain direct
    // path still has only the stage's user words.
    std::array<std::array<Word,4>,16> extended{};
    for (size_t i = 0; i < extended.size(); ++i) {
        extended[i] = derived.front();
        extended[i][0] += i;
    }
    for (Word count : {9u,16u}) {
        auto many = module;
        auto& bank = many.bindings.back();
        bank.count = count;
        bank.guest_descriptor.clear();
        for (const auto& sampler : std::span(extended).first(count))
            bank.guest_descriptor.insert(bank.guest_descriptor.end(),sampler.begin(),sampler.end());
        many.bindings[2].image_samplers[1] = (1u << count)-1;
        auto proof = std::span(extended).first(count);
        check(std::ranges::equal(resolve_indexed_stage_resources(many,draw,memory,&layout,proof).samplers,proof));
        reject(many,draw,memory,"indexed_descriptor_mismatch",&layout,proof.first(count-1));
        bank.count = 17;
        reject(many,draw,memory,"invalid_indexed_binding_count",&layout,proof);
    }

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
    invalid([](auto& m, auto&){ m.bindings[1].image_samplers[0] = 8; }, "invalid_indexed_image_sampler");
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
    procedural_vertex(false);
    procedural_vertex(true);
    direct_vertex_fetch();
    direct_pixel_fetch();
    wide_mesh_fragment();
    inactive_buffer();
    vertex_table();
    fragment_payloads();
    halfword_records();
    sampling();
    unsigned_fetch();
    volume_binding();
    volume_bytes();
    sampled_unit_volume();
    sampled_linear_bgra_volume();
    sampled_r16_volume();
    sampled_thin_r16_volume();
    extended_sampling();
    extended_arrays();
}
