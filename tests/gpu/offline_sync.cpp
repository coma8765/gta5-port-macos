#include "offline_blank_fixture.hpp"
#include "offline_sync.hpp"

using namespace ps5::gpu::offline;

int main() {
    // A blank flip is not a black frame. Its scratch dword is in the NOP
    // payload and both releases following the acquire are required.
    constexpr uint32_t base = 0x1000;
    constexpr uint32_t label = base + 15 * 4;
    const auto valid = blank_fixture(base, 7);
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
    auto writeback = valid;
    writeback[steps[6].offset + 7] = 0x183c0;
    if (decode_scoped_sync(writeback,base)[6].value != 0x183c0) return 11;
    writeback[steps[6].offset + 7] ^= 1;
    if (!rejected(writeback)) return 12;
    auto reused = valid;
    reused[15] = 1;
    if (decode_scoped_sync(reused, base).size() != steps.size()) return 3;
    for (size_t field : {9, 10, 11, 16, 28, 34, 45, 54, 63, 71}) {
        auto bad = valid;
        bad[field] = field == 9 ? 0 : bad[field] ^ 1;
        if (!rejected(bad)) return 4;
    }
}
