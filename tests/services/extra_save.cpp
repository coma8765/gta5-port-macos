#include "services/scoped_offline.hpp"

#include <algorithm>

using namespace ps5;
namespace {
struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 256> data{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > data.size() || out.size() > data.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(data.data() + address, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    bool result_enabled{}, denied{};
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (!result_enabled) throw std::runtime_error("unexpected save output");
        if (address > data.size() || bytes.size() > data.size() - address)
            return cpu::CopyResult::unmapped;
        if (denied) return cpu::CopyResult::protected_access;
        std::copy(bytes.begin(), bytes.end(), data.begin() + address);
        return cpu::CopyResult::ok;
    }
};
void check(bool ok) {
    if (!ok) throw std::runtime_error("offline save mismatch");
}
}

int main() {
    Memory mem;
    services::ScopedOffline offline;
    {
        Memory probe;
        std::array<uint64_t,10> request{0x10000000, 96, 96, 0, 1, 1};
        auto mount = [&](uint64_t input = 8, uint64_t result = 160) {
            std::memcpy(probe.data.data() + 8, request.data(), sizeof(request));
            return offline.mount(probe, {.rdi=input, .rsi=result});
        };
        std::fill_n(probe.data.data() + 96, 30, 'a');
        check(mount() == 0x809f0008);
        check(mount(0) == 0x809f0000 && mount(8, 0) == 0x809f0000);
        check(mount(177) == 0x809f0000 && mount(UINT64_MAX) == 0x809f0000);
        request[0] = request[2] = 0;
        request[4] = 2;
        check(mount() == 0x809f0008);
        request[4] = 0;
        bool rejected = false;
        try { (void)mount(); }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()) == "unsupported_save_mount_mode";
        }
        check(rejected);
        for (unsigned mode : {5u, 0x22u}) {
            request[4] = mode;
            probe.result_enabled = true;
            for (uint64_t blocks : std::array<uint64_t,5>{0, 17, 16384, 16385, UINT64_MAX}) {
                request[2] = blocks;
                std::fill(probe.data.begin() + 144, probe.data.end(), 0xa5);
                std::memcpy(probe.data.data() + 8, request.data(), sizeof(request));
                auto expected = probe.data;
                std::fill_n(expected.begin() + 160, 64, 0);
                const uint64_t required = blocks && blocks < 16384 ? blocks : 16384;
                std::memcpy(expected.data() + 176, &required, sizeof(required));
                check(mount() == 0x809f000a && probe.data == expected);
            }
            std::fill(probe.data.begin() + 144, probe.data.end(), 0xa5);
            const auto before = probe.data;
            probe.denied = true;
            check(mount() == 0x809f0000 && probe.data == before);
            probe.denied = false;
            for (uint64_t output : std::array<uint64_t,4>{0, 193, 256, UINT64_MAX - 62})
                check(mount(8, output) == 0x809f0000 && probe.data == before);
            probe.result_enabled = false;
        }
        request[2] = 0;
        request[4] = 1;
        for (auto name : {"", ".", "..", "a/b", "a\\b", "a:b", "12345678901234567890123456789012"}) {
            std::memcpy(probe.data.data() + 96, name, std::strlen(name) + 1);
            for (unsigned mode : {1u, 5u, 0x22u}) {
                request[4] = mode;
                check(mount() == 0x809f0000);
            }
        }
        request[4] = 1;
        request[1] = UINT64_MAX;
        check(mount() == 0x809f0000);
        request[1] = 0;
        check(mount() == 0x809f0000);
    }
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0) {
        return offline.extra_save.call(nid, mem, {.rdi = a, .rsi = b});
    };
    for (const auto nid : services::extra_save_nids) check(call(nid) == 0x809f0001);
    check(!offline.save("TywrFKCoLGY"));
    check(offline.save("gjRZNnw0JPE") == 1);
    check(call("gjRZNnw0JPE") == 2);
    check(call("lJUQuaKqoKY", 2) == 0);
    check(call("gjRZNnw0JPE") == 3);
    check(call("sDCBrmc61XU", 0) == 0x809f0000);
    check(call("sDCBrmc61XU", 16, 32) == 0x809f0004);
    check(call("ie7qhZ4X0Cc", 32) == 0x809f0004);
    check(call("ie7qhZ4X0Cc", UINT64_MAX) == 0x809f0000);
    mem.data[36] = 1;
    check(call("sDCBrmc61XU", 16, 32) == 0x809f0000);
    check(call("ie7qhZ4X0Cc", 32) == 0x809f0000);
    check(call("S1GkePI17zQ", 80) == 0x809f0000);
    mem.data[96] = 160;
    std::memcpy(mem.data.data() + 160, "../foo", 7);
    check(call("S1GkePI17zQ", 80) == 0x809f0000);
    std::memcpy(mem.data.data() + 160, "slot", 5);
    check(call("S1GkePI17zQ", 80) == 0x809f0008);
    check(!offline.save("yKDy8S5yLA0"));
    check(call("gjRZNnw0JPE") == 0x809f0001);

    services::ExtraSave live;
    check(live.call("gjRZNnw0JPE", mem, {}, true) == 1);
    check(live.call("gjRZNnw0JPE", mem, {}, false) == 0x809f0001);
    check(live.call("4tPhsP6FpDI", mem, {}) == 0x80b80006);
    check(live.call("4tPhsP6FpDI", mem, {}, true, true) == 0x80b8000d);
    check(live.call("4tPhsP6FpDI", mem, {.rdi = 137}, true, true) == 0x80b8000d);
    check(live.call("4tPhsP6FpDI", mem, {.rdi = 16}, true, true) == 0x80b80006);
}
