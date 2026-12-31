#include "scoped_plugins.hpp"
#include "scoped_entry.hpp"
#include "scoped_thread_exit.hpp"
#include "runtime/module_read.hpp"
#include "services/scoped_system_extra.hpp"

#include <cstdio>
#include <cstdlib>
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
            check(library != std::string_view::npos && module.module.native_exports &&
                  module.module.native_exports->libraries.contains(library),
                  "invalid_plugin_export");
            add(name.substr(0, 11), *pc);
        } else {
            add(symbol_nid(name), *pc);
        }
        add(name, *pc);
    }
}

std::optional<uint64_t> lookup(const ScopedPlugins::Image& image, std::string_view key) {
    if (key.empty()) return std::nullopt;
    auto it = image.exports.find(key);
    if (it == image.exports.end() && key.find('#') == key.npos)
        it = image.exports.find(symbol_nid(key));
    if (it == image.exports.end()) return std::nullopt;
    return it->second; // zero is an ambiguous alias, never a callable PC
}

// Guest bytes are untrusted. Keep each completion on exactly one JSON line.
std::string quoted_bytes(std::string_view text) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : text) {
        if (c >= 32 && c < 127 && c != '"' && c != '\\') out += char(c);
        else {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

const char* outcome(uint32_t status) {
    switch (status) {
    case missing: return "missing";
    case absent: return "absent";
    case invalid_image: case 0x80020016: return "invalid";
    case exhausted: return "exhausted";
    case fault: return "fault";
    case busy: return "busy";
    default: return int32_t(status) < 0 ? "error" : "ok";
    }
}
}

ScopedPlugins::ScopedPlugins(cpu::Engine& cpu, const content::Tree& files, const loader::Plan& plan,
                             const PreparedStartup& prepared, const services::NativeObjects& objects,
                             ServiceRegistry& registry, ServiceIndex& traps, services::ScopedCxx& lifetime)
    : engine(cpu), tree(files), base(plan), startup(prepared), objects(objects),
      providers(registry), allowed(traps), cxx(lifetime) {
    const auto* report = std::getenv("PS5_IMPORT_REPORT");
    if (report && std::string_view(report) == "lookups") lookup_sequence = 1;
    if (std::ranges::none_of(startup.targets, [](const auto& entry) {
            const auto& b = *entry.second;
            return !b.deferred && b.required.module == "libkernel.prx" &&
                   b.symbol.starts_with(services::load_start_nid);
        })) return;
    static_assert(finished + 1 < callbacks + page);
    install(engine, trampoline, "invalid_plugin_stub");
    engine.write(stub, clear_override);
    allowed.insert({finished, finished + 1});
}

void ScopedPlugins::record(std::string_view nid, unsigned thread, uint64_t caller, uint64_t event,
                           std::string_view module, uint32_t handle, std::string_view symbol,
                           uint32_t result, bool ambiguous) {
    if (!lookup_sequence) return;
    if (lookup_sequence > 4096) {
        std::fputs("PLUGIN_LOOKUP {\"truncated\":true}\n", stderr);
        lookup_sequence = 0;
        return;
    }
    // Report a guest-relative identity, independent of load bias or handle reuse.
    const loader::Mapping* owner = nullptr;
    if (const auto* plugin = executable(caller)) owner = &plugin->module();
    else for (const auto& image : base.modules)
        if (ScopedThreadExit::executable(image, caller)) { owner = &image; break; }
    const bool load = nid == services::load_start_nid;
    const auto op = load ? "load" : nid == services::dlsym_nid ? "resolve" : "unload";
    const bool success = int32_t(result) >= 0;
    const auto name = quoted_bytes(module);
    std::fprintf(stderr,
        "PLUGIN_LOOKUP {\"seq\":%u,\"event\":%llu,\"thread\":%u,\"importer\":\"%s\",\"offset\":%llu,"
        "\"op\":\"%s\",\"module\":\"%s\",\"handle\":%u,\"symbol\":\"%s\",\"provider\":\"%s\","
        "\"outcome\":\"%s\",\"result\":%u}\n",
        lookup_sequence++, static_cast<unsigned long long>(event), thread,
        owner ? quoted_bytes(owner->name).c_str() : "",
        static_cast<unsigned long long>(owner ? caller - owner->bias : 0), op, name.c_str(),
        load ? (success ? result : 0u) : handle, quoted_bytes(symbol).c_str(), success ? name.c_str() : "",
        ambiguous ? "ambiguous" : outcome(result), result);
}

ScopedPlugins::Dispatch* ScopedPlugins::caller(unsigned thread, const cpu::Registers& r, uint64_t pc) {
    // A tail call from the initializer returns to the checked callback stub.
    if (pending(thread) && r.fs == frame->fs && r.rsp == frame->sp - 32 && pc == link(trampoline))
        return &images.at(frame->handle).dispatch.at(frame->calls.front().owner);
    return executable(pc);
}

ScopedPlugins::Dispatch* ScopedPlugins::executable(uint64_t pc) {
    if (pc < loader::plugin_first || pc >= loader::plugin_end) return nullptr;
    for (auto& [handle, image] : images) {
        if (pc < image.module().bias || pc - image.module().bias >= loader::plugin_stride) continue;
        for (auto& [name, dispatch] : image.dispatch)
            if (ScopedThreadExit::executable(dispatch.module(), pc)) return &dispatch;
    }
    return nullptr;
}

void ScopedPlugins::map(Image& image, const NativeDependencies& files) {
    const auto& plan = image.plan;
    const auto bias = image.module().bias;
    const auto lazy = bias + loader::plugin_stride - page;
    index_functions(image);
    const auto functions = scoped_detail::verified_traps(plan, objects, base.modules);
    std::map<uint64_t, uint64_t> ranges;
    for (size_t i = 0; i < plan.modules.size(); ++i) {
        const auto& module = plan.modules[i];
        const auto& file = files.at(module.name);
        check(module.bias >= bias && module.bias < lazy && !module.module.tls &&
              image.dispatch.emplace(module.name, Dispatch{plan, i, {}, {}}).second, "invalid_plugin_image");
        uint64_t tail{};
        for (const auto& s : module.module.segments) {
            if (!s.memsz) continue;
            check(s.vaddr < lazy - module.bias && s.memsz <= lazy - module.bias - s.vaddr &&
                  (!s.filesz || (s.offset <= file.size() && s.filesz <= file.size() - s.offset)) &&
                  (!s.flags || (!(s.vaddr % page) &&
                   (s.flags == 1 || s.flags == 4 || s.flags == 5 || s.flags == 6))), "invalid_plugin_segment");
            const auto start = module.bias + s.vaddr;
            const auto end = loader::segment_end(module, s, tail);
            auto it = ranges.lower_bound(start);
            check((it == ranges.end() || it->first >= end) &&
                  (it == ranges.begin() || std::prev(it)->second <= start), "plugin_mapping_overlap");
            ranges.emplace_hint(it, start, end);
        }
    }
    // Borrowed startup modules are already initialized and stay resident.
    // Only the new images appear in the loader's dependency-first order.
    std::vector<loader::ModuleStartup> steps;
    size_t stops{};
    for (const auto& name : plan.initialization) {
        auto& dispatch = image.dispatch.at(name);
        steps.push_back({dispatch.index, loader::InitializerOwner::loader});
        dispatch.prior_stops = stops;
        const auto& m = dispatch.module().module;
        stops += m.fini.has_value() + m.fini_array_size / 8;
    }

    // Track each successful map separately, including partial writable
    // tails. Every later admission failure releases these in reverse order.
    image.mappings.reserve(2 * ranges.size() + 1);
    auto allocate = [&](uint64_t start, uint64_t size, unsigned flags) {
        if (size % page) engine.map_tail(start, size);
        else engine.map(start, size, flags);
        image.mappings.emplace_back(start, size);
    };
    for (const auto& module : plan.modules) {
        const auto file = std::span(files.at(module.name));
        for (const auto& s : module.module.segments) {
            if (!s.flags || !s.memsz) continue;
            const auto start = module.bias + s.vaddr, extent = ranges.at(start) - start;
            const auto full = extent & ~(page - 1);
            if (full) allocate(start, full, s.flags);
            if (extent > full) allocate(start + full, extent - full, s.flags);
            if (s.filesz) engine.write(start, file.subspan(s.offset, s.filesz));
        }
        if (module.module.compact_relative)
            for (const auto& r : module.module.relative)
                check(put(engine.memory(), module.bias + r.vaddr, r.value(module.bias)), "plugin_relocation_failed");
    }
    uint64_t deferred = 0;
    Targets targets;
    for (const auto& b : plan.bindings) {
        uint64_t value = b.value;
        if (b.deferred) {
            check(deferred < page, "plugin_deferred_limit");
            value = lazy + deferred++;
        }
        if (b.deferred || (b.selected && b.selected->source == loader::ProviderSource::runtime &&
                           b.selected->identity.kind == loader::SymbolKind::function)) {
            check(b.deferred || functions.contains(value), "invalid_plugin_service");
            targets.emplace(value, &b);
            image.dispatch.at(b.module).targets.emplace(value, &b);
        }
        check(put(engine.memory(), b.target, value), "plugin_relocation_failed");
    }
    services::verify_runtime_objects(engine.memory(), plan);
    image.start = startup_constructors(engine, plan, steps);
    image.stop = startup_constructors(engine, plan, steps, true);
    check(image.stop.size() == stops, "invalid_plugin_finalizers");
    if (deferred) {
        allocate(lazy, page, 5);
        engine.write(lazy, std::vector<uint8_t>(deferred, 0xcc));
    }
    install_traps(image, targets);
    for (auto& [name, dispatch] : image.dispatch)
        dispatch.registry.emplace(providers.for_targets(dispatch.targets));
}

void ScopedPlugins::install_traps(Image& image, const Targets& targets) {
    // Existing services keep their original callback bridges. Only new
    // qualified imports can extend the session's permitted trap set.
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
                const auto bytes = scoped_detail::service_stub(pc).size();
                check(pc - block <= page - bytes && scoped_detail::service_fits(startup.targets, pc, bytes) &&
                      scoped_detail::service_fits(extra_traps, pc, bytes), "plugin_trap_collision");
                auto first = startup.targets.lower_bound(block);
                if (first == startup.targets.end() || first->first >= block + page) {
                    if (!extra_pages.contains(block)) engine.map(block, page, 5);
                    ++extra_pages[block];
                }
                publish = true;
            }
        }
        image.targets.emplace(pc, b);
        // Account for this slot before publication so rollback can release it.
        if (!extra_traps[pc]++) allowed.insert({pc, pc + 1});
        if (publish) engine.write(pc, scoped_detail::service_stub(pc));
    }
}

