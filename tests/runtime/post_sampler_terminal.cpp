#include "runtime/agc_post_sampler_copy.hpp"
#include "live.hpp"

#include <map>
#include <sstream>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;

namespace {
class NoGuestAccess : public cpu::Engine {
public:
    unsigned accesses{};

    [[noreturn]] void unexpected_access() {
        ++accesses;
        throw std::runtime_error("terminal observation accessed the guest");
    }

    cpu::GuestMemory& memory() override { unexpected_access(); }
    void map(uint64_t, uint64_t, unsigned) override { unexpected_access(); }
    void write(uint64_t, std::span<const uint8_t>) override { unexpected_access(); }
    void read(uint64_t, std::span<uint8_t>) override { unexpected_access(); }
    unsigned create(cpu::Registers) override { unexpected_access(); }
    void set_r11(unsigned, uint64_t) override { unexpected_access(); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override {
        unexpected_access();
    }
    bool began_execution() const override { return false; }
    void cancel() override { unexpected_access(); }
};

class GeneratedMemory final : public cpu::GuestMemory {
    std::map<uint64_t, std::vector<uint8_t>> memory_regions;

public:
    uint64_t denied{};
    unsigned writes{};

    template<class T>
    void seed(uint64_t address, T value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(T)>>(value);
        memory_regions[address].assign(bytes.begin(), bytes.end());
    }

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        const auto region = memory_regions.find(address);
        if (address == denied || region == memory_regions.end() || region->second.size() != out.size())
            return cpu::CopyResult::protected_access;
        std::ranges::copy(region->second, out.begin());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        ++writes;
        return cpu::CopyResult::protected_access;
    }
};

class GeneratedGuest final : public NoGuestAccess {
public:
    GeneratedMemory bytes;
    cpu::GuestMemory& memory() override { return bytes; }
    bool gpu_readable(uint64_t, uint64_t) const override { return true; }
};

constexpr std::string_view cancelled_json = R"(,"post_sampler_copy":{"completion":"cancelled",)"
    R"("binding":"not_checked","helper":"not_checked","caller_depth":"not_checked","size":"not_checked",)"
    R"("list_state":"not_checked","list":"not_checked","destination":"not_checked",)"
    R"("source_frame":"not_checked","source":"not_checked","dcb_template":"not_checked"})";

void classification() {
    GeneratedGuest engine;
    constexpr uint64_t dcb = 0x1000, base = 0x4000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t tail = top - 3 * 4096, start = base + 0x100;
    constexpr auto events = std::bit_cast<std::array<uint8_t, 2 * sizeof(addressless_event_packet(16))>>(
        std::array{addressless_event_packet(16), addressless_event_packet(46)});
    constexpr auto bytes = events.size() + sizeof(scratch_words) + 64;
    const CommandAllocation allocation{dcb, base, 1, start + bytes, tail};
    const RegisterList cx{base, tail + 0x1000, 1}, uc{base + 32, tail, 1};
    PublishedList published_cx{indirect::cx}, published_uc{indirect::uc};
    published_cx.list = cx;
    published_uc.list = uc;
    const indirect::Packet cx_packet{indirect::cx, uint32_t(cx.table), 0, 0x80000000u, 1};
    const indirect::Packet uc_packet{indirect::uc, uint32_t(uc.table), 0, 0x80000000u, 1};
    engine.bytes.seed(dcb, std::array{base, top, allocation.end, tail});
    engine.bytes.seed(cx.packet, cx_packet);
    engine.bytes.seed(uc.packet, uc_packet);
    engine.bytes.seed(cx.table, UcPair{});
    engine.bytes.seed(uc.table, UcPair{});
    std::array<uint8_t, bytes> packets{};
    std::ranges::copy(events, packets.begin());
    engine.bytes.seed(start, packets);
    PostPixelSurfaceSync::Completion completed{allocation, cx, start, {}};
    completed.retained.emplace();

    constexpr uint64_t rsp = 0x8018, trap = 0x8000, ret = 0x8020, source = rsp + 0x170;
    MainCall main{};
    main.update_calls.push_back({Service::uc_copy, trap, ret, rsp});
    const cpu::Exit exit{.reason = cpu::Reason::service,
        .state = {.rsp = rsp, .rdi = uc.table + sizeof(UcPair), .rsi = source, .rdx = sizeof(UcPair)},
        .trap_pc = trap};
    engine.bytes.seed(source, UcPair{});

    auto check = [&](std::string_view completion, std::string_view list, std::string_view source_status,
                     const RegisterList* active = nullptr) {
        std::optional pending{completed};
        unsigned binding_checks{};
        const auto result = compare_post_sampler_copy(pending, engine, main, exit, allocation,
            cx, published_cx, active ? *active : uc, published_uc, {},
            [](uint64_t) { return ret; }, [&] { ++binding_checks; return true; });
        if (pending || !result || result->completion != completion || result->list != list ||
            result->destination != std::string_view(list == "match" ? "match" : "not_checked") ||
            result->source != source_status || binding_checks != unsigned(completion == "match") ||
            engine.accesses || engine.bytes.writes)
            throw std::runtime_error("incorrect post-sampler comparison classification");
    };
    check("match", "match", "match");

    auto malformed = uc_packet;
    malformed[0] ^= 1;
    engine.bytes.seed(uc.packet, malformed);
    check("match", "unavailable", "not_checked");
    engine.bytes.seed(uc.packet, uc_packet);
    for (const auto address : {uc.packet, uc.table}) {
        engine.bytes.denied = address;
        check("match", "unavailable", "not_checked");
    }
    for (const auto address : {dcb, cx.table}) {
        engine.bytes.denied = address;
        check("unavailable", "not_checked", "not_checked");
    }
    engine.bytes.denied = start;
    check("unreadable", "not_checked", "not_checked");
    engine.bytes.denied = source;
    check("match", "match", "unreadable");
    engine.bytes.denied = 0;
    auto changed = uc;
    ++changed.pending;
    check("match", "mismatch", "not_checked", &changed);
    check("match", "match", "match");
}
}

