#include "runtime/module_read.hpp"
#include "runtime/preflight.hpp"

#include "ps5/content.hpp"
#include "ps5/loader.hpp"

#ifdef __APPLE__
#include "loader/module.hpp"
#include "runtime/selected_executable.hpp"
#include "runtime/startup.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <chrono>
#endif

#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ps5::runtime {
namespace {
using std::string_view;

string_view error_code(const std::exception& e) {
    // Only stable error codes belong in reports, never host paths.
    string_view reason = e.what();
    if (reason.empty() || reason.size() > 128 ||
        reason.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") != reason.npos)
        reason = "preflight_failed";
    return reason;
}

struct ReportLimit : std::length_error {
    ReportLimit() : std::length_error("report_limit") {}
};

// Buffer the entire document so a limit failure never publishes partial JSON.
struct Json {
    std::string data;

    Json& operator<<(string_view text) {
        if (text.size() > (16u << 20) - data.size()) throw ReportLimit();
        data.append(text);
        return *this;
    }

    Json& operator<<(uint64_t number) { return *this << std::to_string(number); }

    void quote(string_view text) {
        constexpr char hex[] = "0123456789abcdef";
        *this << "\"";
        while (!text.empty()) {
            unsigned char c = text.front();
            size_t n = 1;
            if (c < 32) {
                char escape[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                *this << string_view(escape, sizeof escape);
            } else {
                if (c == '"' || c == '\\') *this << "\\";
                // ELF names can contain arbitrary bytes. Reject invalid UTF-8
                // instead of silently conflating distinct symbol identities.
                if (c >= 128) {
                    n = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
                    if (c < 0xc2 || c > 0xf4 || text.size() < n)
                        throw std::runtime_error("invalid_report_utf8");
                    unsigned char second = text[1];
                    if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second >= 0xa0) ||
                        (c == 0xf0 && second < 0x90) || (c == 0xf4 && second >= 0x90))
                        throw std::runtime_error("invalid_report_utf8");
                    for (size_t i = 1; i < n; ++i)
                        if ((text[i] & 0xc0) != 0x80) throw std::runtime_error("invalid_report_utf8");
                }
                *this << text.substr(0, n);
            }
            text.remove_prefix(n);
        }
        *this << "\"";
    }

    void array(const auto& items, auto emit) {
        *this << "[";
        bool first = true;
        for (const auto& item : items) {
            if (!first) *this << ",";
            first = false;
            emit(item);
        }
        *this << "]";
    }

    void names(const std::vector<std::string>& items) {
        array(items, [&](auto& name) { quote(name); });
    }
};

void descriptor(Json& j, const content::Application& app) {
    j << R"({"entry":)"; j.quote(app.entry);
    j << R"(,"title_id":)"; j.quote(app.title_id);
    j << R"(,"title":)"; j.quote(app.title);
    j << R"(,"version":)"; j.quote(app.version);
    j << R"(,"test_nids":)"; j.names(app.test_nids);
    j << "}";
}

void segment(Json& j, const loader::Segment& s) {
    j << R"({"offset":)" << s.offset << R"(,"vaddr":)" << s.vaddr
      << R"(,"filesz":)" << s.filesz << R"(,"memsz":)" << s.memsz
      << R"(,"flags":)" << s.flags << R"(,"align":)" << s.align << "}";
}

// Raw dynamic tag addresses are module-relative. Array entries need relocation
// before their destinations can be validated by the runtime.
void initializers(Json& j, const auto& m) {
    j << R"({"init":)";
    if (m.init) j << *m.init;
    else j << "null";
    j << R"(,"init_array":)";
    if (m.init_array) j << *m.init_array;
    else j << "null";
    j << R"(,"init_array_size":)" << m.init_array_size << "}";
}

void requirements(Json& j, const loader::Mapping& image, const loader::Plan& plan) {
    std::map<string_view, const loader::Module*> modules;
    for (const auto& mapped : plan.modules) modules.emplace(mapped.name, &mapped.module);
    std::map<string_view, string_view> selected;
    for (const auto& c : image.module.candidates)
        if (c.reason.empty()) selected.emplace(c.dependency, c.path);

    // Only attribute a use to a dependency when the import explicitly says
    // so or ELF lookup selected its export. Never guess from DT_NEEDED order.
    std::map<string_view, std::vector<size_t>> uses, suffixes;
    for (size_t i = 0; i < plan.bindings.size(); ++i) {
        const auto& b = plan.bindings[i];
        if (b.module != image.name) continue;
        if (!image.module.import_hints.empty() && b.symbol.size() == 15)
            suffixes[string_view(b.symbol).substr(11)].push_back(i);
        if (b.required.module) uses[*b.required.module].push_back(i);
        else if (b.selected && b.selected->source == loader::ProviderSource::guest &&
                 b.selected->identity.module && b.provider != image.name)
            uses[*b.selected->identity.module].push_back(i);
    }
    j.array(image.module.dependencies, [&](const auto& dep) {
        j << R"({"dependency":)"; j.quote(dep);
        if (auto it = image.module.import_hints.find(dep); it != image.module.import_hints.end()) {
            const auto& hint = it->second;
            if (plan.stateless_dependencies.contains(dep)) {
                j << R"(,"native_import":{"module":)"; j.quote(hint.module);
                j << R"(,"library":)"; j.quote(hint.library);
                j << R"(,"suffix":)";
            } else {
                j << R"(,"unverified_tag_correlation":{"suffix":)";
            }
            j.quote(hint.suffix);
            j << R"(,"module_bits":)" << hint.module_bits << R"(,"library_bits":)" << hint.library_bits;
            j << R"(,"bindings":)";
            j.array(suffixes[hint.suffix], [&](size_t i) { j << i; });
            j << "}";
        }
        j << R"(,"required_exports":)";
        if (auto it = uses.find(dep); it != uses.end())
            j.array(it->second, [&](size_t i) { j << i; });
        else j << "null";
        j << R"(,"selected_module":)";
        if (auto it = selected.find(dep); it != selected.end()) {
            j.quote(it->second);
            const auto& m = *modules.at(it->second);
            j << R"(,"tls":)" << (m.tls ? "true" : "false");
            j << R"(,"initializers":)"; initializers(j, m);
        } else if (plan.stateless_dependencies.contains(dep)) {
            j << R"(null,"runtime_provider":"stateless","tls":false,"initializers":null)";
        } else {
            j << R"(null,"tls":null,"initializers":null)";
        }
        j << "}";
    });
}

void mapping(Json& j, const loader::Mapping& image, const loader::Plan& plan) {
    const auto& m = image.module;
    j << R"({"name":)"; j.quote(image.name);
    j << R"(,"module_kind":)"; j.quote(m.module_kind);
    j << R"(,"soname":)"; j.quote(m.soname);
    j << R"(,"abi":)" << m.abi << R"(,"bias":)" << image.bias
      << R"(,"entry":)" << m.entry << R"(,"entry_size":)" << m.entry_size
      << R"(,"wrapper_records":)" << m.wrapper_records << R"(,"elf_offset":)" << m.elf_offset
      << R"(,"elf_type":)" << m.elf_type << R"(,"program_headers":)" << m.program_headers
      << R"(,"segments":)";
    j.array(m.segments, [&](auto& s) { segment(j, s); });
    j << R"(,"tls":)";
    if (m.tls) segment(j, *m.tls);
    else j << "null";
    j << R"(,"initializers":)"; initializers(j, m);
    j << R"(,"dependencies":)"; j.names(m.dependencies);
    j << R"(,"dependency_requirements":)"; requirements(j, image, plan);
    j << R"(,"candidates":)";
    j.array(m.candidates, [&](const loader::Candidate& c) {
        j << R"({"dependency":)"; j.quote(c.dependency);
        j << R"(,"path":)"; j.quote(c.path);
        j << R"(,"reason":)"; j.quote(c.reason);
        j << R"(,"selected":)" << (c.reason.empty() ? "true" : "false");
        j << R"(,"soname":)"; j.quote(c.soname);
        j << R"(,"dependencies":)"; j.names(c.dependencies);
        if (c.native_exports) {
            const auto& tags = *c.native_exports;
            j << R"(,"observed_native_exports":{"module":)"; j.quote(tags.module.name);
            j << R"(,"version":)" << tags.module.version << R"(,"libraries":)";
            j.array(tags.libraries, [&](const auto& lib) {
                j << R"({"id":)" << unsigned(lib.first) << R"(,"name":)"; j.quote(lib.second.name);
                j << R"(,"version":)" << lib.second.version << "}";
            });
            j << "}";
        }
        j << R"(,"observed_startup":)";
        if (c.startup) {
            j << R"({"tls":)";
            if (c.startup->tls) segment(j, *c.startup->tls);
            else j << "null";
            j << R"(,"initializers":)"; initializers(j, *c.startup);
            j << R"(,"unsupported_preinit":)" << (c.startup->unsupported_preinit ? "true" : "false") << "}";
        } else j << "null";
        j << R"(,"abi":)" << c.abi << R"(,"exports":)" << c.exports << "}";
    });
    j << R"(,"exports":)";
    j.array(image.exports, [&](auto& symbol) {
        j << R"({"name":)"; j.quote(symbol.first);
        j << R"(,"address":)" << symbol.second << "}";
    });
    // Compact entries contribute to type 8 totals but have no binding indices.
    if (m.compact_relative)
        j << R"(,"compact_relative_count":)" << m.relative.size();
    j << R"(,"relocation_counts":{)";
    bool first = true;
    for (auto [type, count] : m.relocation_counts) {
        if (!first) j << ",";
        first = false;
        j.quote(std::to_string(type));
        j << ":" << count;
    }
    j << "}}";
}

string_view decision(loader::BindingDecision d) {
    using D = loader::BindingDecision;
    switch (d) {
    case D::relative: return "relative";
    case D::tls_module: return "tls_module";
    case D::bound: return "bound";
    case D::weak_zero: return "weak_zero";
    case D::deferred: return "deferred";
    case D::rejected: return "rejected";
    }
    throw std::runtime_error("invalid_binding_decision");
}

// Map keys own the serialized objects. Their addresses are stable across
// insertions, so the report can emit each object once in first-use order.
struct Table {
    std::map<std::string, size_t> indices;
    std::vector<string_view> rows;

