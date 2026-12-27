#pragma once

#include "profile.hpp"
#include "services/runtime_object.hpp"
#include "runtime/generated_startup.hpp"
#include <algorithm>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The compatibility continuation needs the final writable zero-fill range.
// Locate it by address, independent of the program header count and order.
struct StaticStorage {
    uint64_t begin, end, limit;
};

inline StaticStorage static_storage(const loader::Mapping& image) {
    const loader::Segment* data = nullptr;
    uint64_t limit = UINT64_MAX;
    for (const auto& s : image.module.segments) {
        if (!s.flags) {
            limit = std::min(limit, s.vaddr);
            continue;
        }
        if (s.filesz > s.memsz || s.memsz > UINT64_MAX - s.vaddr ||
            s.vaddr + s.memsz > UINT64_MAX - (page - 1))
            throw std::runtime_error("unexpected_layout");
        if (!data || s.vaddr + s.memsz > data->vaddr + data->memsz) data = &s;
    }
    if (!data || data->flags != 6 || data->filesz == data->memsz ||
        limit == UINT64_MAX || limit > UINT64_MAX - image.bias || data->vaddr + data->memsz > limit)
        throw std::runtime_error("invalid_bss_tail");
    return {data->vaddr + data->filesz, data->vaddr + data->memsz, limit};
}

// Establish the complete behavior of this definition from immutable text.
// No guest library code is mapped or copied into the runtime stub.
inline void verify_init_env(const loader::Module& lib, std::span<const uint8_t> bytes) {
    using namespace loader;
    constexpr auto name = "bzQExy189ZI#D#A";
    auto fn = std::ranges::find(lib.symbols, name, &Symbol::name);
    if (lib.abi != 0x209 || lib.soname != "libc.prx" ||
        std::ranges::count(lib.symbols, name, &Symbol::name) != 1 ||
        !fn->section || fn->section >= 0xff00 || fn->info != 0x12 ||
        fn->visibility != 3 || fn->size != 1)
        throw std::runtime_error("invalid_init_env_definition");
    const auto pc = fn->value;
    auto segment = std::ranges::find_if(lib.segments, [&](const Segment& s) {
        return (s.flags & 3) == 1 && pc >= s.vaddr && pc - s.vaddr < s.filesz;
    });
    if (segment == lib.segments.end() || segment->offset > bytes.size() ||
        segment->filesz > bytes.size() - segment->offset ||
        bytes[segment->offset + (pc - segment->vaddr)] != 0xc3 ||
        std::ranges::any_of(lib.relocations, [&](const Relocation& r) {
            return r.vaddr <= pc && pc - r.vaddr < 8;
        }))
        throw std::runtime_error("invalid_init_env_body");
}

// The enclosing image digest pins both the wrapper and its registration
// helper. Check that the inspected definition still names the traced extent.
inline void verify_atexit_definition(const loader::Module& lib, std::span<const uint8_t> bytes) {
    using namespace loader;
    constexpr auto name = "8G2LB+A3rzg#D#A";
    auto fn = std::ranges::find(lib.symbols, name, &Symbol::name);
    if (lib.abi != 0x209 || lib.soname != "libc.prx" ||
        std::ranges::count(lib.symbols, name, &Symbol::name) != 1 ||
        !fn->section || fn->section >= 0xff00 || fn->info != 0x12 ||
        fn->visibility != 3 || fn->size != 75 ||
        std::ranges::any_of(lib.relocations, [&](const Relocation& r) {
            return r.vaddr < fn->value ? fn->value - r.vaddr < 8 : r.vaddr - fn->value < fn->size;
        }) ||
        !std::ranges::any_of(lib.segments, [&](const Segment& s) {
            return (s.flags & 3) == 1 && s.offset <= bytes.size() &&
                   s.filesz <= bytes.size() - s.offset && s.filesz >= fn->size &&
                   fn->value >= s.vaddr && fn->value - s.vaddr <= s.filesz - fn->size;
        })) throw std::runtime_error("invalid_atexit_definition");
}

// Use the same offers for installing storage and verifying GOT/PLT pairs.
// A consistent but swapped pair of selected addresses must still fail.
struct EagerBacking {
    uint64_t constant, canary, allocate, release;

