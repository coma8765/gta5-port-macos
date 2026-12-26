#pragma once

#include "services/uds.hpp"
#include <string_view>

namespace ps5::services {
// aerolib 2883963a, AnyPS5 7251c7a8 libSceNpUniversalDataSystem
// System.cpp, Event.cpp, EventPropertyObject.cpp and EventPropertyArray.cpp.
enum class UdsOp { stats, create, integer, post, destroy, array, append, string };
struct UdsImport { std::string_view nid; UdsOp op; };
inline constexpr UdsImport uds_events[]{
    {"su7jW3VDDb4", UdsOp::stats}, {"p+GcLqwpL9M", UdsOp::create},
    {"YE4dbtbz6OE", UdsOp::integer}, {"CzkKf7ahIyU", UdsOp::post},
    {"wG+84pnNIuo", UdsOp::destroy}, {"Wxbg5x3pTXA", UdsOp::array},
    {"4llLk7YJRTE", UdsOp::append}, {"MfDb+4Nln64", UdsOp::string}
};
inline constexpr std::string_view uds_module = "libSceNpUniversalDataSystem.prx";

// One transient event per session. These opaque tokens are never dereferenced.
// Property values are discarded. Posting cannot award trophies or contact PSN.
class OfflineUdsEvents {
    uint64_t next_ = 8, event_{}, array_{};
    static constexpr uint32_t invalid = uint32_t(-2141900542);
    static bool output(cpu::GuestMemory& mem, uint64_t address, uint64_t value) {
        return address && address <= UINT64_MAX - 7 &&
            mem.write(address, std::bit_cast<std::array<uint8_t, 8>>(value)) == cpu::CopyResult::ok;
    }
public:
    template<class A> void checkpoint(A& ar) { ar(next_, event_, array_); }

    uint64_t properties() const { return event_ ? event_ + 8 : 0; }
    void retire() { event_ = array_ = 0; }

    uint32_t call(const Uds& uds, cpu::GuestMemory& mem, UdsOp op, const cpu::Registers& r) {
        if (op == UdsOp::stats) {
            // GetMemoryStat returns three zero size_t fields in AnyPS5's offline model.
            return r.rdi && r.rdi <= UINT64_MAX - 23 &&
                mem.write(r.rdi, std::array<uint8_t, 24>{}) == cpu::CopyResult::ok ? 0 : invalid;
        }
        if (!uds.initialized()) return uint32_t(-2141900521);
        if (op == UdsOp::create) {
            if (!r.rdi || r.rsi || !r.rdx || event_ || next_ > UINT64_MAX - 24) return invalid;
            if (r.rcx && (r.rcx > r.rdx ? r.rcx - r.rdx : r.rdx - r.rcx) < 8) return invalid;
            if (r.rdx > UINT64_MAX - 7 || r.rcx > UINT64_MAX - 7) return invalid;
            // Retire the token even if a discontiguous second output fails.
            const auto token = next_;
            next_ += 24;
            if (r.rcx && r.rcx > r.rdx && r.rcx - r.rdx == 8) {
                const std::array<uint64_t, 2> pair{token, token + 8};
                if (mem.write(r.rdx, std::bit_cast<std::array<uint8_t, 16>>(pair)) != cpu::CopyResult::ok)
                    return invalid;
            } else {
                std::array<uint8_t, 8> previous{};
                if (r.rcx && (mem.read(r.rcx, previous) != cpu::CopyResult::ok ||
                              !output(mem, r.rcx, token + 8))) return invalid;
                if (!output(mem, r.rdx, token)) {
                    if (r.rcx && mem.write(r.rcx, previous) != cpu::CopyResult::ok)
                        throw std::runtime_error("uds_output_restore_failed");
                    return invalid;
                }
            }
            event_ = token;
            return 0;
        }
        if (!event_) return invalid;
        switch (op) {
        case UdsOp::integer:
        case UdsOp::string:
            return r.rdi == event_ + 8 && r.rsi && (op == UdsOp::integer || r.rdx) ? 0 : invalid;
        case UdsOp::post:
            return uds.registered() && uint32_t(r.rdi) == Uds::context_id &&
                uint32_t(r.rsi) == Uds::handle_id && r.rdx == event_ && !r.rcx ? 0 : invalid;
        case UdsOp::destroy:
            if (r.rdi != event_) return invalid;
            event_ = array_ = 0;
            return 0;
        case UdsOp::array:
            if (r.rdi != event_ + 8 || !r.rsi || r.rdx ||
                (r.rcx && !output(mem, r.rcx, event_ + 16))) return invalid;
            array_ = event_ + 16;
            return 0;
        case UdsOp::append:
            return array_ && r.rdi == array_ && r.rsi ? 0 : invalid;
        default: return invalid;
        }
    }
};
}
