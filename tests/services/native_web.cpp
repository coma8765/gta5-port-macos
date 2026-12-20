#include "services/native_web.hpp"

#include <algorithm>
#include <stdexcept>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::logic_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 1024> bytes{};
    uint64_t denied = UINT64_MAX;
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (addr > bytes.size() || out.size() > bytes.size() - addr) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + addr, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (addr == denied) return cpu::CopyResult::protected_access;
        if (addr > bytes.size() || in.size() > bytes.size() - addr) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + addr);
        return cpu::CopyResult::ok;
    }
    template<class T> void store(uint64_t addr, T value) {
        require(write(addr, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value)) == cpu::CopyResult::ok,
                "fixture write");
    }
};

struct Engine final : cpu::Engine {
    Memory mem;
    cpu::GuestMemory& memory() override { return mem; }
    void map(uint64_t, uint64_t, unsigned) override { throw std::logic_error("unexpected map"); }
    void write(uint64_t, std::span<const uint8_t>) override { throw std::logic_error("unexpected write"); }
    void read(uint64_t, std::span<uint8_t>) override { throw std::logic_error("unexpected read"); }
    unsigned create(cpu::Registers) override { throw std::logic_error("unexpected create"); }
    void set_r11(unsigned, uint64_t) override { throw std::logic_error("unexpected set_r11"); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override {
        throw std::logic_error("unexpected guest execution");
    }
    bool began_execution() const override { return false; }
    void cancel() override { throw std::logic_error("unexpected cancel"); }
};
}

int main() {
    using enum NativeWeb;
    require(native_web_nids.at(size_t(get_representative)) == "gmr-M3dWfR0" &&
            native_web_nids.at(size_t(representative_is_set)) == "449uAhTZ1oc" &&
            native_web_nids.at(size_t(leader_is_set)) == "2iNYrcGDF6g" &&
            native_web_nids.at(size_t(get_leader)) == "JVV9P5rGzk8", "web export order");

    Engine engine;
    auto& memory = engine.mem;
    constexpr uint64_t self = 64, out = 512, object = 768;
    auto call = [&](NativeWeb op, uint64_t first, uint64_t second = 0) {
        return native_web(engine, op, {.rdi = first, .rsi = second});
    };
    auto reject = [&](std::string_view reason, NativeWeb op, uint64_t first, uint64_t second = 0) {
        const auto before = memory.bytes;
        try {
            call(op, first, second);
        } catch (const std::runtime_error& error) {
            require(error.what() == reason && memory.bytes == before, "wrong failure or partial mutation");
            return;
        }
        throw std::logic_error("invalid web call accepted");
    };
    reject("native_web_unknown_call", static_cast<NativeWeb>(255), self);
    reject("native_web_invalid_model", leader_is_set, 0);
    reject("native_web_invalid_model", representative_is_set, UINT64_MAX);
    reject("native_web_flag_unreadable", leader_is_set, 900);

    using Handle = std::array<uint64_t, 3>;
    for (bool leader : {false, true}) {
        const auto get = leader ? get_leader : get_representative;
        const auto present = leader ? leader_is_set : representative_is_set;
        const auto member = self + (leader ? 0xf8 : 0xb0);
        memory.bytes.fill(0);
        require(call(present, self) == 0, "absent flag");
        memory.bytes[member + 24] = 0x80;
        require(call(present, self) == 1 && !call(leader ? representative_is_set : leader_is_set, self),
                "wrong model or flag width");
        for (auto pointer : {uint64_t{0}, object}) {
            const Handle handle{pointer, UINT64_MAX, 0x4567};
            memory.store(member, handle);
            memory.store(object, int32_t{4});
            memory.store(out, Handle{123, 4, 5});
            auto expected = memory;
            expected.store(out, handle);
            if (pointer) expected.store(object, int32_t{5});
            require(call(get, out, self) == out && memory.bytes == expected.bytes, "bad intrusive copy");
        }
        reject("native_web_invalid_output", get, 0, self);
        reject("native_web_invalid_output", get, UINT64_MAX, self);
        reject("native_web_invalid_output", get, member, self);
        reject("native_web_invalid_object", get, object, self);
        reject("native_web_member_unreadable", get, out, 950);
        memory.denied = object;
        reject("native_web_retain_denied", get, out, self);
        memory.denied = out;
        reject("native_web_output_denied", get, out, self);
        memory.denied = UINT64_MAX;
        for (int32_t count : {-1, 0, INT32_MAX}) {
            memory.store(object, count);
            reject("native_web_invalid_count", get, out, self);
        }
        memory.store(member, Handle{1024, 0, 0});
        reject("native_web_count_unreadable", get, out, self);
    }
}
