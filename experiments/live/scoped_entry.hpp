#pragma once

#include "scoped_providers.hpp"
#include "services/protection.hpp"
#include "services/scoped_agc.hpp"
#include "loader/initializers.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/startup.hpp"

#include <cstdlib>
#include <cstring>
#include <set>

namespace ps5::runtime::live_profile {
inline constexpr uint64_t scoped_fs = 0x60000000;
inline constexpr uint64_t scoped_stack_size = 8u << 20;

// AnyPS5 7251c7a8 libSceJson2/Export.cpp JsonMemAllocatorVtable.
// The first four callback bytes are reserved for startup and worker exit.
inline constexpr uint64_t json_pure_virtual = callbacks + 4;
inline constexpr uint64_t json_allocator_vptr = callbacks + 0x20;

namespace scoped_detail {
inline void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Restrict the existing data-only protection service to one verified
// application segment. The engine independently checks every rounded page.
inline uint32_t protect_image(cpu::Engine& engine, const loader::Plan& plan, const cpu::Registers& r) {
    constexpr uint64_t mask = 0x3fff;
    const auto& image = plan.modules.front();
    check(r.rdi >= image.bias && r.rsi && r.rsi <= UINT64_MAX - mask, "invalid_image_protection");
    const auto address = r.rdi - image.bias;
    const auto bytes = (r.rsi + mask) & ~mask;
    check(std::ranges::any_of(image.module.segments, [&](const auto& s) {
        return (s.flags == 6 || (s.flags == 4 && r.rdx == 0x11)) &&
               address >= s.vaddr && bytes <= s.memsz && address - s.vaddr <= s.memsz - bytes;
    }), "invalid_image_protection");
    return services::protect_data(engine, r.rdi, r.rsi, r.rdx);
}

// Decode only the straight-line CRT prefix. Equivalent MOV and LEA forms
// preserve the argument record, saved callback and stack alignment.
inline NativePrefix entry_contract(const loader::Plan& plan, std::span<const uint8_t> elf) {
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    auto code = [&](uint64_t pc, size_t size) {
        for (const auto& s : m.segments)
            if ((s.flags & 3) == 1 && pc >= s.vaddr && size <= s.filesz &&
                pc - s.vaddr <= s.filesz - size && s.offset <= elf.size() && s.filesz <= elf.size() - s.offset)
                return elf.subspan(s.offset + (pc - s.vaddr), size);
        throw std::runtime_error("native_text_unverified");
    };
    auto pc = m.entry;
    auto take = [&](std::initializer_list<uint8_t> op) {
        if (!std::ranges::equal(code(pc, op.size()), op)) return false;
        pc += op.size();
        return true;
    };
    auto expect = [&](std::initializer_list<uint8_t> op) {
        check(take(op), "native_entry_unverified");
    };
    auto relative = [&](uint64_t at) {
        int32_t delta;
        std::memcpy(&delta, code(at, 4).data(), 4);
        const auto target = int64_t(at + 4) + delta;
        check(target >= 0, "native_text_unverified");
        return uint64_t(target);
    };
    auto displacement = [&] {
        const auto target = relative(pc);
        pc += 4;
        return target;
    };
    expect({0x55});
    if (!take({0x48, 0x89, 0xe5})) expect({0x48, 0x8b, 0xec}); // rbp = rsp
    expect({0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x44, 0x8b, 0x37});
    if (!take({0x48, 0x89, 0xf3})) expect({0x48, 0x8b, 0xde}); // rbx = rsi
    if (!take({0x4c, 0x8d, 0x7f, 8})) expect({0x4c, 0x8d, 0xbf, 8, 0, 0, 0});
    const bool via_plt = take({0xe8});
    if (!via_plt) expect({0xff, 0x15}); // call [rip + disp32]
    const auto first = displacement();
    const auto resume = pc;
    if (!take({0x48, 0x89, 0xdf})) expect({0x48, 0x8b, 0xfb}); // rdi = rbx
    expect({0xe8});
    const auto second = displacement();
    if (!take({0x48, 0x8b, 0x3d})) expect({0x48, 0x8d, 0x3d});
    pc += 4; // Callback value is verified by the registration handler.
    expect({0xe8});
    const auto third = displacement();
    expect({0xe8});
    const auto init = displacement();
    code(m.entry, pc - m.entry); // Require one file-backed executable segment.
    check(init < m.entry || init >= pc, "native_init_owner_unverified");
    code(init, 1);
    for (auto target : {second, third}) {
        check(target != init, "duplicate_initializer");
        code(target, 1);
    }
    check(loader::initializer_plan(plan, init).front().owner == loader::InitializerOwner::entry,
          "native_init_owner_unverified");
    if (via_plt) {
        check(first != init, "duplicate_initializer");
        const auto jump = code(first, 6);
        check(jump[0] == 0xff && jump[1] == 0x25, "native_plt_unverified");
    }
    const auto slot = via_plt ? relative(first + 2) : first;
    return {image.bias + slot, image.bias + resume};
}

// Only an offer from the active catalog can grant a return instruction.
// A deferred slot, terminal service or object callback stays a stop.
inline std::set<uint64_t> callable(const loader::Plan& plan, const services::NativeObjects& objects) {
    using namespace loader;
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto catalog = scoped_profile(&objects);
    std::set<uint64_t> result, writes;
    for (size_t i = 0; i < plan.bindings.size(); ++i) {
        const auto& b = plan.bindings[i];
        const auto& r = m.relocations[i];
        check(b.target == image.bias + r.vaddr && b.addend == r.addend && b.symbol_index == r.symbol &&
              std::ranges::any_of(m.segments, [&](const auto& s) {
                  return s.flags == 6 && s.memsz >= 8 && r.vaddr >= s.vaddr &&
                         r.vaddr - s.vaddr <= s.memsz - 8;
              }), "invalid_scoped_slot");
        const auto next = writes.lower_bound(b.target);
        check((next == writes.end() || *next - b.target >= 8) &&
              (next == writes.begin() || b.target - *std::prev(next) >= 8), "overlapping_relocations");
        writes.emplace_hint(next, b.target);
        if (r.type == 8) {
            check(!r.plt && !r.symbol && !b.selected && b.decision == BindingDecision::relative &&
                  b.value == Relative{r.vaddr, r.addend}.value(image.bias), "invalid_relative");
            continue;
        }
        check((r.type == 1 || r.type == 6 || r.type == 7) && (r.type == 7) == r.plt &&
              (r.type == 1 || !r.addend) && r.symbol && r.symbol < m.symbols.size() &&
              m.symbols[r.symbol].name == b.symbol, "invalid_scoped_symbol");
        if (b.deferred) {
            check(!b.selected, "invalid_deferred_call");
            continue;
        }
        check(b.decision == BindingDecision::bound && scoped_value(b, &objects), "invalid_scoped_value");
        const auto& provider = *b.selected;
        const auto& id = provider.identity;
        check(id.identifier == b.symbol && b.symbol.size() == 15 && b.symbol[11] == '#' && b.symbol[13] == '#' &&
              id.abi == m.abi && id.version && !id.version->empty() && id.module == b.required.module &&
              id.abi == b.required.abi && id.identifier == b.required.identifier &&
              id.kind == b.required.kind && id.version == b.required.version &&
              std::ranges::any_of(catalog.native_dependencies, [&](const auto& dep) {
                  return dep.dependency == id.module && dep.abi == id.abi &&
                      id.version == std::to_string(dep.module_bits) + "/" + std::to_string(dep.library_bits) &&
                      std::ranges::any_of(dep.exports, [&](const auto& e) {
                          return e.address == provider.address && e.kind == id.kind &&
                                 std::string_view(b.symbol).substr(0, 11) == e.nid;
                      });
              }), "invalid_scoped_provider");
        if (id.kind == SymbolKind::data) {
            check(!r.plt, "invalid_scoped_data");
            continue;
        }
        if (!extended_terminal(b.value) &&
            std::ranges::none_of(scoped_calls, [&](auto c) { return c.pc == b.value && c.terminal; }))
            result.insert(b.value);
    }
    return result;
}
}

// A fresh engine owns every mapping. Discard it on any error. The plan must
// outlive PreparedStartup, which borrows bindings for the service dispatcher.
inline PreparedStartup prepare_scoped_entry(cpu::Engine& engine, const loader::Plan& plan,
                                           std::span<const uint8_t> elf,
                                           const services::NativeObjects& objects) {
    using scoped_detail::check;
    if (auto issues = startup_blockers(plan); !issues.empty()) throw std::runtime_error(issues.front());
    check(plan.modules.size() == 1, "invalid_scoped_image");
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    constexpr uint64_t limit = 1ull << 47;
    check(m.module_kind == "elf" && m.elf_type == 0xfe10 && m.abi == 0x209 &&
          m.entry_size == elf.size() && image.bias < limit && !m.unsupported_preinit &&
          m.symbol_error.empty() && !m.versioned, "unsupported_scoped_image");
    // The caller supplies the same immutable snapshot used for the link plan.
    // Reject mismatched entry metadata before consuming any planned offsets.
    check(elf.size() >= 64 && !std::memcmp(elf.data(), "\x7f" "ELF", 4) &&
          !std::memcmp(elf.data() + 7, &m.abi, 2) && !std::memcmp(elf.data() + 16, &m.elf_type, 2) &&
          !std::memcmp(elf.data() + 24, &m.entry, 8), "scoped_image_mismatch");
    check(!image.name.empty() && image.name.size() <= page - 64 && image.name.find('\0') == image.name.npos,
          "native_argument_invalid");
    check(!objects.traps().empty() && objects.traps().begin()->first == object_base + 3 * page,
          "invalid_scoped_object_base");

    // AnyPS5 7251c7a8, core/relinker/elfpatcher/src/macos/MacOsImage.cpp
    // GuestTlsBlockSize and MacOsGuestModuleWriter.cpp (TPOFF64). Main TLS
    // ends at FS, followed by a self pointer. Copy tdata after relocation.
    uint64_t block = 0;
    if (const auto& t = m.tls) {
        const auto align = std::max<uint64_t>(1, t->align);
        check(std::has_single_bit(align) && align <= 8192 && t->memsz <= (1u << 20) &&
              t->filesz <= t->memsz && t->vaddr <= limit - image.bias &&
              t->memsz <= limit - image.bias - t->vaddr, "invalid_scoped_tls");
        block = (t->memsz + align - 1) & ~(align - 1);
        if (t->filesz)
            check(std::ranges::any_of(m.segments, [&](const auto& s) {
                return (s.flags & 4) && t->vaddr >= s.vaddr && t->filesz <= s.filesz &&
                       t->vaddr - s.vaddr <= s.filesz - t->filesz &&
                       t->offset == s.offset + (t->vaddr - s.vaddr);
            }), "invalid_scoped_tls_template");
    }
    const uint64_t tls_pages = (block + page - 1) & ~(page - 1);
    std::map<uint64_t, uint64_t> ranges;
    auto reserve = [&](uint64_t start, uint64_t end) {
        const auto next = ranges.lower_bound(start);
        check((next == ranges.end() || next->first >= end) &&
              (next == ranges.begin() || std::prev(next)->second <= start), "scoped_mapping_overlap");
        ranges.emplace_hint(next, start, end);
    };
    reserve(services::ScopedVm::base, services::ScopedVm::end);
    reserve(scoped_fs - tls_pages, scoped_fs + page);
    reserve(guard, guard + page);
    const bool needs_locale = std::ranges::any_of(plan.bindings, [](const auto& binding) {
        // Optional Web API fields can return the NUL byte of the immutable guest locale.
        if (binding.value >= web_model_first && binding.value < web_model_end &&
            std::ranges::count(services::web_query_nids, std::string_view(binding.symbol).substr(0, 11)))
            return true;
        return binding.value >= locale_first_trap && binding.value < locale_first_trap + 2 * locale_nids.size();
    });
    if (needs_locale) reserve(locale_base, locale_base + page);
    reserve(scoped_errno_address, scoped_errno_address + page);
    reserve(object_base, object_base + services::NativeObjects::extent);
    reserve(traps, traps + 4 * page);
    reserve(services::Heap::base, services::Heap::base + services::Heap::capacity);
    reserve(services::Heap::secondary_base, services::Heap::secondary_base + services::Heap::secondary_capacity);
    reserve(top - scoped_stack_size - page, top); // leave a guard below the stack
    uint64_t budget = 256u << 20;
    uint64_t tail = 0;
    for (const auto& s : m.segments) {
        if (!s.memsz) continue;
        check(s.vaddr < limit - image.bias && s.memsz <= limit - image.bias - s.vaddr &&
              s.filesz <= s.memsz && s.offset <= elf.size() && s.filesz <= elf.size() - s.offset &&
              (!s.align || (std::has_single_bit(s.align) && !(image.bias % s.align))), "invalid_scoped_segment");
        const auto start = image.bias + s.vaddr, end = start + s.memsz;
        if (!s.flags) {
            reserve(start, end);
            continue;
        }
        check(!(start % page) && (s.flags == 1 || s.flags == 4 || s.flags == 5 || s.flags == 6),
              "unsupported_scoped_permissions");
        auto rounded = (end + page - 1) & ~(page - 1);
        if (rounded != end && std::ranges::any_of(m.segments, [&](const auto& other) {
                return !other.flags && other.memsz && other.vaddr >= s.vaddr + s.memsz &&
                       other.vaddr < rounded - image.bias;
            })) {
            check(!tail && s.flags == 6 && end >= page, "unsupported_scoped_tail");
            tail = end;
            rounded = end;
        }
        check(rounded - start <= budget, "scoped_mapping_limit");
        budget -= rounded - start;
        reserve(start, rounded);
    }
    const auto prefix = scoped_detail::entry_contract(plan, elf);
    const auto returns = scoped_detail::callable(plan, objects);
    const auto init = std::ranges::find(plan.bindings, prefix.slot, &loader::Binding::target);
    check(init != plan.bindings.end() && (init->type == 7 || init->type == 6) &&
          !init->deferred && init->required.module == "libc.prx" && init->symbol.starts_with("bzQExy189ZI#") &&
          init->required.kind == loader::SymbolKind::function && returns.contains(init->value),
          "invalid_scoped_init_env");
    const bool needs_defaults = returns.contains(user_trap + 68) || returns.contains(user_trap + 70);
    if (needs_defaults) {
        // Defaults::map uses a descriptor, gap and five data/guard pairs.
        constexpr uint64_t extent = 12 * 0x4000;
        for (auto base : {services::Defaults::public_base, services::Defaults::internal_base,
                          services::ScopedAgc::public_base, services::ScopedAgc::internal_base})
            reserve(base, base + extent);
    }
    for (const auto& s : m.segments) {
        if (!s.flags || !s.memsz) continue;
        const auto start = image.bias + s.vaddr, end = start + s.memsz;
        const auto size = ((end == tail ? end : end + page - 1) & ~(page - 1)) - start;
        if (size) engine.map(start, size, s.flags);
        if (end == tail) engine.map_tail(start + size, end % page);
        if (s.filesz) engine.write(start, elf.subspan(s.offset, s.filesz));
    }

    objects.map(engine);
    if (needs_locale) map_locale_tables(engine);
    if (needs_defaults) services::ScopedAgc::map(engine);
    engine.map(scoped_errno_address, page, 6);
    engine.write(scoped_errno_address, std::array<uint8_t, 4>{});
    std::array<uint8_t, 8> canary;
    arc4random_buf(canary.data(), canary.size());
    engine.map(guard, page, 4);
    engine.write(guard, canary);
    PreparedStartup startup;
    startup.origin = gpu::Origin::live;
    auto verified = objects.addresses();
    verified.push_back(guard);
    relocate(engine, plan, startup, verified);
    // Multiple slots may share one trap. Keep the exact CRT slot for the
    // first-call check even when another alias appears later in the plan.
    startup.targets.at(init->value) = &*init;
    startup.init_env = InitEnv{init->value, prefix.resume_pc};
    for (const auto pc : returns) {
        check(startup.targets.contains(pc) && !startup.targets.contains(pc + 1) && pc % page != page - 1,
              "scoped_trap_collision");
        engine.write(pc + 1, std::array<uint8_t, 1>{0xc3});
    }
    engine.map(callbacks, page, 5);
    engine.write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    engine.write(json_pure_virtual, std::array<uint8_t, 1>{0xcc});
    std::array<uint64_t, 8> table{};
    std::fill(table.begin() + 2, table.end(), json_pure_virtual);
    engine.write(json_allocator_vptr - 16, std::bit_cast<std::array<uint8_t, sizeof(table)>>(table));
    engine.map(scoped_fs - tls_pages, tls_pages + page, 6);
    if (m.tls && m.tls->filesz) {
        std::vector<uint8_t> data(m.tls->filesz);
        engine.read(image.bias + m.tls->vaddr, data);
        engine.write(scoped_fs - block, data);
    }
    engine.write(scoped_fs, std::bit_cast<std::array<uint8_t, 8>>(scoped_fs));

    // AnyPS5 7251c7a8 core/relinker/relinker/tests/test_linux_entry_argv.py:
    // RDI points to argc and inline argv. RSI holds the exit callback.
    engine.map(top - scoped_stack_size, scoped_stack_size, 6);
    const auto arg = top - image.name.size() - 1;
    const auto record = (arg - 24) & ~uint64_t{15};
    engine.write(arg, {reinterpret_cast<const uint8_t*>(image.name.c_str()), image.name.size() + 1});
    startup.argument_record = {1, arg, 0};
    const std::array<uint64_t, 4> frame{callbacks, 1, arg, 0};
    engine.write(record - 8, std::bit_cast<std::array<uint8_t, sizeof(frame)>>(frame));
    startup.entry = {.rip = image.bias + m.entry, .rsp = record - 8, .fs = scoped_fs,
                     .rdi = record, .rsi = callbacks + 1};
    return startup;
}
}
