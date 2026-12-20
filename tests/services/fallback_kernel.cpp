#include "services/fallback_kernel.hpp"

#include <cstring>

using namespace ps5;
using namespace std::chrono_literals;

namespace {
services::Counter::Time now{987654321s};
services::Counter::Time sample() { return now; }

struct NoMemory final : cpu::GuestMemory {
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected_kernel_read");
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected_kernel_write");
    }
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("fallback_kernel_test_failed");
}

constexpr std::string_view create_key = "geDaqgH9lTg", delete_key = "PrdHuuDekhY",
                           get_specific = "eoht7mQOCmo", set_specific = "+BzXYkqYeLE";

struct KeyMemory final : cpu::GuestMemory {
    static constexpr uint64_t slot = 0x100001000;
    uint32_t key = UINT32_MAX;
    bool writable = true;

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected_tsd_read");
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        check(address == slot && bytes.size() == sizeof(key));
        if (!writable) return cpu::CopyResult::protected_access;
        std::memcpy(&key, bytes.data(), sizeof(key));
        return cpu::CopyResult::ok;
    }
};

void scheduling() {
    struct Params final : cpu::GuestMemory {
        int32_t requested = 700, policy{}, priority{};
        cpu::CopyResult read(uint64_t a, std::span<uint8_t> bytes) override {
            check(bytes.size() == 4);
            if (a != 0x100000010) return cpu::CopyResult::unmapped;
            std::memcpy(bytes.data(), &requested, 4);
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult write(uint64_t a, std::span<const uint8_t> bytes) override {
            check(bytes.size() == 4);
            if (a != 32 && a != 36) return cpu::CopyResult::protected_access;
            std::memcpy(a == 32 ? &policy : &priority, bytes.data(), 4);
            return cpu::CopyResult::ok;
        }
    } m;
    constexpr uint64_t parent = 0x100000001, worker = 0x200000001;
    services::FallbackKernel kernel(sample, parent);
    auto set = [&](uint64_t fs, uint64_t policy, uint64_t ptr = 0x100000010) {
        return kernel.posix_sched("Xs9hdiD7sAA", m, {.rdi = fs, .rsi = policy, .rdx = ptr});
    };
    auto get = [&](uint64_t fs, uint64_t policy = 32, uint64_t param = 36) {
        return kernel.posix_sched("FIs3-UQT9sg", m, {.rdi = fs, .rsi = policy, .rdx = param});
    };
    check(!get(parent) && m.policy == 1 && m.priority == 700);
    check(set(parent, 1, 0) == 22 && set(parent, 1, UINT64_MAX) == 14);
    check(set(0, 1) == 22 && set(worker, 1) == 3 && set(worker, 2) == 22);
    check(get(0) == 3 && get(worker, 0) == 22 && get(parent, 32, 0) == 22);
    for (int priority : {256, 767, 896, 959}) {
        m.requested = priority;
        check(!set(parent, 0x100000003) && !get(parent) && m.policy == 3 && m.priority == priority);
    }
    kernel.register_thread(worker);
    m.requested = 700;
    check(!set(parent, 1));
    for (int priority : {-1, 255, 768, 895, 960}) {
        m.requested = priority;
        check(set(worker, 1) == 22);
    }
    kernel.select_thread(worker);
    check(!get(worker) && m.policy == 3 && m.priority == 959);
    check(!get(parent) && m.policy == 1 && m.priority == 700);
    check(get(worker, UINT64_MAX) == 14 && m.priority == 700);
    check(get(worker, 32, 40) == 14 && m.policy == 3 && m.priority == 700);
    kernel.retire_thread(worker);
    check(get(worker) == 3);
    kernel.register_thread(worker, 3, 601);
    check(!get(worker) && m.policy == 3 && m.priority == 601);
    check(!get(parent) && m.policy == 1 && m.priority == 700);
}

void thread_lifecycle() {
    constexpr uint64_t main_fs = 0x100000001, worker = 0x200000001;
    services::FallbackKernel kernel(sample, main_fs);
    KeyMemory m;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0) {
        return kernel.dispatch(nid, m, {.rdi = a, .rsi = b});
    };
    auto tid = [&] { return call(services::scoped_tid_nid); };
    auto rejects = [](auto op, std::string_view expected = "invalid_kernel_thread") {
        try { op(); }
        catch (const std::runtime_error& e) { check(e.what() == expected); return; }
        check(false);
    };
    check(!call(create_key, m.slot, 0x1234) && m.key == 1);
    check(!call(set_specific, 1, 99));
    kernel.register_thread(worker);
    check(tid() == 100000);
    rejects([&] { kernel.register_thread(worker); });
    rejects([&] { kernel.register_thread(0); });
    rejects([&] { kernel.retire_thread(main_fs); });
    kernel.select_thread(worker);
    check(tid() == 100001 && !call(get_specific, 1));
    check(!kernel.posix_key("WrOLvHU0yQM", m, {.rdi = 1, .rsi = UINT64_MAX}));
    rejects([&] { kernel.retire_thread(worker); }, "unsupported_thread_key_destructor");
    check(tid() == 100001 && call(get_specific, 1) == UINT64_MAX);
    kernel.select_thread(main_fs);
    check(call(get_specific, 1) == 99);
    check(!call(delete_key, 1) && !call(create_key, m.slot, 0x1234) && m.key == 1);
    check(!call(get_specific, 1));
    check(!call(set_specific, 1, 42));
    kernel.select_thread(worker);
    check(!call(get_specific, 1));
    check(!call(create_key, m.slot) && m.key == 2 && !call(set_specific, 2, 7));
    kernel.retire_thread(worker);
    rejects([&] { kernel.select_thread(worker); });
    rejects([&] { kernel.retire_thread(worker); });
    check(tid() == 100000 && call(get_specific, 1) == 42 && !call(get_specific, 2));
    kernel.register_thread(worker);
    kernel.select_thread(worker);
    check(tid() == 100002 && !call(get_specific, 2));
    kernel.select_thread(main_fs);
    kernel.retire_thread(worker);
    check(tid() == 100000);
}

