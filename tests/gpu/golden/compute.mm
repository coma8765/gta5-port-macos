#include "compute.hpp"
#include "../fill_fixture.hpp"
#include <fstream>
#include <iostream>

namespace {
using namespace compute_golden;
using namespace fill_fixture;

void rejects(std::string_view reason, auto check) {
    try {
        check();
    } catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    } catch (const Error& e) {
        if (reason == e.reason) return;
        throw;
    }
    throw std::runtime_error("negative case accepted");
}

SubmissionCapture control() {
    auto capture = start();
    dispatch(capture, alternate, b, 128, first);
    draw(capture);
    return capture;
}

void host(const SubmissionCapture& capture, const std::string& digest, const Expected& expected) {
    const Case test(capture, digest);
    const auto& e = test.evidence;
    require(e.header == capture.resources[2].address && e.executable.address == alternate &&
            e.allocation.bytes == 240 && e.dispatch.payload() == first &&
            e.dispatch.threads() == 128 && e.dispatch.destination().address == b, "wrong_binding");
    auto bad = [&](const char* reason, auto change) {
        auto copy = capture;
        change(copy);
        rejects(reason, [&] { Case candidate(copy, digest); });
    };
    auto idle = start();
    draw(idle);
    rejects("unknown_dispatch", [&] { Case candidate(idle, digest); });
    bad("duplicate_registration", [](auto& c) {
        auto header = c.resources[2];
        header.address += 0x1000;
        const auto user = header.address + 96, sh = header.address + 152;
        std::memcpy(header.bytes.data() + 8, &user, sizeof(user));
        std::memcpy(header.bytes.data() + 32, &sh, sizeof(sh));
        c.resources.push_back(std::move(header));
    });
    bad("stale_entry", [](auto& c) { ++c.commands.words[8 + 7]; });
    bad("invalid_fill_grid", [&](auto& c) { --c.commands.words[e.command.offset + 1]; });
    bad("short_allocation", [](auto& c) { c.resources[3].bytes.pop_back(); });
    bad("wrong_identity", [](auto& c) { c.resources[3].bytes.back() ^= 1; });
    auto other = capture;
    other.resources[3].bytes.front() ^= 8;
    rejects("unsupported_translation", [&] {
        Case candidate(other, ps5::runtime::source_sha256(other.resources[3].bytes));
    });
    const auto bytes = std::span(reinterpret_cast<const uint8_t*>(expected.records.data()),
                                 expected.records.size() * sizeof(Uint4));
    rejects("wrong_output_size", [&] { compare(expected, b, bytes.first(bytes.size() - 1)); });
    rejects("wrong_destination", [&] { compare(expected, a, bytes); });
    auto wrong = expected;
    wrong.records.back()[3] ^= 1;
    rejects("wrong_output", [&] { compare(wrong, b, bytes); });
}
}

int main(int argc, char** argv) try {
    @autoreleasepool {
        if (argc == 4 && std::string_view(argv[1]) == "--case") {
            std::ifstream stream(argv[3], std::ios::binary | std::ios::ate);
            const auto size = stream.tellg();
            require(size > 0 && size <= max_submission_bytes, "invalid_submission_size");
            std::vector<uint8_t> bytes(size);
            require(bool(stream.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size)),
                    "short_submission");
            const Case test(decode_submission(bytes), argv[2]);
            Expected expected{};
            expected.records.resize(test.evidence.dispatch.threads());
            std::cin.read(reinterpret_cast<char*>(&expected.address), sizeof(Address));
            std::cin.read(reinterpret_cast<char*>(expected.records.data()),
                          std::span(expected.records).size_bytes());
            require(std::cin.good() && std::cin.peek() == EOF, "wrong_output_size");
            return run(test, expected);
        }
        require(argc == 2, "missing_mode");
        const std::string_view mode = argv[1];
        const auto capture = control();
        const auto digest = ps5::runtime::source_sha256(capture.resources[3].bytes);
        // Explicit X/W exchange from the generated control, independent of decode_fill.
        const Expected expected{b, std::vector<Uint4>(128, {3, 0xffffffff, 2, 0x7fc01234})};
        if (mode == "--host") host(capture, digest, expected);
        else if (mode == "--fixture") {
            const auto bytes = encode_submission(capture);
            std::cout << digest << '\n';
            std::cout.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            return std::cout.flush() ? 0 : 1;
        } else if (mode == "--inventory") {
            std::string identity;
            size_t count = 0;
            while (std::cin >> identity) {
                rejects("wrong_identity", [&] { Case candidate(capture, identity); });
                ++count;
            }
            require(count == 41, "incomplete_inventory");
            std::cout << count << " compute identities with unknown dispatch\n";
        } else throw std::runtime_error("invalid_mode");
        std::cout << "generated control only, AW executions=0\n";
    }
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
