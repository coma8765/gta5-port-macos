// Report the actual first rejection from the selected emulator checkout.
// No renderer, worker, GPU driver or live process is started.
#include "scoped_indexed_plan.hpp"
#include <array>
#include <iostream>
#include <optional>
#include <vector>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

template<typename F>
void attempt(std::string_view mode, F action) {
    try {
        action();
        std::cout << mode << "\tok\n";
    } catch (const gpu::Error& error) {
        std::cout << mode << "\trejected\t" << error.reason << '\t' << error.offset << '\t';
        if (error.operation) std::cout << *error.operation;
        else std::cout << '-';
        std::cout << '\n';
    } catch (const std::exception& error) {
        std::cout << mode << "\terror\t" << error.what() << '\n';
    }
}

int main(int argc, char** argv) try {
    const bool linked = argc == 2 && std::string_view(argv[1]) == "--link";
    if (argc != 1 && !linked) return 2;
    std::array<uint32_t, 14> link{};
    if (linked && !std::cin.read(reinterpret_cast<char*>(link.data()), sizeof(link))) return 2;
    std::vector<uint8_t> data(gpu::max_submission_bytes + 1);
    std::cin.read(reinterpret_cast<char*>(data.data()), data.size());
    if (std::cin.bad() || !std::cin.eof()) return 2;
    data.resize(std::cin.gcount());
    const auto frame = gpu::decode_submission(data);
    std::optional<IndexedCommandChain> chain;
    if (linked) {
        attempt("compiler_tail", [&] {
            chain.emplace(IndexedCommandChain::compiler_tail(frame.commands, link));
        });
    }
    // The joined view is a diagnostic projection when original segments are absent.
    // Do not manufacture guest addresses or infer a new link for the real planner.
    attempt(chain ? "linked_preliminary" : "joined_preliminary", [&] {
        (void)scoped_detail::scan_indexed(frame, true, nullptr, chain ? &*chain : nullptr);
    });
    if (chain || !frame.resources.empty()) {
        attempt(chain ? "linked_resource_scan" : "joined_resource_scan", [&] {
            (void)scoped_detail::scan_indexed(frame, false, nullptr, chain ? &*chain : nullptr);
        });
    }
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 2;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
