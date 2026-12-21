#include "scoped_patch.hpp"
#include "scoped_packets.hpp"
#include "scoped_dma.hpp"
#include "services/memory.hpp"
#include <iostream>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t packet = 0x123400010000ull, page = 16384, out = 0x200000;
constexpr uint64_t label = 0x123456789ab8ull;
using Words = std::array<uint32_t, 16>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped patch mismatch");
}

Words snapshot(cpu::Engine& engine) {
    std::array<uint8_t, sizeof(Words)> bytes{};
    check(engine.memory().read(packet, bytes) == cpu::CopyResult::ok);
    return std::bit_cast<Words>(bytes);
}

// Record to CPU-only storage, then relocate the GPU-visible copy.
// The guest owns the copy and the choice of aligned label.
void scratch_copy(cpu::Engine& engine) {
    constexpr auto sp = out + 128, dcb = out + 512, bottom = dcb + 56, end = bottom + 1024;
    constexpr ScopedStackBounds stack{out, out + page};
    auto put = [&](uint64_t dest, std::array<uint64_t, 7> fields) {
        engine.write(dest, std::bit_cast<std::array<uint8_t, 56>>(fields));
    };
    put(dcb, {bottom, end, bottom, end, 0x401000});
    check(scoped_nop(engine, {.rsp=sp, .rdi=dcb, .rsi=10}, stack) == bottom);
    put(sp + 8, {0, 0, 4});
    check(scoped_dma_data(engine, {.rsp=sp, .rdi=dcb, .r9=2}, stack) == bottom + 40);
    put(sp + 8, {1, 1});
    check(scoped_release_mem(engine, {.rsp=sp, .rdi=dcb, .rsi=20, .rcx=1}, stack) == bottom + 68);
    put(sp + 8, {1, UINT32_MAX, 400});
    check(scoped_wait_reg_mem(engine, {.rsp=sp, .rdi=dcb, .rdx=3}, stack) == bottom + 100);
    constexpr auto size = 39 * 4;
    auto read = [&](uint64_t address) {
        std::array<uint8_t, size> bytes{};
        engine.read(address, bytes);
        return std::bit_cast<std::array<uint32_t, 39>>(bytes);
    };
    auto original = read(bottom);
    check(services::guest_memcpy(engine.memory(), packet, bottom, size) == packet);
    check(!scoped_payload(engine, {.rdi=out, .rsi=packet}));
    std::array<uint8_t, 8> payload{};
    engine.read(out, payload);
    check(std::bit_cast<uint64_t>(payload) == packet + 4);
    constexpr auto target = packet + 8;
    check(!scoped_patch_dma_dst(engine, {.rdi=packet+40, .rsi=target}));
    check(!scoped_patch_wait(engine, {.rdi=packet+100, .rsi=target}));
    check(!scoped_patch_release(engine, {.rdi=packet+68, .rsi=target}));
    check(read(bottom) == original);
    for (auto index : {14, 20, 31}) {
        original[index] = uint32_t(target);
        original[index + 1] = uint32_t(target >> 32);
    }
    original[27] |= uint32_t(target >> 32);
    original[28] = uint32_t(target);
    check(read(packet) == original);
}

