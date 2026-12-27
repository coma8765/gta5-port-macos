#include "scoped_dma.hpp"
#include "scoped_packets.hpp"
#include "scoped_record.hpp"

#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_append_test_failed");
}

void reject(auto&& action, std::string_view reason) {
    try { action(); }
    catch (const std::runtime_error& error) {
        check(error.what() == reason);
        return;
    }
    throw std::runtime_error("unexpected_scoped_append_success");
}
}

int main() try {
    constexpr uint64_t page = 0x4000, base = 0x100000;
    constexpr uint64_t dcb = base + page + 0x100, bottom = dcb + 56, top = bottom + 0x400;
    constexpr ScopedStackBounds stack{base, base + 2 * page};
    using Descriptor = std::array<uint64_t, 7>;
    constexpr Descriptor initial{bottom, top, bottom, top, 0x401000, 0, UINT64_C(0xdeadbeef00000000)};
    auto engine = cpu::unicorn();
    engine->map(base, page * 2, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto get = [&]<class T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<T>(bytes);
    };
    cpu::Registers args{.rsp = dcb - 0x98, .rdi = dcb, .rsi = 10};
    put(dcb, initial);
    put(bottom, std::array<uint64_t, 2>{UINT64_MAX, UINT64_MAX});
    check(scoped_nop(*engine, args, stack) == bottom);
    check(get(bottom, std::array<uint32_t, 10>{}) == std::array<uint32_t, 10>{0xc0081000});
    args.rsi = 0x14;
    args.rcx = 1;
    put(args.rsp + 8, std::array<uint64_t, 6>{1, 1, 0, 1, 0, 0});
    check(scoped_release_mem(*engine, args, stack) == bottom + 40);
    check(get(bottom + 40, std::array<uint32_t, 8>{}) ==
          std::array<uint32_t, 8>{0xc0064900, 0x514, 0x20010000, 0, 0, 1, 0, 0});
    auto advanced = initial;
    advanced[2] += 72;
    check(get(dcb, Descriptor{}) == advanced);

    // Missing stack authority must not expand the ordinary GPU-only path.
    reject([&] { scoped_release_mem(*engine, args); }, "invalid_agc_packet_range");
    reject([&] { runtime::agc_release_standalone(*engine, args); }, "invalid_agc_packet_range");
    const auto before = get(bottom, std::array<uint8_t, 0x400>{});
    auto invalid = [&](Descriptor value, uint64_t rsp, ScopedStackBounds bounds, std::string_view reason) {
        put(dcb, value);
        auto call = args;
        call.rsp = rsp;
        reject([&] { scoped_nop(*engine, call, bounds); }, reason);
        check(get(dcb, Descriptor{}) == value && get(bottom, before) == before);
    };
    constexpr auto bad = "invalid_agc_scratch_descriptor";
    invalid(initial, base, stack, bad);
    invalid(initial, dcb, stack, bad);
    invalid(initial, args.rsp, {args.rsp + 8, stack.top}, bad);
    invalid(initial, args.rsp, {base, top - 1}, bad);
    for (auto i : {0, 1, 3, 4, 5, 6}) {
        auto changed = initial;
        changed[i] = i == 4 ? 0 : changed[i] ^ 4;
        invalid(changed, args.rsp, stack, bad);
    }
    for (auto up : {bottom - 4, bottom + 1, top - 4, top + 4}) {
        auto changed = initial;
        changed[2] = up;
        invalid(changed, args.rsp, stack, "invalid_agc_scratch_cursor");
    }

    // A null range on temporary storage must retain the actual payload
    // without ever invoking the callback embedded in the scratch descriptor.
    auto reserved = args;
    reserved.rdx = 0;
    reserved.rcx = 2;
    constexpr std::array<uint32_t, 4> sentinel{17,18,19,20};
    put(top - 16, sentinel);
    for (const auto cursor : {bottom - 4, top - 12, top - 16}) {
        auto descriptor = initial;
        descriptor[2] = cursor;
        put(dcb, descriptor);
        ScopedContextOp op;
        op.begin_range(*engine, reserved, stack, 0xc0007600);
        if (cursor == top - 16) {
            check(op.advance(*engine, false) == cursor);
            check(get(cursor, sentinel) == std::array<uint32_t, 4>{0xc0027600, 0x14, 19, 20});
            check(get(dcb + 16, uint64_t{}) == top);
        } else {
            reject([&] { op.advance(*engine, false); }, "invalid_agc_scratch_cursor");
            check(!op.requested && get(dcb, Descriptor{}) == descriptor && get(top - 16, sentinel) == sentinel);
        }
    }

    // RELEASE_MEM retains its ABI arguments across the allocator callback,
    // while revalidating the replacement descriptor and destination.
    constexpr auto gpu = base + 6 * page;
    engine->map(gpu, page, 6);
    engine->protect_data(gpu, page, 6);
    const auto release = scoped_release_words(*engine, args, stack);
    reject([&] { scoped_release_words(*engine, args, {base, args.rsp + 51}); }, "invalid_scoped_dcb_stack");
    auto begin_release = [&] {
        ScopedContextOp op;
        op.begin_packet(args, stack, {{release.begin(), release.end()}});
        return op;
    };
    auto scratch = initial;
    scratch[2] = top - 28;
    put(dcb, scratch);
    auto temporary = begin_release();
    reject([&] { temporary.advance(*engine, false); }, "invalid_agc_scratch_cursor");
    check(!temporary.requested && get(dcb, Descriptor{}) == scratch);
    put(dcb, initial);
    check(begin_release().record_in_callback(*engine) == bottom && get(bottom, release) == release);

    constexpr Descriptor short_buffer{gpu, gpu + 36, gpu, gpu + 36, 0x401000, 9, 2};
    put(dcb, short_buffer);
    reject([&] { begin_release().record_in_callback(*engine); }, "unsupported_agc_command_capacity");
    auto op = begin_release();
    check(!op.advance(*engine, false) && op.requested == 10 && op.callback == 0x401000 && op.user == 9);
    check(get(dcb, Descriptor{}) == short_buffer);
    // Both explicit words and the reserved suffix count toward the packet
    // limit. The allocator's two spare dwords are separate from this limit.
    auto packet_limit = [&](uint32_t words, uint32_t preserved) {
        ScopedContextOp pending;
        pending.begin_packet(args, stack, {std::vector<uint32_t>(words), preserved});
        check(!pending.advance(*engine, false) && pending.requested == 0x4001 + 2);
    };
    packet_limit(0x4001, 0);
    packet_limit(2, 0x3fff);
    reject([&] { packet_limit(0x4002, 0); }, "invalid_agc_record_plan");
    reject([&] { packet_limit(2, 0x4000); }, "invalid_agc_record_plan");
    reject([&] { packet_limit(2, UINT32_MAX); }, "invalid_agc_record_plan");
    check(get(dcb, Descriptor{}) == short_buffer);

    // A replacement can be writable and large enough without GPU visibility.
    constexpr auto cpu_only = base + 8 * page;
    engine->map(cpu_only, page, 6);
    constexpr Descriptor replacement{cpu_only, cpu_only + 40, cpu_only, cpu_only + 40, 0x401000, 9, 2};
    std::array<uint8_t, 40> untouched{};
    untouched.fill(0xa5);
    put(cpu_only, untouched);
    check(!engine->gpu_readable(cpu_only, sizeof(release)));
    auto into_cpu = begin_release();
    check(!into_cpu.advance(*engine, false) && into_cpu.requested == 10);
    put(dcb, replacement);
    reject([&] { into_cpu.advance(*engine, true); }, "invalid_agc_packet_range");
    check(get(dcb, Descriptor{}) == replacement && get(cpu_only, untouched) == untouched);

    put(dcb, short_buffer);
    auto into_stack = begin_release();
    check(!into_stack.advance(*engine, false));
    put(dcb, initial);
    reject([&] { into_stack.advance(*engine, true); }, "invalid_agc_scratch_descriptor");
    check(get(dcb, Descriptor{}) == initial);
    put(args.rsp + 16, uint64_t{42});
    put(dcb, Descriptor{gpu + 64, gpu + 104, gpu + 64, gpu + 104, 0x401000, 9, 2});
    check(op.advance(*engine, true) == gpu + 64 && get(gpu + 64, release) == release);
    check(get(dcb + 16, uint64_t{}) == gpu + 96);
    reject([&] { op.advance(*engine, true); }, "invalid_agc_context_resume");

    // NOP, WRITE_DATA and both WAIT_REG_MEM widths reserve one whole
    // packet. A callback may change the original payload before returning.
    auto resume_packet = [&](std::vector<uint32_t> words, auto expected) {
        ScopedContextOp pending;
        pending.begin_packet(args, stack, {std::move(words)});
        put(dcb, Descriptor{gpu, gpu + 4, gpu + 4, gpu + 4, 0x401000});
        check(!pending.advance(*engine, false) && pending.requested == expected.size());
        put(gpu + 512, uint32_t{0xdeadbeef});
        put(dcb, Descriptor{gpu, gpu + sizeof(expected), gpu, gpu + sizeof(expected), 0x401000});
        check(pending.advance(*engine, true) == gpu && get(gpu, expected) == expected);
        check(get(dcb + 16, uint64_t{}) == gpu + sizeof(expected));
    };
    args.rsi = 64;
    resume_packet(scoped_nop_words(args), std::array<uint32_t, 64>{0xc03e1000});
    args.rsi = 4;
    args.rcx = 0;
    args.r8 = gpu + 512;
    args.r9 = 1;
    put(args.rsp + 8, std::array<uint64_t, 3>{0, 1, 0});
    put(args.r8, uint32_t{17});
    resume_packet(scoped_detail::write_data_packet(*engine, args, stack, false),
                  std::array<uint32_t, 5>{0xc0033700, 0x100200, 0, 0, 17});
    args.rsi = 0;
    args.rdx = 3;
    args.r8 = args.r9 = 0;
    put(args.rsp + 8, std::array<uint64_t, 3>{1, UINT64_MAX, 0x190});
    resume_packet(scoped_wait_words(*engine, args, stack), std::array<uint32_t, 14>{
        0xc0027904, 0x342, 0xc8010000, 0, 0xc0053c00, 0x13, 0, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000});
    args.rsi = 1;
    resume_packet(scoped_wait_words(*engine, args, stack), std::array<uint32_t, 16>{
        0xc0027904, 0x342, 0xc8020000, 0, 0xc0079300, 0x13, 0, 0, 1, 0, UINT32_MAX, UINT32_MAX,
        0x19, 0xc0017904, 0x342, 0xc8000000});
    args.rsi = 2;
    check(scoped_wait_words(*engine, args, stack).empty());

    // Force failed cursor publication with writable storage across a page boundary.
    constexpr auto split = base + 4 * page;
    engine->map(split - page, page, 4);
    engine->map(split, page, 6);
    put(split - 56, Descriptor{split, split + 0x400, split, split + 0x400, 0x401000});
    put(split, before);
    args.rdi = split - 56;
    args.rsp = split - 256;
    reject([&] { scoped_nop(*engine, args, {split - page, split + page}); }, "agc_cursor_unwritable");
    check(get(split, before) == before && get(split - 40, uint64_t{}) == split);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
