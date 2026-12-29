#include "scoped_plugins.hpp"
#include "scoped_entry.hpp"
#include "scoped_thread_exit.hpp"
#include "runtime/module_read.hpp"
#include "services/scoped_system_extra.hpp"

#include <ranges>
#include <CommonCrypto/CommonDigest.h>

namespace ps5::runtime::live_profile {
namespace {
using scoped_detail::check;
using services::scoped_io::put;
constexpr uint32_t missing = 0x80020002, absent = 0x80020003, invalid_image = 0x80020008,
                   exhausted = 0x8002000c, fault = 0x8002000e, busy = 0x80020010;

// Same public symbol identifier encoding as tools/import_trace.py. The
// library and module suffixes on the definition belong to that ELF alone.
std::string symbol_nid(std::string_view name) {
    constexpr uint8_t suffix[]{0x51,0x8d,0x64,0xa6,0x35,0xde,0xd8,0xc1,
                               0xe6,0xb0,0x39,0xb1,0xc3,0xe5,0x52,0x30};
    std::string bytes(name);
    bytes.append(reinterpret_cast<const char*>(suffix), sizeof(suffix));
    unsigned char hash[CC_SHA1_DIGEST_LENGTH];
    // This fixed legacy identifier is a lookup key, never an integrity check.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash);
#pragma clang diagnostic pop
    uint64_t word;
    std::memcpy(&word, hash, sizeof(word));
    std::string nid;
    for (int shift = 58; shift >= 0; shift -= 6) nid += loader::native_alphabet[(word >> shift) & 63];
    nid += loader::native_alphabet[(word & 15) << 2];
    return nid;
}

void index_functions(ScopedPlugins::Image& image) {
    const auto& module = image.module();
    auto add = [&](std::string key, uint64_t pc) {
        auto [it, inserted] = image.exports.emplace(std::move(key), pc);
        if (!inserted && it->second != pc) it->second = 0; // ambiguous bare NID
    };
    for (const auto& name : module.functions) {
        const auto pc = module.callable(name);
        check(pc && ScopedThreadExit::executable(module, *pc), "invalid_plugin_export");
        if (name.find('#') != name.npos) {
            check(name.size() == 15 && name[11] == '#' && name.ends_with("#A") &&
                  name.find_first_not_of(loader::native_alphabet) == 11, "invalid_plugin_export");
            const auto library = loader::native_alphabet.find(name[12]);
            check(library != std::string_view::npos && module.module.native_exports->libraries.contains(library),
                  "invalid_plugin_export");
            add(name.substr(0, 11), *pc);
        } else {
            add(symbol_nid(name), *pc);
        }
        add(name, *pc);
    }
}

uint64_t lookup(const ScopedPlugins::Image& image, std::string_view key) {
    if (key.empty()) return 0;
    auto it = image.exports.find(key);
    if (it == image.exports.end() && key.find('#') == key.npos)
        it = image.exports.find(symbol_nid(key));
    return it == image.exports.end() ? 0 : it->second;
}
}

ScopedPlugins::ScopedPlugins(cpu::Engine& cpu, const content::Tree& files, const loader::Plan& plan,
                             const PreparedStartup& prepared, const services::NativeObjects& objects,
                             ServiceRegistry& registry, std::vector<Trap>& traps)
    : engine(cpu), tree(files), base(plan), startup(prepared), objects(objects),
      providers(registry), allowed(traps) {
    if (std::ranges::none_of(startup.targets, [](const auto& entry) {
            const auto& b = *entry.second;
            return !b.deferred && b.required.module == "libkernel.prx" &&
                   b.symbol.starts_with(services::load_start_nid);
        })) return;
    static_assert(finished + 1 < callbacks + page);
    install(engine, stub, "invalid_plugin_stub");
    allowed.push_back({finished, finished + 1});
}

uint64_t ScopedPlugins::slot() const {
    for (uint64_t bias = first_slot; bias < end_slot; bias += stride) {
        if (std::ranges::any_of(images, [&](const auto& item) { return item.second.module().bias == bias; }))
            continue;
        // Include inaccessible reservations and rounded startup pages.
        if (std::ranges::none_of(base.modules, [&](const auto& image) {
                return std::ranges::any_of(image.module.segments, [&](const auto& s) {
                    const auto start = image.bias + s.vaddr;
                    return s.memsz && start < bias + stride && start + s.memsz > bias;
                });
            })) return bias;
    }
    return 0;
}

ScopedPlugins::Image* ScopedPlugins::caller(unsigned thread, const cpu::Registers& r, uint64_t pc) {
    // A tail call from the initializer returns to the checked callback stub.
    if (pending(thread) && r.fs == frame->fs && r.rsp == frame->sp - 32 && pc == link(stub))
        return &images.at(frame->handle);
    if (pc < first_slot || pc >= end_slot) return nullptr;
    for (auto& [handle, image] : images)
        if (ScopedThreadExit::executable(image.module(), pc)) return &image;
    return nullptr;
}

void ScopedPlugins::map(Image& image, std::span<const uint8_t> file) {
    const auto& plan = image.plan;
    const auto& module = image.module();
    const auto& m = module.module;
    const auto bias = module.bias;
    const auto lazy = bias + stride - page;
    index_functions(image);
    const auto functions = scoped_detail::verified_traps(plan, objects, base.modules);
    std::map<uint64_t, uint64_t> ranges;
    uint64_t tail{};
    for (const auto& s : m.segments) {
        if (!s.memsz) continue;
        check(s.vaddr < stride - page && s.memsz <= stride - page - s.vaddr &&
              (!s.flags || (!(s.vaddr % page) &&
               (s.flags == 1 || s.flags == 4 || s.flags == 5 || s.flags == 6))), "invalid_plugin_segment");
        auto start = bias + s.vaddr;
        auto end = scoped_detail::segment_end(module, s, tail);
        auto it = ranges.lower_bound(start);
        check((it == ranges.end() || it->first >= end) &&
              (it == ranges.begin() || std::prev(it)->second <= start), "plugin_mapping_overlap");
        ranges.emplace_hint(it, start, end);
    }

    // Track each successful map separately, including partial writable
    // tails. Every later admission failure releases these in reverse order.
    image.mappings.reserve(m.segments.size() + 2);
    auto allocate = [&](uint64_t start, uint64_t size, unsigned flags) {
        if (size % page) engine.map_tail(start, size);
        else engine.map(start, size, flags);
        image.mappings.emplace_back(start, size);
    };
    for (const auto& s : m.segments) {
        if (!s.flags || !s.memsz) continue;
        const auto start = bias + s.vaddr, extent = ranges.at(start) - start;
        const auto full = extent & ~(page - 1);
        if (full) allocate(start, full, s.flags);
        if (extent > full) allocate(start + full, extent - full, s.flags);
        if (s.filesz) engine.write(start, file.subspan(s.offset, s.filesz));
    }
    if (m.compact_relative)
        for (const auto& r : m.relative)
            check(put(engine.memory(), bias + r.vaddr, r.value(bias)), "plugin_relocation_failed");
    uint64_t deferred = 0;
    std::map<uint64_t, const loader::Binding*> targets;
    for (const auto& b : plan.bindings) {
        uint64_t value = b.value;
        if (b.deferred) {
            check(deferred < page, "plugin_deferred_limit");
            value = lazy + deferred++;
            targets.emplace(value, &b);
        } else if (b.selected && b.selected->source == loader::ProviderSource::runtime &&
                   b.selected->identity.kind == loader::SymbolKind::function) {
            check(functions.contains(value), "invalid_plugin_service");
            targets.emplace(value, &b);
        }
        check(put(engine.memory(), b.target, value), "plugin_relocation_failed");
    }
    services::verify_runtime_objects(engine.memory(), plan);
    const std::array steps{loader::ModuleStartup{0, loader::InitializerOwner::loader}};
    image.start = startup_constructors(engine, plan, steps);
    image.stop = startup_constructors(engine, plan, steps, true);
    if (deferred) {
        allocate(lazy, page, 5);
        engine.write(lazy, std::vector<uint8_t>(deferred, 0xcc));
    }
    install_traps(image, targets);
    image.registry.emplace(providers.for_targets(image.targets));
}

void ScopedPlugins::install_traps(Image& image, const std::map<uint64_t, const loader::Binding*>& targets) {
    // Existing services keep their original callback bridges. Only new
    // qualified imports can extend the session's permitted trap set.
    allowed.reserve(allowed.size() + targets.size());
    for (const auto& [pc, b] : targets) {
        bool publish = false;
        if (!b->deferred) {
            const auto block = pc & ~(page - 1);
            check(block >= traps && block < traps + 4 * page && block != callbacks &&
                  pc + 1 < block + page, "invalid_plugin_trap");
            auto compatible = [&](const loader::Binding& prior) {
                return !prior.deferred && prior.required.module == b->required.module &&
                       prior.required.abi == b->required.abi && prior.required.version == b->required.version &&
                       prior.symbol.compare(0, 11, b->symbol, 0, 11) == 0;
            };
            if (auto it = startup.targets.find(pc); it != startup.targets.end()) {
                check(compatible(*it->second), "ambiguous_plugin_service");
                image.targets.emplace(pc, b);
                continue;
            }
            for (const auto& [handle, other] : images)
                if (auto it = other.targets.find(pc); it != other.targets.end())
                    check(compatible(*it->second), "ambiguous_plugin_service");
            if (!extra_traps.contains(pc)) {
                check(!startup.targets.contains(pc + 1) && !startup.targets.contains(pc - 1) &&
                      !extra_traps.contains(pc + 1) && !extra_traps.contains(pc - 1), "plugin_trap_collision");
                auto first = startup.targets.lower_bound(block);
                if (first == startup.targets.end() || first->first >= block + page) {
                    if (!extra_pages.contains(block)) engine.map(block, page, 5);
                    ++extra_pages[block];
                }
                publish = true;
            }
        }
        if (!extra_traps[pc]++) allowed.push_back({pc, pc + 1});
        image.targets.emplace(pc, b);
        // Account for this slot before writing so rollback can release it.
        if (publish) engine.write(pc, std::array<uint8_t, 2>{0xcc, uint8_t(scoped_detail::returning(pc) ? 0xc3 : 0)});
    }
}

void ScopedPlugins::release(uint32_t handle) {
    auto& image = images.at(handle);
    for (const auto& [pc, b] : image.targets) {
        if (startup.targets.contains(pc) || --extra_traps.at(pc)) continue;
        extra_traps.erase(pc);
        std::erase_if(allowed, [pc](Trap t) { return t.pc == pc; });
        if (b->deferred) continue;
        const auto block = pc & ~(page - 1);
        if (extra_pages.contains(block) && !--extra_pages.at(block)) {
            engine.unmap_module_segment(block, page);
            extra_pages.erase(block);
        } else engine.write(pc, std::array<uint8_t, 2>{});
    }
    for (auto [start, size] : image.mappings | std::views::reverse)
        engine.unmap_module_segment(start, size);
    images.erase(handle);
}

std::optional<uint32_t> ScopedPlugins::request(std::string_view nid, unsigned thread, const cpu::Registers& r,
                                               uint64_t caller, uint64_t bottom, uint64_t top, uint64_t event) {
    return services::ScopedSystemExtra::module_request(nid, engine.memory(), r,
        [&](std::string_view text) -> std::optional<uint32_t> {
        auto handle = uint32_t(r.rdi);
        if (nid == services::dlsym_nid) {
            auto it = images.find(handle);
            if (it == images.end() || !it->second.references) return absent;
            const auto address = lookup(it->second, text);
            if (!address) return absent;
            return put(engine.memory(), r.rdx, address) ? 0 : fault;
        }
        if (frame) return busy;
        const bool loading = nid == services::load_start_nid;
        if (loading) {
            if (text.starts_with("/app0/")) text.remove_prefix(6);
            if (!loader::valid_plugin_path(text)) return missing;
            for (auto& [id, image] : images) {
                if (image.module().name != text) continue;
                if (image.references == UINT32_MAX) return exhausted;
                ++image.references;
                return id;
            }
            const auto bias = slot();
            if (!bias || next > INT32_MAX) return exhausted;
            handle = next;
            try {
                uint64_t remaining = stride;
                auto bytes = read_planned_module(tree, text, remaining);
                if (!bytes) return missing;
                auto plan = loader::plan_plugin(std::string(text), *bytes, bias,
                    provider_catalog(session_providers(&objects)), base.modules);
                if (!plan.blockers.empty() || plan.modules.size() != 1) return invalid_image;
                auto& image = images.try_emplace(handle).first->second;
                image.plan = std::move(plan);
                map(image, *bytes);
            } catch (const std::exception&) {
                if (images.contains(handle)) release(handle);
                return invalid_image;
            }
            ++next;
        } else {
            auto it = images.find(handle);
            if (it == images.end()) return absent;
            auto& image = it->second;
            if (image.references > 1) {
                if (r.r9 && !put(engine.memory(), r.r9, uint32_t{})) return fault;
                --image.references;
                return 0;
            }
            if (ScopedThreadExit::executable(image.module(), caller)) return busy;
            if (r.r9 >= image.module().bias && r.r9 - image.module().bias < stride) return fault;
            image.references = 0;
        }
        const auto& image = images.at(handle);
        frame.emplace(Frame{handle, thread, event, r.rsp, r.fs, caller, r.rsi, r.rdx, r.r9, loading});
        if ((loading ? image.start : image.stop).empty()) return finish().value;
        check(valid_stack(r.rsp, bottom, top) && read(engine.memory(), r.rsp, "invalid_plugin_stack") == caller,
              "invalid_plugin_stack");
        launch();
        return std::nullopt;
    });
}

void ScopedPlugins::launch() {
    auto& f = *frame;
    const auto& image = images.at(f.handle);
    f.compare = (f.loading ? image.start : image.stop).at(f.index).address;
    invoke(engine, f.thread, f, f.bytes, f.args, "invalid_plugin_stack");
}

std::optional<ScopedPlugins::Result> ScopedPlugins::resume(unsigned thread, const cpu::Registers& r) {
    check(pending(thread) && r.fs == frame->fs && r.rsp == frame->sp && r.rip == finished + 1 &&
          read(engine.memory(), r.rsp, "invalid_plugin_stack") == stub &&
          read(engine.memory(), r.rsp - 32, "invalid_plugin_stack") == link(stub), "invalid_plugin_return");
    auto& f = *frame;
    const auto& image = images.at(f.handle);
    const auto& m = image.module().module;
    const auto& calls = f.loading ? image.start : image.stop;
    // Only the direct start/stop entry has a status. Array elements are void.
    const auto direct = f.loading ? m.init : m.fini;
    if (direct && f.compare == image.module().bias + *direct) f.status = uint32_t(r.rax);
    if (++f.index < calls.size() && int32_t(f.status) >= 0) {
        launch();
        return std::nullopt;
    }
    check(put(engine.memory(), f.sp, f.caller), "invalid_plugin_stack");
    auto result = finish();
    engine.set_rax(thread, result.value);
    return result;
}

ScopedPlugins::Result ScopedPlugins::finish() {
    const auto f = *frame;
    frame.reset();
    const bool written = !f.output || put(engine.memory(), f.output, f.status);
    const bool failed = !written || int32_t(f.status) < 0;
    const bool keep = f.loading ? !failed : failed;
    if (keep) images.at(f.handle).references = 1;
    else release(f.handle);
    return {f.event, !written ? fault : failed ? invalid_image : f.loading ? f.handle : 0u, f.loading};
}
}
