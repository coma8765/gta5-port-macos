#include "services/scoped_cxx.hpp"

#include <cstring>

using namespace ps5;
using services::ScopedCxx;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_cxx_test_failed");
}

void reject(std::string_view reason, auto fn) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::runtime_error("missing_scoped_cxx_stop");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint64_t, 512> words{};
    uint64_t bias{};
    bool writable = true;
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (addr < bias) return cpu::CopyResult::unmapped;
        addr -= bias;
        if (addr > sizeof(words) || out.size() > sizeof(words) - addr) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), reinterpret_cast<uint8_t*>(words.data()) + addr, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (addr < bias) return cpu::CopyResult::unmapped;
        addr -= bias;
        if (addr > sizeof(words) || in.size() > sizeof(words) - addr) return cpu::CopyResult::unmapped;
        std::memcpy(reinterpret_cast<uint8_t*>(words.data()) + addr, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};

// Minimal synthetic libc with a single protected function export.
std::vector<uint8_t> fixture() {
    std::vector<uint8_t> bytes(4096);
    auto put = [&](size_t pos, auto value) { std::memcpy(bytes.data() + pos, &value, sizeof(value)); };
    put(0, uint64_t{0x09010102464c457f});
    bytes[8] = 2;
    put(16, uint16_t{0xfe18});
    bytes[18] = 62;
    bytes[20] = 1;
    bytes[32] = 64;
    bytes[52] = 64;
    bytes[54] = 56;
    bytes[56] = 2;
    auto segment = [&](size_t pos, uint32_t kind, uint32_t flags, uint64_t at, uint64_t size) {
        put(pos, kind);
        put(pos + 4, flags);
        put(pos + 8, at);
        put(pos + 16, at);
        put(pos + 32, size);
        put(pos + 40, size);
    };
    segment(64, 1, 5, 0, bytes.size());
    segment(120, 2, 4, 256, 9 * 16);
    constexpr char names[] = "\0libc.prx\0bzQExy189ZI#D#A\0libc";
    std::memcpy(bytes.data() + 512, names, sizeof(names));
    put(256, std::array<uint64_t, 18>{5, 512, 10, sizeof(names), 6, 640, 11, 24, 14, 1, 4, 768,
                                    0x61000043, (257ull << 32) | 26,
                                    0x61000047, (0x30001ull << 32) | 26, 0, 0});
    put(768, std::array<uint32_t, 5>{1, 2, 1, 0, 0});
    bytes[664] = 10;
    bytes[668] = 0x12;
    bytes[669] = 3;
    bytes[670] = 1;
    put(672, uint64_t{1024});
    bytes[680] = 1;
    bytes[1024] = 0xc3;
    return bytes;
}
}

