// Read-only frontend to the project's session loader. Only local diagnostics. Never run guest code.
#include "loader/internal.hpp"
#include "startup_inventory.hpp"
#include <filesystem>
#include <set>
#include <string>
using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;
using namespace ps5::loader;

static void quote(std::string_view s) {
    std::cout << '"';
    for (unsigned char c : s) {
        if (c == '"') std::cout << '"';
        std::cout << (c < 32 || c == 127 ? '?' : char(c));
    }
    std::cout << '"';
}
static void row(std::initializer_list<std::string_view> fields) {
    bool sep = false;
    for (auto s : fields) {
        if (sep) std::cout << ',';
        quote(s);
        sep = true;
    }
    std::cout << '\n';
}

// Private inputs to the optional reference scan. Addresses never become
// public report fields and do not participate in provider selection.
static void trace_inputs(const std::string& name, const Module& m) {
    for (const auto& s : m.segments)
        if (s.filesz)
            row({"segment", name, std::to_string(s.offset), std::to_string(s.vaddr),
                 std::to_string(s.filesz), std::to_string(s.flags)});
    for (const auto& r : m.relocations)
        if (r.symbol && r.symbol < m.symbols.size() && !m.symbols[r.symbol].section)
            row({"slot", name, std::to_string(r.vaddr), std::to_string(r.symbol)});
}

static void guest_exports_for_report(const Mapping& image, const std::string& path) {
    const auto& m = image.module;
    if (!m.native_exports || m.elf_type != 0xfe18) return;
    const auto file_name = std::filesystem::path(path).filename().string();
    if (!m.soname.empty() && m.soname != file_name) {
        row({"warning", path, "identity_mismatch"});
        return;
    }
    const auto& tags_out = *m.native_exports;
    for (const auto& sym : m.symbols) {
        const auto& s = sym.name;
        if (!sym.section || !image.exports.contains(s) || s.size() != 15 || s[11] != '#' ||
            !s.ends_with("#A"))
            continue;
        const auto id = native_alphabet.find(s[12]);
        if (id == native_alphabet.npos || !tags_out.libraries.contains(id)) continue;
        const auto& lib = tags_out.libraries.at(id);
        const auto kind = sym.info & 15;
        if (kind != 1 && kind != 2) continue;
        row({"offer", path, file_name, tags_out.module.name, lib.name, s.substr(0, 11),
             kind == 1 ? "data" : "function", std::to_string(m.abi),
             std::to_string(tags_out.module.version), std::to_string(lib.version)});
    }
}

static void bundled_providers(std::string_view root, const Plan& plan) {
    for (const auto& p : plan.bundled)
        row({"bundled", root, p.importer, p.path, p.selected ? "selected" : "declined", p.reason,
             std::to_string(p.imports), std::to_string(p.eager)});
}

// Static export matches remain independent of provider selection.
static void describe_candidate(const std::string& path, const content::Bytes& file) {
    Mapping image;
    auto& tags = image.native_imports;
    image.module = inspect_scoped(file, tags, false);
    auto& m = image.module;
    if (!tags.valid) throw std::runtime_error("invalid_native_tags");
    index_exports(image);
    row({"candidate", path});
    trace_inputs(path, m);
    for (const auto& dep : m.dependencies) row({"needs", path, dep});
    for (const auto& ref : tags.symbols) {
        const auto &mod = tags.modules.at(ref.module), &lib = tags.libraries.at(ref.library);
        row({"request", path, mod.dependency, mod.name, lib.name, ref.nid,
             ref.type == 1   ? "data"
             : ref.type == 2 ? "function"
                             : "unknown",
             std::to_string(tags.abi), std::to_string(mod.version), std::to_string(lib.version),
             std::to_string(ref.symbol_index), ref.eager ? "eager" : "lazy"});
    }
    guest_exports_for_report(image, path);
}

