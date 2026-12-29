#include "allocation_inventory.hpp"
#include "startup_inventory.hpp"
#include "loader/relocation_inventory.hpp"
#include "loader/native_imports.hpp"
#include "runtime/module_read.hpp"
#include "runtime/preflight.hpp"
#include <iostream>
#include <string_view>

namespace {
void print_types(const std::map<uint32_t, size_t>& types) {
    std::cout << '{';
    bool first = true;
    for (auto [type, count] : types) {
        if (!first) std::cout << ',';
        std::cout << '"' << type << "\":" << count;
        first = false;
    }
    std::cout << '}';
}

void entry_relocations(const char* source, std::span<const ps5::loader::NativeDependency> catalog) {
    ps5::loader::NativeImports imports;
    try {
        auto tree = ps5::content::open_tree(source);
        auto entry = ps5::content::describe(*tree).entry;
        auto item = tree->stat(entry);
        if (!item || item->directory) throw std::runtime_error("missing_entry");
        auto counts = ps5::loader::count_relocations(ps5::runtime::read_module(*tree, entry, item->size), imports);
        std::cout << R"({"rela":)";
        print_types(counts.rela);
        std::cout << R"(,"plt":)";
        print_types(counts.plt);
        std::cout << '}';
    } catch (const std::exception& error) {
        // Never serialize arbitrary exception text or partial counts.
        std::string_view reason = error.what();
        if (reason == "relocation_scan_limit" || reason == "relocation_type_limit" ||
            reason == "overlapping_relocation_tables" || reason == "duplicate_relocation_tag" ||
            reason == "invalid_relative" || reason == "invalid_rela" || reason == "unbacked_address")
            std::cout << R"({"reason":")" << reason << R"("})";
        else std::cout << R"({"reason":"inventory_unavailable"})";
    }
    std::cout << R"(,"native_imports":)";
    if (!imports.valid) {
        std::cout << R"({"reason":"native_imports_unavailable"})";
        return;
    }
    const auto counts = ps5::loader::compare_native_imports(imports, catalog);
    std::cout << R"({"referenced":)" << counts.referenced
              << R"(,"dependencies":)" << counts.dependencies
              << R"(,"libraries":)" << counts.libraries
              << R"(,"exact":)" << counts.exact
              << R"(,"missing":)" << counts.missing
              << R"(,"ambiguous":)" << counts.ambiguous
              << R"(,"incompatible":)" << counts.incompatible
              << R"(,"eager":)" << counts.eager
              << R"(,"eager_unmatched":)" << counts.eager_unmatched << '}';
}
}

int main(int argc, char** argv) {
    using namespace ps5::runtime;
    if (argc == 3) {
        const std::string_view mode = argv[1];
        using live_profile::InventoryMode;
        if (mode == "--allocation-trace") return live_profile::allocation_inventory::analyze(argv[2]);
        if (mode == "--startup") return live_profile::startup_inventory(argv[2]);
        if (mode == "--mappings") return live_profile::startup_inventory(argv[2], InventoryMode::mappings);
        if (mode == "--dynamic-risks") return live_profile::startup_inventory(argv[2], InventoryMode::risks);
    }
    if (argc == 3 && std::string_view(argv[1]) == "--compare") {
        auto bare = preflight(argv[2], Request::check);
        // bind_realtime sets continue_submission, enabling progression in start.cpp.
        auto options = live_profile::provider_catalog(live_profile::realtime_providers);
        auto launch = preflight(argv[2], Request::check, options);
        options.select_requested_dependencies = true;
        auto catalog = preflight(argv[2], Request::check, options);
        std::cout << R"({"bare":)" << bare.json << R"(,"launch":)" << launch.json
                  << R"(,"catalog":)" << catalog.json << R"(,"entry_relocations":)";
        entry_relocations(argv[2], options.native_dependencies);
        std::cout << "}\n";
        return bare.complete && launch.complete && catalog.complete && std::cout ? 0 : 1;
    }
    if (argc != 2) return 2;
    auto report = preflight(argv[1], Request::check, live_profile::provider_catalog({live_profile::Through::video_out}));
    std::cout << report.json << '\n';
    return report.complete && std::cout ? 0 : 1;
}
