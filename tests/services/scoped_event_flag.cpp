#include "services/scoped_event_flag.hpp"
#include "checkpoint/archive.hpp"

#include <cstdlib>
#include <cstring>
#include <string_view>

using namespace ps5;
namespace {
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= bytes.size() || out.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address >= bytes.size() || in.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    uint64_t word(size_t address) const {
        uint64_t value;
        std::memcpy(&value, bytes.data() + address, sizeof(value));
        return value;
    }
};
}

int main() {
    // ps5rs 6122a08e libkernel and AnyPS5 7251c7a8 EventFlag/src/EventFlag.cpp.
    const auto& [create, drop, set, wait] = services::scoped_event_flag_nids;
    check(create == "BpFoboUJoZU" && drop == "8mql9OcQnd4" && set == "IOnSvHzqu6A" &&
          wait == "JTvBflhYazQ", "event flag NIDs");
    constexpr uint32_t invalid = 0x80020016, missing = 0x80020003, fault = 0x8002000e,
                       timeout = 0x8002003c, denied = 0x80020001, deleted = 0x8002000d;
    constexpr uint64_t output = 8, result = 16, limit = 24, name = 48, high = 1ull << 63;
    Memory memory;
    std::memcpy(memory.bytes.data() + name, "flag", 5);
    services::ScopedEventFlag flags;
    auto call = [&](std::string_view nid, cpu::Registers regs, uint64_t fs = 1) {
        return flags.dispatch(nid, memory, regs, fs);
    };
    auto park = [&](cpu::Registers regs, uint64_t fs) {
        try {
            call(wait, regs, fs);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "event_flag_wait", "wrong wait reason");
            check(!flags.ready(fs), "premature wake");
            return;
        }
        throw std::runtime_error("wait did not park");
    };
    for (unsigned attr : {3u, 0x30u, 0x80u})
        check(call(create, {.rdi=output, .rsi=name, .rdx=attr}) == invalid && !memory.word(output),
              "invalid attributes published a handle");
    check(call(create, {.rdi=127, .rsi=name}) == fault, "short handle output");
    check(!call(create, {.rdi=output, .rsi=name, .rcx=high}), "create");
    const auto h = memory.word(output);
    check(h && call(wait, {.rdi=h, .rsi=0, .rdx=1}) == invalid, "empty pattern");
    for (unsigned mode : {0u, 3u, 0x31u})
        check(call(wait, {.rdi=h, .rsi=high, .rdx=mode}) == invalid, "invalid wait mode");
    check(call(wait, {.rdi=h, .rsi=high, .rdx=0x11, .rcx=127}) == fault, "short result output");
    check(call(wait, {.rdi=h, .rsi=high | 1, .rdx=1, .rcx=result, .r8=limit}) == timeout &&
          memory.word(result) == high, "AND timeout must retain pattern");

    const cpu::Registers both{.rdi=h, .rsi=high | 1, .rdx=0x21, .rcx=result};
    park(both, 2);
    check(!flags.deadline(2), "untimed waiter");
    check(call(wait, {.rdi=h, .rsi=high, .rdx=1, .rcx=result}, 3) == denied &&
          !memory.word(result), "single waiter contention");
    check(!call(set, {.rdi=h, .rsi=5}) && flags.ready(2), "set wake");
    check(!call(set, {.rdi=h, .rsi=8}) && !call(wait, both, 2) &&
          memory.word(result) == (high | 5), "wake result must preserve pre-clear snapshot");
    check(!call(wait, {.rdi=h, .rsi=6, .rdx=0x12, .rcx=result}) &&
          memory.word(result) == 12, "OR with clear-all");
    check(call(wait, {.rdi=h, .rsi=8, .rdx=2, .rcx=result, .r8=limit}) == timeout &&
          !memory.word(result), "clear-all left bits");
    check(!call(drop, {.rdi=h}) && call(drop, {.rdi=h}) == missing &&
          call(set, {.rdi=h, .rsi=1}) == missing, "retired handle");

    check(!call(create, {.rdi=output, .rsi=name, .rdx=0x21}), "multi create");
    const auto multi = memory.word(output);
    const cpu::Registers consume{.rdi=multi, .rsi=2, .rdx=0x21, .rcx=result};
    const uint32_t micros = 60000000;
    std::memcpy(memory.bytes.data() + limit, &micros, sizeof(micros));
    auto timed = consume;
    timed.r8 = limit;
    const auto before = memory.bytes;
    check(!flags.try_dispatch(wait, memory, timed, 4), "timed wait returned before wake");
    const auto original_deadline = flags.deadline(4);
    check(original_deadline && !flags.try_dispatch(wait, memory, timed, 4) &&
          flags.deadline(4) == original_deadline && memory.bytes == before, "early retry changed wait");
    auto changed = timed;
    changed.rsi = 4;
    bool rejected = false;
    try { (void)flags.try_dispatch(wait, memory, changed, 4); }
    catch (const std::runtime_error& e) { rejected = std::string_view(e.what()) == "changed_event_flag_wait"; }
    check(rejected && flags.deadline(4) == original_deadline, "changed retry consumed wait");
    park(consume, 3);
    check(flags.deadline(4).has_value() && !flags.deadline(3), "wait deadline classification");
    {
        char path[] = "scoped-event-flag-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "test checkpoint path");
        close(fd);
        check(unlink(path) == 0, "reserve fresh checkpoint path");
        struct Cleanup { const char* path; ~Cleanup() { std::remove(path); } } cleanup{path};
        auto visit = [&](auto& ar) { ar(flags); };
        checkpoint::Archive{}.save(path, {}, visit);
        flags = services::ScopedEventFlag{};
        check(!flags.deadline(4), "stale waiter before load");
        checkpoint::Archive{}.load(path, {}, visit);
        check(!flags.ready(4) && !flags.ready(3) && flags.deadline(4).has_value() &&
              !flags.deadline(3), "restored parked waits");
    }
    check(!call(set, {.rdi=multi, .rsi=2}) && flags.ready(4) && !flags.ready(3),
          "FIFO clear must wake only the oldest matching waiter");
    check(flags.try_dispatch(wait, memory, timed, 4) == 0 && memory.word(result) == 2 && memory.word(limit) <= micros,
          "timed result");
    check(!call(drop, {.rdi=multi}) && flags.ready(3), "delete wake");
    check(flags.try_dispatch(wait, memory, consume, 3) == deleted && !memory.word(result), "deleted waiter result");
    check(call(wait, consume, 3) == missing, "delete outcome must be consumed once");
}
