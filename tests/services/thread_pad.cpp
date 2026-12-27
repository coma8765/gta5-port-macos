#include "services/thread_pad.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
constexpr uint64_t pad = 32, output = 80, vtable = 96, entry = 0x4800, child = 0x100004000;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes;
    uint64_t denied{}, readable{128};

    Memory() {
        bytes.fill(0xa5);
        put(pad, vtable);
        put(vtable, entry);
    }

    void put(uint64_t pos, uint64_t value) { std::memcpy(bytes.data() + pos, &value, 8); }
    uint64_t get(uint64_t pos) const {
        uint64_t value;
        std::memcpy(&value, bytes.data() + pos, 8);
        return value;
    }

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > readable || out.size() > readable - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address > bytes.size() || in.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        if (denied >= address && denied - address < in.size())
            return cpu::CopyResult::protected_access;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void reject(const Memory& memory, std::string_view reason, auto call) {
    auto before = memory.bytes;
    try {
        call();
    } catch (const std::runtime_error& e) {
        require(before == memory.bytes, "rejected operation changed guest state");
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("invalid handshake accepted");
}

void bindings() {
    struct Import {
        const char* name;
        bool (*accepts)(const loader::Binding&, uint64_t);
    };
    constexpr Import imports[]{
        {"dGYo9mE8K2A#D#E", thread_pad_construct_binding},
        {"xZqiZvmcp9k#D#E", thread_pad_launch_binding},
        {"a-z7wxuYO2E#D#E", thread_pad_release_binding},
        {"gjLRZgfb3i0#D#E", thread_pad_destroy_binding}
    };
    for (auto& item : imports) {
        loader::Binding b;
        b.symbol = item.name;
        b.type = 7;
        b.value = entry;
        b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, entry};
        b.decision = loader::BindingDecision::bound;
        for (auto& candidate : imports)
            require(candidate.accepts(b, entry) == (&candidate == &item), "wrong pad method");
        require(!item.accepts(b, entry + 1), "wrong trap");
        b.deferred = true;
        require(!item.accepts(b, entry), "deferred method");
        b.deferred = false;
        b.required.module = b.selected->identity.module = "libkernel.prx";
        require(!item.accepts(b, entry), "wrong pad module");
    }
}
}

int main() {
    bindings();
    Memory tls;
    tls.put(8, 8);
    tls.put(16, 16);
    require(current_thread_id(tls, 8) == 8 && current_thread_id(tls, 16) == 16, "thread identity");
    tls.put(16, 8);
    for (auto fs : {0, 16, 121})
        reject(tls, "invalid_thread_self", [&] { current_thread_id(tls, fs); });
    Memory m;
    ThreadPad p, other;
    auto launch = [&] { return p.begin_launch(m, pad, output, child, entry); };
    reject(m, "thread_pad_invalid_launch", launch);
    for (auto address : std::array<uint64_t, 3>{0, 1, UINT64_MAX - 7})
        reject(m, "thread_pad_unreadable", [&] { p.construct(m, address); });
    m.readable = pad + 31;
    reject(m, "thread_pad_unreadable", [&] { p.construct(m, pad); });
    m.readable = pad + 32;
    m.denied = pad + 24;
    reject(m, "thread_pad_unwritable", [&] { p.construct(m, pad); });
    require(!p.active(), "failed construction active");
    m.denied = pad + 25;
    p.construct(m, pad);
    m.readable = 128;
    const auto condition = m.get(pad + 8), mutex = m.get(pad + 16);
    require(p.active() && condition && mutex && condition != mutex && !m.bytes[pad + 24], "ctor state");
    require(m.get(pad) == vtable && m.get(pad + 25) == 0xa5a5a5a5a5a5a5a5ull, "vptr or tail changed");
    reject(m, "thread_pad_busy", [&] { p.construct(m, pad); });
    reject(m, "thread_pad_invalid_release", [&] { p.child_release(m, pad, child); });
    reject(m, "thread_pad_wrong_owner", [&] { p.begin_launch(m, pad + 8, output, child, entry); });
    reject(m, "thread_pad_invalid_launch", [&] { p.begin_launch(m, pad, output, 0, entry); });
    reject(m, "thread_pad_invalid_entry", [&] { p.begin_launch(m, pad, output, child, entry + 1); });
    reject(m, "thread_pad_overlap", [&] { p.begin_launch(m, pad, pad + 24, child, entry); });
    reject(m, "thread_pad_invalid_slot", [&] { p.begin_launch(m, pad, 128, child, entry); });
    m.put(pad, 128);
    reject(m, "thread_pad_invalid_slot", launch);
    m.put(pad, vtable);
    m.put(pad + 8, mutex);
    reject(m, "thread_pad_corrupt", launch);
    m.put(pad + 8, condition);
    m.denied = output + 7;
    reject(m, "thread_pad_output_unwritable", launch);
    m.denied = 0;
    require(p.launch_entry(m, pad, output) == entry && !p.waiting(), "resolve without launching");
    require(launch() == entry && p.waiting() && m.get(output) == child, "launch entry or child");
    reject(m, "thread_pad_invalid_launch", launch);
    reject(m, "thread_pad_invalid_destroy", [&] { p.destroy(m, pad); });
    reject(m, "thread_pad_not_released", [&] { p.finish_launch(m, pad); });
    reject(m, "thread_pad_invalid_release", [&] { other.child_release(m, pad, child); });
    reject(m, "thread_pad_invalid_release", [&] { p.child_release(m, pad, child + 1); });
    m.put(output, 0);
    reject(m, "thread_pad_output_changed", [&] { p.child_release(m, pad, child); });
    m.put(output, child);
    m.denied = pad + 24;
    reject(m, "thread_pad_unwritable", [&] { p.child_release(m, pad, child); });
    m.denied = 0;
    p.child_release(m, pad, child);
    require(p.released() && m.bytes[pad + 24] == 1, "child failed to signal");
    reject(m, "thread_pad_invalid_release", [&] { p.child_release(m, pad, child); });
    reject(m, "thread_pad_invalid_destroy", [&] { p.destroy(m, pad); });
    m.bytes[pad + 24] = 0;
    reject(m, "thread_pad_corrupt", [&] { p.finish_launch(m, pad); });
    m.bytes[pad + 24] = 1;
    p.finish_launch(m, pad);
    reject(m, "thread_pad_not_released", [&] { p.finish_launch(m, pad); });
    m.denied = pad + 23;
    reject(m, "thread_pad_unwritable", [&] { p.destroy(m, pad); });
    m.denied = 0;
    p.destroy(m, pad);
    require(!p.active() && !m.get(pad + 8) && !m.get(pad + 16) && m.get(output) == child,
            "destroyed pad retained handles or consumed worker");
    reject(m, "thread_pad_invalid_destroy", [&] { p.destroy(m, pad); });
    p.construct(m, pad);
    require(m.get(pad + 8) != condition && m.get(pad + 16) != mutex && !m.bytes[pad + 24],
            "reused stale synchronization state");
    p.destroy(m, pad);
}
