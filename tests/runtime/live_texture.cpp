#include "records.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t frame = 0x100000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void layout() {
    Result result;
    result.allocation = pixel_address;
    auto& r = result.exit.state;
    r = {.rdi = 1835008, .rsi = 65536, .rdx = 12, .rcx = frame - 280};
    check(verify_texture_layout(result, frame), "valid layout");
    for (auto* field : {&r.rdi, &r.rsi, &r.rdx, &r.rcx}) {
        *field ^= 1;
        check(!verify_texture_layout(result, frame), "invalid layout argument");
        *field ^= 1;
    }
    result.allocation.reset();
    check(!verify_texture_layout(result, frame), "missing pixel allocation");
}

void mapping() {
    auto engine = cpu::unicorn();
    engine->map(frame - 16384, 16384, 6);
    engine->map(texture_address, texture_size, 6);
    auto locals = [&](uint32_t row, uint32_t pitch) {
        engine->write(frame - 192, std::bit_cast<std::array<uint8_t, 8>>(std::array{row, pitch}));
    };
    cpu::Registers r{.rdi = texture_address, .rsi = pixel_address, .rdx = 3200};
    auto valid = [&] { return verify_texture_map(*engine, r, frame); };
    locals(0, 832);
    check(!valid(), "CPU-only texture");
    engine->protect_data(texture_address, texture_size - 16384, 6);
    check(!valid(), "last page lacks GPU visibility");
    engine->protect_data(texture_address + texture_size - 16384, 16384, 6);
    check(valid(), "valid mapping");
    locals(0, 800);
    check(!valid(), "unpadded pitch");
    locals(1, 832);
    check(!valid(), "wrong first row");
    locals(0, 832);
    for (auto* field : {&r.rdi, &r.rsi, &r.rdx}) {
        *field ^= 1;
        check(!valid(), "invalid first-row copy argument");
        *field ^= 1;
    }
    check(!verify_texture_map(*engine, r, frame + 16384), "unreadable locals");
}
}

int main() try {
    layout();
    mapping();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
