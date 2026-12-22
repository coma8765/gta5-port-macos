#include "gpu/indexed_stage_resources.hpp"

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
            std::string_view reason) {
    try {
        (void)resolve_indexed_stage_resources(module, draw, memory);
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
}

int main() {
    storage();
    sampling();
}
