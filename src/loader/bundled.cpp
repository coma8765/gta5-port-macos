#include "loader/internal.hpp"
#include "loader/initializers.hpp"
#include "loader/native_tls.hpp"

#include <algorithm>
#include <stdexcept>

namespace ps5::loader {
uint64_t plugin_slot(const Plan& plan, const std::function<bool(uint64_t)>& occupied) {
    for (uint64_t bias = plugin_first; bias < plugin_end; bias += plugin_stride) {
        if (occupied && occupied(bias)) continue;
        // Include inaccessible reservations and rounded startup pages.
        if (std::ranges::none_of(plan.modules, [&](const auto& image) {
                return std::ranges::any_of(image.module.segments, [&](const auto& s) {
                    const auto start = image.bias + s.vaddr;
                    return s.memsz && start < bias + plugin_stride && start + s.memsz > bias;
                });
            })) return bias;
    }
    return 0;
}

namespace {
constexpr uint64_t page = 4096;

// An existing startup image already owns its initialization, TLS and storage.
// A plugin or a newly discovered provider may borrow that exact image, or
// request a new file by its canonical PRX name. Never search the host.
void dependencies(Mapping& image, std::span<const Mapping> startup) {
    for (const auto& dep : image.module.dependencies) {
        const std::string app = "Media/Modules/" + dep, bundled = "sce_module/" + dep;
        const Mapping* owner{};
        for (const auto& item : startup) {
            if (item.name != app && item.name != bundled) continue;
            if (owner) throw std::runtime_error("ambiguous_dependency:" + dep);
            owner = &item;
        }
        image.module.candidates.push_back({dep, owner ? owner->name : bundled,
            owner ? "" : "missing_dependency", {}, 0, {}});
    }
}

uint64_t end_of(const Mapping& image) {
    uint64_t end = image.bias;
    for (const auto& s : image.module.segments)
        end = std::max(end, image.bias + s.vaddr + s.memsz);
    return (end + page - 1) & ~(page - 1);
}

// Only validated, file-backed exports are indexed. A provider with a valid
// runtime replacement need not occupy any address space or start children.
struct Trial {
    size_t report;
    Mapping image;
    std::string error;
};

void stage(Plan& plan, const LinkOptions& options, const Reader& read, BundledFiles& files,
           PluginResidents resident) {
    const auto count = plan.modules.size();
    const auto startup = resident.value_or(std::span<const Mapping>{});
    if (resident) dependencies(plan.modules.front(), startup);
    // The loader's dynamic arena lies between startup data and the worker
    // stacks. A plugin group shares its slot and leaves the last page for PLT stops.
    uint64_t cursor = resident ? end_of(plan.modules.front()) : plugin_first;
    const auto limit = resident ? plan.modules.front().bias + plugin_stride - page : plugin_end;
    if (!resident)
        for (const auto& image : plan.modules) cursor = std::max(cursor, end_of(image));
    std::map<std::string, Trial> trials;
    size_t edges = 0, records = 0, relatives = 0;
    for (const auto& image : plan.modules) {
        records += image.module.symbols.size() + image.module.relocations.size();
        if (image.module.compact_relative) relatives += image.module.relative.size();
    }
    for (size_t i = 0; i < plan.modules.size(); ++i) {
        for (size_t j = 0; j < plan.modules[i].module.candidates.size(); ++j) {
            const auto& parent = plan.modules[i];
            const auto& c = parent.module.candidates[j];
            if (++edges > 4096) throw std::runtime_error(parent.name + ":dependency_limit");
            if (c.reason.empty() || !c.dependency.ends_with(".prx") || c.path != "sce_module/" + c.dependency ||
                (c.reason != "unsupported_library_type" && c.reason != "missing_dependency")) continue;
            if (std::ranges::count(parent.module.candidates, c.dependency, &Candidate::dependency) != 1)
                continue; // The existing qualifier rejects competing candidates.
            auto [file, first] = files.try_emplace(c.path);
            if (files.size() > 127) throw std::runtime_error(parent.name + ":dependency_limit");
            if (first && read) {
                try { file->second = read(c.path); }
                catch (const std::runtime_error& e) {
                    throw std::runtime_error(parent.name + ":" + e.what() + ":" + c.path);
                }
            }
            if (!file->second) continue;

            auto [it, added] = trials.try_emplace(c.path);
            auto& trial = it->second;
            if (added) {
                trial.report = plan.bundled.size();
                auto& report = plan.bundled.emplace_back(BundledProvider{parent.name, c.path, {}});
                auto& image = trial.image;
                image.name = c.path;
                try {
                    const auto& file_bytes = *file->second;
                    auto& m = image.module;
                    m = resident ? inspect_plugin(file_bytes, image.native_imports)
                                 : inspect_scoped(file_bytes, image.native_imports, false);
                    const auto& refs = image.native_imports.symbols;
                    report.imports = refs.size();
                    report.eager = std::ranges::count(refs, true, &NativeImports::Reference::eager);
                    if (!m.symbol_error.empty()) throw std::runtime_error(m.symbol_error);
                    if (m.versioned) throw std::runtime_error("unsupported_symbol_version");
                    index_exports(image);
                } catch (const std::runtime_error& e) {
                    trial.error = e.what();
                }
            }
            auto& report = plan.bundled[trial.report];
            if (report.selected) continue; // Rechecked for each importer during link.
            auto& image = trial.image;
            bool needed{};
            report.reason = trial.error.empty() ? match_bundled_library(image, parent.native_imports,
                c.dependency, options, needed) : trial.error;
            if (!report.reason.empty()) continue;
            if (!needed) {
                report.reason = "runtime_covered";
                continue;
            }
            report.importer = parent.name;
            try {
                const auto& m = image.module;
                if (resident && m.tls) throw std::runtime_error("unsupported_plugin_tls");
                if (m.compact_relative) relatives += m.relative.size();
                if (relatives > relocation_scan_limit) throw std::runtime_error("relocation_scan_limit");
                records += m.symbols.size() + m.relocations.size();
                if (records > 262144) throw std::runtime_error("metadata_limit");
                uint64_t align = page;
                for (const auto& s : m.segments) align = std::max(align, s.align);
                if (align > limit) throw std::runtime_error("address_limit");
                image.bias = (cursor + align - 1) & ~(align - 1);
                validate_mapping(image, plan.modules);
                validate_mapping(image, startup);
                cursor = end_of(image);
                if (cursor > limit) throw std::runtime_error("address_limit");
                for (auto& [name, value] : image.exports) value += image.bias;
                validate_writes(image);
                dependencies(image, resident ? startup : std::span<const Mapping>(plan.modules).first(count));
                report.selected = true;
                plan.modules.push_back(std::move(image));
            } catch (const std::runtime_error& e) {
                throw std::runtime_error(report.path + ":" + e.what());
            }
        }
    }
    // A later importer may require a library fully covered for an earlier
    // caller. Requalify every incoming edge against the same selected image.
    for (auto& image : plan.modules)
        for (auto& c : image.module.candidates) {
            auto trial = trials.find(c.path);
            if (trial != trials.end() && plan.bundled[trial->second.report].selected)
                c.reason.clear();
        }
}

void finish(Plan& plan, const LinkOptions& options, PluginResidents resident) {
    initialize(plan, resident.value_or(std::span<const Mapping>{}));
    link(plan, options, {}, plan.modules.front().native_imports, resident);
}

void diagnose(Plan& plan) {
    // Preserve the ordinary inventory diagnostics for unsupported metadata.
    // Where a usable provider was requested, name its failing dependency.
    for (const auto& report : plan.bundled) {
        if (report.reason.empty() || report.reason == "runtime_covered" ||
            report.reason == "invalid_native_tags") continue;
        const auto found = std::ranges::find_if(plan.blockers, [&](const auto& item) {
            return item.starts_with(report.importer + ":") && item.ends_with(":" + report.path);
        });
        if (found != plan.blockers.end()) *found = report.path + ":" + report.reason;
        else if (std::ranges::any_of(plan.bindings, [&](const Binding& b) {
            return b.module == report.importer && b.decision == BindingDecision::rejected &&
                   b.required.module && report.path == "sce_module/" + *b.required.module;
        })) plan.blockers.push_back(report.path + ":" + report.reason);
    }
}
}

// Stage the whole extension before publishing any guest bindings. If a
// transitive dependency breaks admission, relink the original graph. This
// preserves valid runtime calls and lazy stops without retaining a guest PC.
void link_bundled(Plan& plan, const LinkOptions& options, const Reader& read,
                  BundledFiles& files, PluginResidents resident) {
    const auto count = plan.modules.size();
    std::string failure;
    try {
        stage(plan, options, read, files, resident);
        finish(plan, options, resident);
        diagnose(plan);
        if (plan.modules.size() == count) return;
        if (plan.blockers.empty()) {
            if (!resident) native_tls_layout(plan.modules, main_thread_fs);
            std::vector<ModuleStartup> steps;
            for (const auto& name : plan.initialization) {
                const auto it = std::ranges::find(plan.modules, name, &Mapping::name);
                auto index = size_t(it - plan.modules.begin());
                if (index >= count) steps.push_back({index, InitializerOwner::loader});
            }
            resolve_initializers(plan, steps, false);
            if (resident) resolve_initializers(plan, steps, true);
            return;
        }
        failure = plan.blockers.front();
    } catch (const std::runtime_error& error) {
        failure = error.what();
    }

    plan.modules.resize(count);
    for (auto& item : plan.bundled) {
        if (!item.selected && !item.reason.empty()) continue;
        item.reason = failure;
        item.selected = false;
        for (auto& image : plan.modules)
            for (auto& c : image.module.candidates)
                if (c.path == item.path)
                    c.reason = resident ? "missing_dependency" : "unsupported_library_type";
    }
    plan.bindings.clear();
    plan.initialization.clear();
    plan.stateless_dependencies.clear();
    plan.blockers.clear();
    finish(plan, options, resident);
    if (!plan.blockers.empty() || plan.bundled.empty() || failure.find(":module_read_limit:") != failure.npos)
        plan.blockers.insert(plan.blockers.begin(), failure);
}
}
