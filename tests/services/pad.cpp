#include "services/scoped_pad.hpp"
#include "../../experiments/live/window.hpp"
#include "../../experiments/live/menu_probe.hpp"

#include <algorithm>
#include <array>
#include <sstream>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("pad check failed");
}

void rejects(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        check(error.what() == reason);
        return;
    }
    throw std::runtime_error("expected pad diagnostic");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    bool writable{true};

    bool readable{true};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (!readable) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - out.size()) return cpu::CopyResult::overflow;
        if (address + out.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> source) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - source.size()) return cpu::CopyResult::overflow;
        if (address + source.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(source.begin(), source.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void host_input() {
    using runtime::live_profile::window_pad_input;
    constexpr auto state = services::scoped_pad_nids[1];
    constexpr auto read = services::pad_read_nid;
    Memory memory;
    services::ScopedPad pad;
    auto start = [&](services::Pad::Source source) {
        pad = {};
        pad.bind(std::move(source));
        check(pad.dispatch(services::pad_init_nid, memory, {}) == 0);
        check(pad.dispatch(services::pad_open_nid, memory, {.rdi = services::ScopedUser::initial_user}) == 1);
    };
    auto sample = [&](std::string_view nid, uint32_t buttons, uint8_t left_y, bool host = true) {
        const auto result = pad.dispatch(nid, memory, {.rdi = 1, .rsi = 8, .rdx = 1});
        check(result == (nid == read ? 1u : 0u));
        const auto data = memory.bytes.data() + 8;
        uint32_t observed{};
        uint64_t timestamp{};
        std::memcpy(&observed, data, sizeof(observed));
        std::memcpy(&timestamp, data + 80, sizeof(timestamp));
        check(observed == buttons && data[5] == left_y && data[76] == 1 && data[104] == 1);
        check((timestamp != 0) == host);
        return result;
    };

    struct TestWindow final : runtime::live_profile::Window {
        void present(runtime::live_profile::DisplayFrame, uint32_t, uint64_t, uint64_t, std::optional<uint64_t>) override {}
    } window;
    auto& channel = window.pad;
    start(window.pad_source());
    // Queue a quick tap. A bad handle must not consume its leading edge.
    channel->publish(window_pad_input(0x40), false);
    channel->publish({}, false);
    check(pad.dispatch(state, memory, {.rdi = 2, .rsi = 8}) == 0x80920003);
    check(memory.bytes[8 + 76] == 0);
    sample(state, 0x40, 255);
    sample(read, 0, 128);
    channel->publish(window_pad_input(0x10), false);
    sample(read, 0x10, 0);
    channel->publish({}, false);
    sample(state, 0, 128);
    channel->publish(window_pad_input(0x4000), false);
    sample(state, 0x4000, 128);
    sample(read, 0x4000, 128);
    channel->publish({}, false);
    sample(state, 0, 128);

    channel->publish(window_pad_input(0x40), false);
    sample(read, 0x40, 255);
    channel->publish(window_pad_input(0x10), false);
    channel->publish({}, true); // Disconnect drops pending edges and recenters the stick.
    sample(state, 0, 128);
    channel->publish(window_pad_input(0x4000), false);
    sample(read, 0x4000, 128);
    TestWindow restart;
    start(restart.pad_source());
    sample(state, 0, 128);
    start({});
    sample(read, 0, 128, false);
    sample(state, 0, 128, false);

    // Exercise the probe through both guest read ABIs. A successful copy
    // acknowledges one sample even if no new surface has retired.
    runtime::live_profile::MenuProbe probe;
    check(probe.parse("2,5,8"));
    start({});
    probe.start(pad, 1);
    auto poll = [&](std::string_view nid, uint32_t buttons, uint8_t left_y) {
        probe.observe_read(pad, 1, nid, sample(nid, buttons, left_y, false));
    };
    auto evidence = [&] {
        std::ostringstream report;
        probe.print_input(report);
        return report.str();
    };
    poll(read, 0, 128);
    check(probe.select(2, [] {}));
    const auto empty = evidence();
    check(empty == R"("menu_deliveries":0,"menu_events":[])");
    const auto disconnected = pad.dispatch(state, memory, {.rdi = 2, .rsi = 8});
    check(disconnected == 0x80920003);
    probe.observe_read(pad, 2, state, disconnected);
    check(evidence() == empty);
    memory.writable = false;
    const auto unwritable = pad.dispatch(state, memory, {.rdi = 1, .rsi = 8});
    check(unwritable == 0x80920001);
    probe.observe_read(pad, 1, state, unwritable);
    memory.writable = true;
    check(evidence() == empty);
    check(!probe.select(3, [] {}));
    poll(state, 0x40, 255);
    check(evidence() == R"("menu_deliveries":1,"menu_events":[{"event":"press","button":"down","surface":3}])");
    rejects("pad_output_unwritable", [&] { pad.dispatch(read, memory, {.rdi = 1, .rdx = 1}); });
    check(probe.deliveries == 1);
    poll(read, 0, 128);
    const auto down = evidence();
    check(!probe.select(4, [] {}));
    poll(state, 0, 128);
    check(evidence() == down);
    check(probe.deliveries == 2 && probe.select(5, [] {}));
    rejects("pad_output_unwritable", [&] { pad.dispatch(read, memory, {.rdi = 1, .rsi = 0, .rdx = 1}); });
    check(evidence() == down);
    poll(read, 0x4000, 128);
    auto failed = pad.dispatch(state, memory, {.rdi = 1});
    probe.observe_read(pad, 1, state, failed);
    check(failed == 0x80920001 && probe.deliveries == 3);
    check(!probe.select(7, [] {}));
    poll(state, 0, 128);
    check(probe.select(8, [] {}) && probe.complete() && probe.deliveries == 4);
    check(evidence() == R"("menu_deliveries":4,"menu_events":[)"
                        R"({"event":"press","button":"down","surface":3},)"
                        R"({"event":"release","button":"down","surface":3},)"
                        R"({"event":"press","button":"cross","surface":5},)"
                        R"({"event":"release","button":"cross","surface":7}])");

    probe = {};
    check(probe.parse_buttons(std::string("cross,down,up")) && probe.parse("2,5,8,11") && probe.valid_schedule());
    start({});
    probe.start(pad, 1);
    poll(state, 0, 128);
    check(probe.select(2, [] {}));
    poll(state, 0x4000, 128);
    poll(read, 0, 128);
    check(probe.select(5, [] {}));
    poll(read, 0x40, 255);
    poll(state, 0, 128);
    check(probe.select(8, [] {}));
    rejects("pad_output_unwritable", [&] { pad.dispatch(read, memory, {.rdi = 1, .rdx = 1}); });
    check(probe.deliveries == 4);
    poll(read, 0x10, 0);
    failed = pad.dispatch(state, memory, {.rdi = 1});
    probe.observe_read(pad, 1, state, failed);
    check(failed == 0x80920001 && probe.deliveries == 5);
    auto incomplete = probe;
    rejects("menu_probe_missing_input", [&] { incomplete.select(11, [] {}); });
    check(!probe.select(9, [] {}));
    poll(state, 0, 128);
    check(!probe.complete() && probe.select(11, [] {}) && probe.complete() && probe.captures == 4);
    poll(read, 0, 128);
    poll(state, 0, 128);
    check(evidence() == R"("menu_deliveries":6,"menu_events":[)"
                        R"({"event":"press","button":"cross","surface":2},)"
                        R"({"event":"release","button":"cross","surface":2},)"
                        R"({"event":"press","button":"down","surface":5},)"
                        R"({"event":"release","button":"down","surface":5},)"
                        R"({"event":"press","button":"up","surface":8},)"
                        R"({"event":"release","button":"up","surface":9}])");
}

void output_bounds(Memory& memory, size_t length, auto query) {
    memory.bytes.fill(0xcc);
    auto before = memory.bytes;
    rejects("invalid_pad_handle", [&] { query(2, 1); });
    rejects("pad_output_unwritable", [&] { query(1, 0); });
    rejects("pad_output_unwritable", [&] { query(1, UINT64_MAX); });
    rejects("pad_output_unwritable", [&] { query(1, memory.bytes.size() - length + 1); });
    memory.writable = false;
    rejects("pad_output_unwritable", [&] { query(1, 1); });
    memory.writable = true;
    check(memory.bytes == before);
}

void binding_checks(std::string symbol, bool (*matches)(const loader::Binding&, uint64_t)) {
    constexpr uint64_t trap = 0x12000;
    loader::Binding b;
    b.type = 7;
    b.symbol = symbol;
    b.required = {"libScePad.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
    b.decision = loader::BindingDecision::bound;
    b.value = trap;
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    check(matches(b, trap));
    check(!matches(b, trap + 1));
    auto invalid = [&](auto edit) {
        auto copy = b;
        edit(copy);
        check(!matches(copy, copy.value));
    };
    invalid([](auto& c) { c.value = c.selected->address = 0; });
    invalid([](auto& c) { c.value = c.selected->address = UINT64_MAX; });
    invalid([](auto& c) { c.selected->identity.module = "other.prx"; });
    invalid([](auto& c) { c.selected->identity.version = "257/2"; });
    invalid([](auto& c) { c.required.abi = 0x208; });
    invalid([](auto& c) { c.required.kind = loader::SymbolKind::data; });
    invalid([](auto& c) { c.selected->source = loader::ProviderSource::guest; });
    invalid([](auto& c) { c.deferred = true; });
    invalid([](auto& c) {
        c.symbol = c.required.identifier = c.selected->identity.identifier = "AAAAAAAAAAA#M#N";
    });
}
}

int main() {
    host_input();
    binding_checks("hv1luiJrqQM#M#N", services::pad_init_binding);
    binding_checks("xk0AcarP3V4#M#N", services::pad_open_binding);
    binding_checks("gjP9-KQzoUk#M#N", services::pad_controller_information_binding);
    binding_checks("q1cHNfGycLI#M#N", services::pad_read_binding);
    binding_checks("RR4novUEENY#M#N", services::pad_set_light_bar_binding);
    binding_checks("DscD1i9HX1w#M#N", services::pad_reset_light_bar_binding);
    binding_checks("yFVnOdGxvZY#M#N", services::pad_set_vibration_binding);
    services::Pad pad, other;
    Memory memory;
    auto information = [&](uint64_t handle, uint64_t address) {
        return pad.controller_information(memory, handle, address);
    };
    rejects("invalid_pad_handle", [&] { information(1, 1); });
    rejects("pad_not_initialized", [&] { pad.open(1, 0, 0, 0); });
    check(!pad.initialized());
    check(pad.initialize() == 0 && pad.initialized());
    rejects("pad_already_initialized", [&] { pad.initialize(); });
    check(pad.initialized() && !other.initialized());
    check(other.initialize() == 0);
    for (auto args : {std::array<uint64_t, 4>{0, 0, 0, 0}, {2, 0, 0, 0},
                      {1, 1, 0, 0}, {1, 0, 1, 0}, {1, 0, 0, UINT64_MAX}}) {
        rejects("unsupported_pad_configuration", [&] {
            pad.open(args[0], args[1], args[2], args[3]);
        });
        check(!pad.connected(1));
    }
    check(pad.open(1, 0, 0, 0) == 1);
    rejects("pad_already_open", [&] { pad.open(1, 0, 0, 0); });
    check(pad.connected(1) && !other.connected(1));
    check(!pad.connected(0) && !pad.connected(2) && !pad.connected(0x100000001));
    check(other.open(1, 0, 0, 0) == 1);
    output_bounds(memory, 28, information);
    check(information(1, 4) == 0);
    constexpr std::array<uint8_t, 28> expected_info{
        0xa4, 0x70, 0x33, 0x42, 0x80, 7, 0x38, 4, 13, 13, 0, 1, 1};
    check(memory.bytes[3] == 0xcc && memory.bytes[32] == 0xcc);
    check(std::equal(expected_info.begin(), expected_info.end(), memory.bytes.begin() + 4));

    output_bounds(memory, 120, [&](uint64_t handle, uint64_t address) {
        pad.read(memory, handle, address, 1);
    });
    rejects("unsupported_pad_count", [&] { pad.read(memory, 1, 8, 0); });
    rejects("unsupported_pad_count", [&] { pad.read(memory, 1, 8, 65); });
    std::array<uint8_t, 120> neutral{};
    std::fill_n(neutral.begin() + 4, 4, 128);
    neutral[26] = 0x80;
    neutral[27] = 0x3f;
    neutral[76] = neutral[104] = 1;
    auto sample = neutral;
    sample[1] = 0x40;
    sample[4] = 7;
    sample[5] = 8;
    sample[6] = 9;
    sample[7] = 10;
    sample[8] = 11;
    sample[9] = 12;
    sample[80] = 1;
    sample[87] = 2;
    pad.set_input(1, {0x4000, 7, 8, 9, 10, 11, 12, 0x0200000000000001});
    rejects("invalid_pad_handle", [&] { pad.set_input(0, {}); });
    check(pad.read(memory, 1, 8, 64) == 1);
    check(memory.bytes[7] == 0xcc);
    check(std::equal(sample.begin(), sample.end(), memory.bytes.begin() + 8));
    check(other.read(memory, 1, 8, 1) == 1);
    check(std::equal(neutral.begin(), neutral.end(), memory.bytes.begin() + 8));

    memory.bytes[125] = 20;
    memory.bytes[126] = 30;
    memory.bytes[127] = 40;
    check(pad.set_light_bar(memory, 1, 125) == 0);
    check(pad.set_vibration(memory, 1, 126) == 0);
    memory.bytes.fill(0);
    rejects("invalid_pad_handle", [&] { pad.set_light_bar(memory, 2, 4); });
    rejects("pad_parameter_unreadable", [&] { pad.set_light_bar(memory, 1, 126); });
    rejects("pad_parameter_unreadable", [&] { pad.set_vibration(memory, 1, 127); });
    rejects("pad_parameter_unreadable", [&] { pad.set_vibration(memory, 1, 0); });
    memory.readable = false;
    rejects("pad_parameter_unreadable", [&] { pad.set_light_bar(memory, 1, 1); });
    check(pad.outputs().rgb == std::array<uint8_t, 3>{20, 30, 40});
    check(pad.outputs().motors == std::array<uint8_t, 2>{30, 40});
    check(other.outputs().rgb == std::array<uint8_t, 3>{});
    check(other.outputs().motors == std::array<uint8_t, 2>{});
    rejects("invalid_pad_handle", [&] { pad.reset_light_bar(2); });
    check(pad.reset_light_bar(1) == 0);
    check(pad.outputs().rgb == std::array<uint8_t, 3>{});
    check(pad.outputs().motors == std::array<uint8_t, 2>{30, 40});
    check(pad.read(memory, 1, 8, 1) == 1);
    check(std::equal(sample.begin(), sample.end(), memory.bytes.begin() + 8));
    pad = {};
    check(!pad.connected(1) && !pad.initialized());
    check(pad.initialize() == 0 && pad.open(1, 0, 0, 0) == 1);
    check(pad.read(memory, 1, 8, 1) == 1);
    check(std::equal(neutral.begin(), neutral.end(), memory.bytes.begin() + 8));
    check(pad.outputs().motors == std::array<uint8_t, 2>{});
}
