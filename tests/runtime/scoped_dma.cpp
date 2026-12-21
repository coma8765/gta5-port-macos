#include "scoped_dma.hpp"
#include "scoped_packets.hpp"

#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x100000, page = 0x4000, dcb = base + 456, rsp = base + 256;
constexpr uint64_t start = base + 512;
using Page = std::array<uint8_t, page>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_dma_test_failed");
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
    store(dcb, std::array<uint64_t, 7>{start, top, start, top, stack.top ? base : 0});
    auto expect = [&](uint64_t old, auto words) {
        check(old == cursor && read_at<decltype(words)>(engine, cursor) == words);
        cursor += sizeof(words);
        check(read_at<uint64_t>(engine, dcb + 16) == cursor);
    };
    auto rejects = [&](auto call, cpu::Registers args, std::string_view reason) {
        const auto before = read_at<Page>(engine, base);
        try { call(engine, args, stack); }
        catch (const std::runtime_error& error) {
            check(error.what() == reason && read_at<Page>(engine, base) == before);
            return;
        }
        throw std::runtime_error("malformed scoped packet accepted");
    };

    cpu::Registers dma{.rsp=rsp, .rdi=dcb, .rsi=3, .rdx=0x1d, .rcx=6,
                       .r8=0x1111222233334444, .r9=0x10a};
    store(rsp + 8, std::array<uint64_t, 6>{5, 0x5555666677778888, 0xfc001234, 3, 3, 3});
    expect(scoped_dma_data(engine, dma, stack), std::array<uint32_t, 7>{
        0xc0055000, 0xc4102001, 0x77778888, 0x55556666, 0x33334444, 0x11112222, 0xf8001234});
    dma.r9 = 0x164;
    dma.r8 = 0;
    expect(scoped_dma_data(engine, dma, stack), std::array<uint32_t, 7>{
        0xc0055000, 0x84102001, 0x30158, 0, 0, 0, 0xec001234});
    dma.rsp = UINT64_MAX - 32;
    rejects(scoped_dma_data, dma, "invalid_scoped_dcb_stack");
    dma.rsp = base + page - 48;
    rejects(scoped_dma_data, dma, "invalid_scoped_dcb_stack");

    cpu::Registers wait{.rsp=rsp, .rdi=dcb, .rsi=0x100, .rdx=0x106, .rcx=15,
                        .r8=7, .r9=0x1234abcd0004};
    store(rsp + 8, std::array<uint64_t, 3>{0x1111222233334444, 0x5555666677778888, 0x1000fffff});
    expect(scoped_wait_reg_mem(engine, wait, stack), std::array<uint32_t, 14>{
        0xc0027904, 0x342, 0xc8011234, 0xabcd0004, 0xc0053c00, 0x060003d6, 0xabcd0004,
        0x1234, 0x33334444, 0x77778888, 0xffff, 0xc0017904, 0x342, 0xc8000000});
    wait.r9 += 3;
    rejects(scoped_wait_reg_mem, wait, "invalid_scoped_wait_reg_mem");
    wait.rsi = 1;
    rejects(scoped_wait_reg_mem, wait, "invalid_scoped_wait_reg_mem");
    wait.rcx = 7;
    expect(scoped_wait_reg_mem(engine, wait, stack), std::array<uint32_t, 16>{
        0xc0027904, 0x342, 0xc8021234, 0xabcd0007, 0xc0079300, 0x060001d6, 0xabcd0000,
        0x1234, 0x33334444, 0x11112222, 0x77778888, 0x55556666, 0xffff, 0xc0017904, 0x342, 0xc8000000});
    wait.r9 = 1ull << 48;
    rejects(scoped_wait_reg_mem, wait, "invalid_scoped_wait_reg_mem");
    wait.r9 = 0;
    wait.rsi = 0;
    expect(scoped_wait_reg_mem(engine, wait, stack), std::array<uint32_t, 14>{
        0xc0027904, 0x342, 0xc8010000, 0, 0xc0053c00, 0x06000356, 0,
        0, 0x33334444, 0x77778888, 0xffff, 0xc0017904, 0x342, 0xc8000000});
    store(rsp + 24, 0x100000u);
    rejects(scoped_wait_reg_mem, wait, "invalid_scoped_wait_reg_mem");
    wait.rsi = 2;
    const auto before = read_at<Page>(engine, base);
    check(!scoped_wait_reg_mem(engine, wait, stack) && before == read_at<Page>(engine, base));

    cpu::Registers write{.rsp=rsp, .rdi=dcb, .rsi=0x11f, .rdx=0x103, .rcx=0x123400000004,
                         .r8=cursor, .r9=0x100000002};
    store(rsp + 8, std::array<uint64_t, 2>{0x101, 0x101});
    store(cursor, std::array<uint32_t, 2>{0xaaaaaaaa, 0x55555555});
    expect(scoped_write_data(engine, write, stack), std::array<uint32_t, 6>{
        0xc0043700, 0x46110f00, 4, 0x1234, 0xaaaaaaaa, 0x55555555});
    write.r8 = base + page - 4;
    rejects(scoped_write_data, write, "invalid_scoped_write_payload");
    write.r8 = start;
    for (auto count : {0, 0x3ffe}) {
        write.r9 = count;
        rejects(scoped_write_data, write, "invalid_scoped_write_data");
    }
    write.r9 = 2;
    write.rcx++;
    rejects(scoped_write_data, write, "invalid_scoped_write_data");
    write.rcx--;
    write.rsi = 0;
    rejects(scoped_write_data, write, "invalid_scoped_write_data");
}

void adjacent_stack(cpu::Engine& engine) {
    constexpr uint64_t bottom = base + page, top = bottom + page;
    engine.map(bottom, page, 6);
    engine.map(top, page, 6);
    engine.write(top - 64, std::array<uint8_t, 128>{});
    auto boundary = [&](auto call, uint64_t offset, uint64_t width, uint64_t r9 = 0) {
        // The last parameter starts on the next mapped page. All arguments
        // are otherwise valid, and the output is an ordinary GPU DCB.
        cpu::Registers args{.rsp=top - offset, .rdi=dcb, .r8=start, .r9=r9};
        const auto before = read_at<Page>(engine, base);
        auto reject = [&](ScopedStackBounds stack) {
            try { call(engine, args, stack); }
            catch (const std::runtime_error& error) {
                check(std::string_view(error.what()) == "invalid_scoped_dcb_stack");
                check(read_at<Page>(engine, base) == before);
                return;
            }
            throw std::runtime_error("out-of-stack argument accepted");
        };
        reject({bottom, top});
        if (width > 1) reject({bottom, top + width - 1});
        reject({args.rsp + 8, top + width});
        const auto old = read_at<uint64_t>(engine, dcb + 16);
        check(call(engine, args, {bottom, top + width}) == old);
    };
    boundary(scoped_dma_data, 48, 1);
    boundary(scoped_wait_reg_mem, 24, 4);
    boundary(scoped_write_data, 16, 1, 1);
    boundary(scoped_release_mem, 48, 4);
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, page, 6);
    packets(*engine, {base, base + page});
    engine->protect_data(base, page, 6);
    packets(*engine, {});
    adjacent_stack(*engine);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
