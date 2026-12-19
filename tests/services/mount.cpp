#include "services/dialogs.hpp"
#include "services/mount.hpp"

#include <algorithm>
#include <cstring>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("save mount check failed");
}

void rejects(std::string_view reason, auto invoke) {
    try {
        invoke();
    } catch (const std::runtime_error& error) {
        check(error.what() == reason);
        return;
    }
    throw std::runtime_error("missing save mount diagnostic");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 200> bytes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> output) override {
        if (address > UINT64_MAX - output.size()) return cpu::CopyResult::overflow;
        if (address + output.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, output.size(), output.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected save mount write");
    }
};

void create_slot() {
    using services::SaveMount;
    struct Writable : Memory {
        bool denied = true;
        cpu::CopyResult write(uint64_t address, std::span<const uint8_t> value) override {
            if (address > bytes.size() || value.size() > bytes.size() - address)
                return cpu::CopyResult::unmapped;
            if (denied) return cpu::CopyResult::protected_access;
            std::copy(value.begin(), value.end(), bytes.begin() + address);
            return cpu::CopyResult::ok;
        }
    } memory;
    constexpr uint64_t input = 8, name = 96, output = 128;
    const std::array<uint64_t, 10> request{1, name, 48, 0, 32, UINT32_MAX};
    std::memcpy(memory.bytes.data() + input, request.data(), sizeof(request));
    std::memcpy(memory.bytes.data() + name, "slot", 5);
    std::fill(memory.bytes.begin() + output, memory.bytes.end(), 0x5a);
    const auto original = memory.bytes;
    SaveMount slot;
    auto create = [&] { return slot.create(memory, input, output, true); };
    rejects("save_data_not_initialized", [&] { slot.create(memory, input, output, false); });
    rejects("unsupported_save_mount", [&] { SaveMount::mount(memory, input, output, true); });
    for (auto offset : {0, 4, 16, 24, 32, 36, 40, 44, 48, 56, 64, 72}) {
        memory.bytes[input + offset] ^= 1;
        rejects("unsupported_save_mount", create);
        memory.bytes = original;
    }
    memory.bytes[name] = '/';
    rejects("unsupported_save_name", create);
    memory.bytes = original;
    for (uint64_t bad : {uint64_t{0}, input, name})
        rejects("invalid_save_mount_result", [&] { slot.create(memory, input, bad, true); });
    rejects("save_mount_result_unwritable", create);
    memory.denied = false;
    rejects("save_mount_result_unwritable", [&] { slot.create(memory, input, output + 9, true); });
    check(!slot.active() && memory.bytes == original);
    auto continuing = [&](uint32_t mode) { return slot.continue_mount(memory, input, output, true, mode); };
    rejects("unsupported_save_mount", [&] { continuing(1); });
    auto expected = original;
    std::fill_n(expected.begin() + output, 64, 0);
    std::memcpy(expected.data() + output, "/savedata0", 11);
    expected[output + 28] = 1;
    check(!create() && slot.active() && memory.bytes == expected);
    memory.bytes = original;
    memory.bytes[name + 9] = 1; // irrelevant bytes after the terminator
    check(create() == 0x809f0003 && memory.bytes[output] == 0x5a);
    check(continuing(32) == SaveMount::busy && memory.bytes[output] == 0x5a);
    memory.bytes[name] = 'z';
    rejects("unsupported_save_slot", create);
    memory.bytes = original;
    SaveMount other;
    check(!other.active() && !other.create(memory, input, output, true) && memory.bytes == expected);

    auto unmount = [&] { return slot.unmount(memory, 0, output, true); };
    std::memcpy(memory.bytes.data() + output, "/savedata00", 12);
    check(unmount() == SaveMount::not_mounted && slot.active() && create() == SaveMount::busy);
    std::fill_n(memory.bytes.begin() + output, 16, 'x');
    rejects("unsupported_save_point", unmount);
    rejects("save_point_unreadable", [&] { slot.unmount(memory, 0, 185, true); });
    memory.bytes = expected;
    check(slot.active() && !unmount() && !slot.active() && other.active() && memory.bytes == expected);
    check(unmount() == SaveMount::not_mounted);
    auto check_remount = [&](uint32_t mode) {
        memory.bytes[input + 32] = uint8_t(mode);
        memory.bytes[output + 28] = 0x5a;
        check(!continuing(mode) && slot.active() && memory.bytes[output + 28] == 0);
        check(continuing(mode) == SaveMount::busy && !unmount());
    };
    check_remount(1);
    check_remount(32);
    check(!create() && slot.active() && memory.bytes == expected);
    memory.bytes[output + 15] = 1; // Ignore padding after the NUL.
    check(!unmount() && !slot.active() && other.active());
}

