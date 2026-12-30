#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <bit>
#include <optional>
#include <sstream>
#include <string_view>

namespace ps5::services {
// Both exit paths (AnyPS5 7251c7a8, libc/src/Process.cpp) and both throw
// helpers take a signed int in EDI. Never call the host CRT.
enum class TerminalArgument { none, error, status };
struct TerminalImport {
    std::string_view module, nid, reason;
    TerminalArgument argument{};
};
inline constexpr TerminalImport assert_failure{"libc.prx", "-QgqOT5u2Vk", "guest_assert_failed"};
inline constexpr TerminalImport cpp_error{"libc.prx", "W0j6vCxh9Pc", "guest_throw_cpp_error", TerminalArgument::error};
inline constexpr TerminalImport terminal_imports[]{
    {"libkernel.prx", "Ou3iL1abvng", "guest_stack_check_failed"},
    assert_failure, cpp_error,
    {"libc.prx", "qYhnoevd9bI", "guest_libc_terminate"},
    {"libc.prx", "bRujIheWlB0", "guest_throw_c_error", TerminalArgument::error},
    {"libc.prx", "XKRegsFpEpk", "guest_libc_return_from_main", TerminalArgument::status},
    {"libc.prx", "uMei1W9uyNo", "guest_libc_exit", TerminalArgument::status},
};

// Keep the human-readable interactive diagnostic and a stable reason
// for the structured session report, without parsing exception text.
struct GuestTerminalFailure final : std::runtime_error {
    std::string_view reason;
    std::optional<int32_t> error;
    GuestTerminalFailure(const TerminalImport& entry, const std::string& detail, int32_t value)
        : std::runtime_error(detail), reason(entry.reason) {
        if (entry.argument == TerminalArgument::error) error = value;
    }
};

struct GuestProcessExit final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] inline void terminal_call(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    const auto entry = std::ranges::find(terminal_imports, nid, &TerminalImport::nid);
    if (entry == std::end(terminal_imports)) throw std::runtime_error("unknown_terminal_service");
    // The guest stack holds the return PC. RIP points into the import stub.
    // Do not dereference assertion strings or attempt guest exception unwinding.
    std::array<uint8_t, 8> bytes{};
    std::ostringstream detail;
    detail << entry->reason << " return_pc=";
    if (memory.read(r.rsp, bytes) == cpu::CopyResult::ok)
        detail << "0x" << std::hex << std::bit_cast<uint64_t>(bytes) << std::dec;
    else
        detail << "unavailable";
    if (entry->argument == TerminalArgument::status) {
        detail << " status=" << int32_t(r.rdi);
        throw GuestProcessExit(detail.str());
    }
    if (entry->argument == TerminalArgument::error) detail << " error=" << int32_t(r.rdi);
    throw GuestTerminalFailure(*entry, detail.str(), int32_t(r.rdi));
}
}
