#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <map>
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pixel BFE entry mismatch at line " + std::to_string(at.line()));
}

static void reject(std::string_view expected, auto run) {
    try { run(); }
    catch (const std::runtime_error& e) {
        check(expected == e.what());
        return;
    }
    throw std::runtime_error("accepted invalid pixel entry layout");
}

static Code extract(unsigned dst) {
    // Set M0, extract bits 16..26 of v4, then export the result.
    return {0xbefc0308,0xd5480000u | dst,260u | (144u << 9) | (139u << 18),
            0xf800180f,0x01010101u * dst,0xbf810000};
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),request).source;
}

int main() {
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b6,0}};
    std::array<unsigned,32> exports{};
    auto draw = [&] {
        return draw_pixel_request([&](unsigned reg) -> std::optional<uint32_t> {
            if (regs.contains(reg)) return regs.at(reg);
            return {};
        },exports);
    };
    constexpr unsigned address = 0xa1b4, enable = 0xa1b3;
    auto layout = [&](unsigned slots, unsigned active) {
        regs[address] = slots;
        regs[enable] = active;
        return draw();
    };
    const auto code = extract(4);
    reject("pixel input layout unavailable for undefined v4 at byte 4",[&]{ lower(code); });
    for (unsigned missing : {address,enable,0xa1b6u}) {
        layout(0x702,0x402);
        regs.erase(missing);
        reject("missing or unsupported pixel interpolation state",draw);
        regs[missing] = 0;
    }

    // Each layout reserves four VGPRs before the enabled component.
    // Disabled sample XY takes two, pull-model takes three, and each
    // disabled position component still takes one.
    const auto x = layout(0x103,0x102);
    const auto y = layout(0x308,0x200);
    const auto z = layout(0x702,0x402);
    for (unsigned dst : {0u,4u,5u,10u,18u}) {
        const auto words = extract(dst);
        auto verify = [&](const PixelRequest& request, char component) {
            const auto source = lower(words,request);
            check(source.contains(std::string("uint r4 = (as_type<uint>(position.") + component +
                  ") >> (16u & 31u)) & ((1u << (11u & 31u)) - 1u);"));
            check(source.contains("uint4(r4, r4, r4, r4)"));
        };
        verify(x,'x');
        verify(y,'y');
        verify(z,'z');
    }
    // Remove the X slot, disable Z, or reserve an extra pair before X.
    // A valid component in a neighboring VGPR cannot supply v4.
    for (auto request : {layout(0x602,0x402),layout(0x702,0x302),layout(0x703,0x402)})
        reject("undefined v4 at byte 4",[&]{ lower(code,request); });
    reject("unsupported_pixel_inputs",[&]{ lower(code,layout(0x302,0x702)); });

    // A prior VGPR definition wins over entry routing, even without SPI state.
    auto replaced = code;
    replaced[0] = 0x7e080281;
    for (auto request : {PixelRequest{},z}) {
        const auto source = lower(replaced,request);
        check(source.contains("uint r4 = (r0 >> (16u & 31u))") && !source.contains("position."));
    }

    // A later flat read requires its own primitive export and route.
    auto flat = code;
    flat.insert(flat.begin()+3,0xc81a0002); // P0, attr0.x -> v6
    flat[5] = 0x06060404;
    regs[0xa1b6] = 1;
    regs[0xa191] = 1027; // flat, location 3
    exports[3] = 1;
    check(lower(flat,layout(0x702,0x402)).contains("user(locn3)"));
    exports[3] = 2;
    reject("unmatched_varying: invalid pixel interpolation route",[&]{ lower(flat,draw()); });
    regs[0xa191] = 1026;
    reject("unmatched pixel interpolation route",draw);
}