    size_t intern(Json row) {
        auto [it, inserted] = indices.try_emplace(std::move(row.data), rows.size());
        if (inserted) rows.push_back(it->first);
        return it->second;
    }

    void emit(Json& j) const {
        j.array(rows, [&](string_view row) { j << row; });
    }
};

void identity(Json& j, const loader::SymbolIdentity& id,
              const loader::Binding* requirement = nullptr, Table* provenance = nullptr) {
    j << R"({"identifier":)";
    if (id.identifier.empty()) j << "null";
    else j.quote(id.identifier);
    j << R"(,"module":)";
    if (id.module) j.quote(*id.module);
    else j << "null";
    j << R"(,"abi":)";
    if (id.abi) j << *id.abi;
    else j << "null";
    j << R"(,"version":)";
    if (id.version) j.quote(*id.version);
    else j << "null";
    j << R"(,"kind":)";
    switch (id.kind) {
    case loader::SymbolKind::unknown: j << "null"; break;
    case loader::SymbolKind::function: j.quote("function"); break;
    case loader::SymbolKind::data: j.quote("data"); break;
    }
    if (requirement) {
        j << R"(,"symbol_index":)" << requirement->symbol_index;
        Json fields;
        fields << R"({"identifier":)" << (id.identifier.empty() ? "null" : R"("dynsym")");
        fields << R"(,"abi":)" << (id.abi ? R"("e_ident")" : "null");
        fields << R"(,"module":)" << (id.module ? R"("import_descriptor")" : "null");
        fields << R"(,"version":)" << (id.version ? R"("import_descriptor")" : "null");
        fields << R"(,"kind":)";
        if (requirement->kind_evidence.empty()) fields << "null";
        else fields.quote(requirement->kind_evidence);
        fields << "}";
        j << R"(,"evidence":)";
        if (provenance) j << provenance->intern(std::move(fields));
        else j << fields.data;
    }
    j << "}";
}

struct BindingTables {
    Table required, selected, evidence, diagnostics, provenance;
};

void diagnostic(Json& j, const loader::Binding& b, BindingTables& tables, bool compact) {
    j << R"("decision":)";
    j.quote(decision(b.decision));
    j << R"(,"required":)";
    if (b.type == 8 || b.decision == loader::BindingDecision::tls_module) j << "null";
    else {
        Json row;
        identity(row, b.required, &b, compact ? &tables.provenance : nullptr);
        j << tables.required.intern(std::move(row));
    }
    j << R"(,"selected":)";
    if (b.selected) {
        Json row;
        row << R"({"source":)";
        row.quote(b.selected->source == loader::ProviderSource::guest ? "guest" : "runtime");
        row << R"(,"address":)" << b.selected->address << R"(,"identity":)";
        identity(row, b.selected->identity);
        row << "}";
        j << tables.selected.intern(std::move(row));
    } else j << "null";

    // Unknown qualifiers are evidence gaps for unresolved lookups, not
    // additional constraints on successful unversioned ELF bindings.
    j << R"(,"missing_evidence":)";
    if (b.reason == "unresolved_symbol" || b.reason == "insufficient_import_evidence") {
        std::vector<std::string> missing{"provider"};
        if (b.required.identifier.empty()) missing.emplace_back("identifier");
        if (!b.required.module || b.required.module->empty()) missing.emplace_back("module");
        if (!b.required.abi) missing.emplace_back("abi");
        if (!b.required.version || b.required.version->empty()) missing.emplace_back("version");
        if (b.required.kind == loader::SymbolKind::unknown) missing.emplace_back("kind");
        Json row;
        row.names(missing);
        j << tables.evidence.intern(std::move(row));
    } else j << "null";
}

enum class BindingFormat { full, compact, shared_addend };

void addend(Json& j, const loader::Binding& b) {
    j << R"("addend":)" << std::to_string(b.addend) << ",";
}

void binding(Json& j, const loader::Binding& b, BindingTables& tables, BindingFormat format) {
    j << R"({"module":)"; j.quote(b.module);
    j << R"(,"symbol":)"; j.quote(b.symbol);
    j << R"(,"provider":)"; j.quote(b.provider);
    j << R"(,"reason":)"; j.quote(b.reason);
    if (b.deferred && format == BindingFormat::full) j << R"(,"policy":"stop_before_use")";
    if (b.reason == "relocation_target_overflow")
        j << R"(,"target":null,"offset":)" << b.offset;
    else j << R"(,"target":)" << b.target;
    j << R"(,"type":)" << b.type
      << R"(,"value":)" << b.value << R"(,"deferred":)" << (b.deferred ? "true" : "false") << ",";
    if (format != BindingFormat::shared_addend) addend(j, b);
    if (format != BindingFormat::full) {
        Json row;
        row << "{";
        if (format == BindingFormat::shared_addend) addend(row, b);
        diagnostic(row, b, tables, true);
        row << "}";
        j << R"("diagnostic":)" << tables.diagnostics.intern(std::move(row));
    } else {
        diagnostic(j, b, tables, false);
    }
    j << "}";
}

void bindings(Json& j, const loader::Plan& plan, BindingFormat format) {
    // Both lists index bindings in loader order, preserving repeated symbols
    // without duplicating records against the report size limit.
    BindingTables tables;
    std::vector<size_t> startup, deferred;
    size_t index = 0;
    j.array(plan.bindings, [&](const loader::Binding& b) {
        (b.deferred ? deferred : startup).push_back(index++);
        binding(j, b, tables, format);
    });
    j << R"(,"required_identities":)"; tables.required.emit(j);
    j << R"(,"selected_providers":)"; tables.selected.emit(j);
    j << R"(,"evidence_sets":)"; tables.evidence.emit(j);
    j << R"(,"startup_writes":)";
    j.array(startup, [&](size_t i) { j << i; });
    j << R"(,"deferred_calls":)";
    j.array(deferred, [&](size_t i) { j << i; });
    if (format != BindingFormat::full) {
        j << R"(,"provenance":)"; tables.provenance.emit(j);
        if (!deferred.empty()) j << R"(,"deferred_policy":"stop_before_use")";
        j << R"(,"diagnostics":)";
        tables.diagnostics.emit(j);
    }
    j << "}";
}

loader::Plan plan_tree(const content::Tree& tree, const std::string& entry,
                       const loader::LinkOptions& options = {}) {
    uint64_t remaining = module_read_budget;
    return loader::plan_typed(entry, [&](string_view path) -> std::optional<content::Bytes> {
        return read_planned_module(tree, path, remaining);
    }, options);
}

void check(Json& j, const content::Tree& tree, const std::string& entry,
           const loader::LinkOptions& options) {
    auto plan = plan_tree(tree, entry, options);
    plan.blockers.emplace_back("backend_unqualified");
    j << R"(,"status":"blocked","last_stage":"static_check","reason":)";
    j.quote(plan.blockers.front());
    j << R"(,"blockers":)"; j.names(plan.blockers);
    j << R"(,"modules":)";
    j.array(plan.modules, [&](auto& image) { mapping(j, image, plan); });
    j << R"(,"initialization":)"; j.names(plan.initialization);
    j << R"(,"bindings":)";
    // Retry only the binding suffix, including the final document delimiter.
    const auto start = j.data.size();
    for (auto format : {BindingFormat::full, BindingFormat::compact}) {
        try {
            bindings(j, plan, format);
            return;
        } catch (const ReportLimit&) {
            j.data.resize(start);
        }
    }
    // Repeated addends can save enough space for long symbol names.
    bindings(j, plan, BindingFormat::shared_addend);
}
}

