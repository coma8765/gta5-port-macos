#include "loader/internal.hpp"
#include "loader/initializers.hpp"
#include "loader/native_image.hpp"

#include <algorithm>
#include <bit>
#include <set>
#include <stdexcept>

namespace ps5::loader {
namespace {
constexpr uint64_t limit = 1ull << 47;
constexpr uint64_t page = 4096;

// Writable bytes immediately before a no-access tail must not be rounded
// into it. Each image may have at most one such partial writable page.
uint64_t segment_end(const Module& m, uint64_t bias, const Segment& s, uint64_t& tail) {
    if (bias >= limit || s.vaddr >= limit - bias || s.memsz > limit - bias - s.vaddr)
        throw std::runtime_error("address_limit");
    const auto end = bias + s.vaddr + s.memsz;
    if (!s.flags) return end;
    const auto rounded = (end + page - 1) & ~(page - 1);
    if (rounded != end && std::ranges::any_of(m.segments, [&](const auto& other) {
            return !other.flags && other.memsz && other.vaddr >= s.vaddr + s.memsz &&
                   other.vaddr < rounded - bias;
        })) {
        if (tail || s.flags != 6 || end < page) throw std::runtime_error("unsupported_scoped_tail");
        tail = end;
        return end;
    }
    return rounded;
}

bool backed(const Module& m, const Symbol& sym) {
    return std::any_of(m.segments.begin(), m.segments.end(), [&](Segment s) {
        auto length = (sym.info & 15) == 2 ? s.filesz : s.memsz;
        if ((sym.info & 15) == 2 && !(s.flags & 1)) return false;
        return sym.value >= s.vaddr && sym.value - s.vaddr < length &&
               sym.size <= length - (sym.value - s.vaddr);
    });
}

bool visible(const Symbol& sym) {
    auto binding = sym.info >> 4, type = sym.info & 15;
    return sym.section && !sym.name.empty() && (binding == 1 || binding == 2) &&
           ((sym.visibility & 3) == 0 || (sym.visibility & 3) == 3) && type <= 2;
}

// A zero-size global SHN_ABS / STT_NOTYPE marker in a native PRX is
// metadata. It has no mapped guest address, even if its value falls in a LOAD.
bool native_marker(const Module& m, const Symbol& s) {
    return m.elf_type == 0xfe18 && s.section == 0xfff1 && s.info == 0x10 &&
           !s.visibility && !s.size;
}
}

uint64_t segment_end(const Mapping& image, const Segment& s, uint64_t& tail) {
    return segment_end(image.module, image.bias, s, tail);
}

uint64_t native_bias(const Module& m, std::span<const Mapping> resident,
                     std::span<const AddressRange> reserved, uint64_t first, uint64_t ceiling) {
    uint64_t alignment = page;
    for (const auto& s : m.segments) {
        if (s.align && !std::has_single_bit(s.align)) throw std::runtime_error("invalid_segment");
        alignment = std::max(alignment, s.align);
    }
    if (alignment > limit || first >= limit || ceiling > limit)
        throw std::runtime_error("address_limit");
    auto align = [=](uint64_t value) { return (value + alignment - 1) & ~(alignment - 1); };

    // Page-aligned moves preserve all rounded extents, including zero-fill.
    first = align(first);
    uint64_t preferred = first, tail = 0;
    std::vector<AddressRange> loads, occupied;
    for (const auto& s : m.segments)
        if (s.memsz) loads.push_back({s.vaddr, segment_end(m, first, s, tail) - first});
    for (auto r : reserved) {
        if (r.start > r.end || r.end > limit) throw std::runtime_error("address_limit");
        if (r.start != r.end) occupied.push_back(r);
    }
    for (const auto& image : resident) {
        if (image.bias < ceiling) preferred = std::max(preferred, align(image.bias));
        tail = 0;
        for (const auto& s : image.module.segments) {
            if (!s.memsz) continue;
            const auto end = segment_end(image, s, tail);
            occupied.push_back({image.bias + s.vaddr, end});
        }
    }

    // A prefix maximum finds the furthest blocking end even for nested
    // reservations. Skip directly past every collision at this bias.
    std::ranges::sort(occupied, {}, &AddressRange::start);
    for (size_t i = 1; i < occupied.size(); ++i)
        occupied[i].end = std::max(occupied[i].end, occupied[i - 1].end);
    auto search = [&](uint64_t bias, uint64_t stop) -> std::optional<uint64_t> {
        while (bias < stop) {
            auto next = bias;
            for (auto load : loads) {
                if (load.end > ceiling - bias) return {};
                auto it = std::ranges::lower_bound(occupied, bias + load.end, {}, &AddressRange::start);
                if (it != occupied.begin() && std::prev(it)->end > bias + load.start)
                    next = std::max(next, std::prev(it)->end - load.start);
            }
            if (next == bias) return bias;
            bias = align(next);
        }
        return {};
    };
    // Prefer discovery order. A large alignment or a sparse image can
    // leave the only valid bias below a previously placed library.
    if (auto bias = search(preferred, ceiling)) return *bias;
    if (auto bias = search(first, std::min(preferred, ceiling))) return *bias;
    throw std::runtime_error("native_placement_exhausted");
}

void index_exports(Mapping& image) {
    const auto& m = image.module;
    if (m.elf_type == 0xfe18)
        for (const auto& r : m.relocations)
            if (r.symbol < m.symbols.size() && native_marker(m, m.symbols[r.symbol]))
                throw std::runtime_error("unsupported_export");
    for (const auto& sym : image.module.symbols) {
        if (!visible(sym) || native_marker(m, sym)) continue;
        if (sym.section >= 0xff00 || !backed(image.module, sym))
            throw std::runtime_error("unsupported_export");
        if (!image.exports.emplace(sym.name, image.bias + sym.value).second)
            throw std::runtime_error("duplicate_export");
        // backed() checks the complete function range against executable
        // file bytes, excluding zero-fill and the end of the segment.
        if ((sym.info & 15) == 2) image.functions.insert(sym.name);
    }
}

void validate_mapping(const Mapping& image, std::span<const Mapping> resident) {
    // Every relative target has already passed the full writable span
    // check. Bounding each biased segment also bounds all compact writes.
    if (image.bias >= limit) throw std::runtime_error("address_limit");
    if (image.module.unsupported_preinit) throw std::runtime_error("unsupported_preinit_array");
    for (const auto& s : image.module.segments) {
        if (s.align && image.bias % s.align) throw std::runtime_error("misaligned_bias");
        if (s.vaddr + s.memsz > limit - image.bias) throw std::runtime_error("address_limit");
        if ((s.flags & ~7u) || (s.flags & 3) == 3)
            throw std::runtime_error("unsupported_permissions");
        for (const auto& other : resident)
            for (const auto& t : other.module.segments)
                if (s.memsz && t.memsz && image.bias + s.vaddr < other.bias + t.vaddr + t.memsz &&
                    other.bias + t.vaddr < image.bias + s.vaddr + s.memsz)
                    throw std::runtime_error("mapping_overlap");
    }
}

// The imported symbol suffix names IDs local to the caller. Match against
// the provider's own library IDs and module ID zero, never the raw suffix.
std::string match_application_library(const Mapping& image, const NativeImports& imports,
                                      std::string_view dep, const LinkOptions& options) {
    const auto& m = image.module;
    if (!options.scoped_native || m.elf_type != 0xfe18 || !dep.ends_with(".prx") ||
        image.name != "Media/Modules/" + std::string(dep)) return "unsupported_library_type";
    if (!imports.valid || !image.native_imports.valid || !m.native_exports)
        return "invalid_native_tags";
    const auto& tags = *m.native_exports;
    if (m.abi != 0x209 || m.abi != imports.abi) return "abi_mismatch";
    if (!m.soname.empty() && m.soname != dep) return "identity_mismatch";
    for (const auto& offer : options.native_dependencies)
        if (offer.dependency == dep || offer.module == tags.module.name) return "ambiguous_dependency";
    auto mod = std::ranges::find_if(imports.modules, [&](const auto& item) {
        return item.second.dependency == dep;
    });
    if (mod == imports.modules.end() || mod->second.name != tags.module.name) return "module_mismatch";
    if (mod->second.version != tags.module.version) return "version_mismatch";

    std::map<std::string_view, const Symbol*> definitions;
    for (const auto& s : m.symbols)
        if (visible(s) && !definitions.emplace(s.name, &s).second) return "duplicate_export";
    bool requested = false;
    for (const auto& ref : imports.symbols) {
        if (ref.module != mod->first) continue;
        requested = true;
        const auto& lib = imports.libraries.at(ref.library);
        auto exported = std::ranges::find_if(tags.libraries, [&](const auto& item) {
            return item.second.name == lib.name;
        });
        if (exported == tags.libraries.end()) return "module_mismatch";
        if (exported->second.version != lib.version) return "version_mismatch";
        auto symbol = definitions.find(ref.nid + "#" + native_alphabet.at(exported->first) + "#A");
        if (symbol == definitions.end() || native_marker(m, *symbol->second)) return "unresolved_symbol";
        if (!ref.type || (symbol->second->info & 15) != ref.type) return "symbol_kind_mismatch";
    }
    return requested ? "" : "unreferenced_dependency";
}

namespace {
uint64_t application_bias(const Module& module, std::span<const Mapping> prior,
                          std::span<const AddressRange> reserved) {
    return native_bias(module, prior, reserved, 0x50000000, plugin_first);
}

// Exact relative paths only. A .sprx with a similar stem is evidence for a
// diagnostic, never a substitute. The reader reports absence with nullopt.
std::vector<Candidate> discover(Plan& plan, const std::string& dep, const Reader& read,
                                size_t parent, const LinkOptions& options, BundledFiles* files) {
    std::vector<Candidate> found;
    std::optional<Mapping> selected;
    constexpr auto modules = "Media/Modules/";
    const bool prx = dep.ends_with(".prx");
    for (std::string prefix : {"", "sce_module/", "fakelib/", modules}) {
        // Application modules are requested by their exact PRX names.
        if (prefix == modules && !prx) continue;
        for (bool alias : {false, true}) {
            if (alias && (!prx || prefix == modules)) continue;
            auto path = prefix + (alias ? dep.substr(0, dep.size()-4) + ".sprx" : dep);
            Candidate c{dep, path, {}, {}, 0, {}};
            auto* snapshot = files && prx && !alias && prefix == "sce_module/" ? &(*files)[path] : nullptr;
            try {
                auto data = read(path);
                if (!data) continue;
                NativeImports imports;
                auto module = options.scoped_native && prefix == "Media/Modules/"
                    ? inspect_scoped(*data, imports, false) : inspect(*data, false);
                c.soname = module.soname;
                c.abi = module.abi;
                c.elf_type = module.elf_type;
                c.native_exports = module.native_exports;
                c.dependencies = module.dependencies;
                Mapping image{path, std::move(module), 0, {}, {}, std::move(imports)};
                const auto& m = image.module;
                c.startup = CandidateStartup{m.tls, m.init, m.init_array, m.init_array_size,
                                             m.unsupported_preinit};
                if (m.elf_type == 0xfe18)
                    c.reason = match_application_library(image, plan.modules[parent].native_imports, dep, options);
                else if (m.elf_type != 3) c.reason = "unsupported_library_type";
                else if (!m.symbol_error.empty()) c.reason = m.symbol_error;
                else if (m.versioned) c.reason = "unsupported_symbol_version";
                else if (m.abi != plan.modules.front().module.abi) c.reason = "abi_mismatch";
                else if (alias || m.soname != dep) c.reason = "identity_mismatch";
                if (c.reason.empty()) {
                    image.bias = m.elf_type == 0xfe18
                        ? application_bias(m, plan.modules, options.native_reservations)
                        : 0x50000000ull + (plan.modules.size() - 1) * 0x10000000ull;
                    index_exports(image);
                    c.exports = image.exports.size();
                    validate_mapping(image, plan.modules);
                    selected = std::move(image);
                } else {
                    // Count visible definitions for inventory without proposing addresses.
                    c.exports = std::count_if(m.symbols.begin(), m.symbols.end(), visible);
                    if (snapshot && m.elf_type == 0xfe18 && m.native_exports)
                        *snapshot = std::move(data);
                }
            } catch (const std::runtime_error& error) {
                c.reason = error.what();
            }
            found.push_back(std::move(c));
        }
    }
    auto count = std::count_if(found.begin(), found.end(), [](const auto& c) {
        return c.reason.empty();
    });
    if (count == 1 && (selected->module.elf_type != 0xfe18 || found.size() == 1)) {
        plan.modules.push_back(std::move(*selected));
    } else if (count) {
        for (auto& c : found) if (c.reason.empty()) c.reason = "ambiguous_dependency";
    } else if (found.empty()) {
        found.push_back({dep, dep, "missing_dependency", {}, 0, {}});
    }
    return found;
}

}

void initialize(Plan& plan, std::span<const Mapping> resident) {
    std::map<std::string, size_t> indices;
    for (size_t i = 0; i < plan.modules.size(); ++i) indices.emplace(plan.modules[i].name, i);
    std::set<size_t> done, active;
    auto visit = [&](auto&& self, size_t i) -> void {
        if (done.contains(i)) return;
        auto& image = plan.modules[i];
        if (!active.insert(i).second) {
            plan.blockers.push_back(image.name + ":dependency_cycle");
            return;
        }
        for (const auto& c : image.module.candidates) {
            if (!c.reason.empty()) continue;
            if (auto child = indices.find(c.path); child != indices.end()) self(self, child->second);
            else if (std::ranges::find(resident, c.path, &Mapping::name) == resident.end())
                plan.blockers.push_back(image.name + ":missing_dependency:" + c.path);
        }
        active.erase(i);
        done.insert(i);
        plan.initialization.push_back(image.name);
    };
    visit(visit, 0);
}

std::vector<ModuleStartup> initializer_plan(const Plan& plan, std::optional<uint64_t> entry_call,
                                            bool native_dependencies) {
    if (plan.modules.empty() || plan.initialization.size() != plan.modules.size())
        throw std::runtime_error("incomplete_initialization");
    std::map<std::string_view, size_t> indices;
    for (size_t i = 0; i < plan.modules.size(); ++i)
        if (!indices.emplace(plan.modules[i].name, i).second)
            throw std::runtime_error("ambiguous_initializer_module");

    const bool scoped = entry_call && plan.modules.size() > 1;
    if (scoped && !native_dependencies) throw std::runtime_error("native_init_owner_unverified");
    std::vector<ModuleStartup> steps;
    std::set<std::string_view> ready, selected;
    for (const auto& name : plan.initialization) {
        auto it = indices.find(name);
        if (it == indices.end()) throw std::runtime_error("unknown_initializer_module");
        const auto index = it->second;
        const auto& m = plan.modules[index].module;
        std::set<std::string_view> needed;
        if (scoped)
            for (const auto& dep : m.dependencies)
                if (!plan.stateless_dependencies.contains(dep)) needed.insert(dep);
        for (const auto& c : m.candidates) {
            if (!c.reason.empty()) continue;
            if (!ready.contains(c.path)) throw std::runtime_error("invalid_initialization_order");
            if (scoped) {
                if (!needed.erase(c.dependency) || !c.dependency.ends_with(".prx") ||
                    (c.path != "Media/Modules/" + c.dependency && c.path != "sce_module/" + c.dependency))
                    throw std::runtime_error("native_dependency_startup_unverified");
                selected.insert(c.path);
            }
        }
        if (!needed.empty()) throw std::runtime_error("native_dependency_startup_unverified");
        if (!ready.insert(name).second) throw std::runtime_error("duplicate_initializer_module");
        if (m.unsupported_preinit) throw std::runtime_error("unsupported_preinit_array");
        if (entry_call && index == 0) {
            if (m.elf_type != 0xfe10 || m.abi != 0x209 ||
                m.init != entry_call || m.init_array || m.init_array_size || m.entry == *entry_call)
                throw std::runtime_error("native_init_owner_unverified");
            steps.push_back({index, InitializerOwner::entry});
        } else {
            if (scoped ? (m.elf_type != 0xfe18 || m.abi != 0x209)
                       : (m.module_kind != "elf" || (m.elf_type != 2 && m.elf_type != 3) || m.abi))
                throw std::runtime_error("unsupported_startup_abi");
            if (m.init_array.has_value() != bool(m.init_array_size) || m.init_array_size % 8 ||
                m.init_array_size > 65536)
                throw std::runtime_error("invalid_initializer_array");
            if (scoped && m.init_array && std::ranges::none_of(m.segments, [&](const auto& s) {
                    return (s.flags & 4) && *m.init_array >= s.vaddr && m.init_array_size <= s.memsz &&
                           *m.init_array - s.vaddr <= s.memsz - m.init_array_size;
                })) throw std::runtime_error("invalid_initializer_array");
            steps.push_back({index, m.init || m.init_array ? InitializerOwner::loader
                                                          : InitializerOwner::none});
        }
    }
    if (steps.back().index != 0) throw std::runtime_error("invalid_initialization_order");
    // A topological list alone may contain disconnected images. Every PRX
    // must have an incoming DT_NEEDED edge from a later module in that list.
    if (scoped && selected.size() + 1 != steps.size())
        throw std::runtime_error("native_dependency_startup_unverified");
    return steps;
}

bool valid_runtime_address(const Plan& plan, const Provider& provider) {
    if (provider.address >= limit) return false;
    if (provider.identity.kind != SymbolKind::function) return true;
    // Runtime stubs can live outside the ELF images, but cannot override NX.
    for (const auto& image : plan.modules) {
        if (provider.address < image.bias) continue;
        auto offset = provider.address - image.bias;
        for (const auto& s : image.module.segments)
            if (!(s.flags & 1) && offset >= s.vaddr && offset - s.vaddr < s.memsz)
                return false;
    }
    return true;
}

std::optional<uint64_t> Mapping::callable(std::string_view symbol) const {
    auto it = functions.find(symbol);
    if (it == functions.end()) return std::nullopt;
    return exports.at(*it);
}

std::vector<Provider> guest_exports(const Mapping& image) {
    std::vector<Provider> result;
    const auto& m = image.module;
    for (const auto& sym : m.symbols) {
        if (!visible(sym) || native_marker(m, sym)) continue;
        auto it = image.exports.find(sym.name);
        if (it == image.exports.end()) continue;
        SymbolIdentity id;
        id.identifier = sym.name;
        if (!m.soname.empty()) id.module = m.soname;
        id.abi = m.abi;
        if (image.callable(sym.name)) id.kind = SymbolKind::function;
        else if ((sym.info & 15) == 1) id.kind = SymbolKind::data;
        result.push_back({std::move(id), ProviderSource::guest, it->second});
    }
    return result;
}

static Mapping main_mapping(std::string entry, Module module) {
    const uint64_t bias = module.elf_type == 2 ? 0 : 0x800000;
    return {std::move(entry), std::move(module), bias, {}, {}};
}

Mapping inspect_main(std::string entry, std::span<const uint8_t> file, NativeImports* evidence) {
    // Scoped inspection also rejects duplicate relocation tags and table aliasing.
    NativeImports imports;
    auto image = main_mapping(std::move(entry), inspect_scoped(file, imports));
    validate_mapping(image, {});
    validate_writes(image);
    if (evidence) *evidence = std::move(imports);
    return image;
}

static bool discover_plan(Plan& result, const std::string& entry, const Reader& read,
                          const LinkOptions& options, BundledFiles& files) {
    NativeImports scoped;
    try {
        auto data = read(entry);
        if (!data) throw std::runtime_error("missing_entry");
        auto module = options.scoped_native ? inspect_scoped(*data, scoped) : inspect(*data);
        result.modules.push_back(main_mapping(entry, std::move(module)));
    } catch (const std::runtime_error& error) {
        result.blockers.push_back(entry + ":" + error.what());
        return false;
    }
    auto& main = result.modules.front();
    main.native_imports = std::move(scoped);
    try {
        validate_mapping(main, {});
        if (!main.module.symbol_error.empty()) throw std::runtime_error(main.module.symbol_error);
        if (main.module.versioned) throw std::runtime_error("unsupported_symbol_version");
        index_exports(main);
    } catch (const std::runtime_error& error) {
        main.exports.clear();
        main.functions.clear();
        result.blockers.push_back(entry + ":" + error.what());
    }

    // Read each dependency once in breadth-first DT_NEEDED order.
    std::map<std::string, std::vector<Candidate>> seen;
    std::map<std::string, size_t> native_children;
    size_t edges = 0, records = 0;
    size_t compact = main.module.compact_relative ? main.module.relative.size() : 0;
    for (size_t i = 0; i < result.modules.size(); ++i) {
        auto& m = result.modules[i].module;
        records += m.symbols.size() + m.relocations.size();
        if (records > 262144) {
            result.blockers.push_back(result.modules[i].name + ":metadata_limit");
            return false;
        }
        auto deps = m.dependencies; // discover may grow modules
        std::set<std::string> processed;
        for (const auto& dep : deps) {
            if (!processed.insert(dep).second) continue;
            if (++edges > 4096 || (!seen.contains(dep) && seen.size() >= 127)) {
                result.blockers.push_back(result.modules[i].name + ":dependency_limit");
                return false;
            }
            if (!seen.contains(dep)) {
                const auto before = result.modules.size();
                seen.emplace(dep, discover(result, dep, read, i, options, options.scoped_native ? &files : nullptr));
                // Charge at discovery, before a wide graph can accumulate
                // large children waiting for breadth-first processing.
                if (result.modules.size() != before) {
                    const auto& child = result.modules.back();
                    if (child.module.elf_type == 0xfe18) native_children.emplace(dep, before);
                    if (child.module.compact_relative) compact += child.module.relative.size();
                    if (compact > relocation_scan_limit) {
                        result.blockers.push_back(child.name + ":relocation_scan_limit");
                        result.modules.pop_back();
                        return false;
                    }
                }
            } else if (auto child = native_children.find(dep); child != native_children.end()) {
                // Shared dependencies may have different local IDs in each importer.
                auto reason = match_application_library(result.modules[child->second],
                                                        result.modules[i].native_imports, dep, options);
                if (!reason.empty()) {
                    result.blockers.push_back(result.modules[i].name + ":" + reason + ":" + dep);
                    return false;
                }
            }
            const auto& found = seen.at(dep);
            for (const auto& candidate : found) {
                records += candidate.dependencies.size();
                if (candidate.native_exports) records += 1 + candidate.native_exports->libraries.size();
            }
            if (records > 262144) {
                result.blockers.push_back(result.modules[i].name + ":metadata_limit");
                return false;
            }
            auto& candidates = result.modules[i].module.candidates;
            candidates.insert(candidates.end(), found.begin(), found.end());
        }
    }
    return true;
}

static void link_scoped(Plan& plan, const LinkOptions& options, const Reader& read, BundledFiles& files) {
    const auto count = plan.modules.size();
    link_bundled(plan, options, read, files);
    // Only the final graph, after bundled selection or rollback, determines
    // the TLS extent and active services. The support arena starts at plugin_first.
    if (count <= 1 || !options.selected_reservations) return;
    const auto selected = options.selected_reservations(plan);
    if (selected.empty()) return;
    auto reserved = options.native_reservations;
    reserved.insert(reserved.end(), selected.begin(), selected.end());
    bool moved = false;
    for (size_t i = 1; i < count; ++i) {
        auto& image = plan.modules[i];
        const auto prior = std::span<const Mapping>(plan.modules).first(i);
        if (image.module.elf_type == 0xfe18) {
            const auto bias = application_bias(image.module, prior, reserved);
            if (bias != image.bias) {
                image.bias = bias;
                image.exports.clear();
                image.functions.clear();
                index_exports(image);
                moved = true;
            }
        }
        if (moved) validate_mapping(image, prior);
    }
    if (!moved) return;

    // Recompute every write and provider address from the same snapshots.
    // Selection must be stable after this single, bounded re-placement.
    auto blockers = std::exchange(plan.blockers, {});
    plan.bindings.clear();
    plan.stateless_dependencies.clear();
    link(plan, options, {}, plan.modules.front().native_imports);
    if (!blockers.empty()) plan.blockers = std::move(blockers);
    if (options.selected_reservations(plan) != selected)
        throw std::runtime_error("unstable_native_placement");
}

static Plan build_plan(std::string entry, const Reader& read, const LinkOptions& options,
                       const LegacyServices& services) {
    BundledFiles files;
    Plan result;
    if (!discover_plan(result, entry, read, options, files)) return result;
    if (options.scoped_native && result.blockers.empty()) {
        try {
            link_scoped(result, options, read, files);
        } catch (const std::runtime_error& error) {
            // Never expose a partially moved graph or provisional addresses.
            return Plan{.blockers = {error.what()}};
        }
        return result;
    }
    link(result, options, services, result.modules.front().native_imports);
    initialize(result);
    return result;
}

// Preserve structural checks even when static extraction lacks runtime
// backing. Bindings select the layout but never leave this function.
std::vector<Mapping> inspect_application_mappings(std::string entry, const Reader& read,
                                                  const LinkOptions& options) {
    BundledFiles files;
    Plan plan;
    if (!options.scoped_native || !discover_plan(plan, entry, read, options, files))
        throw std::runtime_error("invalid_application_mappings");
    initialize(plan);
    if (!plan.blockers.empty() || plan.initialization.size() != plan.modules.size())
        throw std::runtime_error("invalid_application_mappings");
    for (const auto& image : plan.modules) {
        for (const auto& c : image.module.candidates) {
            if (c.reason == "module_read_limit" || placement_error(c)) throw std::runtime_error(c.reason);
            if (c.reason == "ambiguous_dependency" ||
                (!c.reason.empty() && c.path.starts_with("Media/Modules/")))
                throw std::runtime_error("unverified_application_library");
        }
        if (&image != &plan.modules.front()) {
            if (image.module.elf_type != 0xfe18 || !image.native_imports.valid ||
                !image.module.native_exports)
                throw std::runtime_error("unverified_application_library");
            validate_writes(image);
        }
    }
    if (options.selected_reservations && plan.modules.size() > 1) {
        const auto count = plan.modules.size();
        plan.initialization.clear();
        link_scoped(plan, options, read, files);
        plan.modules.resize(count);
    }
    return std::move(plan.modules);
}

Plan plan_typed(std::string entry, const Reader& read, const LinkOptions& options) {
    return build_plan(std::move(entry), read, options, {});
}

Plan plan_plugin(std::string path, std::span<const uint8_t> file, uint64_t bias,
                 const LinkOptions& options, std::span<const Mapping> resident, const Reader& read) {
    Plan result;
    try {
        if (!options.scoped_native || !valid_plugin_path(path))
            throw std::runtime_error("invalid_plugin_path");
        Mapping image{std::move(path), {}, bias};
        auto& m = image.module;
        m = inspect_plugin(file, image.native_imports);
        if (!native_image(m) || m.elf_type != 0xfe18 || m.abi != 0x209 ||
            !m.native_exports || !image.native_imports.valid)
            throw std::runtime_error("invalid_plugin_image");
        if (!m.soname.empty() && image.name != "Media/Plugins/" + m.soname)
            throw std::runtime_error("identity_mismatch");
        if (m.tls) throw std::runtime_error("unsupported_plugin_tls");
        validate_mapping(image, resident);
        index_exports(image);
        result.modules.push_back(std::move(image));
        BundledFiles files;
        link_bundled(result, options, read, files, resident);
    } catch (const std::runtime_error& error) {
        result.blockers.emplace_back(error.what());
    }
    return result;
}

Plan plan(std::string entry, const Reader& read, const LegacyServices& services) {
    return build_plan(std::move(entry), read, {}, services);
}

Plan plan(std::string entry, const Reader& read) {
    return plan_typed(std::move(entry), read, {});
}
}
