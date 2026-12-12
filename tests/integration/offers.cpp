// Test-only provider injection. The CLI has no provider registration path.
#include "runtime/preflight.hpp"
#include <iostream>

int main(int argc, char** argv) {
    using namespace ps5;
    if (argc != 2) return 2;
    loader::LinkOptions options;
    unsigned abi;
    std::string kind, name;
    while (std::cin >> abi >> kind >> name) {
        if (abi > UINT16_MAX || (kind != "function" && kind != "data")) return 2;
        auto type = kind == "function" ? loader::SymbolKind::function : loader::SymbolKind::data;
        options.providers.push_back({{{"fixture"}, uint16_t(abi), {"1"}, type, name},
                                     loader::ProviderSource::runtime,
                                     0x50000000 + 16 * options.providers.size()});
    }
    auto result = runtime::preflight(argv[1], runtime::Request::check, options);
    std::cout << result.json << '\n';
    return result.complete ? 0 : 1;
}
