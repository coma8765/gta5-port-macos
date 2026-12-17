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
    R"("source_frame":"not_checked","source":"not_checked","dcb_template":"not_checked",)"
    R"("producer_frame":"not_checked","producer_slot":"not_checked","update_link":"not_checked",)"
    R"("outer_edge":"not_checked","caller_object":"not_checked","member_target":"not_checked",)"
    R"("intermediate_call":"not_checked"})";

void producer_comparisons() {
    constexpr uint64_t text_base = 0x2000, sampler_return = text_base + 8;
    auto code = std::array<uint8_t, 72>{};
    constexpr auto instructions = std::to_array<uint8_t>({
        0x48,0x8b,0x45,0xe0, 0xff,0x90,0xb8,0,0,0,
        0x48,0x8b,0x45,0xe0, 0x48,0x8b,0x40,0x58, 0x48,0x8b,0x4d,0xf8, 0x48,0x8b,0x55,0xf8,
        0x48,0x63,0x92,0x2c,0x07,0,0, 0x48,0x8b,0xbc,0xd1,0x50,0x07,0,0, 0xff,0xd0,
    });
    std::ranges::copy(instructions, code.begin() + 8);
    const auto edges = verify_post_sampler_edges(code, text_base, sampler_return);
    if (!edges || edges->first != sampler_return + 10 || edges->second != sampler_return + 43)
        throw std::runtime_error("incorrect generated post-sampler edge decode");
    for (size_t i = 0; i < instructions.size(); ++i) {
        code[8 + i] ^= 1;
        const auto changed = verify_post_sampler_edges(code, text_base, sampler_return);
        if (i < 10 ? bool(changed) : !changed || changed->second)
            throw std::runtime_error("post-sampler edge decoder ignored changed operands");
        code[8 + i] ^= 1;
    }

    constexpr uint64_t rsp = 0x8018, trap = 0x8100, ret = 0x8108, registered_rsp = rsp - 32;
    constexpr uint64_t producer = rsp + 0x1a8, middle = producer + 32, update = producer + 0x70;
    constexpr uint64_t wrap_resume = 0x9108, old_call = 0x9208, second_call = 0x9308, update_return = 0x9408;
    constexpr uint64_t dcb = 0xa000, entry = 0xb000;
    MainCall main{};
    PlatformCall profile{Service::uc_copy, trap, ret, registered_rsp, 1, registered_rsp + 0x170, wrap_resume};
    profile.callers = PlatformCall::Callers{registered_rsp + 0x38, registered_rsp + 0x1a8, wrap_resume, old_call};
    main.update_calls.push_back(profile);
    main.post_pixel_surface_sync = PostPixelSurfaceSyncSite{{}, update, update_return,
        IndexedSamplerSite{sampler_return, 0x800, edges}};
    cpu::Exit exit{.reason = cpu::Reason::service, .state = {.rsp = rsp, .rsi = rsp + 0x170, .rbp = rsp + 0x38},
                   .trap_pc = trap};
    std::map<uint64_t, uint64_t> frame{
        {exit.state.rbp, producer}, {exit.state.rbp + 8, wrap_resume},
        {producer, middle}, {producer + 8, second_call}, {middle, update}, {middle + 8, edges->first},
        {update + 8, update_return}, {update - 0x20, dcb},
        {dcb + PostSamplerEdges::first_member, entry + 0x100}, {dcb + PostSamplerEdges::second_member, entry + 0x100},
    };
    const auto compare = [&] {
        const auto before = exit.state.rsp;
        PostSamplerCopyChecks fields;
        compare_post_sampler_caller(fields, main, exit, ret, dcb, [&](uint64_t at) { return frame.at(at); },
            [&](uint64_t link) -> std::optional<uint64_t> {
                return link == old_call || link == second_call ? std::optional{entry} : std::nullopt;
            });
        if (exit.state.rsp != before) throw std::runtime_error("caller comparison changed the exit");
        return fields;
    };
    const auto matches = [](const char* actual, std::string_view expected) { return actual == expected; };
    const auto first = compare();
    if (!matches(first.producer_frame, "match") || !matches(first.producer_slot, "match") ||
        !matches(first.update_link, "one_intermediate") || !matches(first.outer_edge, "first_member") ||
        !matches(first.caller_object, "descriptor_match") || !matches(first.member_target, "unavailable") ||
        !matches(first.intermediate_call, "wrapper_target_match"))
        throw std::runtime_error("new depth lost the expected relative caller");
    frame[producer] = update;
    frame[producer + 8] = edges->first;
    frame[dcb + PostSamplerEdges::first_member] = entry;
    const auto direct = compare();
    if (!matches(direct.update_link, "direct") || !matches(direct.outer_edge, "first_member") ||
        !matches(direct.member_target, "wrapper_target_match") || !matches(direct.intermediate_call, "not_checked"))
        throw std::runtime_error("direct caller did not use the checked member");
    frame[producer] = middle;
    frame[producer + 8] = second_call;
    frame[dcb + PostSamplerEdges::first_member] = entry + 0x100;
    frame[middle + 8] = edges->second;
    if (!matches(compare().outer_edge, "second_member"))
        throw std::runtime_error("post-sampler observations collapsed distinct edges");
    frame[middle + 8] = edges->second + 8;
    if (!matches(compare().outer_edge, "mismatch"))
        throw std::runtime_error("an unknown caller reused the member");
    frame[middle + 8] = edges->first;
    frame[middle] = update + 8;
    if (!matches(compare().update_link, "mismatch"))
        throw std::runtime_error("outer link escaped the anchored update frame");
    frame[middle] = update;
    exit.state.rsi += 8;
    if (!matches(compare().producer_slot, "mismatch") || !matches(compare().producer_frame, "match"))
        throw std::runtime_error("a foreign source slot passed caller evidence");
    frame.erase(middle + 8);
    if (!matches(compare().outer_edge, "unreadable"))
        throw std::runtime_error("unreadable saved return was not distinguished");
    frame[middle + 8] = edges->first;
    frame[update - 0x20] = dcb + 16;
    const auto other = compare();
    if (!matches(other.caller_object, "descriptor_mismatch") || !matches(other.member_target, "unavailable"))
        throw std::runtime_error("unverified caller object was dereferenced");
}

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
    producer_comparisons();
}
