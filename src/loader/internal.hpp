#pragma once
#include "ps5/loader.hpp"
#include "loader/relocation_inventory.hpp"

namespace ps5::loader {
using LegacyServices = std::map<std::string, uint64_t>;
bool valid_runtime_address(const Plan&, const Provider&);
std::string qualify_native(const Plan&, const std::vector<NativeDependency>&, LinkOptions&);
Module inspect_scoped(std::span<const uint8_t>, NativeImports&, bool main_program = true);
Module inspect_plugin(std::span<const uint8_t>, NativeImports&);
std::string match_application_library(const Mapping&, const NativeImports&, std::string_view,
                                      const LinkOptions&);
std::string match_bundled_library(const Mapping&, const NativeImports&, std::string_view,
                                  const LinkOptions&, bool& needed);
void index_exports(Mapping&);
uint64_t segment_end(const Mapping&, const Segment&, uint64_t& tail);
uint64_t native_bias(const Module&, std::span<const Mapping> resident,
                     std::span<const AddressRange> reserved, uint64_t first, uint64_t limit);
inline bool placement_error(const Candidate& c) {
    return c.elf_type == 0xfe18 && (c.reason == "native_placement_exhausted" ||
           c.reason == "address_limit" || c.reason == "unsupported_scoped_tail");
}
std::vector<Mapping> inspect_application_mappings(std::string, const Reader&,
                                                  std::span<const AddressRange> reserved);
void validate_writes(const Mapping&);
// Native suffixes are private to an importing image. Only the qualifier
// can construct guest offers, and only from a mapped dependency.
struct ScopedOffers {
    LinkOptions runtime;
    std::map<std::string, std::pair<const Mapping*, Provider>> guest;
    std::set<std::string> stateless;
};
// A supplied span (even empty) selects standalone PRX qualification.
using PluginResidents = std::optional<std::span<const Mapping>>;
// Each dynamic group reserves a slot including its private lazy trap page.
inline constexpr uint64_t plugin_first = 1ull << 32, plugin_end = 2ull << 32, plugin_stride = 64ull << 20;
uint64_t plugin_slot(const Plan&, const std::function<bool(uint64_t)>& occupied = {});
using BundledFiles = std::map<std::string, std::optional<std::vector<uint8_t>>>;
void validate_mapping(const Mapping&, std::span<const Mapping>);
void initialize(Plan&, std::span<const Mapping> resident = {});
void link_bundled(Plan&, const LinkOptions&, const Reader&, BundledFiles&, PluginResidents = {});
std::string qualify_scoped(const Plan&, const Mapping&, const NativeImports&,
                           const LinkOptions&, ScopedOffers&,
                           std::map<uint64_t, const NativeExport*>&, PluginResidents = {});
void link(Plan&, const LinkOptions&, const LegacyServices&, const NativeImports&, PluginResidents = {});
std::vector<Provider> guest_exports(const Mapping&);
}
