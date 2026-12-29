#include "loader/initializers.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/startup.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
namespace {
constexpr uint64_t page = 4096;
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

// Visit only adjacent words together. Never copy through gaps or rewrite
// unrelated bytes. Replaying the same walk avoids an undo address per word.
constexpr size_t batch_words = page / sizeof(Word);
template<class Visit>
void compact_batches(const loader::Plan& plan, Visit visit) {
    for (const auto& image : plan.modules) {
        if (!image.module.compact_relative) continue;
        auto rest = std::span(image.module.relative);
        while (!rest.empty()) {
            size_t n = 1;
            while (n < rest.size() && n < batch_words && rest[n].vaddr == rest[0].vaddr + n * 8)
                ++n;
            if (!visit(image.bias + rest.front().vaddr, image.bias, rest.first(n))) return;
            rest = rest.subspan(n);
        }
    }
}

void relocate_compact(cpu::GuestMemory& memory, const loader::Plan& plan) {
    // Readability does not prove writability. Snapshot all compact targets
    // before the first store. GuestMemory rejects a failed copy in full.
    std::vector<uint8_t> undo;
    for (const auto& image : plan.modules)
        if (image.module.compact_relative)
            undo.resize(undo.size() + image.module.relative.size() * sizeof(Word));
    size_t offset = 0;
    compact_batches(plan, [&](uint64_t target, uint64_t, auto batch) {
        auto bytes = std::span(undo).subspan(offset, batch.size() * sizeof(Word));
        require(memory.read(target, bytes) == cpu::CopyResult::ok, "startup_read_denied");
        offset += bytes.size();
        return true;
    });

    size_t committed = 0;
    std::array<uint64_t, batch_words> values;
    try {
        compact_batches(plan, [&](uint64_t target, uint64_t bias, auto batch) {
            // Match the linker's modulo-2^64 B + A semantics.
            for (size_t i = 0; i < batch.size(); ++i) values[i] = batch[i].value(bias);
            const auto bytes = batch.size() * sizeof(Word);
            require(memory.write(target, {reinterpret_cast<const uint8_t*>(values.data()), bytes}) ==
                    cpu::CopyResult::ok, "startup_write_denied");
            committed += bytes;
            return true;
        });
    } catch (...) {
        offset = 0;
        compact_batches(plan, [&](uint64_t target, uint64_t, auto batch) {
            if (offset == committed) return false;
            auto bytes = std::span(undo).subspan(offset, batch.size() * sizeof(Word));
            require(memory.write(target, bytes) == cpu::CopyResult::ok, "startup_rollback_failed");
            offset += bytes.size();
            return true;
        });
        throw;
    }
}

// The engine rejects overlapping mappings. Keep the same page-rounded
// intervals for first-fit placement of the synthetic process's own pages.
struct Layout {
    std::map<uint64_t, uint64_t> ranges;