static void candidates(const content::Tree& tree, const Plan& plan, const LinkOptions& options) {
    for (const auto& dep : options.native_dependencies) {
        row({"catalog", dep.dependency});
        for (const auto& e : dep.exports) {
            if (e.kind == SymbolKind::unknown || e.convention != native_convention(e.kind)) continue;
            row({"offer", "runtime", dep.dependency, dep.module, dep.library, e.nid,
                 e.kind == SymbolKind::data ? "data" : "function", std::to_string(dep.abi),
                 std::to_string(dep.module_bits), std::to_string(dep.library_bits)});
        }
    }
    // Cache the exact support snapshots across independent trials. Charge a
    // file once to the scan and separately to each plugin's own read limit.
    const auto bias = plugin_slot(plan);
    uint64_t remaining = module_read_budget;
    std::map<std::string, content::Bytes, std::less<>> support;
    auto read = [&](std::string_view path, uint64_t limit) -> std::optional<content::Bytes> {
        if (auto it = support.find(path); it != support.end()) {
            if (it->second.size() > limit) throw std::runtime_error("module_read_limit");
            return it->second;
        }
        auto budget = std::min(remaining, limit);
        auto data = read_planned_module(tree, path, budget);
        if (!data) return std::nullopt;
        remaining -= data->size();
        if (path.starts_with("sce_module/")) return support.emplace(path, std::move(*data)).first->second;
        return data;
    };
    for (const std::string dir : {"", "Media/Plugins", "Media/Modules", "sce_module"}) {
        std::vector<content::Entry> entries;
        try {
            if (!dir.empty() && !tree.stat(dir)) continue;
            entries = tree.list(dir);
        } catch (const std::runtime_error& e) {
            row({"warning", dir, startup_reason(e.what())});
            continue;
        }
        for (const auto& item : entries) {
            if (item.directory || !(item.name.ends_with(".prx") || item.name.ends_with(".sprx"))) continue;
            const auto path = dir.empty() ? item.name : dir + "/" + item.name;
            if (std::ranges::any_of(plan.modules, [&](const auto& m) { return m.name == path; })) continue;
            bool pending_plugin = dir == "Media/Plugins" && item.name.ends_with(".prx");
            try {
                const auto file = read(path, module_read_budget);
                if (!file) throw std::runtime_error("missing_dependency");
                if (pending_plugin) {
                    Plan trial;
                    if (!bias) trial.blockers.emplace_back("no_plugin_slot");
                    else if (file->size() > plugin_stride) trial.blockers.emplace_back("module_read_limit");
                    else {
                        auto budget = plugin_stride - file->size();
                        trial = plan_plugin(path, *file, bias, options, plan.modules, [&](std::string_view name) {
                            auto data = read(name, budget);
                            if (data) budget -= data->size();
                            return data;
                        });
                    }
                    bundled_providers(path, trial);
                    row({"plugin", path, trial.blockers.empty() ? "planned" : "blocked",
                         std::to_string(trial.blockers.size()), trial.blockers.empty() ? "" : trial.blockers.front()});
                    pending_plugin = false;
                }
                describe_candidate(path, *file);
            } catch (const std::runtime_error& e) {
                if (pending_plugin) row({"plugin", path, "blocked", "1", startup_reason(e.what())});
                row({"warning", path, startup_reason(e.what())});
            }
        }
    }
}

