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
void index_exports(Mapping&);
std::vector<Mapping> inspect_application_mappings(std::string, const Reader&);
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
std::string qualify_scoped(const Plan&, const Mapping&, const NativeImports&,
                           const LinkOptions&, ScopedOffers&,
                           std::map<uint64_t, const NativeExport*>&, PluginResidents = {});
void link(Plan&, const LinkOptions&, const LegacyServices&, const NativeImports&, PluginResidents = {});
std::vector<Provider> guest_exports(const Mapping&);
}