    uint64_t reserve(uint64_t base, uint64_t size) {
        for (auto [start, end] : ranges) {
            if (base + size <= start) break;
            base = std::max(base, end);
        }
        require(base <= (1ull << 47) - size, "startup_address_limit");
        ranges.emplace(base, base + size);
        return base;
    }
};

uint64_t arguments(cpu::Engine& engine, std::span<const std::string> argv, uint64_t top) {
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

}

std::vector<Constructor> startup_constructors(cpu::Engine& engine, const loader::Plan& plan,
                                              std::span<const loader::ModuleStartup> steps, bool finalize) {
    std::map<std::string_view, const loader::Mapping*> images;
    std::map<uint64_t, const loader::Binding*> writes;
    for (const auto& image : plan.modules) images.emplace(image.name, &image);
    for (const auto& b : plan.bindings) writes.emplace(b.target, &b);

    std::vector<Constructor> calls;
    std::set<uint64_t> scheduled;
    auto append = [&](const loader::Mapping& owner, uint64_t address) {
        require(calls.size() < 128, "initializer_limit");
        require(std::ranges::any_of(owner.module.segments, [&](auto s) {
            const auto base = owner.bias + s.vaddr;
            return (s.flags & 1) && address >= base && address - base < s.filesz;
        }), "invalid_initializer");
        // Direct and relative targets can lack a dynamic symbol. Reject
        // known object storage unless a validated function starts here too.
        const auto offset = address - owner.bias;
        const bool data = std::ranges::any_of(owner.module.symbols, [&](const auto& sym) {
            return sym.section && sym.section < 0xff00 && (sym.info & 15) == 1 &&
                   (offset == sym.value || (offset > sym.value && offset - sym.value < sym.size));
        });
        if (data) {
            require(std::ranges::any_of(owner.functions, [&](const auto& name) {
                return owner.callable(name) == address;
            }), "invalid_initializer");
        }
        // Resolve aliases after relocation, including cross-module references.
        require(scheduled.insert(address).second, "duplicate_initializer");
        calls.push_back({address, owner.name});
    };
    for (const auto& step : steps) {
        if (step.owner == loader::InitializerOwner::none) continue;
        require(step.owner == loader::InitializerOwner::loader, "unexpected_initializer_owner");
        const auto& image = plan.modules.at(step.index);
        const auto& m = image.module;
        const auto direct = finalize ? m.fini : m.init;
        const auto array = finalize ? m.fini_array : m.init_array;
        const auto size = finalize ? m.fini_array_size : m.init_array_size;
        if (direct) append(image, image.bias + *direct);
        if (!array) continue;
        for (uint64_t offset = 0; offset < size; offset += 8) {
            const auto slot = image.bias + *array + offset;
            Word bytes{};
            require(engine.memory().read(slot, bytes) == cpu::CopyResult::ok,
                    "initializer_read_denied");
            const auto address = std::bit_cast<uint64_t>(bytes);
            if (m.compact_relative) {
                // Preflight excluded partial overlaps and competing bindings.
                const auto it = std::ranges::lower_bound(m.relative, slot - image.bias, {},
                                                         &loader::Relative::vaddr);
                if (it != m.relative.end() && it->vaddr == slot - image.bias) {
                    require(address == it->value(image.bias), "invalid_initializer");
                    append(image, address);
                    continue;
                }
            }
            // Partial writes must not turn a symbol relocation into an
            // apparently unrelocated pointer. Each binding writes 8 bytes.
            auto it = writes.lower_bound(slot >= 7 ? slot - 7 : 0);
            if (it == writes.end() || it->first >= slot + 8) {
                append(image, address);
                continue;
            }
            const auto& b = *it->second;
            require(b.target == slot && b.value == address, "invalid_initializer");
            if (b.decision == loader::BindingDecision::relative) {
                append(image, address);
                continue;
            }
            require(b.decision == loader::BindingDecision::bound && b.selected &&
                    b.selected->source == loader::ProviderSource::guest &&
                    b.selected->identity.kind == loader::SymbolKind::function &&
                    b.selected->address == address, "invalid_initializer");
            require(images.contains(b.provider), "invalid_initializer");
            const auto& owner = *images.at(b.provider);
            require(owner.callable(b.symbol) == address, "invalid_initializer");
            append(owner, address);
        }
    }
    if (finalize) std::ranges::reverse(calls);
    return calls;
}

void relocate(cpu::Engine& engine, const loader::Plan& plan, PreparedStartup& startup,
              std::span<const uint64_t> verified_data, uint64_t tls_resolver,
              const std::set<uint64_t>* scoped_traps) {
    if (auto blockers = startup_blockers(plan, tls_resolver); !blockers.empty())
        throw std::runtime_error(blockers.front());
    // Compact validation and rollback must also leave service metadata intact.
    const bool compact = std::ranges::any_of(plan.modules, [](const auto& image) {
        return image.module.compact_relative;
    });
    decltype(startup.targets) staged_targets;
    decltype(startup.function_slots) staged_slots;
    if (compact) {
        staged_targets = startup.targets;
        staged_slots = startup.function_slots;
    }
    auto& targets = compact ? staged_targets : startup.targets;
    auto& slots = compact ? staged_slots : startup.function_slots;
    // Reserve all typed targets first so lazy placement is independent of
    // relocation order. Never share a trap inherited from an earlier plan.
    const bool share_tls = tls_resolver && !targets.contains(tls_resolver);
    const bool scoped = scoped_traps && startup.origin == gpu::Origin::live && targets.empty();
    for (const auto& b : plan.bindings) {
        if (!b.selected || b.selected->source != loader::ProviderSource::runtime) continue;
        const auto& provider = *b.selected;
        const auto& id = provider.identity;
        if (id.kind == loader::SymbolKind::data &&
            std::ranges::find(verified_data, provider.address) != verified_data.end())
            continue;
        require(id.kind == loader::SymbolKind::function && b.value == provider.address,
                "unsupported_runtime_binding");
        if (b.type == 6 && !b.addend && !b.deferred && b.decision == loader::BindingDecision::bound)
            slots.emplace(b.target, provider.address);
        auto [it, added] = targets.emplace(provider.address, &b);
        if (!added) {
            const auto& prior = it->second->selected->identity;
            // Scoped imports encode library and module IDs local to each ELF.
            // The catalog has independently qualified both suffixes and PCs.
            const bool same = it->second->module == b.module && id.identifier == prior.identifier;
            const bool alias = scoped && scoped_traps->contains(provider.address) &&
                it->second->module != b.module && id.identifier.size() == 15 && prior.identifier.size() == 15 &&
                id.identifier.compare(0, 11, prior.identifier, 0, 11) == 0;
            require((same || alias || (share_tls && provider.address == tls_resolver)) &&
                    id.module == prior.module && id.abi == prior.abi &&
                    id.version == prior.version && id.kind == prior.kind,
                    "ambiguous_trap");
            // A GLOB_DAT reference and a PLT slot can share a function.
            // Keep the call slot for the boundary report in either order.
            if (b.type == 7) it->second = &b;
        }
    }

    // Track whole page-rounded ranges, including zero-fill. Never place a
    // lazy trap inside a later page of a multi-page segment.
    std::map<uint64_t, uint64_t> occupied;
    for (const auto& image : plan.modules)
        for (const auto& s : image.module.segments) {
            if (!s.memsz) continue;
            const auto start = image.bias + s.vaddr;
            occupied.emplace((start + s.memsz + page - 1) & ~(page - 1), start & ~(page - 1));
        }
    for (auto address : verified_data) {
        const auto base = address & ~(page - 1);
        occupied.emplace(base + page, base);
    }
    if (compact) relocate_compact(engine.memory(), plan);
    uint64_t next = 0x71000000;
    for (const auto& b : plan.bindings) {
        auto value = b.value;
        if (b.deferred) {
            for (;;) {
                require(next < (1ull << 47), "trap_address_exhausted");
                auto range = occupied.upper_bound(next);
                if (range != occupied.end() && next >= range->second) next = range->first;
                else if (targets.contains(next)) ++next;
                else break;
            }
            value = next++;
            targets.emplace(value, &b);
        }
        store(engine, b.target, value);
    }

    std::optional<uint64_t> mapped;
    for (const auto& [pc, binding] : targets) {
        const auto base = pc & ~(page - 1);
        if (mapped != base) {
            engine.map(base, page, rx);
            mapped = base;
        }
        engine.write(pc, std::array<uint8_t, 1>{0xcc});
    }
    if (compact) {
        startup.targets.swap(staged_targets);
        startup.function_slots.swap(staged_slots);
    }
}

PreparedStartup prepare_generated(cpu::Engine& engine, const loader::Plan& plan,
                                  const GeneratedImages& files,
                                  std::span<const std::string> argv) {
    require(!argv.empty(), "missing_argv");
    if (auto blockers = startup_blockers(plan); !blockers.empty())
        throw std::runtime_error(blockers.front());
    const auto& main = plan.modules.front();
    const auto steps = loader::initializer_plan(plan);
    Layout layout;
    uint64_t remaining = 16u << 20;
    for (const auto& image : plan.modules) {
        const auto& m = image.module;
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
            layout.ranges.emplace(base, base + size);
            engine.write(address, file.subspan(s.offset, s.filesz));
            if (s.memsz > s.filesz)
                engine.write(address + s.filesz, std::vector<uint8_t>(s.memsz - s.filesz));
        }
    }
    PreparedStartup startup;
    relocate(engine, plan, startup);
    for (const auto& [pc, binding] : startup.targets) {
        const auto base = pc & ~(page - 1);
        layout.ranges.emplace(base, base + page);
    }
    uint64_t fs = 0;
    if (auto t = main.module.tls) {
        require(t->memsz <= page && t->align <= page, "unsupported_startup_tls");
        fs = layout.reserve(0x60000000, page);
        std::vector<uint8_t> block(t->memsz);
        // Copy the relocated template. The tbss tail is zero even when its
        // virtual range overlaps bytes belonging to another ELF section.
        if (t->filesz) engine.read(main.bias + t->vaddr, std::span(block).first(t->filesz));
        engine.map(fs, page, rw);
        engine.write(fs, block);
    }
    const auto stack = layout.reserve(0x7fff0000 - 2 * page, 2 * page);
    const auto sp = arguments(engine, argv, stack + 2 * page);
    startup.constructors = startup_constructors(engine, plan, steps);
    if (!startup.constructors.empty()) {
        startup.landing = layout.reserve(0x70000000, page);
        engine.map(startup.landing, page, rx);
    }
    startup.entry = {main.bias + main.module.entry, sp, fs, 0, sp};
    return startup;
}
}
