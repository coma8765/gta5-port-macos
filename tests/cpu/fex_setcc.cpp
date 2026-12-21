#include "ps5/cpu.hpp"

#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, extent = 16384, stack = code + extent;
constexpr unsigned forms = 20, stride = 32;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void emit(std::vector<uint8_t>& bytes, unsigned cc, unsigned form) {
    // Legacy AL..BL and AH..BH, bare REX SPL..DIL, then R8B..R15B.
    const unsigned reg = form < 8 ? form % 4 : form - 4;
    const uint8_t rm = reg & 7;
    const uint8_t ext = reg >> 3;
    bytes.insert(bytes.end(), {
        0x4d, 0x39, 0xc8,                                      // cmp r8,r9
        uint8_t(0x4c | ext), 0x89, uint8_t(0xd8 | rm),          // mov dst,r11
    });
    if (form >= 8) bytes.push_back(form < 12 ? 0x40 : (form < 16 ? 0x41 : 0x4f));
    // Vary the ignored ModRM.reg field as well as REX.R/X/W.
    const uint8_t modrm = 0xc0 | ((cc & 7) << 3) | (form < 8 ? form : rm);
    constexpr uint32_t top = stack + 4096;
    bytes.insert(bytes.end(), {
        0x0f, uint8_t(0x90 + cc), modrm,
        uint8_t(0x48 | (ext << 2)), 0x89, uint8_t(0xc0 | (rm << 3)), // mov rax,dst
        0xbc, uint8_t(top), uint8_t(top >> 8), uint8_t(top >> 16), uint8_t(top >> 24), // mov esp,top
        0xcc,                                                 // end native sample
        0x9c, 0x5a, 0xcc,                                     // pushfq; pop rdx; int3
    });
}
}

int main() try {
    auto reference = unicorn(), candidate = fexcore();
    std::vector<uint8_t> bytes;
    for (unsigned cc = 0; cc < 16; ++cc) {
        for (unsigned form = 0; form < forms; ++form) {
            emit(bytes, cc, form);
            bytes.resize(((cc * forms + form) + 1) * stride, 0xcc);
        }
    }
    for (auto* cpu : {reference.get(), candidate.get()}) {
        cpu->map(code, extent, 5);
        cpu->map(stack, 4096, 6);
        cpu->write(code, bytes);
    }

    auto compare = [&](unsigned a, unsigned b, unsigned index, const char* phase) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto x = reference->run(a, 128, deadline);
        auto y = candidate->run(b, 128, deadline);
        if (x.reason != Reason::service || state(x) != state(y))
            throw std::runtime_error(std::string(phase) + " mismatch, cc=" + std::to_string(index / forms) +
                                     " form=" + std::to_string(index % forms));
    };
    struct Sample { unsigned a, b, index; };
    std::vector<Sample> samples;
    candidate->profile_frame(0);
    for (unsigned cc = 0; cc < 16; ++cc) {
        // Equal, borrow, positive odd parity and signed overflow.
        for (uint64_t lhs : {1ULL, 0ULL, 2ULL, 1ULL << 63}) {
            for (unsigned form = 0; form < forms; ++form) {
                const unsigned index = cc * forms + form;
                Registers input{.rip = code + index * stride, .r11 = 0xabcdef123456789a,
                                .r8 = lhs, .r9 = 1};
                const unsigned a = reference->create(input), b = candidate->create(input);
                compare(a, b, index, "destination");
                samples.push_back({a, b, index});
            }
        }
        candidate->profile_frame(cc + 1);
    }
    // Keep the independent full flags observation outside native counts.
    for (auto s : samples) compare(s.a, s.b, s.index, "flags");
} catch (const std::runtime_error& error) {
    if (std::string(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