Report preflight(const std::filesystem::path& source, Request request, const loader::LinkOptions& options) {
    string_view stage = "none";
    std::optional<content::PackageVersions> versions;
    try {
        auto tree = content::open_tree(source, request == Request::inspect ? &versions : nullptr);
        stage = "source_opened";
        auto app = content::describe(*tree);
        stage = "identified";
        Json j;
        j << R"({"schema_version":1,"executed":false,"descriptor":)";
        descriptor(j, app);
        if (request == Request::inspect) {
#ifdef __APPLE__
            if (cold_selection_enabled() || static_selection_enabled()) {
                const auto file = read_entry_snapshot(*tree, app.entry);
                loader::inspect(file);
                j << R"(,"executable_sha256":)";
                j.quote(source_sha256(file));
            }
#endif
            j << R"(,"track":"inspect","status":"pass","reason":"ok","last_stage":"identified"})";
        } else {
            j << R"(,"track":"check")";
            check(j, *tree, app.entry, options);
        }
        return {std::move(j.data), true};
    } catch (const std::exception& e) {
        Json j;
        j << R"({"schema_version":1,"executed":false,"status":"fail","track":)";
        j.quote(request == Request::inspect ? "inspect" : "check");
        j << R"(,"last_stage":)";
        j.quote(stage);
        j << R"(,"reason":)"; j.quote(error_code(e));
        if (versions) {
            j << R"(,"package_versions":{"contentVersion":)"; j.quote(versions->content);
            j << R"(,"sdkVersion":)"; j.quote(versions->sdk);
            j << R"(,"requiredSystemSoftwareVersion":)"; j.quote(versions->required_system);
            j << "}";
        }
        j << "}";
        return {std::move(j.data), false};
    }
}

