#include "runtime/generated_startup.hpp"
#include "runtime/session.hpp"
#include "runtime/startup.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
namespace {
constexpr uint64_t page = 4096, top = 0x7fff0000, tls = 0x60000000, landing = 0x70000000;
constexpr unsigned rw = 6, rx = 5;
using Word = std::array<uint8_t, 8>;
static_assert(std::endian::native == std::endian::little);

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void store(cpu::Engine& engine, uint64_t address, uint64_t value) {
    require(engine.memory().write(address, std::bit_cast<Word>(value)) == cpu::CopyResult::ok,
            "startup_write_denied");
}

uint64_t arguments(cpu::Engine& engine, std::span<const std::string> argv) {
    // Lower page reserved for call frames. Empty envp and AT_NULL follow argv.
    engine.map(top - 2 * page, 2 * page, rw);
    require(argv.size() <= 128, "argument_limit");
    std::vector<uint64_t> words(argv.size() + 5);
    words[0] = argv.size();
    uint64_t cursor = top;
    for (size_t i = 0; i < argv.size(); ++i) {
        const auto& arg = argv[i];
        require(arg.size() < cursor - (top - page) && arg.find('\0') == arg.npos, "invalid_argument");
        cursor -= arg.size() + 1;
        engine.write(cursor, {reinterpret_cast<const uint8_t*>(arg.c_str()), arg.size() + 1});
        words[1 + i] = cursor;
    }
    auto sp = (cursor - words.size() * 8) & ~uint64_t{15};
    require(sp >= top - page, "argument_limit");
    for (size_t i = 0; i < words.size(); ++i) store(engine, sp + i * 8, words[i]);
    return sp;
}

std::vector<uint64_t> constructors(cpu::Engine& engine, const loader::Plan& plan) {
    std::vector<uint64_t> calls;
    for (const auto& name : plan.initialization) {
        const auto& image = *std::find_if(plan.modules.begin(), plan.modules.end(),
                                         [&](const auto& m) { return m.name == name; });
        const auto& m = image.module;
        auto append = [&](uint64_t address) {
            require(calls.size() < 128, "initializer_limit");
            require(std::any_of(m.segments.begin(), m.segments.end(), [&](auto s) {
                const auto base = image.bias + s.vaddr;
                return (s.flags & 1) && address >= base && address - base < s.filesz;
            }), "invalid_initializer");
            calls.push_back(address);
        };
        if (m.init) append(image.bias + *m.init);
        if (!m.init_array) continue;
        for (uint64_t offset = 0; offset < m.init_array_size; offset += 8) {
            Word bytes{};
            require(engine.memory().read(image.bias + *m.init_array + offset, bytes)
                    == cpu::CopyResult::ok, "initializer_read_denied");
            append(std::bit_cast<uint64_t>(bytes));
        }
    }
    return calls;
}
}

unsigned start_generated(cpu::Engine& engine, const GeneratedImages& files,
                         std::span<const std::string> argv,
                         std::chrono::steady_clock::time_point deadline) {
    require(!argv.empty(), "missing_argv");
    auto plan = loader::plan(argv.front(), [&](std::string_view name)
                             -> std::optional<std::vector<uint8_t>> {
        if (auto it = files.find(name); it != files.end()) return it->second;
        return std::nullopt;
    });
    if (auto blockers = startup_blockers(plan); !blockers.empty())
        throw std::runtime_error(blockers.front());
    const auto& main = plan.modules.front();
    uint64_t remaining = 16u << 20;
    for (const auto& image : plan.modules) {
        const auto& m = image.module;
        require(m.module_kind == "elf" && (m.elf_type == 2 || m.elf_type == 3) && !m.abi,
                "unsupported_startup_abi");
        require(&image == &main || !m.tls, "dependency_tls_unsupported");
        auto file = std::span(files.at(image.name));
        for (const auto& s : m.segments) {
            if (!s.memsz) continue;
            const auto address = image.bias + s.vaddr;
            const auto base = address & ~(page - 1);
            const auto size = (address - base + s.memsz + page - 1) & ~(page - 1);
            require(size <= remaining, "startup_mapping_limit");
            remaining -= size;
            // Shared pages are rejected by the engine, never widened to RWX.
            engine.map(base, size, s.flags);
            engine.write(address, file.subspan(s.offset, s.filesz));
            if (s.memsz > s.filesz)
                engine.write(address + s.filesz, std::vector<uint8_t>(s.memsz - s.filesz));
        }
    }
    for (const auto& b : plan.bindings) {
        require(!b.deferred && b.reason.empty(), "unresolved_startup_binding");
        store(engine, b.target, b.value);
    }
    uint64_t fs = 0;
    if (auto t = main.module.tls) {
        require(t->memsz <= page && t->align <= page, "unsupported_startup_tls");
        fs = tls;
        std::vector<uint8_t> block(t->memsz);
        // Copy the relocated template. The tbss tail is zero even when its
        // virtual range overlaps bytes belonging to another ELF section.
        if (t->filesz) engine.read(main.bias + t->vaddr, std::span(block).first(t->filesz));
        engine.map(fs, page, rw);
        engine.write(fs, block);
    }
    const auto sp = arguments(engine, argv);
    const auto calls = constructors(engine, plan);
    // Synthetic ABI uses fresh registers for each call and entry. Only memory,
    // including the TLS block, survives a constructor's successful return.
    engine.map(landing, page, rx);
    for (auto address : calls) {
        store(engine, sp - 8, landing);
        auto thread = engine.create({address, sp - 8, fs});
        Session session(engine, std::array{thread}, 128, 32, deadline);
        auto exit = session.dispatch({}, landing).exit;
        if (exit.reason != cpu::Reason::stopped)
            throw std::runtime_error("initializer_failed:" + exit.detail);
        require(exit.state.rip == landing && exit.state.rsp == sp && exit.state.fs == fs,
                "invalid_initializer_return");
    }
    return engine.create({main.bias + main.module.entry, sp, fs, 0, sp});
}
}
