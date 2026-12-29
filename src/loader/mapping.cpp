#include "loader/internal.hpp"
#include "loader/initializers.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace ps5::loader {
namespace {
constexpr uint64_t limit = 1ull << 47;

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

void exports(Mapping& image) {
    for (const auto& sym : image.module.symbols) {
        if (!visible(sym)) continue;
        if (sym.section >= 0xff00 || !backed(image.module, sym))
            throw std::runtime_error("unsupported_export");
        if (!image.exports.emplace(sym.name, image.bias + sym.value).second)
            throw std::runtime_error("duplicate_export");
        // backed() checks the complete function range against executable
        // file bytes, excluding zero-fill and the end of the segment.
        if ((sym.info & 15) == 2) image.functions.insert(sym.name);
    }
}

void validate(const Mapping& image, const Plan& plan) {
    // Every relative target has already passed the full writable span
    // check. Bounding each biased segment also bounds all compact writes.
    if (image.bias >= limit) throw std::runtime_error("address_limit");
    if (image.module.unsupported_preinit) throw std::runtime_error("unsupported_preinit_array");
    for (const auto& s : image.module.segments) {
        if (s.align && image.bias % s.align) throw std::runtime_error("misaligned_bias");
        if (s.vaddr + s.memsz > limit - image.bias) throw std::runtime_error("address_limit");
        if ((s.flags & ~7u) || (s.flags & 3) == 3)
            throw std::runtime_error("unsupported_permissions");
        for (const auto& other : plan.modules)
            for (const auto& t : other.module.segments)
                if (s.memsz && t.memsz && image.bias + s.vaddr < other.bias + t.vaddr + t.memsz &&
                    other.bias + t.vaddr < image.bias + s.vaddr + s.memsz)
                    throw std::runtime_error("mapping_overlap");
    }
}

// Exact relative paths only. A .sprx with a similar stem is evidence for a
// diagnostic, never a substitute. The reader reports absence with nullopt.
std::vector<Candidate> discover(Plan& plan, const std::string& dep, const Reader& read) {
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
            try {
                auto data = read(path);
                if (!data) continue;
                auto module = inspect(*data, false);
                c.soname = module.soname;
                c.abi = module.abi;
                c.elf_type = module.elf_type;
                c.native_exports = std::move(module.native_exports);
                c.dependencies = module.dependencies;
                auto bias = 0x50000000ull + (plan.modules.size()-1) * 0x10000000ull;
                Mapping image{path, std::move(module), bias, {}, {}};
                const auto& m = image.module;
                c.startup = CandidateStartup{m.tls, m.init, m.init_array, m.init_array_size,
                                             m.unsupported_preinit};
                if (m.elf_type != 3) c.reason = "unsupported_library_type";
                else if (!m.symbol_error.empty()) c.reason = m.symbol_error;
                else if (m.versioned) c.reason = "unsupported_symbol_version";
                else if (m.abi != plan.modules.front().module.abi) c.reason = "abi_mismatch";
                else if (alias || m.soname != dep) c.reason = "identity_mismatch";
                if (c.reason.empty()) {
                    exports(image);
                    c.exports = image.exports.size();
                    validate(image, plan);
                    selected = std::move(image);
                } else {
                    // Count visible definitions for inventory without proposing addresses.
                    c.exports = std::count_if(m.symbols.begin(), m.symbols.end(), visible);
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
    if (count == 1) {
        plan.modules.push_back(std::move(*selected));
    } else if (count > 1) {
        for (auto& c : found) if (c.reason.empty()) c.reason = "ambiguous_dependency";
    } else if (found.empty()) {
        found.push_back({dep, dep, "missing_dependency", {}, 0, {}});
    }
    return found;
}

void initialize(Plan& plan) {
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
        for (auto& c : image.module.candidates)
            if (c.reason.empty()) self(self, indices.at(c.path));
        active.erase(i);
        done.insert(i);
        plan.initialization.push_back(image.name);
    };
    visit(visit, 0);
}
}

std::vector<ModuleStartup> initializer_plan(const Plan& plan, std::optional<uint64_t> entry_call) {
    if (plan.modules.empty() || plan.initialization.size() != plan.modules.size())
        throw std::runtime_error("incomplete_initialization");
    std::map<std::string_view, size_t> indices;
    for (size_t i = 0; i < plan.modules.size(); ++i)
        if (!indices.emplace(plan.modules[i].name, i).second)
            throw std::runtime_error("ambiguous_initializer_module");

    std::vector<ModuleStartup> steps;
    std::set<std::string_view> ready;
    for (const auto& name : plan.initialization) {
        auto it = indices.find(name);
        if (it == indices.end()) throw std::runtime_error("unknown_initializer_module");
        const auto index = it->second;
        const auto& m = plan.modules[index].module;
        for (const auto& candidate : m.candidates)
            if (candidate.reason.empty() && !ready.contains(candidate.path))
                throw std::runtime_error("invalid_initialization_order");
        if (!ready.insert(name).second) throw std::runtime_error("duplicate_initializer_module");
        if (m.unsupported_preinit) throw std::runtime_error("unsupported_preinit_array");
        if (entry_call) {
            if (index || plan.modules.size() != 1 || m.elf_type != 0xfe10 || m.abi != 0x209 ||
                m.init != entry_call || m.init_array || m.init_array_size || m.entry == *entry_call)
                throw std::runtime_error("native_init_owner_unverified");
            steps.push_back({index, InitializerOwner::entry});
        } else {
            if (m.module_kind != "elf" || (m.elf_type != 2 && m.elf_type != 3) || m.abi)
                throw std::runtime_error("unsupported_startup_abi");
            if (m.init_array.has_value() != bool(m.init_array_size) || m.init_array_size % 8 ||
                m.init_array_size > 65536)
                throw std::runtime_error("invalid_initializer_array");
            steps.push_back({index, m.init || m.init_array ? InitializerOwner::loader
                                                          : InitializerOwner::none});
        }
    }
    if (steps.back().index != 0) throw std::runtime_error("invalid_initialization_order");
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
        if (!visible(sym)) continue;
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
    validate(image, {});
    validate_writes(image);
    if (evidence) *evidence = std::move(imports);
    return image;
}

static Plan build_plan(std::string entry, const Reader& read, const LinkOptions& options,
                       const LegacyServices& services) {
    Plan result;
    NativeImports scoped;
    try {
        auto data = read(entry);
        if (!data) throw std::runtime_error("missing_entry");
        auto module = options.scoped_native ? inspect_scoped(*data, scoped) : inspect(*data);
        result.modules.push_back(main_mapping(entry, std::move(module)));
    } catch (const std::runtime_error& error) {
        result.blockers.push_back(entry + ":" + error.what());
        return result;
    }
    auto& main = result.modules.front();
    try {
        validate(main, {});
        if (!main.module.symbol_error.empty()) throw std::runtime_error(main.module.symbol_error);
        if (main.module.versioned) throw std::runtime_error("unsupported_symbol_version");
        exports(main);
    } catch (const std::runtime_error& error) {
        main.exports.clear();
        main.functions.clear();
        result.blockers.push_back(entry + ":" + error.what());
    }

    // Read each dependency once in breadth-first DT_NEEDED order.
    std::map<std::string, std::vector<Candidate>> seen;
    size_t edges = 0, records = 0;
    size_t compact = main.module.compact_relative ? main.module.relative.size() : 0;
    for (size_t i = 0; i < result.modules.size(); ++i) {
        auto& m = result.modules[i].module;
        records += m.symbols.size() + m.relocations.size();
        if (records > 262144) {
            result.blockers.push_back(result.modules[i].name + ":metadata_limit");
            return result;
        }
        auto deps = m.dependencies; // discover may grow modules
        std::set<std::string> processed;
        for (const auto& dep : deps) {
            if (!processed.insert(dep).second) continue;
            if (++edges > 4096 || (!seen.contains(dep) && seen.size() >= 127)) {
                result.blockers.push_back(result.modules[i].name + ":dependency_limit");
                return result;
            }
            if (!seen.contains(dep)) {
                const auto before = result.modules.size();
                seen.emplace(dep, discover(result, dep, read));
                // Charge at discovery, before a wide graph can accumulate
                // large children waiting for breadth-first processing.
                if (result.modules.size() != before) {
                    const auto& child = result.modules.back();
                    if (child.module.compact_relative) compact += child.module.relative.size();
                    if (compact > relocation_scan_limit) {
                        result.blockers.push_back(child.name + ":relocation_scan_limit");
                        result.modules.pop_back();
                        return result;
                    }
                }
            }
            const auto& found = seen.at(dep);
            for (const auto& candidate : found) {
                records += candidate.dependencies.size();
                if (candidate.native_exports) records += 1 + candidate.native_exports->libraries.size();
            }
            if (records > 262144) {
                result.blockers.push_back(result.modules[i].name + ":metadata_limit");
                return result;
            }
            auto& candidates = result.modules[i].module.candidates;
            candidates.insert(candidates.end(), found.begin(), found.end());
        }
    }
    link(result, options, services, scoped);
    initialize(result);
    return result;
}

Plan plan_typed(std::string entry, const Reader& read, const LinkOptions& options) {
    return build_plan(std::move(entry), read, options, {});
}

Plan plan(std::string entry, const Reader& read, const LegacyServices& services) {
    return build_plan(std::move(entry), read, {}, services);
}

Plan plan(std::string entry, const Reader& read) {
    return plan_typed(std::move(entry), read, {});
}
}
