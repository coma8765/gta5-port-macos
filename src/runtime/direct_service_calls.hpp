#pragma once
#include "runtime/agc_prim_tail.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "cpu/native_service_text.hpp"
#endif

namespace ps5::runtime {
// One DT-init invocation and one immutable image range. No guest pointers,
// slot contents, stubs, service identities or wrapper decisions are saved.
class DirectServiceCalls {
#ifdef PS5_ARM_NATIVE_SERVICES
    struct Entry { uint64_t epoch{}, ret{}, slot{}; };
    using Table = std::array<Entry, 256>;
    cpu::NativeServiceText* text;
    const uint64_t begin, end;
    std::unique_ptr<Table> table;
    Entry& entry(uint64_t ret) const {
        return (*table)[(ret * 0x9e3779b97f4a7c15ULL) >> 56];
    }
public:
    DirectServiceCalls(cpu::Engine& engine, uint64_t first, uint64_t last)
        : text(cpu::native_service_text(engine)), begin(first), end(last),
          table(text ? std::make_unique<Table>() : nullptr) {}

    bool known(uint64_t ret, uint64_t slot) const {
        if (!text) return false;
        const auto& e = entry(ret);
        return e.epoch && e.ret == ret && e.slot == slot && e.epoch == text->service_text_epoch();
    }

    // Called only after the ordinary service path succeeds. Prove both
    // mappings and both instruction encodings using checked guest reads.
    void remember(uint64_t ret, uint64_t slot) {
        if (!text) return;
        const auto epoch = text->service_text_epoch();
        std::array<uint8_t, 5> call;
        std::array<uint8_t, 6> jump;
        if (!epoch || ret >= end || ret < call.size() ||
            !agc_text_range(ret - call.size(), call.size(), begin, end) ||
            !text->read_service_text(ret - call.size(), call) || call[0] != 0xe8) return;
        const auto plt = agc_relative_target(ret - call.size(), call);
        if (!plt || !agc_text_range(*plt, jump.size(), begin, end) ||
            !text->read_service_text(*plt, jump) || jump[0] != 0xff || jump[1] != 0x25 ||
            agc_relative_target(*plt, jump) != slot || epoch != text->service_text_epoch()) return;
        entry(ret) = {epoch, ret, slot};
    }
#else
public:
    DirectServiceCalls(cpu::Engine&, uint64_t, uint64_t) {}
    bool known(uint64_t, uint64_t) const { return false; }
    void remember(uint64_t, uint64_t) {}
#endif
};
}