void thread_specific_data() {
    // AnyPS5 7251c7a8 Pthread/src/Tsd.cpp uses 512 one-based int keys.
    constexpr uint64_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x80020023;
    constexpr uint64_t pointer = 0x123456789abc;
    KeyMemory memory;
    services::FallbackKernel first(sample), second(sample);
    auto call = [&](std::string_view nid, uint64_t key, uint64_t value = 0) {
        return first.dispatch(nid, memory, {.rdi = key, .rsi = value});
    };
    for (auto key : {0u, 1u, 513u, UINT32_MAX}) {
        check(call(get_specific, key) == 0);
        check(call(set_specific, key, pointer) == invalid);
        check(call(delete_key, key) == invalid);
    }
    check(call(create_key, memory.slot) == 0 && memory.key == 1);
    check(call(get_specific, 1) == 0 && call(set_specific, 1, pointer) == 0);
    check(call(get_specific, 1) == pointer);

    // A denied key store must leave both the output and allocator unchanged.
    memory.writable = false;
    check(call(create_key, memory.slot) == fault && memory.key == 1);
    check(call(set_specific, 2, pointer) == invalid && call(get_specific, 1) == pointer);
    memory.writable = true;
    check(call(create_key, memory.slot) == 0 && memory.key == 2);
    check(call(set_specific, 2, pointer + 8) == 0);

    check(second.dispatch(create_key, memory, {.rdi = memory.slot}) == 0 && memory.key == 1);
    check(second.dispatch(get_specific, memory, {.rdi = 1}) == 0);
    check(second.dispatch(set_specific, memory, {.rdi = 1, .rsi = pointer + 16}) == 0);
    check(call(get_specific, 1) == pointer);
    check(call(delete_key, 1) == 0 && call(delete_key, 1) == invalid);
    check(call(get_specific, 1) == 0 && call(set_specific, 1, pointer) == invalid);
    check(call(create_key, memory.slot) == 0 && memory.key == 1);
    check(call(get_specific, 1) == 0 && call(get_specific, 2) == pointer + 8);
    check(second.dispatch(get_specific, memory, {.rdi = 1}) == pointer + 16);
    check(call(set_specific, 2, 0) == 0 && call(get_specific, 2) == 0);

    for (uint32_t key = 3; key <= 512; ++key)
        check(call(create_key, memory.slot) == 0 && memory.key == key);
    memory.key = UINT32_MAX;
    check(call(create_key, memory.slot) == exhausted && memory.key == UINT32_MAX);
    check(call(delete_key, 512) == 0);
    check(call(create_key, memory.slot) == 0 && memory.key == 512);
}
}