int main() {
    Memory memory;
    loader::Plan plan;
    auto& image = plan.modules.emplace_back();
    image.bias = 0x8000;
    image.module.segments.push_back({0, 0x1000, 128, 256, 5});
    constexpr uint64_t code = 0x9000, hook = 0xa000;
    auto file = fixture();
    ScopedCxx cxx(plan, file, hook);
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return cxx.dispatch(nid, memory, {.rax = 42, .rdi = a, .rsi = b, .rdx = c});
    };
    check(call("bzQExy189ZI") == 42 && !cxx.pending_initializer());
    file[1024] = 0x90;
    reject("unsupported_scoped_init_env", [&] { ScopedCxx bad(plan, file); });
    check(!call("8G2LB+A3rzg") && !cxx.exit_count());
    check(!call("8G2LB+A3rzg", hook));
    check(!call("tsvEmnenz48", code, 21, 1));
    check(!call("tsvEmnenz48", code + 1, 22, 2));
    check(!call("tsvEmnenz48", code + 2, 23, 1));
    for (auto pc : {code - 1, code + 128, hook, uint64_t{0}})
        reject("invalid_scoped_exit_callback", [&] { call("tsvEmnenz48", pc); });
    check(cxx.exit_count() == 4 && !cxx.take_exit(3));
    auto last = cxx.take_exit(1).value();
    check(last.callback == code + 2 && last.argument == 23 && last.dso == 1 && last.takes_argument);
    check(cxx.take_exit()->argument == 22 && cxx.take_exit()->argument == 21);
    auto plain = cxx.take_exit().value();
    check(plain.callback == hook && !plain.takes_argument && !cxx.take_exit());
    {
        loader::Plan plugin;
        auto& owner = plugin.modules.emplace_back();
        owner.bias = 0x20000;
        owner.module.segments = {{0, 0x1000, 128, 256, 5}, {0, 0x2000, 128, 256, 7}};
        const auto text = owner.bias + 0x1000;
        auto add = [&](uint64_t pc) {
            return cxx.dispatch(services::cxa_atexit_nid, memory, {.rdi = pc, .rdx = 9}, &owner);
        };
        reject("invalid_scoped_exit_callback", [&] { add(text); });
        cxx.attach_plugin(plugin);
        for (auto pc : {text - 1, text + 128, text + 0x1000})
            reject("invalid_scoped_exit_callback", [&] { add(pc); });
        check(!call(services::cxa_atexit_nid, code, 21, 9) && !add(text + 127));
        reject("pending_plugin_exit", [&] { cxx.detach_plugin(plugin, false); });
        check(cxx.exit_count() == 2 && cxx.finalize_next(9, [&](const auto& record) {
            check(record.callback == text + 127);
        }));
        cxx.detach_plugin(plugin, false);
        reject("invalid_scoped_exit_callback", [&] { add(text); });
        cxx.attach_plugin(plugin);
        check(!add(text));
        cxx.detach_plugin(plugin, true);
        check(cxx.exit_count() == 1 && cxx.take_exit()->callback == code);
    }

    for (size_t i = 0; i < ScopedCxx::exit_limit; ++i) check(!call("tsvEmnenz48", code));
    reject("scoped_exit_limit", [&] { call("8G2LB+A3rzg", code); });

    constexpr auto acquire = "3GPpjQdAMTw", release = "9rAeANT2tyE", abort_guard = "2emaaluWzUw";
    // Relocate the same BSS fixture and exercise each caller on the
    // same guest memory. Failed writes must never claim guard ownership.
    for (uint64_t bias : {0x200000ull, 0x174000000ull}) {
        Memory moved;
        moved.bias = bias;
        const auto slot = bias + 24;
        auto invoke = [&](auto nid) {
            return cxx.dispatch(nid, moved, {.fs = 1, .rax = 42, .rdi = slot});
        };
        services::StaticGuard pinned;
        services::ContinuingStaticGuards continuing;
        moved.writable = false;
        reject("invalid_scoped_cxx_write", [&] { invoke(acquire); });
        reject("invalid_scoped_cxx_write", [&] { pinned.acquire(moved, slot); });
        check(!moved.words[3]);
        moved.writable = true;
        check(invoke(acquire) == 1 && moved.words[3] == 0x100);
        check(invoke(abort_guard) == 42 && !moved.words[3]);
        check(pinned.acquire(moved, slot) == 1 && moved.words[3] == 0x100);
        check(!pinned.release(moved, slot) && moved.words[3] == 1);
        check(!invoke(acquire));
        check(!continuing.call(moved, slot, true, bias, bias + 32));
        check(continuing.call(moved, bias, true, bias, bias + 32) == 1);
        check(!continuing.call(moved, bias, false, bias, bias + 32) && moved.words[0] == 1);
    }
    memory.words[1] = 0xab0000;
    check(call(acquire, 8) == 1 && memory.words[1] == 0xab0100);
    reject("scoped_guard_busy", [&] { call(acquire, 8); });
    check(call(acquire, 16) == 1);
    reject("invalid_scoped_guard_owner", [&] { call(release, 8); });
    call(abort_guard, 16);
    check(memory.words[2] == 0 && call(acquire, 16) == 1);
    memory.writable = false;
    reject("invalid_scoped_cxx_write", [&] { call(release, 16); });
    memory.writable = true;
    check(call(release, 16) == 42);
    check(call(release, 8) == 42);
    check(memory.words[1] == 0xab0001 && !call(acquire, 8));
    reject("invalid_scoped_cxx_read", [&] { call(acquire, UINT64_MAX); });

    // Two worker initializers may complete in acquisition order. Each
    // worker still has to release its own innermost guard first.
    auto worker = [&](std::string_view nid, uint64_t address, uint64_t fs) {
        return cxx.dispatch(nid, memory, {.fs = fs, .rdi = address});
    };
    check(worker(acquire, 640, 1) == 1 && worker(acquire, 648, 2) == 1);
    reject("scoped_lock_wait", [&] { worker(acquire, 640, 2); });
    reject("invalid_scoped_guard_owner", [&] { worker(release, 648, 1); });
    reject("invalid_scoped_guard_owner", [&] { worker(abort_guard, 640, 2); });
    check(memory.words[80] == 0x100 && memory.words[81] == 0x100);
    worker(release, 640, 1);
    check(!worker(acquire, 640, 2) && memory.words[81] == 0x100);
    worker(abort_guard, 648, 2);
    check(worker(acquire, 648, 1) == 1);
    worker(release, 648, 1);

    for (size_t i = 0; i < 64; ++i) check(call(acquire, 1024 + 8 * i) == 1);
    reject("scoped_guard_busy", [&] { call(acquire, 1536); });
    check(!memory.words[192]);
    for (size_t i = 64; i; --i) call(abort_guard, 1024 + 8 * (i - 1));

    constexpr auto init = "YaHc3GS7y7g", lock = "iS4aWbUonl0", unlock = "gTuXQwP9rrs", destroy = "5Lf51jvohTQ";
    reject("unsupported_scoped_mutex_type", [&] { call(init, 24, 0x202); });
    memory.writable = false;
    reject("invalid_scoped_cxx_write", [&] { call(init, 24, 2); });
    memory.writable = true;
    check(!call(init, 24, 2) && !call(lock, 24) && call(lock, 24) == 3);
    memory.words[4] = memory.words[3];
    reject("invalid_scoped_mutex", [&] { call(lock, 32); });
    reject("scoped_mutex_locked", [&] { call(destroy, 24); });
    check(!call(unlock, 24));
    call(destroy, 24);
    reject("invalid_scoped_mutex", [&] { call(lock, 24); });
    check(!call(init, 24, 1) && memory.words[3] != memory.words[4]);
    memory.words[3] = memory.words[4];
    reject("invalid_scoped_mutex", [&] { call(lock, 24); });
    for (auto nid : {"XwLA5cTHjt4", "lKEN2IebgJ0", "XXXXXXXXXXX"})
        reject("unsupported_scoped_cxx", [&] { call(nid); });

    ScopedCxx process(plan, 128);
    auto env = [&] { return process.dispatch("bzQExy189ZI", memory, {.rax = 77}); };
    reject("invalid_scoped_process_parameters", env);
    auto& w = memory.words;
    w[16] = 0x40;
    w[17] = 0x4942524f;
    w[23] = 256;
    w[32] = 0x38;
    w[38] = 512;
    w[64] = 0x78;
    w[65] = 2;
    w[66] = code;
    w[67] = code + 1;
    w[68] = code + 128;
    reject("invalid_scoped_heap_callback", env);
    w[68] = code;
    reject("incomplete_scoped_heap_api", env);
    std::fill_n(w.begin() + 68, 10, code + 2);
    reject("scoped_heap_initializer_required", env);
    check(process.pending_initializer() == code && process.allocator_finalizer() == code + 1);
    check(process.allocator_callbacks().back() == code + 2);
    reject("invalid_scoped_heap_return", [&] { process.complete_initializer(code + 1); });
    process.complete_initializer(code);
    check(env() == 77 && !process.pending_initializer());
}