void ScopedPlugins::release(uint32_t handle, bool rollback) {
    auto& image = images.at(handle);
    cxx.detach_plugin(image.plan, rollback);
    for (const auto& [pc, b] : image.targets) {
        if (startup.targets.contains(pc) || --extra_traps.at(pc)) continue;
        extra_traps.erase(pc);
        allowed.erase(pc);
        if (b->deferred) continue;
        const auto block = pc & ~(page - 1);
        if (extra_pages.contains(block) && !--extra_pages.at(block)) {
            engine.unmap_module_segment(block, page);
            extra_pages.erase(block);
        } else {
            constexpr uint8_t zeros[sizeof(scoped_detail::divide_stub)]{};
            engine.write(pc, std::span(zeros).first(scoped_detail::service_stub(pc).size()));
        }
    }
    for (auto [start, size] : image.mappings | std::views::reverse)
        engine.unmap_module_segment(start, size);
    images.erase(handle);
}

// Compare only the leaf of a selected startup module. Never use a folded
// spelling for file I/O or for opening a new plugin. Exact names win.
const loader::Mapping* ScopedPlugins::resident_module(std::span<const loader::Mapping> libraries,
                                                      std::string_view path) {
    constexpr std::string_view root = "Media/Modules/";
    auto eligible = [&](std::string_view name) {
        return name.starts_with(root) && name.ends_with(".prx") &&
               name.find('/', root.size()) == name.npos;
    };
    if (!eligible(path)) return nullptr;
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : int(c); };
    const loader::Mapping* found = nullptr;
    bool ambiguous = false;
    for (const auto& library : libraries) {
        if (library.name == path) return &library;
        if (!eligible(library.name) || !std::ranges::equal(library.name, path, {}, lower, lower)) continue;
        if (found) ambiguous = true;
        found = &library;
    }
    return ambiguous ? nullptr : found;
}

