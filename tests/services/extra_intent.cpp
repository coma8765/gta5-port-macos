#include "services/game_intent.hpp"

#include <algorithm>

namespace {
using namespace ps5;

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 1440> data{};
    bool writable{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at > data.size() || out.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy_n(data.data() + at, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (at > data.size() || in.size() > data.size() - at) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), data.data() + at);
        return cpu::CopyResult::ok;
    }
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("offline game intent mismatch");
}
}

int main() {
    Memory memory;
    ps5::services::GameIntent intent;
    constexpr uint64_t record = 56;
    auto receive = [&](uint64_t at) {
        return intent.call("jEIXUAr9XE8", memory, {.rdi = at});
    };
    auto terminate = [&] { return intent.call("0HBYxYAjmf0", memory, {}); };
    memory.data[8] = 40;
    check(!terminate() && receive(0) == 0x80553802);
    check(!intent.initialize(memory, 8));
    check(receive(0) == 0x80553804 && receive(UINT64_MAX) == 0x80553804);
    std::fill(memory.data.begin() + record, memory.data.end(), 0xa5);
    memory.writable = true;
    auto before = memory.data;
    check(receive(record) == 0x80553804 && before == memory.data);
    uint64_t size = 0x4140;
    std::memcpy(memory.data.data() + record, &size, 8);
    before = memory.data;
    memory.writable = false;
    check(receive(record) == 0x80553804 && before == memory.data);
    memory.writable = true;
    check(receive(record + 9) == 0x80553804 && before == memory.data);
    check(receive(record) == 0x80553806);
    auto first = before.begin() + record;
    std::fill(first + 8, first + 12, 0xff);
    std::fill(first + 12, first + 76, 0);
    std::fill(first + 339, first + 1370, 0);
    check(before == memory.data);
    check(!terminate() && receive(record) == 0x80553802 && before == memory.data);
    check(!intent.initialize(memory, 8) && receive(record) == 0x80553806);
}
