#include "services/scoped_math.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped math check at " + std::to_string(line));
}
}

int main() try {
    using services::scoped_powf;
    check(scoped_powf(0, 0) == 1 && scoped_powf(0, 0.5f) == 0);
    check(std::bit_cast<uint32_t>(scoped_powf(-0.f, 3)) == 0x80000000u);
    check(std::bit_cast<uint32_t>(scoped_powf(-0.f, 2)) == 0);
    check(scoped_powf(-2, -3) == -0.125f && scoped_powf(-2, 4) == 16);
    auto reject_power = [](float x, float y, std::string_view reason) {
        try { scoped_powf(x, y); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        check(false);
    };
    reject_power(0, -1, "unsupported_powf_arguments");
    reject_power(-2, 0.5f, "unsupported_powf_arguments");
    reject_power(INFINITY, 2, "unsupported_powf_arguments");
    reject_power(2, NAN, "unsupported_powf_arguments");
    reject_power(2, 256, "unsupported_powf_result");
    using services::scoped_nearbyintf;
    constexpr uint32_t down = 1u << 13, up = 2u << 13, truncate = 3u << 13;
    check(scoped_nearbyintf(1.5f, 0) == 2 && scoped_nearbyintf(2.5f, 0) == 2);
    check(scoped_nearbyintf(-1.25f, down) == -2 && scoped_nearbyintf(1.25f, up) == 2);
    check(scoped_nearbyintf(-1.75f, truncate) == -1);
    check(scoped_nearbyintf(0x1p-149f, up) == 1);
    check(std::bit_cast<uint32_t>(scoped_nearbyintf(-0x1p-149f, down | 0x40)) == 0x80000000u);
    check(scoped_nearbyintf(-INFINITY, up) == -INFINITY);
    constexpr uint32_t payload = 0xffc00042u;
    check(std::bit_cast<uint32_t>(scoped_nearbyintf(std::bit_cast<float>(payload), down)) == payload);

    auto engine = cpu::unicorn();
    engine->map(0x100000, 4096, 5);
    const auto thread = engine->create({.rip = 0x100000});
    constexpr uint64_t sentinel = 0xdeadbeef01234567ull;
    auto call = [&](std::string_view nid) {
        return services::scoped_math(nid, *engine, thread, {.rax = sentinel});
    };
    auto unary = [&](std::string_view nid, double x, double expected) {
        engine->set_double_result(thread, x);
        check(call(nid) == sentinel);
        check(std::bit_cast<uint64_t>(engine->double_arg(thread)) == std::bit_cast<uint64_t>(expected));
    };
    unary("7Ly52zaL44Q", -0., -0.);
    unary("JBcgYuW8lPU", 1., 0.);
    unary("OXmauLdQ8kY", 1., std::atan(1.));
    unary("T7uyNqP7vQA", 0.25, std::tan(0.25));
    unary("WuMbPBKN1TU", 10., 1.);
    unary("dnaeGXbjP6E", -35., 0x1p-35);

    auto rejects = [&](std::string_view nid, double x, std::string_view reason) {
        engine->set_double_result(thread, x);
        try { call(nid); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && engine->double_arg(thread) == x);
            return;
        }
        check(false);
    };
    rejects("7Ly52zaL44Q", 0x1.0000000000001p0, "unsupported_math_argument");
    rejects("JBcgYuW8lPU", -2., "unsupported_math_argument");
    rejects("WuMbPBKN1TU", 0., "unsupported_math_argument");
    rejects("T7uyNqP7vQA", INFINITY, "unsupported_math_argument");
    rejects("dnaeGXbjP6E", 1024., "unsupported_math_result");
    rejects("unknown", 2., "unsupported_scoped_math");

    auto classify64 = [&](uint64_t bits, bool nan, bool finite, uint64_t sign) {
        engine->set_double_result(thread, std::bit_cast<double>(bits));
        check(call("GfxAp9Xyiqs") == nan && call("dhK16CKwhQg") == finite && call("Rw4J-22tu1U") == sign);
        check(std::bit_cast<uint64_t>(engine->double_arg(thread)) == bits);
    };
    classify64(1, false, true, 0);
    classify64(0x8000000000000000ull, false, true, 0x8000);
    classify64(0xfff0000000000000ull, false, false, 0x8000);
    classify64(0x7ff0000000000001ull, true, false, 0);
    classify64(0xfff8000000000010ull, true, false, 0x8000);
    auto classify32 = [&](uint32_t bits, bool nan, bool finite, bool inf) {
        engine->set_scalar_result(thread, std::bit_cast<float>(bits));
        check(call("lA94ZgT+vMM") == nan && call("Q8pvJimUWis") == finite && call("rDMyAf1Jhug") == inf);
        check(std::bit_cast<uint32_t>(engine->scalar_args(thread)[0]) == bits);
    };
    classify32(0x80000001u, false, true, false);
    classify32(0x7f800000u, false, false, true);
    classify32(0xff800000u, false, false, true);
    classify32(0xff800001u, true, false, false);
    classify32(0x7fc00000u, true, false, false);
    const auto mxcsr = engine->jump_state(thread).mxcsr;
    engine->set_double_result(thread, std::bit_cast<double>(0x12345678bf000000ull)); // low lane -0.5f
    check(call("c+4r-T-tEIc") == sentinel);
    check(std::bit_cast<uint64_t>(engine->double_arg(thread)) == 0x1234567880000000ull);
    check(engine->jump_state(thread).mxcsr == mxcsr);
    rejects("c+4r-T-tEIc", std::bit_cast<double>(0x123456787f800001ull), "unsupported_math_argument");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
