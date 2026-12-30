#pragma once
#include "loader/module.hpp"
#include "loader/relocation_inventory.hpp"
#include <functional>
#include <set>
#include <string_view>
#include <utility>

namespace ps5::loader {
using Reader = std::function<std::optional<std::vector<uint8_t>>(std::string_view)>;
struct Mapping {
    std::string name;
    Module module;
    uint64_t bias{};
    std::map<std::string, uint64_t> exports; // absolute guest addresses
    std::set<std::string, std::less<>> functions; // validated STT_FUNC subset

    NativeImports native_imports{}; // Image-local namespaces in scoped plans.

    std::optional<uint64_t> callable(std::string_view symbol) const;
};
// The main image before provider selection. Validate address ranges, permissions
// and every relocation's write footprint without resolving or invoking imports.
Mapping inspect_main(std::string entry, std::span<const uint8_t> file, NativeImports* evidence = nullptr);

enum class SymbolKind { unknown, function, data };
struct SymbolIdentity {
    std::optional<std::string> module;
    std::optional<uint16_t> abi; // Same encoding as Module::abi. Zero is a known ABI.
    std::optional<std::string> version;
    SymbolKind kind{SymbolKind::unknown};
    std::string identifier;
};

enum class ProviderSource { guest, runtime };
struct Provider {
    SymbolIdentity identity;
    ProviderSource source{ProviderSource::runtime};
    uint64_t address{}; // absolute guest address
};

// Explicit replacement modules for a bounded native start. They supply no
// guest TLS or constructors. Missing functions may only stop at a lazy PLT
// boundary. Data storage and function traps are provided by the runtime.
enum class NativeStartup {
    unknown, stateless,
    // Scoped only, no exports. Require exclusively lazy function slots
    // or, for offline_unused, no references to either ID.
    offline_lazy, offline_unused
};
enum class NativeCallingConvention { none, sysv_amd64 };
constexpr NativeCallingConvention native_convention(SymbolKind kind) {
    return kind == SymbolKind::function ? NativeCallingConvention::sysv_amd64
                                        : NativeCallingConvention::none;
}
struct NativeExport {
    std::string nid;
    SymbolKind kind{SymbolKind::unknown};
    uint64_t address{};
    NativeCallingConvention convention{native_convention(kind)};
};
struct NativeDependency {
    std::string dependency, module, library;
    uint16_t module_bits{}, library_bits{}, abi{};
    NativeStartup startup{NativeStartup::unknown};
    std::vector<NativeExport> exports;
    // Scoped only. An unreferenced declaration may instead pass the exact
    // offline_unused proof. No exports are offered along that path.
    bool allow_unused{};
};

struct AddressRange {
    uint64_t start, end; // Half-open guest address range.
    bool operator==(const AddressRange&) const = default;
};

struct Plan;
struct LinkOptions {
    // Runtime offers only. Guest providers come from validated mapped exports.
    std::vector<Provider> providers;
    // Keyed by importing Mapping::name and ELF symbol index.
    std::map<std::pair<std::string, uint32_t>, SymbolIdentity> imports;
    // An all-runtime profile for one native main image. Cannot be combined
    // with unscoped offers or hand-written import overrides.
    std::vector<NativeDependency> native_dependencies;
    // Catalog mode selects only modules requested by this guest. The default
    // keeps the exact dependency contract for pinned launchers.
    bool select_requested_dependencies{};
    // Opt in to independent native module and library IDs. Supply one
    // NativeDependency per pair, version and ABI. Only exact matches offer symbols.
    bool scoped_native{};
    // Runtime-owned ranges that selected native libraries must avoid.
    std::vector<AddressRange> native_reservations;
    // Additional ranges from the selected modules and services, independent of guest addresses.
    std::vector<AddressRange> (*selected_reservations)(const Plan&){};
};

enum class BindingDecision { relative, bound, weak_zero, deferred, rejected, tls_module };
struct Binding {
    std::string module, symbol, provider, reason;
    uint64_t target{}, value{}; // absolute 64-bit relocation write
    uint32_t type{};
    bool deferred{};
    SymbolIdentity required;
    std::optional<Provider> selected;
    int64_t addend{};
    uint64_t offset{}; // original r_offset, even when bias + offset overflows
    BindingDecision decision{BindingDecision::rejected};
    uint32_t symbol_index{}; // ELF r_info, scoped to the importing module
    std::string_view kind_evidence; // static source label, empty when unknown
};
// One record per evaluated bundled file, including rolled-back graphs.
// Cost counts imported symbol indices in this image, not relocation slots.
struct BundledProvider {
    std::string importer, path, reason;
    size_t imports{}, eager{};
    bool selected{};
};
struct Plan {
    std::vector<Mapping> modules; // main first, segment offsets physical
    // Stable guest TLS IDs follow mapping order, including holes for images
    // without PT_TLS. ID 1 is reserved for the executable.
    static constexpr uint64_t tls_module_id(size_t index) { return index + 1; }
    std::vector<Binding> bindings;
    std::vector<std::string> initialization, blockers;
    std::set<std::string> stateless_dependencies; // validated runtime profiles
    std::vector<BundledProvider> bundled;
};
Plan plan_typed(std::string entry, const Reader&, const LinkOptions&);
// A plugin borrows resident startup exports without relinking those images.
// The caller owns the guest mapping and rejects plans with blockers.
bool valid_plugin_path(std::string_view path);
Plan plan_plugin(std::string path, std::span<const uint8_t> file, uint64_t bias,
                 const LinkOptions&, std::span<const Mapping> resident = {}, const Reader& = {});
Plan plan(std::string entry, const Reader&);
// Legacy matches are diagnostic only. Use plan_typed for runtime bindings.
Plan plan(std::string entry, const Reader&, const std::map<std::string, uint64_t>& services);
}
