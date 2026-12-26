// CPU-side witness only. No continuation is executed by the observation API.
#include "cpu/native_service_text.hpp"
#include <bit>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace ps5::cpu;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

enum class Case { single, pending, fenced, bare, refused, stale, permissions, mapping, unmapping, result };

void trial(Case kind) {
    using enum Case;
    constexpr uint64_t code = 0x1700000, stub = code+128, ret = code+256;
    constexpr uint64_t data = code+16384, rsp = data+264, slot = data+4096;
    // tests/cpu/fex_regions_aot.py IMAGE. Enter the generated ADD/RET at
    // offset 36 with the trap stub and its continuation on the guest stack.
    constexpr uint8_t image[]{
        0xe8,16,0,0,0, 0x48,0x83,0xc6,4, 0x48,0x83,0xc7,4, 0x83,0xe9,1, 0x75,0xee,
        0xcc,0xcc,0xcc, 0x8b,0x16, 0xe8,3,0,0,0, 0x89,7,0xc3,
        0x83,0xfa,0,0x74,3, 1,0xd0,0xc3, 0x83,0xf0,0x55,0xc3};
    bool joined = false;
    auto engine = fexcore();
    enable_native_instruction_guard(*engine);
    auto* source = native_service_text(*engine);
    check(source != nullptr, "native service fixture disabled");
    engine->map(code,8192,5);
    engine->map(data,16384,6);
    if (kind == unmapping) engine->map(data+32768,4096,6);
    engine->protect_data(data,16384,6);
    engine->write(code, image);
    engine->write(stub, std::array<uint8_t,2>{0xcc,0xc3});
    const auto put = [&](uint64_t at, uint64_t word) {
        engine->write(at, std::bit_cast<std::array<uint8_t,8>>(word));
    };
    put(rsp-8,stub);
    put(rsp,ret);
    put(slot,stub);
    const auto id = engine->create({.rip=kind == bare ? stub : code+36,
                                    .rsp=kind == bare ? rsp : rsp-8, .rax=5, .rdx=3});
    constexpr double initial = 1.25;
    engine->set_double_result(id,initial);
    if (kind == pending || kind == fenced) {
        const GpuWriteRange range{kind == fenced ? slot : data+8192,8};
        check(engine->defer_gpu_writes({&range,1},[&] { joined = true; }), "defer failed");
    }
    constexpr auto deadline = std::chrono::steady_clock::time_point::max();
    const auto trap = engine->run(id,64,deadline);
    check(trap.reason == Reason::service && trap.trap_pc == stub && trap.state.rsp == rsp,
          "missing service exit");
    source->begin_observation(id+1,trap);
    check(!source->observe_service(id+1,trap,slot,ret).eligible,"wrong owner");
    auto fake = trap;
    ++fake.state.rax;
    source->begin_observation(id,fake);
    check(!source->observe_service(id,fake,slot,ret).resident,"forged export");

    auto observe = [&](uint64_t target) {
        source->begin_observation(id,trap);
        std::array<uint8_t,8> word{};
        std::array<uint8_t,2> op{};
        check(source->read_service_operand(rsp,word),"stack read");
        check(source->read_service_operand(slot,word) == (kind != fenced),"slot read");
        if (kind != fenced) check(source->read_service_operand(stub,op),"stub read");
        if (kind == unmapping && target == ret) engine->unmap_data(data+32768,4096);
        return source->observe_service(id,trap,slot,target);
    };
    check(!observe(ret+1).eligible,"wrong stack target");
    if (kind == single) {
        // Keep the authentic exit and all three operands. Change only a live
        // pending GPR after export, as a stale integer argument would differ.
        engine->set_r11(id,trap.state.r11 ^ 1);
        const auto stale_gpr = observe(ret);
        check(stale_gpr.charged && stale_gpr.operands && !stale_gpr.eligible,"stale live GPR");
        engine->set_r11(id,trap.state.r11);
    }
    const auto pre = observe(ret);
    check(!joined && pre.resident && pre.charged == (kind != bare),"incorrect predecessor");
    if (kind == bare || kind == fenced || kind == unmapping) {
        check(!pre.eligible && !pre.operands,"unsafe witness");
        engine->finish_gpu_writes();
        check(joined == (kind == fenced),"unexpected publication");
        return;
    }
    check(pre.eligible && pre.token && pre.gpu_pending == (kind == pending) &&
          pre.xmm0 == std::bit_cast<uint64_t>(initial), "missing operand or bank proof");
    const uint64_t bits = kind == pending ? std::bit_cast<uint64_t>(3.25) : std::bit_cast<uint32_t>(-0.0f);
    const unsigned bytes = kind == pending ? 8 : 4;
    if (bytes == 8) engine->set_double_result(id,3.25);
    else engine->set_scalar_result(id,-0.0f);
    engine->set_rax(id,trap.state.rax);
    if (kind == stale) put(slot,stub+1);
    if (kind == permissions) engine->protect_data(data,16384,4);
    if (kind == mapping) engine->map(data+32768,4096,6);
    if (kind == refused)
        check(!engine->try_checked_service_ret(id,64,deadline,ret+1,trap),"wrong checked target");
    const auto exit = engine->try_checked_service_ret(id,64,deadline,ret,trap);
    check(exit && exit->state.rip == ret && exit->state.rsp == rsp+8 && !joined,"original RET changed");
    const bool matched = source->verify_service(id,pre,*exit,bits ^ (kind == result),bytes);
    check(matched == (kind == single || kind == pending),"incorrect continuation match");
    check(!source->verify_service(id,pre,*exit,bits,bytes) && !joined,"replayed or publishing witness");
    engine->finish_gpu_writes();
    check(joined == (kind == pending),"lost publication");
}
}

int main() try {
    for (auto c : {Case::single, Case::pending, Case::fenced, Case::bare, Case::refused,
                   Case::stale, Case::permissions, Case::mapping, Case::unmapping, Case::result}) trial(c);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
