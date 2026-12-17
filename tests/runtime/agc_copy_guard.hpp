#pragma once
#include "runtime/agc_copy_guard.hpp"
#include "services/memory.hpp"

inline void test_agc_copy_guard() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t stack = 0x100000, sp = stack + 0x108, trap = 0x4000;
    constexpr uint64_t cx = 0x32372, sh = 0x324c2, uc = 0x32612;
    auto engine = cpu::unicorn();
    engine->map(stack, 16384, 6);
    auto& memory = engine->memory();
    const std::array<uint8_t, 8> source{1,2,3,4}, sentinel{9,8,7,6};
    cpu::Registers r{.rsp = sp, .rdi = stack + 0x900, .rsi = stack + 0xa00, .rdx = source.size()};
    engine->write(r.rsi, source);
    engine->write(r.rdi, sentinel);

    MainCall main{};
    auto site = [&](Service service, uint64_t ret, uint64_t depth, uint64_t resume) {
        PlatformCall call{service, trap, ret, depth, 1, r.rsi, resume};
        call.callers = PlatformCall::Callers{depth + 56, depth + 104, resume, 0x6000};
        return call;
    };
    const auto first = site(Service::cx_copy, cx, sp, 0x5000);
    const auto second = site(Service::cx_copy, cx, sp, 0x5010);
    main.update_calls = {first, second, site(Service::cx_copy, cx, sp + 16, 0x5020),
                         site(Service::uc_copy, uc, sp, 0x5030)};
    // No prior copy or pending list. Both endpoints are live stack data.
    auto probe = [&](uint64_t ret, uint64_t depth, uint64_t resume, uint64_t parent_resume, bool valid = false) {
        r.rsp = depth;
        r.rbp = depth + 56;
        auto word = [&](uint64_t p) {
            if (p == r.rbp) return depth + 104;
            return p == r.rbp + 8 ? resume : parent_resume;
        };
        auto matches = [&](const PlatformCall& call) {
            return call.return_pc == ret && call.rsp == depth && call.callers->matches(r, word);
        };
        const bool matched = std::ranges::any_of(main.update_calls, matches) ||
                             std::ranges::any_of(main.frame_calls, matches);
        if (matched != valid) throw std::runtime_error("wrong register copy caller selection");
        if (!matched && !reserved_register_copy(main, ret)) services::guest_memcpy(memory, r.rdi, r.rsi, r.rdx);
        auto after = source;
        if (memory.read(r.rdi, after) != cpu::CopyResult::ok || after != sentinel)
            throw std::runtime_error("unmatched register copy wrote stack data");
    };
    probe(cx, sp, 0x5000, 0x6000, true);
    probe(cx, sp, 0x5010, 0x6000, true);
    probe(cx, sp + 16, 0x5020, 0x6000, true);
    probe(cx, sp + 32, 0x5020, 0x6000); // Wrong viewport depth.
    probe(cx, sp, 0x5008, 0x6000);      // Neither state wrapper at RSP+64.
    probe(uc, sp + 16, 0x5030, 0x6000);
    main.update_calls.clear();
    main.frame_calls = {site(Service::cx_copy, cx, sp, 0x5040), site(Service::sh_copy, sh, sp, 0x5050)};
    main.frame_calls.push_back(site(Service::cx_copy, cx, sp + 16, 0x5040));
    main.frame_calls.push_back(site(Service::sh_copy, sh, sp + 16, 0x5050));
    for (uint64_t depth : {sp, sp + 16}) {
        probe(cx, depth, 0x5040, 0x6000, true);
        probe(sh, depth, 0x5050, 0x6000, true);
        probe(cx, depth, 0x5040, 0x6001);
        probe(sh, depth, 0x5050, 0x6001);
    }
    main.update_calls = {site(Service::copy, 0x7000, sp, 0x5060)};
    if (reserved_register_copy(main, 0x7000) || reserved_register_copy(main, cx + 1))
        throw std::runtime_error("unrelated memcpy reserved");

    constexpr uint64_t packet = stack + 0x700, table = stack + 0x800, input = stack + 0xc00;
    constexpr uint64_t pairs = 16, length = pairs * 8;
    engine->protect_data(stack, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    const indirect::Packet header{indirect::cx, uint32_t(table), 0, 0x80000000u, 1};
    put(packet, header);
    std::array<uint8_t, length> payload{}, untouched{};
    payload.fill(0x21);
    untouched.fill(0xab);
    put(input, payload);
    put(table + 8, untouched);
    RegisterList active{packet, table, 1, 0, 1 + pairs};
    PublishedList saved{indirect::cx};
    if (!saved.extend(*engine, active)) throw std::runtime_error("could not seed register list");
    const auto prior_bytes = saved.bytes;
    const cpu::Registers copy{.rdi = table + 8, .rsi = input, .rdx = length};
    auto unchanged = [&] {
        std::array<uint8_t, length> destination{};
        std::array<uint8_t, sizeof(header)> packet_bytes{};
        return active.count == 1 && !active.pending && saved.list.count == 1 &&
               !saved.list.pending && saved.bytes == prior_bytes &&
               memory.read(copy.rdi, destination) == cpu::CopyResult::ok && destination == untouched &&
               memory.read(packet, packet_bytes) == cpu::CopyResult::ok &&
               std::bit_cast<indirect::Packet>(packet_bytes) == header;
    };
    auto reject = [&](cpu::Registers args, uint64_t registered_source, std::string_view expected) {
        try {
            copy_register_list(*engine, args, registered_source, pairs, active, saved, [] {});
        } catch (const std::runtime_error& error) {
            if (error.what() != expected) throw;
            if (unchanged()) return;
            throw std::runtime_error("failed register copy changed guest bytes or bookkeeping");
        }
        throw std::runtime_error("invalid register copy accepted");
    };
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx}) {
        auto bad = copy;
        bad.*field += 8;
        reject(bad, input, "invalid_register_copy");
    }
    auto unreadable = copy;
    unreadable.rsi = stack + 0x40000;
    reject(unreadable, unreadable.rsi, "memcpy_read_denied");
    if (copy_register_list(*engine, copy, input, pairs, active, saved, [] {}) != copy.rdi ||
        active.count != 1 || active.pending != pairs || saved.list.pending != pairs ||
        !saved.retained(*engine))
        throw std::runtime_error("successful register copy lost pending suffix");
    indirect::verify_list(*engine, packet, indirect::cx, table, 1);
    if (agc_cx_add(*engine, {.rdi = packet, .rsi = pairs}))
        throw std::runtime_error("register add did not complete");
    active.count += pairs;
    active.pending = 0;
    if (!saved.extend(*engine, active) || saved.list.count != 17 || !saved.retained(*engine))
        throw std::runtime_error("register add did not publish the copied suffix");
}
