#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("mixed pack mismatch at line " + std::to_string(at.line()));
}

static PixelRequest draw(unsigned format, unsigned info) {
    const std::map<unsigned,unsigned> regs{
        {0xa1c5,format},{0xa08f,15},{0xa08e,15},{0xa31c,info},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0}};
    return draw_pixel_request([&](unsigned reg) -> std::optional<unsigned> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    },{});
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, const PixelRequest& request, const std::string& reason) {
    try { lower(code,request); }
    catch (const std::runtime_error& e) {
        if (e.what() == reason + " at byte " + std::to_string((code.size()-3)*4)) return;
        throw;
    }
    throw std::runtime_error("accepted mixed export, expected " + reason);
}

int main() {
    const auto half = draw(4,(12 << 2) | (7 << 8));
    const auto norm = draw(5,12 << 2);
    const auto integer = draw(4,(12 << 2) | (4 << 8));
    auto missing = half;
    missing.target_mask.reset();
    auto no_format = half, no_color = half;
    no_format.formats.reset();
    no_color.color_info[0].reset();
    // v2 = 1.0, v3 = 0.0. Both constants below have the same bits as
    // packing (0,1) into v1, but neither instruction proves a packing mode.
    constexpr uint32_t pack1 = 0x5e020503; // pkrtz v1, v3, v2
    for (bool reverse : {false,true}) {
        auto program = [reverse](const Code& definitions) {
            Code code{0x7e0402f2,0x7e060280,0x5e000502}; // pkrtz v0, v2, v2
            code.insert(code.end(),definitions.begin(),definitions.end());
            code.insert(code.end(),{0xf8001c0f,reverse ? 1u : 0x100u,0xbf810000});
            return code;
        };
        for (const Code& constant : {Code{0x7e0202ff,0x3c000000},Code{0x7e0270bc}}) {
            auto defs = constant;
            for (bool overwrite : {false,true}) {
                if (overwrite) defs.insert(defs.begin(),pack1);
                const auto code = program(defs);
                reject(code,{},"missing pixel render state for packed export");
                reject(code,missing,"missing pixel render state");
                reject(code,no_format,"missing pixel render state");
                reject(code,no_color,"missing pixel destination format");
                reject(code,norm,"unsupported pixel packing/format mismatch");
                reject(code,integer,"unsupported pixel destination format or mapping");
                const auto stage = lower(code,half);
                check(stage.source.contains(constant.size() == 1 ? "reverse_bits(60u)" : "1006632960u"));
                const std::string last = overwrite ? "r16" : "r12";
                const auto pair = "as_type<half2>(" + last + ")";
                const auto output = stage.source.substr(stage.source.find("out.color0 ="));
                check(stage.formats == 4 && stage.write_mask == 15 &&
                      output.contains(pair) && output.contains("as_type<half2>(r8)") &&
                      (output.find(pair) < output.find("as_type<half2>(r8)")) == reverse);
            }
            // Replacing the untyped word with an actual pack restores inference.
            defs = constant;
            defs.push_back(pack1);
            const auto typed = program(defs);
            const auto raw = lower(typed);
            check(raw.formats == 4 && raw.write_mask == 15 &&
                  raw.source.contains(constant.size() == 1 ? "as_type<half2>(r16)" :
                                                             "as_type<half2>(r20)"));
            reject(typed,norm,"unsupported pixel packing/format mismatch");
        }
    }
}