void exercise(cpu::Engine& engine) {
    engine.map(packet, page, 6);
    engine.map(out, page, 6);
    auto put = [&](Words p) {
        engine.write(packet, std::bit_cast<std::array<uint8_t, sizeof(Words)>>(p));
    };
    auto reject = [&](auto fn, cpu::Registers a) {
        const auto before = snapshot(engine);
        try {
            fn(engine, a);
        } catch (const std::runtime_error&) {
            check(snapshot(engine) == before);
            return;
        }
        throw std::runtime_error("invalid patch accepted");
    };
    const cpu::Registers args{.rdi = packet, .rsi = label};
    Words dma{0xc0055000, 1, 2, 3, 4, 5, 6};
    put(dma);
    reject(scoped_patch_dma_dst, args); // CPU-only packet
    engine.protect_data(packet, page, 6);
    check(!scoped_patch_dma_dst(engine, args));
    dma[4] = 0x56789ab8;
    dma[5] = 0x1234;
    check(snapshot(engine) == dma);
    check(!scoped_patch_dma_src(engine, {.rdi = packet, .rsi = 0xfedcba9876543211ull}));
    dma[2] = 0x76543211;
    dma[3] = 0xfedcba98;
    check(snapshot(engine) == dma);
    reject(scoped_patch_dma_dst, {.rdi = packet + 1});
    reject(scoped_patch_dma_dst, {.rdi = UINT64_MAX - 3});
    reject(scoped_patch_release, args);
    engine.protect_data(packet, page, 4);
    reject(scoped_patch_dma_src, args);
    engine.protect_data(packet, page, 6);

    auto payload = [&](uint32_t header, uint64_t expected) {
        put({header});
        check(!scoped_payload(engine, {.rdi = out, .rsi = packet, .rdx = 1ull << 32}));
        std::array<uint8_t, 8> bytes{};
        check(engine.memory().read(out, bytes) == cpu::CopyResult::ok);
        check(std::bit_cast<uint64_t>(bytes) == expected);
    };
    payload(0xc0081000, packet + 4);
    reject(scoped_payload, {.rdi = packet + 8, .rsi = packet});
    reject(scoped_payload, {.rdi = out, .rsi = packet, .rdx = 1});
    payload(0xffff1000, 0);
    put({0xfffe1000});
    reject(scoped_payload, {.rdi = out, .rsi = packet});

    // Direct register data follows the offset. AnyPS5 Cb/src/Registers.cpp
    // emits the offset alone for an empty SH or UC range.
    constexpr uint64_t type = 0xabcdef0100000007ull;
    for (auto header : {0xc0016900u, 0xc0027600u, 0xc0027900u, 0xc0007600u, 0xc0007900u}) {
        const Words direct{header, 0x8c, 0x12345678, 0x87654321};
        put(direct);
        engine.write(out, std::array<uint8_t, 8>{});
        check(!scoped_payload(engine, {.rdi = out, .rsi = packet, .rdx = type}));
        std::array<uint8_t, 8> bytes{};
        check(engine.memory().read(out, bytes) == cpu::CopyResult::ok);
        check(std::bit_cast<uint64_t>(bytes) == packet + 8 && snapshot(engine) == direct);
    }
    auto reject_payload = [&](Words words, uint64_t output, std::string_view reason) {
        put(words);
        constexpr std::array<uint8_t, 8> sentinel{1, 2, 3, 4, 5, 6, 7, 8};
        engine.write(out, sentinel);
        try {
            scoped_payload(engine, {.rdi = output, .rsi = packet, .rdx = type});
        } catch (const std::runtime_error& e) {
            std::array<uint8_t, 8> bytes{};
            check(e.what() == reason && snapshot(engine) == words);
            check(engine.memory().read(out, bytes) == cpu::CopyResult::ok && bytes == sentinel);
            return;
        }
        throw std::runtime_error("invalid payload accepted");
    };
    reject_payload({0xc0081000}, out, "unsupported_agc_payload_type");
    reject_payload({0xc0017602, 0x8c, 42}, out, "unsupported_agc_payload_type");
    reject_payload({0xc0006900, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0026900, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0017600, 0x10000, 42}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0027900, 0xffff}, out, "invalid_agc_payload_packet");
    reject_payload({0xcfff7600, 0x8c}, out, "invalid_agc_payload_packet");
    reject_payload({0xc0017600, 0x8c, 42}, packet + 8, "invalid_agc_payload_output");

    Words wait{0xc0027904, 0x342, 0xc801ffff, 0, 0xc0053c00, 0x13, 3, 0xabcfffff,
               1, UINT32_MAX, 0x19, 0xc0017904, 0x342, 0xc8000000};
    put(wait);
    check(!scoped_patch_wait(engine, {.rdi = packet, .rsi = label + 4}));
    wait[2] = 0xc8011234;
    wait[3] = 0x56789abc;
    wait[6] = 0x56789abf;
    wait[7] = 0xabcc1234;
    check(snapshot(engine) == wait);
    reject(scoped_patch_wait, {.rdi = packet, .rsi = 1ull << 48});
    wait = {0xc0027900, 0x342, 0xc8020000, 0, 0xc0079300, 0, 5, 0,
            0, 0, 0, 0, 0, 0xc0017900, 0x342, 0xc8000000};
    put(wait);
    reject(scoped_patch_wait, {.rdi = packet, .rsi = label + 4});
    check(!scoped_patch_wait(engine, args));
    wait[2] = 0xc8021234;
    wait[3] = 0x56789ab8;
    wait[6] = 0x56789abd;
    wait[7] = 0x1234;
    check(snapshot(engine) == wait);
    wait[13] |= 4;
    put(wait);
    reject(scoped_patch_wait, args);

    Words release{0xc0064900, 0x514, 0x40010000, 0, 0, 1};
    put(release);
    reject(scoped_patch_release, {.rdi = packet, .rsi = label + 4});
    reject(scoped_patch_release, {.rdi = packet});
    check(!scoped_patch_release(engine, args));
    release[3] = 0x56789ab8;
    release[4] = 0x1234;
    check(snapshot(engine) == release);
    put({0xc0044700, 0, 0, 0x20abffff});
    reject(scoped_patch_release, {.rdi = packet, .rsi = 1ull << 48});
    check(!scoped_patch_release(engine, args));
    check(snapshot(engine) == Words{0xc0044700, 0, 0x56789ab8, 0x20ab1234});
}
}

int main() try {
    auto engine = cpu::unicorn();
    exercise(*engine);
    scratch_copy(*engine);
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