std::optional<uint32_t> ScopedPlugins::request(std::string_view nid, unsigned thread, const cpu::Registers& r,
                                               uint64_t caller, uint64_t bottom, uint64_t top, uint64_t event,
                                               bool startup_ready) {
    std::string module, symbol;
    bool ambiguous = false, finished_here = false;
    if (lookup_sequence && nid != services::load_start_nid) {
        const auto it = images.find(uint32_t(r.rdi));
        if (it != images.end()) module = it->second.module().name;
    }
    const auto result = services::ScopedSystemExtra::module_request(nid, engine.memory(), r,
        [&](std::string_view text) -> std::optional<uint32_t> {
        auto handle = uint32_t(r.rdi);
        if (nid == services::dlsym_nid) {
            if (lookup_sequence) symbol = text;
            auto it = images.find(handle);
            if (it == images.end() || !it->second.references) return absent;
            const auto address = lookup(it->second, text);
            if (!address) return absent;
            if (!*address) { ambiguous = true; return absent; }
            return put(engine.memory(), r.rdx, *address) ? 0 : fault;
        }
        const bool loading = nid == services::load_start_nid;
        if (loading && text.starts_with("/app0/")) text.remove_prefix(6);
        if (loading && lookup_sequence) module = text;
        if (frame) return busy;
        if (loading) {
            const auto* resident = resident_module(std::span(base.modules).subspan(1), text);
            if (resident) {
                text = resident->name;
                if (lookup_sequence) module = text;
            }
            for (auto& [id, image] : images) {
                if (image.module().name != text) continue;
                if (image.references == UINT32_MAX) return exhausted;
                ++image.references;
                return id;
            }
            // Reopen only a selected, initialized library by its exact path.
            // There is no second file read, mapping or startup transaction.
            if (resident) {
                if (!startup_ready) return busy;
                if (next > INT32_MAX) return exhausted;
                Image image;
                image.resident = resident;
                image.references = 1;
                try { index_functions(image); }
                catch (const std::runtime_error&) { return invalid_image; }
                images.emplace(next, std::move(image));
                return next++;
            }
            if (!loader::valid_plugin_path(text)) return missing;
            const auto bias = loader::plugin_slot(base, [&](uint64_t slot) {
                return std::ranges::any_of(images, [&](const auto& item) { return item.second.module().bias == slot; });
            });
            if (!bias || next > INT32_MAX) return exhausted;
            handle = next;
            try {
                uint64_t remaining = loader::plugin_stride;
                auto bytes = read_planned_module(tree, text, remaining);
                if (!bytes) return missing;
                // Retain exactly the snapshots used for qualification. All
                // dependency reads share the root's bounded read budget.
                NativeDependencies files;
                const auto& root = files.emplace(text, std::move(*bytes)).first->second;
                auto read = [&](std::string_view path) -> std::optional<content::Bytes> {
                    if (auto it = files.find(path); it != files.end()) return it->second;
                    auto data = read_planned_module(tree, path, remaining);
                    if (!data) return std::nullopt;
                    return files.emplace(path, std::move(*data)).first->second;
                };
                auto plan = loader::plan_plugin(std::string(text), root, bias,
                    session_catalog(&objects), base.modules, read);
                if (!plan.blockers.empty()) {
                    const auto* report = std::getenv("PS5_IMPORT_REPORT");
                    if (report && std::string_view(report) == "providers") {
                        auto reason = plan.blockers.front().substr(0, 512);
                        for (auto& c : reason) if (c < 32 || c > 126) c = '?';
                        std::fprintf(stderr, "PLUGIN_BLOCKER %s\n", reason.c_str());
                    }
                    return invalid_image;
                }
                if (plan.modules.empty() || plan.initialization.size() != plan.modules.size() ||
                    plan.initialization.back() != text) return invalid_image;
                // Dynamic groups own their mappings. Don't start a second
                // copy or borrow a provider another handle can release.
                for (const auto& module : std::span(plan.modules).subspan(1))
                    for (const auto& [id, other] : images)
                        if (other.dispatch.contains(module.name)) return busy;
                auto& image = images.try_emplace(handle).first->second;
                image.plan = std::move(plan);
                map(image, files);
                cxx.attach_plugin(image.plan);
            } catch (const std::exception&) {
                if (images.contains(handle)) release(handle, true);
                return invalid_image;
            }
            ++next;
        } else {
            auto it = images.find(handle);
            if (it == images.end()) return absent;
            auto& image = it->second;
            if (image.resident || image.references > 1) {
                if (r.r9 && !put(engine.memory(), r.r9, uint32_t{})) return fault;
                if (!--image.references) images.erase(it);
                return 0;
            }
            if (caller >= image.module().bias && caller - image.module().bias < loader::plugin_stride) return busy;
            if (r.r9 >= image.module().bias && r.r9 - image.module().bias < loader::plugin_stride) return fault;
            image.references = 0;
        }
        const auto& image = images.at(handle);
        frame.emplace(Frame{handle, thread, event, r.rsp, r.fs, caller, r.rsi, r.rdx, r.r9, loading,
                            loading ? image.start : image.stop});
        // finish records the actual result after initialization or rollback,
        // including the synchronous case with no guest entry points.
        if (frame->calls.empty()) {
            finished_here = true;
            return finish().value;
        }
        check(valid_stack(r.rsp, bottom, top) && read(engine.memory(), r.rsp, "invalid_plugin_stack") == caller,
              "invalid_plugin_stack");
        launch();
        return std::nullopt;
    });
    if (lookup_sequence && result && !finished_here)
        record(nid, thread, caller, event, module, uint32_t(r.rdi), symbol, *result, ambiguous);
    return result;
}

