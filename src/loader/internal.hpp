#pragma once
#include "ps5/loader.hpp"
#include "loader/relocation_inventory.hpp"

namespace ps5::loader {
using LegacyServices = std::map<std::string, uint64_t>;
bool valid_runtime_address(const Plan&, const Provider&);
std::string qualify_native(const Plan&, const std::vector<NativeDependency>&, LinkOptions&);
Module inspect_scoped(std::span<const uint8_t>, NativeImports&, bool main_program = true);
std::string match_application_library(const Mapping&, const NativeImports&, std::string_view,
                                      const LinkOptions&);
void index_exports(Mapping&);
std::vector<Mapping> inspect_application_mappings(std::string, const Reader&);
void validate_writes(const Mapping&);
std::string qualify_scoped(const Plan&, const NativeImports&, const std::vector<NativeDependency>&,
                           LinkOptions&, std::set<std::string>&);
void link(Plan&, const LinkOptions&, const LegacyServices&, const NativeImports&);
std::vector<Provider> guest_exports(const Mapping&);
}
