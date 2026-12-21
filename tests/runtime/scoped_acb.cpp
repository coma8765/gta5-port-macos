#include "scoped_acb.hpp"

#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x100000, page = 0x4000, rsp = base + 128;
constexpr uint64_t acb = base + 456, start = base + 512;
using Page = std::array<uint8_t, page>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_acb_test_failed");
}

template<class T> T read_at(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void packets(cpu::Engine& engine, ScopedStackBounds stack) {
    auto store = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    uint64_t cursor = start;
    const auto top = stack.top ? start + 0x400 : base + page;
    store(acb, std::array<uint64_t, 7>{start, top, start, top, stack.top ? base : 0});
    auto expect = [&](uint64_t result, auto words) {
        check(result == cursor && read_at<decltype(words)>(engine, cursor) == words);
        cursor += sizeof(words);
        check(read_at<uint64_t>(engine, acb + 16) == cursor);
    };
    auto reject = [&](auto call, cpu::Registers args, std::string_view reason) {
        const auto before = read_at<Page>(engine, base);
        try { call(engine, args, stack); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && read_at<Page>(engine, base) == before);
            return;
        }
        throw std::runtime_error("invalid_acb_packet_accepted");
    };
    auto short_stack = [&](auto call, cpu::Registers args, size_t extent) {
        args.rsp = base + page - extent + 1;
        reject(call, args, "invalid_scoped_dcb_stack");
    };

    cpu::Registers acquire{.rsp=rsp, .rdi=acb, .rsi=0x100004000, .rdx=0x1234567890ff,
                           .rcx=2, .r8=0x100000190};
    expect(scoped_acb_acquire(engine, acquire, stack), std::array<uint32_t, 8>{
        0xc0065800, 0, 2, 0, 0x34567890, 0x12, 0x19, 0xc000});
    acquire.rdx = 0x100;
    acquire.rcx = UINT64_MAX;
    acquire.r8 = UINT32_MAX;
    expect(scoped_acb_acquire(engine, acquire, stack), std::array<uint32_t, 8>{
        0xc0065800, 0, 0xfffffffe, 0xff, 1, 0, 0xffff, 0xc000});

    cpu::Registers write{.rsp=rsp, .rdi=acb, .rsi=0x105, .rdx=0x102, .rcx=0x1111222233334445,
                         .r8=cursor, .r9=0x100000002};
    store(cursor, std::array<uint32_t, 2>{7, 9});
    store(rsp + 8, std::array<uint64_t, 2>{0x101, 0x101});
    expect(scoped_acb_write(engine, write, stack), std::array<uint32_t, 6>{
        0xc0043700, 0x04110500, 0x33334445, 0x11112222, 7, 9});
    short_stack(scoped_acb_write, write, 17);
    write.rsi = 16;
    reject(scoped_acb_write, write, "invalid_scoped_write_data");
    write.rsi = 0;
    reject(scoped_acb_write, write, "invalid_scoped_write_data");
    write.rsi = 1;
    write.r8 = base + page - 4;
    reject(scoped_acb_write, write, "invalid_scoped_write_payload");

    cpu::Registers dma{.rsp=rsp, .rdi=acb, .rsi=0x15, .rdx=6, .rcx=0x1111222233334444,
                       .r8=0x10a, .r9=5};
    store(rsp + 8, std::array<uint64_t, 4>{0x5555666677778888, 0xfc001234, 3, 3});
    expect(scoped_acb_dma(engine, dma, stack), std::array<uint32_t, 7>{
        0xc0055000, 0x44102000, 0x77778888, 0x55556666, 0x33334444, 0x11112222, 0xd8001234});
    dma.r8 = 0x125;
    expect(scoped_acb_dma(engine, dma, stack), std::array<uint32_t, 7>{
        0xc0055000, 0x24102000, 0x30184, 0, 0x33334444, 0x11112222, 0xcc001234});
    dma.r8 = 0x64;
    expect(scoped_acb_dma(engine, dma, stack), std::array<uint32_t, 7>{
        0xc0055000, 0x04102000, 0x77778888, 0x55556666, 0x33334444, 0x11112222, 0xcc001234});
    short_stack(scoped_acb_dma, dma, 33);

    cpu::Registers wait{.rsp=rsp, .rdi=acb, .rsi=0x100, .rdx=0x103, .rcx=7,
                        .r8=0x1234abcd0004, .r9=0x1111222233334444};
    store(rsp + 8, std::array<uint64_t, 2>{0x5555666677778888, 0x1000fffff});
    expect(scoped_acb_wait(engine, wait, stack), std::array<uint32_t, 14>{
        0xc0027900, 0x342, 0xc8011234, 0xabcd0004, 0xc0053c00, 0x06000013, 0xabcd0004,
        0x1234, 0x33334444, 0x77778888, 0xffff, 0xc0017900, 0x342, 0xc8000000});
    wait.r8 += 3;
    reject(scoped_acb_wait, wait, "invalid_scoped_wait_reg_mem");
    wait.rsi = 1;
    expect(scoped_acb_wait(engine, wait, stack), std::array<uint32_t, 16>{
        0xc0027900, 0x342, 0xc8021234, 0xabcd0007, 0xc0079300, 0x06000013, 0xabcd0000,
        0x1234, 0x33334444, 0x11112222, 0x77778888, 0x55556666, 0xffff, 0xc0017900, 0x342, 0xc8000000});
    short_stack(scoped_acb_wait, wait, 20);
    store(rsp + 16, 0x100000u);
    reject(scoped_acb_wait, wait, "invalid_scoped_wait_reg_mem");
    wait.rsi = 2;
    wait.rsp = 0;
    const auto before = read_at<Page>(engine, base);
    check(!scoped_acb_wait(engine, wait, stack) && before == read_at<Page>(engine, base));

    store(acb + 16, top - 28);
    reject(scoped_acb_acquire, acquire,
           stack.top ? "invalid_agc_scratch_cursor" : "unsupported_agc_command_capacity");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, page, 6);
    packets(*engine, {base, base + page});
    engine->protect_data(base, page, 6);
    packets(*engine, {});
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
