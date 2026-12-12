#include "loader/module.hpp"

#include <cstring>
#include <stdexcept>

using namespace ps5::loader;
using Bytes = std::vector<uint8_t>;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("loader expectation failed");
}

template<class T> static void put(Bytes& b, size_t at, T value) {
    std::memcpy(b.data() + at, &value, sizeof value);
}

static void reject(const Bytes& bytes, std::string_view reason) {
    try {
        inspect(bytes);
    } catch (const std::runtime_error& error) {
        if (error.what() == reason) return;
        throw;
    }
    throw std::runtime_error("accepted malformed module");
}

int main() {
    Stack stack;
    check(stack.pointer % 16 == 0 && stack.words.front() == 0);

    Bytes elf(121);
    put(elf, 0, 0x464c457fu);
    elf[4] = 2; elf[5] = elf[6] = 1;
    elf[16] = 2; elf[18] = 62; elf[24] = 16; elf[32] = 64;
    elf[52] = 64; elf[54] = 56; elf[56] = 1;
    elf[64] = 1; elf[68] = 5; elf[72] = 120; elf[80] = 16;
    elf[96] = 1; elf[104] = 8;
    elf[120] = 0xcc;
    auto plan = inspect(elf);
    check(plan.segments.size() == 1 && plan.segments.front().offset == 120);
    check(plan.entry == 16 && plan.segments.front().memsz == 8);

    // PT_DYNAMIC and the initializer array share a file-backed RX page.
    Bytes dynamic = elf;
    dynamic.resize(272);
    dynamic[56] = 2;
    dynamic[72] = 176;
    dynamic[96] = dynamic[104] = 96;
    dynamic[120] = 2;
    dynamic[128] = 184;
    dynamic[136] = 24;
    dynamic[152] = dynamic[160] = 64;
    dynamic[184] = 12; dynamic[192] = 16;
    dynamic[200] = 25; dynamic[208] = 88;
    dynamic[216] = 27; dynamic[224] = 8;
    auto initialized = inspect(dynamic);
    check(initialized.init == 16 && initialized.init_array == 88 && initialized.init_array_size == 8);
    dynamic[224] = 7;
    reject(dynamic, "invalid_initializer_array");
    dynamic[224] = 32;
    reject(dynamic, "invalid_initializer_array");
    dynamic[224] = 0;
    check(!inspect(dynamic).init_array);
    dynamic[216] = 12;
    reject(dynamic, "duplicate_initializer_tag");
    dynamic[216] = 0;
    reject(dynamic, "missing_initializer_tag");
    dynamic[192] = 112;
    reject(dynamic, "invalid_initializer");

    // One segment physically follows the wrapper header at a different offset.
    Bytes wrapped(257);
    put(wrapped, 0, 0x1d3d154fu);
    put(wrapped, 12, uint16_t(192));
    put(wrapped, 16, wrapped.size());
    wrapped[24] = 1;
    put(wrapped, 32, 0x2804u);
    put(wrapped, 40, 256u);
    wrapped[48] = wrapped[56] = 1;
    std::memcpy(wrapped.data()+64, elf.data(), 120);
    wrapped[256] = 0xcc;
    check(inspect(wrapped).segments.front().offset == 256);
    wrapped[32] ^= 2;
    reject(wrapped, "opaque_segment");
    wrapped[32] ^= 2;
    wrapped[34] = 0x10;
    reject(wrapped, "missing_segment");

    elf[24] = 17;
    reject(elf, "invalid_entry");
    elf[24] = 16;
    elf[104] = 0;
    reject(elf, "invalid_segment");
    elf[104] = 8;
    elf.pop_back();
    reject(elf, "module_truncated");
    put(elf, 32, UINT64_MAX);
    reject(elf, "module_truncated");
}
