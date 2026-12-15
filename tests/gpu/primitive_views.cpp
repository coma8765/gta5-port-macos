#include "gpu/primitive_views.hpp"

#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address viewport = 0x123400010000, dimensions = viewport + 0x100;
constexpr Address table = 0x4567fffffff0, selectors = table + 0x100;
constexpr Address data = 0x789afffffff0;
constexpr std::array<Word, 12> sh{
    Word(viewport), 0x00101234, 1, 0x4dfac,
    Word(dimensions), 0x00101234, 1, 0x4dfac,
    Word(table), Word(table >> 32), Word(selectors), Word(selectors >> 32)
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("primitive input mismatch");
}

void reject(auto run, std::string_view reason, Address address) {
    try {
        run();
    } catch (const Error& e) {
        check(e.reason == reason && e.address == address);
        return;
    }
    throw std::runtime_error("invalid primitive input accepted");
}

Snapshot snapshot(Address address, const auto& words) {
    return {address, {reinterpret_cast<const uint8_t*>(words.data()), sizeof(words)}};
}

CommandEvent draw(Word count, Word base, const std::array<Word, 12>& regs = sh) {
    std::array<Word, 2> uc{0x24a, base};
    Snapshot state[]{snapshot(0x1000, uc)};
    std::vector<Word> commands{0xc0036400, 0x1000, 0, 0x80000000, 1, 0xc00c7600, 0x8c};
    commands.insert(commands.end(), regs.begin(), regs.end());
    commands.insert(commands.end(), {0xc0012d00, count, 2});
    auto events = CommandReducer{}.reduce_ordered({commands, state}, 0x8000);
    return std::get<CommandEvent>(events.at(0));
}

void records() {
    std::array<Word, 8> descriptors{Word(data), 0x20789a, 6, 0x4dfac, 0, 0x20789b, 6, 0x38fac};
    std::array<Word, 2> pair{0, 1};
    std::array<uint8_t, 36 * 32> buffer{};
    buffer[24 * 32] = 0x71;
    Snapshot resources[]{snapshot(table, descriptors), snapshot(data, buffer), snapshot(selectors, pair)};
    const PrimitiveViews first(draw(6, 0), resources);
    check(first.selectors() == pair);
    auto six = first.checked_vertices();
    check(six.address == data && six.bytes.size() == 192 && six.records == 6 && six.stride == 32);
    reject([&]{ first.viewport(); }, "missing_range", viewport);
    reject([&]{ first.dimensions(); }, "missing_range", dimensions);
    descriptors[2] = descriptors[6] = 76800;
    const PrimitiveViews stream(draw(24, 0), resources);
    const PrimitiveViews tail(draw(12, 24), resources);
    check(stream.checked_vertices().bytes.size() == 768);
    resources[1] = {data + 768, std::span(buffer).last(384)};
    const auto next = tail.checked_vertices();
    check(next.address == data + 768 && next.records == 12 && next.bytes.front() == 0x71);
    reject([&]{ stream.vertices(); }, "missing_range", data);
    resources[1].data = resources[1].data.first(383);
    reject([&]{ tail.vertices(); }, "missing_range", data + 768);
    resources[1] = snapshot(data, buffer);
    resources[0].data = resources[0].data.first(31);
    reject([&]{ tail.vertices(); }, "missing_range", table);
    resources[0] = snapshot(table, descriptors);
    resources[2].data = resources[2].data.first(7);
    check(tail.vertices().bytes.size() == 384);
    reject([&]{ tail.checked_vertices(); }, "missing_range", selectors);
    resources[2] = snapshot(selectors, pair);
    for (unsigned i : {0, 1}) {
        for (Word bit = 1; bit; bit <<= 1) {
            pair[i] ^= bit; // index, override, offset and reserved bits
            reject([&]{ tail.checked_vertices(); }, "unsupported_primitive_selectors", selectors);
            pair[i] ^= bit;
        }
    }
    descriptors[3] ^= 1;
    reject([&]{ tail.vertices(); }, "unsupported_vertex_control", data + 768);
}

void constants() {
    // Capture only the two active DWORDs from each one-record float4 V#.
    std::array<float, 2> size{1920.5f, 1080};
    std::array<int32_t, 2> texture{256, 512};
    Snapshot resources[]{snapshot(viewport, size), snapshot(dimensions, texture)};
    const PrimitiveViews inputs(draw(6, 0), resources);
    check(inputs.viewport() == size && inputs.dimensions() == texture);
    reject([&]{ inputs.vertices(); }, "missing_range", table);
    reject([&]{ inputs.selectors(); }, "missing_range", selectors);
    for (Word bits : {0u, 0x80000000u, 1u, 0xbf800000u, 0x7f7fffffu, 0x7f800000u, 0x7fc00001u}) {
        size[1] = std::bit_cast<float>(bits);
        reject([&]{ inputs.viewport(); }, "invalid_primitive_viewport", viewport);
    }
    for (int32_t invalid : {0, -1, INT32_MIN}) {
        texture[0] = invalid;
        reject([&]{ inputs.dimensions(); }, "invalid_primitive_dimensions", dimensions);
    }
    for (auto& r : resources) r.data = r.data.first(7);
    reject([&]{ inputs.viewport(); }, "missing_range", viewport);
    reject([&]{ inputs.dimensions(); }, "missing_range", dimensions);
    auto wrong = sh;
    wrong[2] = 2;
    wrong[7] = 0x38fac;
    const PrimitiveViews bad(draw(6, 0, wrong), resources);
    reject([&]{ bad.viewport(); }, "buffer_bounds", viewport);
    reject([&]{ bad.dimensions(); }, "unsupported_buffer_control", dimensions);
}

void pointers() {
    auto regs = sh;
    regs[9] |= 0x10000;
    regs[10] |= 1;
    const PrimitiveViews invalid(draw(6, 0, regs), {});
    reject([&]{ invalid.vertices(); }, "invalid_primitive_pointer", table | (1ull << 48));
    reject([&]{ invalid.selectors(); }, "invalid_primitive_pointer", selectors + 1);
    regs[8] = 0xfffffff0;
    regs[9] = 0xffff;
    regs[10] = regs[11] = 0;
    const PrimitiveViews outside(draw(6, 0, regs), {});
    reject([&]{ outside.vertices(); }, "buffer_overflow", (1ull << 48) - 16);
    reject([&]{ outside.selectors(); }, "invalid_primitive_pointer", 0);
    CommandEvent cmd{CommandKind::draw, 0, 6, {}};
    const PrimitiveViews empty(cmd, {});
    reject([&]{ empty.vertices(); }, "missing_register", 0x2c94);
    reject([&]{ empty.selectors(); }, "missing_register", 0x2c96);
    reject([&]{ empty.viewport(); }, "missing_register", 0x2c8c);
    reject([&]{ empty.dimensions(); }, "missing_register", 0x2c90);
    cmd.count = 12;
    reject([&]{ PrimitiveViews(cmd, {}); }, "unsupported_draw", 0);
    cmd = draw(24, 0);
    cmd.kind = CommandKind::dispatch;
    reject([&]{ PrimitiveViews(cmd, {}); }, "unsupported_draw", 0);
}
}

int main() {
    records();
    constants();
    pointers();
}