void bindings() {
    using namespace loader;
    constexpr uint64_t trap = 0x70000020;
    Binding b{};
    b.type = 7;
    b.value = trap;
    b.symbol = "ZP4e7rlzOUk#B#C";
    b.required = {"libSceSaveData.native.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
    b.decision = BindingDecision::bound;
    b.selected = Provider{b.required, ProviderSource::runtime, trap};
    check(services::save_mount_binding(b, trap));
    check(!services::save_unmount_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "uW4vfTwMQVo#B#C";
    check(services::save_unmount_binding(b, trap));
    check(!services::save_mount_binding(b, trap));
    b.selected->identity.abi = 0x109;
    check(!services::save_unmount_binding(b, trap));
    b.selected->identity = b.required;
    b.required.module = b.selected->identity.module = "libSceSaveData.prx";
    check(!services::save_unmount_binding(b, trap));
}
}

int main() {
    bindings();
    create_slot();
    using services::SaveMount;
    Memory memory;
    services::Dialogs session;
    constexpr uint64_t input = 8, name = 96, output = 128;
    auto put = [&](size_t offset, auto value) {
        std::memcpy(memory.bytes.data() + input + offset, &value, sizeof(value));
    };
    put(0, uint32_t{1});
    put(8, name);
    put(32, uint32_t{1});
    put(40, UINT32_MAX);
    put(16, uint64_t{48});
    std::memcpy(memory.bytes.data() + name, "empty", 6);
    std::fill_n(memory.bytes.data() + output, 64, 0xa5);
    const auto original = memory.bytes;
    auto mount = [&] { return SaveMount::mount(memory, input, output, session.save_data_initialized()); };
    SaveMount slot;
    auto unmount = [&] { return slot.unmount(memory, 0, output, session.save_data_initialized()); };
    rejects("save_data_not_initialized", mount);
    rejects("save_data_not_initialized", unmount);
    check(session.initialize_save_data(0) == 0);
    check(mount() == 0x809f0008 && memory.bytes == original);
    rejects("unsupported_save_point", unmount);
    std::fill_n(memory.bytes.data() + output, 16, 0);
    check(unmount() == 0x809f0004);
    std::memcpy(memory.bytes.data() + output, "/savedata0", 11);
    check(unmount() == 0x809f0004);
    rejects("unsupported_save_unmount", [&] { slot.unmount(memory, 1, output, true); });
    rejects("save_point_unreadable", [&] { slot.unmount(memory, 0, 185, true); });
    rejects("invalid_save_mount_result", [&] { SaveMount::mount(memory, input, 0, true); });
    rejects("save_mount_unreadable", [&] { SaveMount::mount(memory, 121, output, true); });

    for (auto offset : {0, 4, 16, 24, 32, 36, 40, 44, 48, 56, 64, 72}) {
        memory.bytes = original;
        memory.bytes[input + offset] ^= 4;
        rejects("unsupported_save_mount", mount);
    }
    memory.bytes = original;
    put(8, UINT64_MAX);
    rejects("save_name_unreadable", mount);
    memory.bytes = original;
    std::fill_n(memory.bytes.data() + name, 32, 'x');
    rejects("unsupported_save_name", mount);
    memory.bytes[name + 31] = 0;
    check(mount() == SaveMount::not_found);
    for (const char* invalid : {"", ".", "..", "a/b", "a:b", "a\\b"}) {
        std::memcpy(memory.bytes.data() + name, invalid, std::strlen(invalid) + 1);
        rejects("unsupported_save_name", mount);
    }
}