    explicit EagerBacking(const loader::LinkOptions& options) {
        using namespace loader;
        auto lookup = [&](std::string_view module, std::string_view nid, SymbolKind kind) {
            uint64_t address{};
            for (const auto& dep : options.native_dependencies) {
                if (dep.dependency != module || dep.abi != 0x209 || dep.module_bits != 257 ||
                    dep.library_bits != 1) continue;
                for (const auto& e : dep.exports) {
                    if (e.nid != nid || e.kind != kind) continue;
                    if (address || !e.address || e.address == UINT64_MAX)
                        throw std::runtime_error("invalid_eager_offer");
                    address = e.address;
                }
            }
            if (!address) throw std::runtime_error("missing_eager_offer");
            return address;
        };
        constant = lookup("libc.prx", "P330P3dFF68", SymbolKind::data);
        canary = lookup("libkernel.prx", "f7uOxY9mM1U", SymbolKind::data);
        allocate = lookup("libc.prx", services::malloc_nid, SymbolKind::function);
        release = lookup("libc.prx", services::free_nid, SymbolKind::function);
        if (constant % page || canary % page || constant == canary || allocate == release)
            throw std::runtime_error("invalid_eager_offer");
    }
};

inline uint64_t verify_eager_backing(const loader::Plan& plan, const PreparedStartup& startup,
                                     const EagerBacking& backing) {
    using namespace loader;
    struct Expected {
        std::string_view nid, module;
        uint32_t type;
        SymbolKind kind;
        uint64_t address;
        uint32_t index{};
        uint64_t eager{}, plt{};
    };
    Expected expected[] = {
        {"P330P3dFF68", "libc.prx", 1, SymbolKind::data, backing.constant},
        {"f7uOxY9mM1U", "libkernel.prx", 6, SymbolKind::data, backing.canary},
        {services::malloc_nid, "libc.prx", 6, SymbolKind::function, backing.allocate},
        {services::free_nid, "libc.prx", 6, SymbolKind::function, backing.release},
    };
    const auto& image = plan.modules.at(0);
    std::set<uint64_t> seen;
    for (const auto& b : plan.bindings) {
        if (b.type != 1 && b.type != 6 && b.type != 7) continue;
        const auto nid = std::string_view(b.symbol).substr(0, 11);
        const auto e = std::ranges::find(expected, nid, &Expected::nid);
        if (e == std::end(expected)) {
            if (b.type != 7) throw std::runtime_error("unexpected_eager_target");
            continue;
        }
        if (!seen.insert(b.target).second || !b.target || b.module != image.name ||
            !b.symbol_index || (e->index && b.symbol_index != e->index) ||
            b.symbol.size() != 15 || b.symbol[11] != '#' || b.symbol[13] != '#' ||
            b.addend || b.deferred || b.decision != BindingDecision::bound || !b.selected ||
            b.value != e->address || b.selected->source != ProviderSource::runtime ||
            b.selected->address != e->address)
            throw std::runtime_error("invalid_eager_backing");
        auto matches = [&](const SymbolIdentity& id) {
            return id.module == e->module && id.identifier == b.symbol && id.kind == e->kind &&
                   id.abi == 0x209 && id.version == "257/1";
        };
        if (!matches(b.required) || !matches(b.selected->identity))
            throw std::runtime_error("invalid_eager_provider");
        e->index = b.symbol_index;
        if (b.type == 7) {
            if (e->kind != SymbolKind::function || e->plt || !startup.targets.contains(e->address) ||
                startup.targets.at(e->address) != &b)
                throw std::runtime_error("invalid_eager_trap");
            e->plt = b.target;
        } else {
            if (b.type != e->type || (e->kind == SymbolKind::function && e->eager))
                throw std::runtime_error("invalid_eager_backing");
            e->eager = b.target;
        }
    }
    for (const auto& e : expected)
        if (!e.eager || (e.kind == SymbolKind::function && !e.plt))
            throw std::runtime_error("missing_eager_backing");
    return std::ranges::find(expected, services::malloc_nid, &Expected::nid)->eager;
}
}
