#include "pixel_draws.hpp"
#include <source_location>

namespace {
using namespace ps5::gpu;
using Words = std::vector<Word>;

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("automatic pixel control at line " + std::to_string(at.line()));
}

constexpr Word ps = 0x10000, vs = 0x20000, cs = 0x30000, cx = 0x40000;
constexpr Word end = 0xbf810000;
Resource resource(Word address, const Words& words) {
    Resource r{address, std::vector<uint8_t>(words.size()*4)};
    std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
    return r;
}

// Synthetic relocated header with one adjacent LO/HI pair.
Resource header(Word base, Word stage, Word slot, Word size) {
    const Word address = base + 0x1000;
    Words words(stage ? 28 : 76);
    words[0] = 0x34333231;
    words[1] = 24;
    words[4] = base;
    words[8] = address + 96;
    words[16] = words.size()*4;
    words[17] = size;
    words[22] = stage << 16;
    words[23] = 2;
    words[24] = slot;
    words[25] = base >> 8;
    words[26] = slot + 1;
    if (!stage) words[2] = address + 112;
    return resource(address,words);
}

struct Stream {
    SubmissionCapture capture;
    Words& commands() { return capture.commands.words; }
    Stream(Word dst = 0x80000, Word target = 0x90000) {
        Words fill{0xd7460004,0x04010c08,0x7e000204,0x7e020205,0x7e040206,0x7e060207,
                   0xe01c2000,0x80000004,end};
        fill.resize(40);
        Words context{0x1b3,0,0x1b4,0,0x1c5,4,0x8e,15,0x8f,15,0x318,target>>8,
                      0x390,0,0x3b0,0,0x31c,0x8028,0x31b,0,0x31d,0,0x31e,0x48,
                      0x3b8,0x4dc6c000,0x200,0,0x2d5,0x02002000};
        capture.resources = {resource(ps,{0xbf800000,end,0,0}),header(ps,1,8,16),
                             resource(vs,{0xbf800000,end,0,0}),header(vs,2,0xc8,16),
                             resource(cs,fill),header(cs,0,0x20c,160),resource(cx,context),
                             resource(cx+256,{0x1b6,0}),resource(cx+512,{0x1b6,0x8000})};
        capture.commands = {0x50000,{
            0xc0037600,0x207,64,1,1,0xc0027600,0x20c,cs>>8,0,
            0xc0027600,0x212,0x402c0041,0x90,
            0xc0087600,0x240,dst,16<<16,64,0x4bfac,0,0,0,0,
            0xc0031500,64,1,1,0x61,
            0xc0039f00,cx,0,0x80000000,Word(context.size()/2),
            0xc0027600,0xc8,vs>>8,0}};
    }

    void draw(Word width = 64) {
        if (width) commands().insert(commands().end(),
            {0xc0039f00,cx+(width == 64 ? 256u : 512u),0,0x80000000,1});
        commands().insert(commands().end(),{0xc0027600,8,ps>>8,0,0xc0012d00,3,2});
    }

    Words widths() const {
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        shader_steps::OfflineCommands input(capture.commands,memory);
        const auto events = input.reduce_pixel_draws();
        const auto packets = inspect(input.body);
        const auto evidence = pixel_draws::automatic::widths(capture,events,packets);
        Words results;
        for (const auto& item : events) {
            const auto* cmd = std::get_if<CommandEvent>(&item);
            if (!cmd || !cmd->is_reduced_draw()) continue;
            results.push_back(0);
            if (!evidence.contains(cmd->offset)) continue;
            pixel_draws::Draw draw{capture,"p-v------",*cmd,memory,packets,cmd->offset};
            draw.width_only_entry = evidence.at(cmd->offset);
            auto request = draw.request();
            check(!request.base && request.width_only_entry == ps);
            auto code = draw.code(0);
            ShaderRecompiler::RdnaProgram program;
            ShaderRecompiler::DecodeRdnaProgram(code,program);
            results.back() = pixel_lane_width(request,program);
            code[0] ^= 1;
            check(!pixel_lane_width(request,program));
            code[0] ^= 1;
            request.resources([&](Word reg){ return cmd->get(reg); },memory);
            check(!pixel_lane_width(request,program));
        }
        return results;
    }
};
}

int main() try {
    Stream valid;
    valid.draw();
    valid.draw(32);
    valid.draw(0);
    check(valid.widths() == Words{64,32,0});
    for (Word address : {ps-1020,ps,ps+0x1000,cx,cx+256,0x50000u,cs+0x1000}) {
        Stream alias(address);
        alias.draw();
        check(alias.widths() == Words{0});
    }
    Stream adjacent(ps-1024);
    adjacent.draw();
    check(adjacent.widths() == Words{64});
    Stream prior(0x80000,ps);
    prior.draw();
    prior.draw();
    check(prior.widths() == Words{64,0});
    for (auto i : {0,2}) {
        auto store = valid;
        store.capture.resources[i] = resource(i ? vs : ps,{0xe01c2000,0x80000004,end,0});
        check(store.widths() == Words{64,0,0});
    }
    auto changed = valid;
    changed.capture.resources[4].bytes[0] ^= 1 << 4;
    check(changed.widths() == Words{0,0,0});
    auto stale = valid;
    stale.capture.resources[1].bytes[100] ^= 1;
    check(stale.widths() == Words{0,0,0});
    auto partial = valid;
    partial.capture.resources[0].bytes.pop_back();
    check(partial.widths() == Words{0,0,0});
    auto duplicate = valid;
    auto another = header(ps,1,8,16);
    another.address += 0x1000;
    another.bytes[33] += 0x10;
    duplicate.capture.resources.push_back(another);
    check(duplicate.widths() == Words{0,0,0});
    Stream replaced;
    replaced.draw();
    replaced.commands().insert(replaced.commands().end()-3,{0xc0027600,8,ps>>8,0});
    check(replaced.widths() == Words{0});

    Stream conflict;
    conflict.draw();
    conflict.commands().insert(conflict.commands().end()-7,{0xc0039f00,cx+512,0,0x80000000,1});
    check(conflict.widths() == Words{0});

    // Conflicting state from before the launch is overwritten entirely.
    Stream renewed;
    renewed.commands().insert(renewed.commands().begin(),{
        0xc0039f00,cx+256,0,0x80000000,1,0xc0039f00,cx+512,0,0x80000000,1});
    renewed.draw();
    check(renewed.widths() == Words{64});

    Stream missing;
    missing.draw(0);
    check(missing.widths() == Words{0});
    Stream split;
    split.draw();
    split.commands().insert(split.commands().end()-3,{0xc0017600,8,ps>>8});
    check(split.widths() == Words{0});
    Stream release;
    release.commands().insert(release.commands().begin(),{0xc0001200,0,0xc004105c,1,0,1,0,0});
    release.draw();
    const auto release_word = release.commands().size();
    release.commands().insert(release.commands().end(),
        {0xc0064900,0x0422062f,0x41030000,ps,0,0,0,0});
    release.draw();
    check(release.widths() == Words{64,0});
    release.commands()[release_word+3] = 0xa0000;
    check(release.widths() == Words{64,64});
} catch (const Error& error) {
    throw std::runtime_error(error.reason);
}
