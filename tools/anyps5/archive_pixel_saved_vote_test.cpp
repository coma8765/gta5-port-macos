#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using namespace ps5::gpu;

static void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error("saved vote mismatch at line " + std::to_string(where.line()));
}

static void exercise(bool indirect) {
    constexpr Word wait = 0xbf8cc07f;
    const Word pair = indirect ? 32 : 16;
    std::vector<Word> code;
    if (indirect) code.insert(code.end(),{0xf4080800,0xfa000000,wait});
    code.insert(code.end(),{indirect ? 0xf4201a90u : 0xf4201a80u,0xfa00001c});
    if (indirect) code.insert(code.end(),{0xbefc031e,0xbeb4047e,0xbefe0a7e});
    const auto drain = code.size();
    code.insert(code.end(),{wait,0x7c0900f9,0x8686806au | pair<<8});
    if (!indirect) code.insert(code.end(),{0xbefc0318,0xbeb4047e});
    code.insert(code.end(),{0xc8240000,0xbeea0400u | pair,0xc8250001});
    const auto first = code.size();
    code.insert(code.end(),{
        0xbf86000b,0x7e0a0280,0x7e0c0280,0x7e0e0280,0x7e1002f2,
        0x87ea007eu | pair<<8,0xbf860004,
        0xf4300602,0xfa000010,wait,0x7e0a0227, // last payload word to v5
        0x7e120305, // inner join, v9 = v5
        0xbefe0434,0xf800180f,0x09090909,0xbf810000});

    Word descriptor[]{0x2000,16u<<16,2,0x4dfac};
    Word data[8]{};
    std::array<uint8_t,80> payload{};
    Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptor),sizeof(descriptor)}},
        {0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},
        {0x3000,payload}};
    std::map<unsigned,Word> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2)|(7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0x302},{0xa1b4,0x302},
        {0xa1b6,1},{0xa191,0},{0x2c0b,8u<<1}};
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto request = draw_pixel_request(get,{15});
    auto lower = [&](const auto& words) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto reject = [&](const auto& words) {
        try { lower(words); }
        catch (const std::runtime_error&) { return; }
        catch (const Error&) { return; }
        check(false);
    };
    for (Word bits : {0u,0x80000000u,0xbf800000u,0x7fc00000u,1u,0x3f800000u,0x7f800000u}) {
        const bool active = std::bit_cast<float>(bits) > 0.f;
        data[0] = active ? 0 : 1;
        data[7] = bits;
        Word users[]{0x1000,0,0,0,0x3000,16u<<16,5,0x4dfac};
        if (!indirect) std::ranges::copy(descriptor,users);
        for (unsigned n = 0; n < 8; ++n) regs[0x2c0c+n] = n < 4 || active ? users[n] : 0;
        request.resources(get,std::span(memory).first(active ? 3 : 2));
        const auto stage = lower(code);
        auto bind_stage = [&]{ return archive_graphics::bind(stage.reads,request.users,request.memory); };
        check(stage.specialized() && stage.reads.size() == 1u+indirect+active);
        const auto& vote = stage.reads[indirect].predicate;
        check(vote && vote->expected == active && vote->word == 0);
        const auto bound = bind_stage();
        if (active) {
            check(bound.back().data.size() == 80 && stage.source.contains("[19]"));
            memory[2].data = std::span(payload).first(79);
            try { bind_stage(); check(false); } catch (const Error&) {}
            memory[2].data = payload;
        }
        // The earlier prefix word must not be used for revalidation.
        data[0] ^= 1;
        check(bind_stage().size() == bound.size());
        data[7] = active ? 0 : 1;
        try { bind_stage(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == "stale_scalar_predicate"); }
        data[7] = bits;
        auto mutate = [&](unsigned index, Word value) {
            auto changed = code;
            changed[index] = value;
            reject(changed);
        };
        mutate(drain,0xbf8cc17f);
        mutate(drain+1,0x7c0902f9);
        mutate(first-2,0xbeea0400u | (pair+2));
        mutate(first+3,0xbe800480u | pair<<16); // destroy the saved pair
        mutate(first+3,0xbefe0434); // change EXEC after the first vote
        // A separately proven empty inner mask uses the existing static
        // skip. It needs neither this specialization nor any payload.
        auto empty = code;
        empty[first+5] = 0xbeea0480;
        const auto skipped = lower(empty);
        check(!skipped.specialized() && skipped.reads.size() == 1u+indirect);
        check(archive_graphics::bind(skipped.reads,request.users,request.memory).size() == 1u+indirect);
        mutate(first+5,0x87ea007eu | (pair+2)<<8);
        mutate(first+6,0xbf870004);
        mutate(first+9,0xbf8cc17f);
        if (!active) mutate(first,0xbf86000a); // skipped v5 reaches consumer
        request.verified_draw = false;
        reject(code);
        request.verified_draw = true;
        request.linked = false;
        reject(code);
        request.linked = true;
        const auto snapshots = request.memory;
        request.memory = snapshots.first(1); // missing comparison data
        reject(code);
        request.memory = snapshots;
        if (indirect) {
            mutate(2,0xbf8cc17f); // stale descriptor
            request.memory = snapshots.subspan(1);
            reject(code);
            request.memory = snapshots;
        }
    }
}

int main() {
    exercise(false);
    exercise(true);
}
