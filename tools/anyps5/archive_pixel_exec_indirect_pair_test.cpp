#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("indirect pair mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { (void)lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe indirect pair");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void exercise(bool vcc) {
    constexpr Word wait = 0xbf8cc07f, move = 0x7e0c0280, imm = 0xfa000000;
    const Word entry = vcc ? 0x40 : 0x90;
    const Word offset = vcc ? 0x10b0 : 0x10;
    const Word earlier = vcc ? 0x10c4 : 0x18;
    const Word neighbor = vcc ? 0x10a8 : 0x28;
    const Word parent = vcc ? 0 : 32, dst = vcc ? 106 : 38;
    const Word save = vcc ? 0xbe9e2400 : 0xbea42400;
    const unsigned guard = vcc ? 36 : 37, reload = vcc ? 49 : 42;
    const unsigned pair = reload+3;
    // The s32 case requires both higher pairs before EXECZ. The s0
    // case has a lower adjacent pair behind a fresh post-join reload.
    Code code{0xf4080b0e,imm+entry,wait,0xf4240c16,imm+earlier,wait};
    if (!vcc) code.insert(code.end(),{0xf4240d16,imm+neighbor,wait});
    code.insert(code.end(),{0x7e000230,0x7e020231,0x7c0800f2});
    code.resize(guard,move);
    code.insert(code.end(),{save+106,0xbf880000});
    code.resize(reload,move);
    code.insert(code.end(),{0xf408000eu + (parent<<6),imm+entry,wait,
                            0xf4240000+(dst<<6)+(parent>>1),imm+offset,wait,
                            0x7e000200+dst,0x7e020201+dst});
    code[guard+1] += code.size()-guard-2;
    code.push_back(vcc ? 0xbefe041e : 0xbefe0424);
    if (vcc) code.insert(code.end(),{0xf4080c0e,imm+entry,wait,0xf4241198,imm+neighbor,wait});
    code.insert(code.end(),{0xf800180f,0x01000100,0xbf810000});

    constexpr auto unknown = "unproven pixel scalar read path";
    reject(code,4*pair,unknown);
    auto active = code, skipped = code;
    active[guard] = save+126;
    skipped[guard] = save+128;
    const auto live = lower(active), off = lower(skipped);
    const unsigned index = vcc ? 3 : 4;
    check(live.reads.size() == off.reads.size()+2 && off.reads.size() == (vcc ? 4 : 3));
    const auto& child = live.reads[index];
    const auto& descriptor = live.reads[index-1];
    check(descriptor.raw && descriptor.sgpr == 28 && descriptor.offset == entry &&
          descriptor.bytes == 16 && descriptor.slot == live.reads.front().slot);
    check(child.parent == int(index-1) && child.offset == offset && child.bytes == 8 && !child.prefix());
    check(off.reads.back().offset == neighbor && off.reads.back().parent == (vcc ? 2 : 0));
    for (unsigned n = 0; n < 2; ++n) {
        auto name = "r"+std::to_string(4*(pair+3+n))+" = ";
        check(live.source.contains(name+"b"+std::to_string(child.slot)+"["+std::to_string(n)+"];"));
        check(!off.source.contains(name));
        auto bad = active;
        bad[pair+2] |= 0x100;
        bad[pair+3] = 0x7e000200+dst+n;
        reject(bad,4*(pair+3),"scalar dataflow");
    }
    auto bad = code;
    bad[reload+1] += 16;
    reject(bad,4*reload,unknown);
    bad = code;
    bad[reload-1] = 0xbe9d0380;
    reject(bad,4*reload,unknown);
    bad = code;
    bad[reload+2] |= 0x100;
    reject(bad,4*reload,unknown);
    bad = active;
    bad[reload+2] |= 0x100;
    reject(bad,4*pair,"scalar dataflow");
    for (unsigned n = 0; n < 4; ++n) {
        bad = active;
        bad.insert(bad.begin()+pair,0xbe800380+((parent+n)<<16));
        ++bad[guard+1];
        reject(bad,4*(pair+1),"scalar dataflow");
    }

    // A valid extent and a fully available descriptor do not imply
    // that a snapshot includes any bytes of the conditional child.
    std::array<Word,30> users{};
    users[28] = 0x1000;
    const std::array<Word,4> table{0x2000,16u<<16,0x110,0x4dfac};
    const std::array<Word,2> a{1,2}, b{3,4}, selected{5,6};
    Snapshot data[]{{0x1000+entry,bytes(table)},{0x2000+earlier,bytes(a)},
                    {0x2000+neighbor,bytes(b)},{0x2000+offset,bytes(selected)}};
    auto required = std::span(data).first(3);
    check(archive_graphics::bind(off.reads,users,required).size() == 3);
    auto missing = [&](std::span<const Snapshot> snapshots) {
        try { (void)archive_graphics::bind(live.reads,users,snapshots); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted incomplete indirect pair");
    };
    missing(required);
    for (unsigned n : {4u,7u}) {
        data[3] = {0x2000+offset,bytes(selected).first(n)};
        missing(data);
    }
    data[3] = {0x2000+offset,bytes(selected)};
    const auto bound = archive_graphics::bind(live.reads,users,data);
    const auto slot = std::ranges::find(bound,child.slot,&Bound::slot);
    check(bound.size() == 4 && slot != bound.end() && slot->data.size() == 8 &&
          slot->data.data() == bytes(selected).data());
}

int main() {
    exercise(false);
    exercise(true);
}
