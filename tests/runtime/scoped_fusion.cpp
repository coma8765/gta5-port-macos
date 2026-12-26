#include "scoped_fusion.hpp"
#include "scoped_resources.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped fusion assertion at " + std::to_string(line));
}
constexpr uint64_t page = 16384, data = 0x100000, code = 0x200000;
constexpr auto front = data + 256, back = data + 512, result = data + 1024, scratch = result + 96;
constexpr uint32_t flags = 0x21000000;
}

int main() try {
    auto engine = cpu::unicorn();
    services::ScopedShader registry;
    for (auto base : {data,code}) {
        engine->map(base,page,6);
        engine->protect_data(base,page,6);
    }
    auto owned = [&](uint64_t addr, size_t size, bool program) {
        const auto base = program ? code : data;
        return (addr >= base && addr-base < page && size <= page-(addr-base)) ||
               registry.owns_fused(addr,size,program);
    };
    auto read = [&]<size_t N>(uint64_t address, std::array<uint32_t,N>& words) {
        std::array<uint8_t,4*N> bytes{};
        check(engine->memory().read(address,bytes) == cpu::CopyResult::ok);
        words = std::bit_cast<std::array<uint32_t,N>>(bytes);
    };
    auto create = [&](bool first) {
        const auto header = first ? front : back;
        const auto program = first ? code : code+256;
        std::array<uint32_t,48> image{};
        image[0] = 0x34333231; image[1] = 0x18;
        image[8] = 96-32; image[10] = 144-40; // Relative SH and specials.
        image[16] = sizeof(image); image[17] = first ? 36 : 8;
        image[22] = 48 | ((first ? 4u : 6u) << 16);
        image[23] = first ? 2 : 6;
        image[38] = 0x2d5; image[39] = 1u << 22;
        if (first) {
            image[24] = 0x8a; image[25] = 9;
            image[26] = 0x8b; image[27] = 6;
            std::array<uint32_t,9> prefix{0x7e000280,0xbe802006,0xbf9f0000};
            std::memcpy(prefix.data()+3,"barefoot",8);
            prefix[8] = 12;
            engine->write(program,std::bit_cast<std::array<uint8_t,36>>(prefix));
        } else {
            image[24] = 0xc8; image[26] = 0xc9; image[27] = flags;
            image[28] = 0x88; image[30] = 0x89;
            image[32] = 0x8a; image[33] = 2;
            image[34] = 0x8b; image[35] = 1;
            engine->write(program,std::array<uint8_t,8>{0,0,0x81,0xbf,0,0,0x9f,0xbf});
        }
        engine->write(header,std::bit_cast<std::array<uint8_t,sizeof(image)>>(image));
        check(!registry.create(engine->memory(),data,header,program,owned));
    };
    create(true);
    create(false);
    auto registrations = [&] {
        size_t n = 0;
        registry.for_each_shader([&](auto&&...){ ++n; });
        return n;
    };
    const cpu::Registers args{.rdi=result,.rsi=front,.rdx=back,.rcx=scratch};
    auto fuse = [&](const auto& r) { return fuse_scoped_shader(*engine,registry,r,owned); };
    // A rejected public header must roll back scratch, registry and pages.
    auto blocked = args;
    blocked.rdi = data+page;
    try { (void)fuse(blocked); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "fusion_result_unwritable"); }
    std::array<uint32_t,12> prior{};
    read(scratch,prior);
    check(prior == std::array<uint32_t,12>{} && registrations() == 2 &&
          !engine->gpu_readable(services::ScopedShader::fusion_base,4));
    check(!fuse(args) && registrations() == 3);
    std::array<uint32_t,36> output{};
    read(result,output);
    const auto base = output[4] | (uint64_t(output[5])<<32);
    check(registry.owns_fused(base,264,true) && output[17] == 264 &&
          output[8] == scratch && !output[9] && output[22] == (2u<<16 | 48) && output[23] == 6);
    const services::Shader::ProgramPair pair{0xc8,uint32_t(base>>8),0xc9,flags};
    check(std::ranges::equal(pair,std::span(output).subspan(24,4)) &&
          output[28] == 0x88 && output[29] == (base+256)>>8 &&
          output[30] == 0x89 && output[31] == 0 && output[33] == 9 && output[35] == 7);
    const auto verified = registry.verified_program(engine->memory(),pair,owned);
    check(verified && verified->record.code == base && verified->record.type == 2 &&
          registry.owns_fused(verified->record.header,verified->sizes.header,false));
    check(engine->gpu_readable(base,264) && !engine->gpu_writable(base,264));
    auto dual_capture = [&](uint32_t gs, uint32_t hi) {
        const services::Shader::ProgramPair secondary{0x88,gs,0x89,hi};
        check(bool(registry.verified_program(engine->memory(),secondary,owned)) == (hi == 0));
        gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x7000,
            {data+2048,{0xc0027600,0xc8,output[25],flags,0xc0027600,0x88,gs,hi,
                        0xc0012d00,3,2}}};
        services::ScopedMap mappings;
        try {
            const auto result = capture_resources(*engine,mappings,capture,registry);
            check(!hi && gs == output[29] && result.overflow.empty() && result.missing.empty() &&
                  capture.resources.size() == 2);
        } catch (const gpu::Error& error) {
            check((hi || gs != output[29]) && error.reason == "invalid_fused_program_pair" &&
                  capture.resources.empty());
        }
    };
    dual_capture(output[29],0);
    dual_capture(output[29],1u<<24);
    std::array<uint32_t,66> fused{};
    read(base,fused);
    check(fused[0] == 0x7e000280 && fused[63] == 0xbf800000 && fused[64] == 0xbf810000);

    std::array<uint32_t,36> after{};
    engine->write(result,std::array<uint8_t,144>{});
    check(!fuse(args));
    read(result,after);
    check(after == output && registrations() == 3);

    // Sentinels make accidental republication observable even on a cache hit.
    engine->write(result,std::array<uint8_t,144>{});
    auto unchanged = [&] {
        read(result,after);
        check(after == std::array<uint32_t,36>{} && registrations() == 3);
    };
    auto invalid = args;
    invalid.rsi = back;
    check(fuse(invalid) == 0x8a6c0008u);
    unchanged();
    auto reject = [&](auto r, std::string_view reason) {
        try { (void)fuse(r); }
        catch (const std::runtime_error& e) { check(reason == e.what()); unchanged(); return; }
        throw std::runtime_error("accepted invalid fusion input");
    };
    invalid = args;
    invalid.rcx = result+8;
    reject(invalid,"fusion_output_alias");
    invalid.rcx = front + 96;
    reject(invalid,"fusion_output_alias");
    engine->write(front+76,std::array<uint8_t,1>{1});
    reject(args,"stale_shader_half");
    engine->write(front+76,std::array<uint8_t,1>{0});
    // Same header layout, different front instructions. Each pair is
    // individually registered, but they belong to distinct allocations.
    engine->write(code,std::array<uint8_t,1>{0x81});
    check(!fuse(args) && registrations() == 4);
    read(result,after);
    check(after[29] != output[29]);
    dual_capture(after[29],0);
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
