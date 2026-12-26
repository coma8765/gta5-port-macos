// Synthetic exec target for tools/scoped_pad_tap.cpp. No engine or guest image.
#include "macos/pad_channel.hpp"
#include "services/scoped_pad.hpp"
#include "scoped_live.hpp"

#include <cassert>
#include <unistd.h>

using namespace ps5;

struct Output : cpu::GuestMemory {
    uint32_t buttons{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override { return cpu::CopyResult::unmapped; }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (address != 1) return cpu::CopyResult::protected_access;
        assert(bytes.size() == 120 && bytes[4] == 128 && bytes[5] == 128);
        std::memcpy(&buttons, bytes.data(), sizeof(buttons));
        return cpu::CopyResult::ok;
    }
};

int main(int argc, char** argv) {
    runtime::live_profile::Checkpoints options;
    assert(options.parse(argc, argv) && options.pad_stdin && options.load && options.extended_mappings);
    assert(std::string_view(argv[2]) == "--execute-scoped");
    const auto expected = std::stoul(argv[1]);
    const auto press = std::stoul(options.load);
    auto source = macos::pad_source(STDIN_FILENO);
    assert(source);
    services::ScopedPad pad;
    Output out;
    cpu::Registers regs{};
    auto call = [&](std::string_view nid) { return pad.dispatch(nid, out, regs); };
    assert(call(services::pad_init_nid) == 0);
    regs.rdi = services::ScopedUser::initial_user;
    assert(call(services::pad_open_nid) == 1);
    pad.bind(std::move(source));
    const auto state = services::scoped_pad_nids[1];
    regs.rsi = regs.rdx = 1;
    for (unsigned i = 1; i <= press + 2; ++i) {
        regs.rdi = 2;
        assert(call(state) == 0x80920003 && !out.buttons);
        regs.rdi = 1;
        if (press == 15) {
            regs.rsi = 2;
            assert(call(state) == 0x80920001);
            regs.rsi = 1;
        }
        if (i % 2) assert(call(services::pad_read_nid) == 1);
        else assert(call(state) == 0);
        assert(out.buttons == (i == press ? expected : 0));
    }
}