void aio_parameters() {
    struct Params final : cpu::GuestMemory {
        std::array<uint32_t, 15> words{};
        unsigned writes{};
        cpu::CopyResult read(uint64_t, std::span<uint8_t>) override { throw std::logic_error("read"); }
        cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> bytes) override {
            if (addr != 42) return cpu::CopyResult::unmapped;
            check(bytes.size() == 60 || bytes.size() == 20);
            std::memcpy(words.data(), bytes.data(), bytes.size());
            ++writes;
            return cpu::CopyResult::ok;
        }
    } m;
    services::FallbackKernel kernel;
    check(kernel.dispatch("vYU8P9Td2Zo", m, {}) == 0 && !m.writes);
    check(kernel.dispatch("nu4a0-arQis", m, {.rdi = 42}) == 0);
    check(m.words == std::array<uint32_t,15>{32,32,1,1048576,1048576,32,32,1,1048576,1048576,32,32,0,0,0});
    check(kernel.dispatch("9WK-vhNXimw", m, {.rdi = 42, .rsi = UINT32_MAX}) == 0x80020016);
    check(kernel.dispatch("9WK-vhNXimw", m, {.rdi = 42, .rcx = 1}) == 0x80020016);
    check(kernel.dispatch("9WK-vhNXimw", m, {.rdi = UINT64_MAX}) == 0x8002000e && m.writes == 1);
    check(kernel.dispatch("9WK-vhNXimw", m, {.rdi = 42, .rsi = 128, .rdx = 3, .rcx = 1,
                                           .r8 = 0x1000000, .r9 = 64}) == 0);
    check(m.writes == 2 && m.words[0] == 128 && m.words[4] == 64 && m.words[5] == 32);
}