#ifdef __APPLE__
namespace {
auto digest(const content::Bytes& image) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> result;
    CC_SHA256(image.data(), CC_LONG(image.size()), result.data());
    return result;
}
}

Report bounded_preflight(const std::filesystem::path& source) {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    string_view stage = "none";
    string_view unchanged = "null";
    auto header = [&] {
        Json j;
        j << R"({"schema_version":1,"track":"bounded","executed":false,"dispatch_count":0)"
          << R"(,"guest_pc":null,"resume_pc":null,"target":null,"last_stage":)";
        j.quote(stage);
        j << R"(,"source_unchanged":)" << unchanged
          << R"(,"elapsed_ms":)" << duration_cast<milliseconds>(steady_clock::now() - start).count()
          << R"(,"module":)";
        return j;
    };
    try {
        content::ImageFile file(source);
        std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> before;
        auto image = file.read([&](const auto& bytes) { before = digest(bytes); });
        // Plan exactly the bytes we hashed. Release all loader and tree state
        // before rereading the pinned source, including on invalid input.
        std::string entry;
        std::vector<std::string> blockers;
        std::string failure;
        try {
            auto tree = content::image_tree(std::move(image));
            stage = "source_opened";
            entry = content::describe(*tree).entry;
            stage = "identified";
            blockers = private_blockers(plan_tree(*tree, entry));
            stage = "static_check";
        } catch (const std::exception& e) {
            failure = error_code(e);
        }
        file.read([&](const auto& bytes) {
            if (before != digest(bytes)) throw std::runtime_error("source_changed");
        });
        unchanged = "true";
        if (!failure.empty()) throw std::runtime_error(failure);
        if (blockers.empty()) throw std::runtime_error("private_execution_disabled");
        auto j = header();
        j.quote(entry);
        j << R"(,"status":"blocked","reason":)"; j.quote(blockers.front());
        j << R"(,"blockers":)"; j.names(blockers);
        j << "}";
        return {std::move(j.data), true};
    } catch (const std::exception& e) {
        if (error_code(e) == "source_changed") unchanged = "false";
        auto j = header();
        j << R"(null,"status":"fail","reason":)"; j.quote(error_code(e));
        j << "}";
        return {std::move(j.data), false};
    }
}
#endif
}