int main(int argc, char** argv) {
    const bool all = argc == 3 && std::string_view(argv[2]) == "--all";
    if (argc != 2 && !all) return 2;
    const char* stage = "entry";
    try {
        auto tree = content::open_tree(argv[1]);
        auto entry = content::describe(*tree).entry;
        uint64_t remaining = module_read_budget;
        auto main = read_planned_module(*tree, entry, remaining);
        if (!main) throw std::runtime_error("missing_entry");
        NativeImports tags;
        count_relocations(*main, tags);
        if (!tags.valid) throw std::runtime_error("invalid_native_tags");
        stage = "native_objects";
        constexpr std::string_view path = "sce_module/libc.prx";
        auto libc = read_planned_module(*tree, path, remaining);
        if (!libc) throw std::runtime_error("missing_native_libc");
        services::NativeObjects objects(*libc, object_base);
        stage = "typed_plan";
        auto options = provider_catalog(session_providers(&objects));
        auto plan = plan_typed(
            entry,
            [&](std::string_view name) -> std::optional<content::Bytes> {
                if (name == entry) return std::move(main);
                if (name == path) return std::move(libc);
                return read_planned_module(*tree, name, remaining);
            },
            options);
        bundled_providers("startup", plan);
        std::set<std::string> stops;
        for (const auto& msg : startup_blockers(plan, scoped_tls_trap))
            stops.emplace(blocker_code(plan, msg));
        for (const auto& stop : stops) row({"blocker", stop});
        if (plan.modules.empty()) throw std::runtime_error("no_mapped_entry");
        size_t pos = 0;
        for (const auto& img : plan.modules) {
            const auto& m = img.module;
            const auto& imports = img.native_imports;
            row({"module", img.name});
            if (all) {
                trace_inputs(img.name, m);
                guest_exports_for_report(img, img.name);
            }
            std::set<std::string> needed(m.dependencies.begin(), m.dependencies.end());
            for (const auto& dep : needed) {
                bool offered = std::ranges::any_of(options.native_dependencies, [&](const auto& offer) {
                    return offer.dependency == dep;
                });
                std::string selected, reason;
                bool found = false;
                for (const auto& c : m.candidates)
                    if (c.dependency == dep) {
                        if (c.reason.empty()) selected = c.path;
                        if (c.reason != "missing_dependency") found = true;
                        if (!c.reason.empty()) reason += (reason.empty() ? "" : " | ") + c.reason;
                    }
                std::string status;
                if (!selected.empty())
                    status = "guest";
                else if (plan.stateless_dependencies.contains(dep))
                    status = "runtime";
                else if (found)
                    status = "unqualified";
                else if (offered)
                    status = "unverified";
                else
                    status = "missing";
                row({"dep", img.name, dep, status, selected, found ? "yes" : "no", reason});
            }
            for (const auto& r : m.relocations) {
                if (pos >= plan.bindings.size()) throw std::runtime_error("incomplete_bindings");
                const auto& b = plan.bindings[pos++];
                if (b.module != img.name || b.offset != r.vaddr || b.type != r.type ||
                    b.symbol_index != r.symbol)
                    throw std::runtime_error("binding_mismatch");
                const bool rejected = b.decision == BindingDecision::rejected;
                if (r.type == 16 && !rejected) row({"tls", img.name});
                if (rejected) row({"rejected", img.name, b.reason});
                if (!r.symbol || r.symbol >= m.symbols.size() || m.symbols[r.symbol].section) continue;
                auto it = std::ranges::lower_bound(imports.symbols, r.symbol, {},
                                                   &NativeImports::Reference::symbol_index);
                if (it == imports.symbols.end() || it->symbol_index != r.symbol)
                    throw std::runtime_error("unidentified_import");
                const auto& mod = imports.modules.at(it->module);
                const auto& lib = imports.libraries.at(it->library);
                const bool lazy = r.plt && r.type == 7 && !m.bind_now;
                const bool runtime = b.selected && b.selected->source == ProviderSource::runtime;
                const bool terminal =
                    runtime && b.selected->identity.kind == SymbolKind::function &&
                    (extended_terminal(b.value) || std::ranges::any_of(scoped_calls, [&](auto c) {
                         return c.terminal && c.pc == b.value;
                     }));
                const bool bound = b.decision == BindingDecision::bound && b.selected &&
                                   (!runtime || lazy || scoped_value(b, &objects));
                auto status = b.deferred ? "deferred"
                              : rejected ? "rejected"
                              : !bound   ? "unresolved"
                              : terminal ? "terminal"
                              : runtime  ? "runtime"
                                         : "guest";
                row({"import", img.name, mod.dependency, mod.name, lib.name, it->nid,
                     it->type == 1   ? "data"
                     : it->type == 2 ? "function"
                                     : "unknown",
                     std::to_string(imports.abi), std::to_string(mod.version), std::to_string(lib.version),
                     std::to_string(r.symbol), lazy ? "lazy" : "eager", status, b.reason, b.provider});
            }
        }
        if (pos != plan.bindings.size()) throw std::runtime_error("incomplete_bindings");
        if (all) {
            stage = "optional_scan";
            candidates(*tree, plan, options);
        }
        row({"done"});
    } catch (const std::exception& e) {
        row({"error", stage, e.what()});
    }
    return std::cout ? 0 : 1;
}
