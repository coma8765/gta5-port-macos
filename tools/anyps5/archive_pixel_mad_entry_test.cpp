#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pixel MAD entry mismatch at line " + std::to_string(at.line()));
}

static PixelRequest layout(unsigned address, unsigned enabled) {
    PixelRequest request;
    request.linked = true;
    request.formats = 9;
    request.input_address = address;
    request.input_enable = enabled;
    return request;
}

static auto lower(const Code& code, const PixelRequest& request) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, const PixelRequest& request, const std::string& reason) {
    try {
        lower(code,request);
    } catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (message == reason || message.starts_with(reason + " (")) return;
        throw;
    }
    throw std::runtime_error("expected " + reason);
}

int main() {
    // Center occupies v0:v1. Disabled X and Y still reserve v2:v3.
    const auto z = layout(0x702,0x402);
    constexpr unsigned v4 = 256 + 4;
    constexpr unsigned operands[][3] = {{v4,43,47}, {43,v4,47}, {43,47,v4}};
    for (unsigned slot = 0; slot < 3; ++slot) {
        const auto& [x,y,add] = operands[slot];
        const Code code{
            0xf4300800,0xfa000000, // s[32:47] from the descriptor at s0
            0xbf8cc07f,            // lgkmcnt(0)
            0xd5410006,x | (y << 9) | (add << 18),
            0xf800180f,0x06060606,0xbf810000};

        reject(code,{},"pixel input layout unavailable for undefined v4 at byte 12");
        reject(code,layout(0,0),"undefined v4 at byte 12");
        reject(code,layout(0x702,2),"undefined v4 at byte 12");
        reject(code,layout(0x602,0x402),"undefined v4 at byte 12"); // Z moved to v3
        auto pending = code;
        pending[2] |= 0x100; // lgkmcnt(1) leaves the load unproven
        reject(pending,z,"unsupported pixel scalar dataflow at byte 12");

        auto expression = [slot](std::string vector) {
            const std::string a = "as_type<float>(b0[11])";
            const std::string b = "as_type<float>(b0[15])";
            const auto v = "as_type<float>(" + vector + ")";
            if (slot == 0) return v + " * " + a + " + " + b;
            if (slot == 1) return a + " * " + v + " + " + b;
            return a + " * " + b + " + " + v;
        };
        const auto stage = lower(code,z);
        check(stage.reads.size() == 1 && stage.reads[0].sgpr == 0 &&
              stage.reads[0].offset == 0 && stage.reads[0].bytes == 64);
        check(stage.source.contains(expression("as_type<uint>(position.z)")));

        auto local = code;
        local.insert(local.begin(),0x7e080281); // v4 = 1
        for (const auto& request : {PixelRequest{},z}) {
            const auto written = lower(local,request);
            check(!written.position && written.source.contains("uint r0 = 1u;") &&
                  written.source.contains(expression("r0")));
        }
    }
}
