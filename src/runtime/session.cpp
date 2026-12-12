#include "runtime/session.hpp"
#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>

namespace ps5::runtime {
namespace {
constexpr uint64_t page = 4096, tls_base = 0x60000000;
constexpr unsigned rx = 5, rw = 6;
constexpr std::string_view dependency = "libfixture.so";

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

template<class T>
void write_value(cpu::Engine& engine, uint64_t address, T value) {
    static_assert(std::endian::native == std::endian::little);
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

void install(cpu::Engine& engine, uint64_t address, uint64_t size, unsigned flags,
             std::span<const uint8_t> data) {
    auto base = address & ~(page - 1);
    require(size && size <= page - (address - base) && data.size() <= size,
            "unexpected fixture segment size");
    engine.map(base, page, flags);
    if (!data.empty()) engine.write(address, data);
    if (size > data.size()) engine.write(address + data.size(), Bytes(size - data.size()));
}

std::span<const uint8_t> contents(const Bytes& file, const loader::Segment& s) {
    require(s.offset <= file.size() && s.filesz <= file.size() - s.offset,
            "invalid fixture file range");
    return std::span(file).subspan(s.offset, s.filesz);
}

// A tick is one bounded dispatch. Only a budget yield requeues the runnable thread.
Observation execute(cpu::Engine& engine, Fixture fixture, uint64_t entry, uint64_t target) {
    loader::Stack stack;
    engine.map(stack.pointer & ~(page - 1), page, rw);
    write_value(engine, stack.pointer, stack.words);
    const bool b = fixture == Fixture::B;
    const uint64_t fs = b ? tls_base : 0;
    auto thread = engine.create({entry, stack.pointer, fs});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    unsigned ticks = 0;
    auto dispatch = [&](cpu::Reason expected, uint64_t stop = 0) {
        while (ticks < 32 && std::chrono::steady_clock::now() < deadline) {
            ++ticks;
            auto exit = engine.run(thread, 2, deadline, stop);
            if (exit.reason == cpu::Reason::budget) continue;
            require(exit.reason == expected, "unexpected CPU exit: " + exit.detail);
            require(exit.state.rsp == stack.pointer && exit.state.fs == fs,
                    "fixture stack or TLS base changed");
            return exit.state;
        }
        engine.cancel();
        throw std::runtime_error("fixture dispatch limit");
    };

    auto trap = dispatch(cpu::Reason::service);
    require(trap.rip == entry + (b ? 18 : 9), "unexpected service PC");
    Observation result{b ? "test.error" : "test.sum", trap.rip, trap.rsp, trap.fs,
                       uint32_t(trap.rax), std::nullopt, ticks, ticks};
    if (b) {
        engine.set_r11(thread, target);
        // Stop at B's final RET, after the caller copies the service result into EDI.
        auto caller = dispatch(cpu::Reason::stopped, entry + 23);
        require(caller.rip == entry + 23, "unexpected caller PC");
        result.caller_result = std::bit_cast<int32_t>(uint32_t(caller.rdi));
        result.ticks = ticks;
    }
    return result;
}
}

Observation run_raw(Fixture fixture, const Bytes& text, const Bytes& service_text) {
    // Addresses and initial data from the pinned fixture assembly and linker layout.
    // No module inspection, relocation plan or symbol lookup on this path.
    bool b = fixture == Fixture::B;
    require(text.size() == (b ? 24 : 10) && service_text.size() == (b ? 8 : 0),
            "unexpected raw fixture size");
    auto engine = cpu::unicorn();
    uint64_t entry = b ? 0x8012a8 : 0x400000;
    install(*engine, entry, text.size(), rx, text);
    if (b) {
        engine->map(tls_base, page, rw);
        write_value(*engine, tls_base, uint32_t{4});
        engine->map(0x803000, page, rw);
        write_value(*engine, 0x8033a8, uint64_t{0x8033b0});
        write_value(*engine, 0x8033b0, uint32_t{9});
        install(*engine, 0x50001250, service_text.size(), rx, service_text);
    }
    return execute(*engine, fixture, entry, b ? 0x50001252 : 0);
}

Observation run_loaded(Fixture fixture, const content::Tree& app, const Bytes& library) {
    const bool b = fixture == Fixture::B;
    auto metadata = content::describe(app);
    require(metadata.entry == "eboot.bin" && metadata.test_nids.size() == 1 &&
            metadata.test_nids.front() == (b ? "test.error" : "test.sum"),
            "unexpected fixture metadata");
    auto entry = app.stat(metadata.entry);
    require(entry && !entry->directory && entry->size <= 65536, "invalid fixture entry");
    auto executable = app.read(metadata.entry, 0, entry->size);
    auto plan = loader::plan(metadata.entry, [&](std::string_view name) -> std::optional<Bytes> {
        if (name == "eboot.bin") return executable;
        if (name == dependency && !library.empty()) return library;
        return std::nullopt;
    });
    if (!plan.blockers.empty()) throw std::runtime_error(plan.blockers.front());
    require(plan.modules.size() == (b ? 2 : 1), "unexpected fixture module count");
    const auto& main = plan.modules.front();
    require(main.name == "eboot.bin" && main.bias == (b ? 0x800000 : 0) &&
            main.module.tls.has_value() == b &&
            main.module.module_kind == (b ? "test_wrapper" : "elf"), "unexpected fixture layout");
    uint64_t target = 0;
    if (b) {
        // TESTWR01 stores its NUL-terminated service identifier after the 24-byte header.
        const auto& nid = metadata.test_nids.front();
        require(24 + nid.size() < main.module.elf_offset && main.module.elf_offset <= executable.size() &&
                std::string_view(reinterpret_cast<const char*>(executable.data() + 24), nid.size()) == nid &&
                executable[24 + nid.size()] == 0, "wrapper service mismatch");
        const auto& lib = plan.modules.back();
        require(lib.name == dependency && lib.bias == 0x50000000, "unexpected fixture library");
        require(lib.exports.contains("fixture_error"), "missing fixture_error export");
        auto symbol = lib.callable("fixture_error");
        require(symbol.has_value(), "incompatible_callable");
        target = *symbol;
    }
    require(plan.bindings.size() == (b ? 1 : 0), "unexpected fixture relocation count");
    for (const auto& binding : plan.bindings)
        require(binding.reason.empty() && !binding.deferred && binding.type == 8,
                "unsupported fixture relocation");

    auto engine = cpu::unicorn();
    for (const auto& mapping : plan.modules) {
        const auto& file = mapping.name == "eboot.bin" ? executable : library;
        for (const auto& s : mapping.module.segments)
            if (s.memsz) install(*engine, mapping.bias + s.vaddr, s.memsz, s.flags, contents(file, s));
    }
    for (const auto& binding : plan.bindings)
        write_value(*engine, binding.target, binding.value);
    if (auto tls = main.module.tls)
        install(*engine, tls_base, tls->memsz, rw, contents(executable, *tls));
    return execute(*engine, fixture, main.bias + main.module.entry, target);
}
}
