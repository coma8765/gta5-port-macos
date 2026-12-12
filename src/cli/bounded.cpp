#include "runtime/preflight.hpp"

#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace std::literals;
    if (argc != 3 || argv[2] != "--json"sv) {
        std::cerr << "usage: ps5_bounded IMAGE --json\n";
        return 2;
    }
    auto report = ps5::runtime::bounded_preflight(argv[1]);
    std::cout << report.json << '\n' << std::flush;
    return report.complete && std::cout ? 0 : 1;
}
