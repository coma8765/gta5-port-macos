#include "runtime/preflight.hpp"

#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace ps5::runtime;
    using namespace std::literals;
    if (argc != 4 || (argv[1] != "inspect"sv && argv[1] != "check"sv) || argv[3] != "--json"sv) {
        std::cerr << "usage: ps5run (inspect|check) SOURCE --json\n";
        return 2;
    }
    auto report = preflight(argv[2], argv[1] == "inspect"sv ? Request::inspect : Request::check);
    std::cout << report.json << '\n';
    return report.complete && std::cout ? 0 : 1;
}
