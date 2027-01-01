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

    // Release can be the first packet in an unallocated guest DCB.
    constexpr uint64_t target = base + 6*page;
    engine->map(target, page, 6);
    engine->protect_data(target, page, 6);
    constexpr Descriptor empty{0, 0, 0, 0, 0x401000, 42, 0};
    auto start_release = [&](const Descriptor& descriptor) {
        put(dcb, descriptor);
        ScopedContextOp op;
        op.begin(dcb, scoped_release_words(*engine, args, stack), args.rsp, stack);
        return op;
    };
    auto release = start_release(empty);
    check(!release.advance(*engine, false) && release.callback == empty[4] &&
          release.user == empty[5] && release.requested == 8 && get(dcb, Descriptor{}) == empty);
    put(args.rsp + 16, uint64_t{99});
    put(dcb, Descriptor{target, target + 32, target});
    check(release.advance(*engine, true) == target && get(dcb + 16, uint64_t{}) == target + 32);
    check(get(target, std::array<uint32_t, 8>{}) == get(bottom + 40, std::array<uint32_t, 8>{}));
    reject([&] { release.advance(*engine, true); }, "invalid_agc_context_resume");

    auto reserved = empty;
    reserved[6] = 2;
    release = start_release(reserved);
    check(!release.advance(*engine, false) && release.requested == 10);
    reserved[0] = reserved[2] = target + 32;
    reserved[1] = target + 68;
    put(dcb, reserved);
    reject([&] { release.advance(*engine, true); }, "insufficient_agc_growth");
    check(get(dcb, Descriptor{}) == reserved && !get(target + 32, uint64_t{}));
    release = start_release(empty);
    check(!release.advance(*engine, false));
    constexpr auto cpu_only = target + page;
    engine->map(cpu_only, page, 6);
    put(dcb, Descriptor{cpu_only, cpu_only + 32, cpu_only});
    reject([&] { release.advance(*engine, true); }, "invalid_agc_packet_range");
    auto full_scratch = initial;
    full_scratch[2] = full_scratch[1];
    release = start_release(full_scratch);
    reject([&] { release.advance(*engine, false); }, "invalid_agc_scratch_cursor");
    put(args.rsp + 16, uint64_t{1});
    put(dcb, advanced);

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

    // AcquireMem reads a four-byte poll interval after the saved return address.
    // Its eight words fit exactly at the end of this caller-owned scratch array.
    constexpr auto rsp = split - page - 256, first = rsp + 28, end = first + 108;
    constexpr auto up = end - 32, buffer = rsp + 184;
    constexpr ScopedStackBounds bounds{rsp, split};
    constexpr Descriptor acquire{first, end, up, end, 0x401000};
    constexpr std::array<uint32_t, 8> packet{0xc0065800, 0, 0x1b000, 0, 0x104ae000, 0, 0x19, 0x2d388};
    engine->map(split - 2 * page, page, 6);
    cpu::Registers call{.rsp=rsp, .rdi=buffer, .rcx=0x2d388, .r8=0x104ae00000, .r9=0x1b00000};
    put(rsp + 8, uint64_t{0xffffffff00000190});
    put(buffer, acquire);
    put(up - 4, uint32_t{0x1234});
    put(end, uint32_t{0x5678});
    const auto saved = get(rsp, std::array<uint8_t, 256>{});
    reject([&] { runtime::agc_acquire_standalone(*engine, call); }, "invalid_agc_packet_range");
    reject([&] { scoped_acquire_mem(*engine, call); }, "invalid_agc_packet_range");
    reject([&] { scoped_acquire_mem(*engine, call, {rsp, rsp + 11}); }, "invalid_scoped_dcb_stack");
    auto overflow = call;
    overflow.rsp = UINT64_MAX - 8;
    reject([&] { scoped_acquire_mem(*engine, overflow); }, "invalid_scoped_dcb_stack");
    auto readonly = call;
    readonly.rdi = split - page;
    put(readonly.rdi, acquire);
    reject([&] { scoped_acquire_mem(*engine, readonly, bounds); }, "agc_cursor_unwritable");
    check(get(rsp, saved) == saved && get(readonly.rdi, Descriptor{}) == acquire);
    check(scoped_acquire_mem(*engine, call, bounds) == up);
    auto full = acquire;
    full[2] = end;
    check(get(buffer, Descriptor{}) == full && get(up, packet) == packet);
    check(get(up - 4, uint32_t{}) == 0x1234 && get(end, uint32_t{}) == 0x5678);
    reject([&] { scoped_acquire_mem(*engine, call, bounds); }, "invalid_agc_scratch_cursor");
    check(get(buffer, Descriptor{}) == full && get(up, packet) == packet);

    // Event and register writers can share the same scratch descriptor.
    put(buffer, acquire);
    put(rsp + 8, std::array<uint32_t, 4>{8, 11, 9, 12});
    check(scoped_event_write(*engine, {.rsp=rsp, .rdi=buffer, .rsi=15}, bounds) == up);
    check(scoped_sh_pairs(*engine, {.rsp=rsp, .rdi=buffer, .rsi=rsp+8, .rdx=2}, bounds) == up + 8);
    check(get(up, std::array<uint32_t, 6>{}) ==
          std::array<uint32_t, 6>{0xc0004600, 0x40f, 0xc0027600, 8, 11, 12});
    check(get(buffer + 16, uint64_t{}) == up + 24);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
