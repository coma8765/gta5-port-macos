#include "services/hull_fusion.hpp"
#include <string_view>

namespace {
using ps5::services::fused_hull_registers;
using Image = std::vector<uint8_t>;
constexpr uint64_t front_address = 0x100040000, back_address = 0x200080000;
constexpr size_t sh = 100; // Dword-aligned relocated SH section.

void put(Image& image, size_t offset, auto value) {
    std::memcpy(image.data() + offset, &value, sizeof(value));
}

Image image(uint64_t base, uint64_t code, uint8_t type, std::initializer_list<uint32_t> words) {
    Image result(sh + words.size() * 4);
    put(result, 0, 0x34333231u);
    put(result, 4, 0x18u);
    put(result, 16, code);
    put(result, 32, base + sh);
    put(result, 64, uint32_t(result.size()));
    put(result, 68, 512u);
    result[90] = type;
    result[92] = uint8_t(words.size() / 2);
    std::memcpy(result.data() + sh, words.begin(), words.size() * 4);
    return result;
}

const auto front = image(front_address, 0x123456789a00, 5, {
    0x100, 0xabc, 0x10a, 0x2000001f, 0x100, 0xdef, 0x10b, 0x9800002a,
    0x100, 0x123, 0x10a, 0x3000003f});
const auto back = image(back_address, 0x400000, 7, {
    0x10b, 0x14abcdd5, 0x100, 0, 0x148, 0, 0x149, 0xcafe1201,
    0x108, 0x4000, 0x109, 0, 0x10a, 0xd3456707, 0x100, 1,
    0x10b, 0xffffffff, 0x100, 2, 0x148, 3, 0x149, 4});

void merge(uint32_t fr1, uint32_t fr2, uint32_t br1, uint32_t br2,
           uint32_t expected1, uint32_t expected2) {
    auto f = front, b = back;
    put(f, sh + 12, fr1);
    put(f, sh + 28, fr2);
    put(b, sh + 52, br1);
    put(b, sh + 4, br2);
    const auto f0 = f, b0 = b;
    Image expected(b.begin() + sh, b.end());
    put(expected, 4, expected2);
    put(expected, 12, 0xabcu);
    put(expected, 20, 0x3456789au);
    put(expected, 28, 0xcafe1212u);
    put(expected, 52, expected1);
    put(expected, 60, 0xdefu);
    if (fused_hull_registers(f, front_address, b, back_address) != expected || f != f0 || b != b0)
        throw std::runtime_error("incorrect hull scratch or mutated inputs");
}

void reject(auto change, std::string_view reason) {
    auto f = front, b = back;
    change(f, b);
    try { (void)fused_hull_registers(f, front_address, b, back_address); }
    catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("invalid hull accepted");
}
}

int main() {
    // Front and back totals 200 and 40, two shared groups. Preserve
    // unrelated bits, the third checksum, and duplicate LS/RSRC values.
    merge(0x2000001f, 0x9800002a, 0xd3456707, 0x14abcdd5, 0xe345671f, 0x2cabcdeb);
    // A 60-register gap uses the producer's +7 adjustment.
    merge(0x1f, 0x70000000, 0x3000001e, 0x0800003f, 0x3000001f, 0x10000001);
    // The larger back VGPR count already covers both totals.
    merge(1, 0x88000010, 0x1000003f, 0, 0x1000003f, 0x08000010);
    reject([](auto& f, auto&) { f.resize(95); }, "invalid_hull_header");
    reject([](auto&, auto& b) { b.pop_back(); }, "invalid_hull_header");
    reject([](auto& f, auto&) { put(f, 16, 0x1000000000000ull); }, "invalid_hull_code");
    reject([](auto& f, auto&) { put(f, 16, 0x123456789a01ull); }, "invalid_hull_code");
    reject([](auto& f, auto&) { put(f, 32, front_address + 92); }, "invalid_hull_register_range");
    reject([](auto&, auto& b) { put(b, 32, back_address + 97); }, "invalid_hull_register_range");
    reject([](auto&, auto& b) { put(b, 32, UINT64_MAX - 3); }, "invalid_hull_register_range");
    reject([](auto&, auto& b) { ++b[92]; }, "invalid_hull_register_range");
    reject([](auto& f, auto&) { f[92] = 2; }, "missing_hull_register");
    reject([](auto&, auto& b) { b[92] = 7; }, "missing_hull_register");
    reject([](auto& f, auto&) { put(f, sh + 24, 0u); }, "missing_hull_register");
    reject([](auto&, auto& b) { put(b, sh + 48, 0u); }, "missing_hull_register");
    reject([](auto&, auto& b) { b[92] = 8; put(b, sh + 16, 0u); }, "missing_hull_register");
    reject([](auto&, auto& b) { b[92] = 8; put(b, sh + 24, 0u); }, "missing_hull_register");
}