int main() {
    scheduling();
    thread_lifecycle();
    aio_parameters();
    {
        services::FallbackKernel lane(sample, 123);
        struct Mask : cpu::GuestMemory {
            uint64_t value{};
            cpu::CopyResult read(uint64_t, std::span<uint8_t>) override { throw std::logic_error("read"); }
            cpu::CopyResult write(uint64_t a, std::span<const uint8_t> buf) override {
                check(a == 42 && buf.size() == 8);
                std::memcpy(&value, buf.data(), 8);
                return cpu::CopyResult::ok;
            }
        } m;
        auto get = [&] { return lane.dispatch("rcrVFJsQWRY", m, {.rdi = 123, .rsi = 42}); };
        check(!get() && m.value == 0x1fff);
        check(!lane.dispatch("bt3CTBKmGyI", m, {.rdi = 123, .rsi = 0x8028}));
        check(lane.dispatch("g0VTBxfJyu0", m, {}) == 3);
        check(lane.dispatch("bt3CTBKmGyI", m, {.rdi = 123, .rsi = 0x2000}) == 0x80020016);
        check(lane.dispatch("bt3CTBKmGyI", m, {.rdi = 124, .rsi = 1}) == 0x80020003);
        check(lane.dispatch("rcrVFJsQWRY", m, {.rdi = 123, .rsi = UINT64_MAX}) == 0x8002000e);
        check(!get() && m.value == 0x28);
        lane.register_thread(124);
        lane.select_thread(124);
        check(lane.dispatch("g0VTBxfJyu0", m, {}) == 3);
        check(!lane.dispatch("bt3CTBKmGyI", m, {.rdi = 124, .rsi = 0x1000}));
        check(lane.dispatch("g0VTBxfJyu0", m, {}) == 12);
        check(!get() && m.value == 0x28);
        lane.select_thread(123);
        check(!lane.dispatch("rcrVFJsQWRY", m, {.rdi = 124, .rsi = 42}) && m.value == 0x1000);
        check(lane.dispatch("g0VTBxfJyu0", m, {}) == 3);
        lane.retire_thread(124);
        check(lane.dispatch("rcrVFJsQWRY", m, {.rdi = 124, .rsi = 42}) == 0x80020003);
    }
    thread_specific_data();
    {
        KeyMemory m;
        services::FallbackKernel keys;
        check(keys.posix_key("mqULNdimTn0", m, {}) == 22);
        m.writable = false;
        check(keys.posix_key("mqULNdimTn0", m, {.rdi = m.slot}) == 14);
        m.writable = true;
        check(!keys.posix_key("mqULNdimTn0", m, {.rdi = m.slot}) && m.key == 1);
        check(!keys.dispatch(set_specific, m, {.rdi = 1, .rsi = UINT64_MAX}));
        check(keys.posix_key("0-KXaS70xy4", m, {.rdi = 1}) == UINT64_MAX);
        check(!keys.posix_key("WrOLvHU0yQM", m, {.rdi = 1, .rsi = 0x80020016}));
        check(keys.dispatch(get_specific, m, {.rdi = 1}) == 0x80020016);
        check(!keys.posix_key("6BpEZuDT7YI", m, {.rdi = 1}));
        check(keys.posix_key("WrOLvHU0yQM", m, {.rdi = 1}) == 22);
    }
    NoMemory memory;
    const cpu::Registers regs{.rdi = UINT64_MAX, .rsi = UINT64_MAX};
    services::FallbackKernel kernel(sample);
    auto query = [&](std::string_view nid) { return kernel.dispatch(nid, memory, regs); };
    constexpr auto process = "4J2sUJmuHZQ", ticks = "fgxnMeTNUtY";
    constexpr auto frequency = "BNowx2l588E", cpu_id = "g0VTBxfJyu0";
    constexpr std::array<std::string_view, 8> imports{
        process, ticks, frequency, cpu_id, create_key, delete_key, get_specific, set_specific};
    static_assert(services::fallback_kernel_nids == imports);
    check(query("EI-5-jlq2dE") == 100000);
    check(!query(process) && !query(ticks) && !query(cpu_id));
    check(query(frequency) == services::Counter::frequency());
    now += 999ns;
    check(!query(process));
    now += 1ns;
    check(query(process) == 1 && query(ticks) == query(frequency) / 1'000'000);
    now += 1499999us;
    check(query(process) == 1'500'000 && query(ticks) == query(frequency) * 3 / 2);

    services::FallbackKernel fresh(sample);
    check(!fresh.dispatch(process, memory, regs) && !fresh.dispatch(ticks, memory, regs));
    check(query("EI-5-jlq2dE") == 100000 && fresh.dispatch("EI-5-jlq2dE", memory, regs) == 100000);
    now += 1s;
    check(fresh.dispatch(process, memory, regs) == 1'000'000 && query(process) == 2'500'000);
    check(fresh.dispatch(ticks, memory, regs) == query(frequency));
    for (auto nid : {"HoLVWNanBBc", "lLMT9vJAck0", "1jfXLRVzisc", "4J2sUJmuHZQ#A#B", ""}) {
        try {
            query(nid);
            throw std::runtime_error("unexpected_kernel_success");
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_fallback_kernel");
        }
    }
}
