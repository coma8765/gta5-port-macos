#include "runtime/agc_first_draw_inputs.hpp"

#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

using namespace ps5::gpu;
using ps5::runtime::first_draw_capture_detail::commit_phase_prefix;

namespace {
constexpr auto option = "PS5_EXPERIMENT_CAPTURE_PREFIX_SWAP";

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void set_gate(const char* value) {
    check((value ? setenv(option, value, 1) : unsetenv(option)) == 0, "capture option");
}

SubmissionCapture fixture() {
    SubmissionCapture c{Origin::live, 1, 1, 1};
    c.commands = {16, {1, 2}};
    c.resources = {{32, {3, 4}}, {64, {5, 6}}, {96, {7, 8}}};
    validate_submission(c);
    return c;
}

void success(const char* gate, bool reuse) {
    set_gate(gate);
    auto c = fixture();
    auto expected = c;
    Resource expanded{62, {1, 2, 5, 6}};
    expected.resources[1] = expanded;
    const auto commands = reinterpret_cast<uintptr_t>(c.commands.words.data());
    const auto other = reinterpret_cast<uintptr_t>(c.resources.back().bytes.data());
    const auto* payload = expanded.bytes.data();
    commit_phase_prefix(c, 1, std::move(expanded));
    check(c == expected && encode_submission(c) == encode_submission(expected), "changed capture");
    check(payload == c.resources[1].bytes.data(), "replacement payload copied");
    check((commands == reinterpret_cast<uintptr_t>(c.commands.words.data())) == reuse, "command storage");
    check((other == reinterpret_cast<uintptr_t>(c.resources.back().bytes.data())) == reuse, "resource storage");
}

Error reject(Resource expanded, bool reuse) {
    set_gate(reuse ? "1" : "0");
    auto c = fixture();
    const auto original = c;
    const auto* scalar = c.resources[1].bytes.data();
    try {
        commit_phase_prefix(c, 1, std::move(expanded));
    } catch (const Error& error) {
        check(c == original && c.resources[1].bytes.data() == scalar, "scalar rollback");
        return error;
    }
    throw std::runtime_error("invalid replacement accepted");
}
}

int main() {
    success(nullptr, false);
    success("0", false);
    success("10", false);
    success("1", true);
    for (const auto& bad : std::vector<Resource>{{16, {1}}, {96, {1}}, {64, {}},
                                                  {UINT64_MAX, {1, 2}},
                                                  {64, std::vector<uint8_t>(max_submission_bytes)}}) {
        const auto a = reject(bad, false);
        const auto b = reject(bad, true);
        check(std::string_view(a.reason) == b.reason && a.address == b.address &&
              a.offset == b.offset && a.bytes == b.bytes, "changed failure diagnostic");
    }
}
