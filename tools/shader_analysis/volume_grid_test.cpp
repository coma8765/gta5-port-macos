#include "gpu/commands.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
using Words = std::vector<Word>;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected volume grid reduction");
}

struct Stream {
    Words first{0x20c, 7, 0x20d, 0, 0x212, 0x402c00c1, 0x213, 0xba0,
                0x207, 8, 0x208, 8, 0x209, 1, 0x228, 0};
    Words second{0x20c, 9, 0x20d, 0, 0x212, 1, 0x213, 0x9c,
                 0x207, 64, 0x208, 1, 0x209, 1};
    // 17 x 9 x 5 texels, rounded up to 3 x 2 x 5 groups.
    Words words{
        0xc0036300, 0x8000, 0, 0x80000000, 8, 0xc0107600, 0x240,
        0x1000, 0xb00000, 4 | (8 << 14), 0xa0900004, 4, 0x700000, 0, 0,
        0x200000, 0x20000, 765, 0xb004, 0x300000, 0, 3, 0,
        0xc0031500, 3, 2, 5, 0x41,
        0xc0036300, 0x9000, 0, 0x80000000, 7, 0xc00e7600, 0x240,
        11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 46, 0xc0004600, 44,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, 0x30e8, 0, 4,
        0xc0064900, 0x06000514, 0x20000000, 0x30e8, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, 0x30e8,
        0xc0053c00, 0x06000013, 0x30e8, 0, 1, UINT32_MAX, 25,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 255, 1, 0, 25, 0x103c0,
        0xc0031500, 1, 1, 1, 0x41};

    auto reduce(bool generic = true) const {
        auto bytes = [](const Words& w) {
            return std::span(reinterpret_cast<const uint8_t*>(w.data()), w.size()*4);
        };
        const Snapshot memory[]{{0x8000, bytes(first)}, {0x9000, bytes(second)}};
        CommandReducer reducer;
        if (generic) return reducer.reduce_generic_ordered({words, memory}, 0x3000);
        return reducer.reduce_ordered({words, memory}, 0x3000, DrawSupport::mixed);
    }

    void reject(size_t at = 23, std::string_view why = "unsupported_dispatch", bool generic = true) const {
        try { reduce(generic); }
        catch (const Error& e) {
            if (e.offset != at || e.reason != why) throw std::runtime_error(e.reason);
            return;
        }
        check(false);
    }
};
}

int main() {
    const Stream base;
    const auto events = base.reduce();
    check(events.size() == 13);
    const auto& a = std::get<CommandEvent>(events.front());
    const auto& b = std::get<CommandEvent>(events.back());
    check(a.kind == CommandKind::dispatch && a.offset == 23 && !a.thread_dimensions &&
          a.count == 3 && a.dispatch_y == 2 && a.dispatch_z == 5 &&
          a.require(0x2e0c) == 7 && a.require(0x2e40) == 0x1000);
    check(b.kind == CommandKind::dispatch && b.offset == 104 && !b.thread_dimensions &&
          b.count == 1 && b.dispatch_y == 1 && b.dispatch_z == 1 &&
          b.require(0x2e0c) == 9 && b.require(0x2e40) == 11);
    check(std::get<SyncEvent>(events[5]).address == 0x30e8);
    check(std::get<SyncEvent>(events[11]).kind == SyncOp::standalone_acquire);
    base.reject(23, "unsupported_dispatch", false);

    for (auto axis : {24, 25, 26})
        for (Word value : {0u, 6u, UINT32_MAX}) {
            auto bad = base;
            bad.words[axis] = value;
            bad.reject();
        }
    for (auto at : {6, 11, 17, 27, 34, 106, 108}) {
        auto bad = base;
        bad.words[at] ^= 1;
        bad.reject();
    }
    // Exactly 65,536 groups and 128 tiles. One more slice exceeds both.
    auto limit = base;
    limit.words[8] |= 3u << 30;
    limit.words[9] = 63 | (255 << 14);
    limit.words[11] = 63;
    limit.words[17] = 256*256*64;
    limit.words[24] = limit.words[25] = 32;
    limit.words[26] = 64;
    check(std::get<CommandEvent>(limit.reduce().front()).dispatch_z == 64);
    limit.words[11]++;
    limit.words[17] += 256*256;
    limit.words[26]++;
    limit.reject();
    // A timestamp release cannot replace the second launch of the
    // leading form. This reducer has no journal or validated depth child.
    auto detached = base;
    detached.words.resize(28);
    detached.words.insert(detached.words.end(), {
        0xc0064900, 0x06000528, 3u << 29, 0xa000, 0, 0, 0, 0});
    detached.reject();
    detached.words.insert(detached.words.end(), {0xc0021018, 1, 0, 0});
    detached.reject();

    auto missing = base;
    missing.words[4] = 7;
    missing.reject();
    auto interrupted = base;
    interrupted.words.insert(interrupted.words.begin()+28, {0xc0017600, 0x240, 1});
    interrupted.reject();
    auto stale = base;
    stale.second[12] = 0x22a;
    stale.reject();
    auto duplicate = base;
    duplicate.first[10] = 0x207;
    duplicate.reject();
    auto broken = base;
    broken.words[71] ^= 8;
    broken.reject(49, "unsupported_sync");
    auto truncated = base;
    truncated.words.resize(104);
    truncated.reject();
    for (Word target : {0x8000u, 0x9000u, 0x3000u}) {
        auto alias = base;
        alias.words.insert(alias.words.begin(), {0xc0064900, 0x52d, 0x20010000, target, 0, 1, 0, 0});
        alias.reject(31);
    }
}