void ScopedPlugins::launch() {
    auto& f = *frame;
    const auto& call = f.calls.front();
    const bool root = call.owner == images.at(f.handle).module().name;
    f.compare = call.address;
    invoke(engine, f.thread, f, root ? f.bytes : 0, root ? f.args : 0, "invalid_plugin_stack");
}

std::optional<ScopedPlugins::Result> ScopedPlugins::resume(unsigned thread, const cpu::Registers& r) {
    check(pending(thread) && r.fs == frame->fs && r.rsp == frame->sp && r.rip == finished + 1 &&
          read(engine.memory(), r.rsp, "invalid_plugin_stack") == stub &&
          read(engine.memory(), r.rsp - 32, "invalid_plugin_stack") == link(trampoline), "invalid_plugin_return");
    auto& f = *frame;
    const auto& image = images.at(f.handle);
    const auto& owner = image.dispatch.at(f.calls.front().owner);
    f.calls = f.calls.subspan(1);
    // Array elements are void. Preserve the first failure while cleaning
    // up, and never replace a successful root result with a dependency's.
    const auto& module = owner.module();
    const auto direct = f.loading ? module.module.init : module.module.fini;
    if (int32_t(f.status) >= 0 && direct && f.compare == module.bias + *direct) {
        if (!owner.index || int32_t(r.rax) < 0) f.status = uint32_t(r.rax);
        if (int32_t(f.status) < 0) {
            if (f.loading) {
                // The reverse stop list ends with exactly the dependencies
                // that had finished starting before this failed DT_INIT.
                f.calls = std::span(image.stop).last(owner.prior_stops);
            } else if (!owner.index) {
                // A refused root stop leaves all of its dependencies live.
                f.calls = {};
                f.retain = true;
            }
        }
    }
    if (!f.calls.empty()) {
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
    const bool keep = f.loading ? !failed : f.retain;
    const auto result = !written ? fault : failed ? invalid_image : f.loading ? f.handle : 0u;
    if (lookup_sequence)
        record(f.loading ? services::load_start_nid : services::stop_unload_nid, f.thread, f.caller,
               f.event, images.at(f.handle).module().name, f.handle, {}, result);
    if (keep) images.at(f.handle).references = 1;
    else release(f.handle, f.loading);
    return {f.event, result, f.loading};
}
}