int main() {
    NoGuestAccess engine;
    const MainCall main{};
    constexpr uint64_t start = 0x4080;
    constexpr auto bytes = 2 * sizeof(addressless_event_packet(16)) + sizeof(scratch_words) + 64;
    const CommandAllocation allocation{0x1000, 0x4000, 1, start + bytes, 0x403000};
    const RegisterList cx{0x4000, 0x403000, 1}, uc{};
    PublishedList published_cx{indirect::cx};
    published_cx.list = cx;
    const PublishedList published_uc{indirect::uc};
    // Model the host receipt from a checked release with a generated snapshot.
    PostPixelSurfaceSync::Completion completed{allocation, cx, start, {}};
    completed.retained.emplace();
    std::stop_source stopped;
    stopped.request_stop();

    auto observe = [&](auto& pending, const cpu::Exit& exit, std::stop_token stop) {
        return compare_post_sampler_copy(pending, engine, main, exit, allocation,
            cx, published_cx, uc, published_uc, stop,
            [&](uint64_t) -> uint64_t { engine.unexpected_access(); },
            [&]() -> bool { engine.unexpected_access(); });
    };
    auto check = [&](cpu::Reason reason, const char* detail, std::stop_token stop,
                     std::string_view expected_json) {
        std::optional pending{completed};
        Result result;
        result.exit = {reason, {.rip = 0x8011}, detail, 0x8010};
        result.post_sampler_copy = observe(pending, result.exit, stop);
        std::ostringstream out;
        write_post_sampler_copy(out, result);
        if (pending || out.str() != expected_json || result.exit.reason != reason ||
            result.exit.detail != detail || result.exit.state.rip != 0x8011 || result.exit.trap_pc != 0x8010)
            throw std::runtime_error("incorrect post-sampler terminal evidence");

        // A later boundary cannot report an already consumed receipt.
        result.post_sampler_copy = observe(pending, result.exit, stop);
        std::ostringstream again;
        write_post_sampler_copy(again, result);
        if (result.post_sampler_copy || !again.str().empty())
            throw std::runtime_error("replayed post-sampler terminal evidence");
    };

    for (const char* detail : {"cancelled", "deadline", "dispatch_limit"})
        check(cpu::Reason::cancelled, detail, {}, cancelled_json);
    check(cpu::Reason::service, "int3", stopped.get_token(), cancelled_json);
    check(cpu::Reason::stopped, "main_returned", {}, {});
    check(cpu::Reason::fault, "unknown_service", stopped.get_token(), {});
    if (engine.accesses)
        throw std::runtime_error("terminal observation ran a guest check");
    classification();
}
