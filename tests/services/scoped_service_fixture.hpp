#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <map>

namespace ps5::test {
// Paused service calls use only the declared pages and result registers.
// The generated ARM64 worker exercises the executable guest stubs.
struct ServiceFixture final : cpu::Engine {
    struct Memory final : cpu::GuestMemory {
        std::map<uint64_t, std::array<uint8_t, 4096>> pages;
        uint8_t* locate(uint64_t p, size_t n) {
            auto it = pages.find(p & ~uint64_t{4095});
            const auto offset = p % 4096;
            return it != pages.end() && n <= 4096 - offset ? it->second.data() + offset : nullptr;
        }
        cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
            if (out.empty()) return cpu::CopyResult::ok;
            auto src = locate(p, out.size());
            if (!src) return cpu::CopyResult::unmapped;
            std::copy_n(src, out.size(), out.begin());
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
            if (in.empty()) return cpu::CopyResult::ok;
            auto dst = locate(p, in.size());
            if (!dst) return cpu::CopyResult::unmapped;
            std::ranges::copy(in, dst);
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult fill(uint64_t p, uint8_t value, size_t n) override {
            if (!n) return cpu::CopyResult::ok;
            auto dst = locate(p, n);
            if (!dst) return cpu::CopyResult::unmapped;
            std::fill_n(dst, n, value);
            return cpu::CopyResult::ok;
        }
    } ram;
    std::array<uint64_t, 2> rax{};
    uint64_t r11{};
    std::array<float, 2> floats{};
    std::array<double, 2> doubles{};
    cpu::GuestMemory& memory() override { return ram; }
    void set_rax(unsigned id, uint64_t x) override { rax.at(id) = x; }
    void set_r11(unsigned, uint64_t x) override { r11 = x; }
    std::array<float, 2> scalar_args(unsigned) override { return floats; }
    void set_scalar_result(unsigned, float x) override { floats[0] = x; }
    double double_arg(unsigned, unsigned i = 0) override { return doubles.at(i); }
    void set_double_result(unsigned, double x) override { doubles[0] = x; }
    void map(uint64_t p, uint64_t n, unsigned flags) override {
        if (n != 4096 || p % 4096 || flags != 6 || !ram.pages.try_emplace(p).second)
            throw std::logic_error("unexpected service mapping");
    }
    void write(uint64_t p, std::span<const uint8_t> in) override {
        if (ram.write(p, in) != cpu::CopyResult::ok) throw std::logic_error("invalid fixture write");
    }
    void read(uint64_t p, std::span<uint8_t> out) override {
        if (ram.read(p, out) != cpu::CopyResult::ok) throw std::logic_error("invalid fixture read");
    }
    unsigned create(cpu::Registers) override { throw std::logic_error("unexpected create"); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override {
        throw std::logic_error("unexpected execution");
    }
    bool began_execution() const override { return false; }
    void cancel() override { throw std::logic_error("unexpected cancellation"); }
};
}
