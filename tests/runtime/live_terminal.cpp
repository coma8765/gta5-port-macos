#include "runtime/additional_services.hpp"
#include <iostream>

using namespace ps5;

int main() try {
    auto engine = cpu::unicorn();
    constexpr uint64_t stack = 0x100000, return_pc = 0x12345abcd;
    constexpr auto bytes = std::bit_cast<std::array<uint8_t, 8>>(return_pc);
    engine->map(stack, 16384, 6);
    engine->write(stack + 8, bytes);
    runtime::AdditionalServices providers;
    services::GameIntent intent;
    services::ExtraSave save;
    auto check = [&](std::string_view nid, std::string_view reason, bool exits = false,
                     uint64_t arg = 0x1234fffffffe, uint64_t rsp = stack + 8) {
        const auto& imports = services::progression_imports;
        auto it = std::ranges::find(imports, nid, &services::ProgressionImport::nid);
        if (it == imports.end() || it->group != services::ProviderGroup::terminal)
            throw std::logic_error("missing terminal provider");
        try {
            providers.call(*it, *engine, 0, {.rip=0x70000801, .rsp=rsp, .rdi=arg}, false, intent, save);
        } catch (const services::GuestProcessExit& e) {
            if (exits && reason == e.what()) return;
            throw;
        } catch (const std::runtime_error& e) {
            if (!exits && reason == e.what()) return;
            throw;
        }
        throw std::logic_error("terminal call returned");
    };
    check("Ou3iL1abvng", "guest_stack_check_failed return_pc=0x12345abcd");
    check("-QgqOT5u2Vk", "guest_assert_failed return_pc=0x12345abcd", false, UINT64_MAX);
    check("W0j6vCxh9Pc", "guest_throw_cpp_error return_pc=0x12345abcd error=-2");
    check("qYhnoevd9bI", "guest_libc_terminate return_pc=0x12345abcd");
    check("bRujIheWlB0", "guest_throw_c_error return_pc=0x12345abcd error=22", false, 22);
    check("XKRegsFpEpk", "guest_libc_return_from_main return_pc=0x12345abcd status=0", true, 0);
    check("uMei1W9uyNo", "guest_libc_exit return_pc=0x12345abcd status=-2", true);
    check("Ou3iL1abvng", "guest_stack_check_failed return_pc=unavailable", false, 0, UINT64_MAX);
    std::array<uint8_t, 8> after{};
    engine->read(stack + 8, after);
    if (after != bytes) throw std::logic_error("terminal call changed guest stack");
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
