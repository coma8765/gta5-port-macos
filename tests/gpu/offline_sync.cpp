#include "offline_sync.hpp"

using namespace ps5::gpu::offline;

int main() {
    // A blank flip is not a black frame. Its scratch dword is in the NOP
    // payload and both releases following the acquire are required.
    constexpr uint32_t base = 0x1000;
    constexpr uint32_t label = base + 15 * 4;
    const std::vector<uint32_t> valid{
        0xc0064900, 0x528, 0x60000000, 0x2000, 0, 0, 0, 0,
        0xc004105c, 7, UINT32_MAX, 1, 0, 0,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, label, 0, 4,
        0xc0064900, 0x514, 0x20000000, label, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, label,
        0xc0053c00, 0x13, label, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320,
        0xc0064900, 0x528, 0x60000000, 0x2010, 0, 0, 0, 0,
        0xc0064900, 0x528, 0x42000000, 0x2020, 0, 9, 0, 0
    };
    auto steps = decode_scoped_sync(valid, base);
    auto mixed = valid;
    mixed[8] = 0xc0031500;
    try { decode_scoped_sync(mixed, base); return 9; }
    catch (const SyncDecodeError& e) { if (e.offset != 8) return 10; }
    if (steps.size() != 9 || steps[1].kind != SyncStep::blank_flip || steps[1].value != 7 ||
        !steps[0].timestamp || !steps[7].timestamp || !steps[8].interrupt) return 1;
    auto rejected = [](std::span<const uint32_t> words) {
        try { decode_scoped_sync(words, base); }
        catch (const std::runtime_error&) { return true; }
        return false;
    };
    for (size_t i = 9; i < valid.size(); ++i)
        if (!rejected(std::span(valid).first(i))) return 2;
    auto reused = valid;
    reused[15] = 1;
    if (decode_scoped_sync(reused, base).size() != steps.size()) return 3;
    for (size_t field : {9, 10, 11, 16, 28, 34, 45, 54, 63, 71}) {
        auto bad = valid;
        bad[field] = field == 9 ? 0 : bad[field] ^ 1;
        if (!rejected(bad)) return 4;
    }
}
