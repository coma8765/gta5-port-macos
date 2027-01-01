#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("multi-vote XYZ mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void invalid(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid XYZ evidence");
}

int main() {
    // Control with a supported, simpler predicate. On the nonzero edge
    // the same s20 descriptor supplies scalar data and an indexed XYZ read
    // of the last record. Zero must not require the complete typed view.
    constexpr Word wait = 0xbf8cc07f;
    const Code control{
        0xf424088a,0xfa0000dc,wait,      // s34:35 from bytes [220,228)
        0x7e00028e,0xbf072280,0xbf840006, // v0 = 14, skip if s34 == 0
        0xf424090a,0xfa0000d0,wait,
        0xea6a2000,0x80050000,0xbf8c3f70,
        0xf800180f,0,0xbf810000};
    PixelRequest draw;
    draw.users.resize(24);
    auto& users = draw.users;
    users[20] = 0x1000;
    users[21] = 16u << 16;
    users[22] = 15;
    users[23] = 0x4dfac;
    std::array<Word,64> data{};
    const auto storage = std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    Snapshot memory[]{{0x1000,storage.first(228)}};
    draw.memory = memory;
    auto bind_stage = [&](const PixelStage& stage) {
        return archive_graphics::bind(stage.reads,users,draw.memory);
    };
    const auto off = lower(control,draw);
    check(off.specialized() && off.reads.size() == 1 && off.buffers.empty() &&
          !off.source.contains("data0") && bind_stage(off).at(0).data.size() == 228);
    data[56] = 2; // high word is not the selector
    check(bind_stage(off).size() == 1);
    data[55] = 2;
    invalid("stale_scalar_predicate",[&]{ bind_stage(off); });

    memory[0].data = storage.first(240);
    const auto on = lower(control,draw);
    check(on.specialized() && on.reads.size() == 2 && on.buffers.size() == 1);
    const auto& xyz = on.buffers.front();
    check(xyz.descriptor == DescriptorRef{-1,20} && xyz.typed == TypedFormat::float_xyzw &&
          xyz.formatted_words == 3 && xyz.extent == 12 && xyz.formatted_offset == 0);
    auto view = [&] {
        const auto bound = bind_stage(on);
        check(bound.size() == 1 && bound.front().data.size() == 228);
        return indexed_view(xyz,descriptor<4>(xyz.descriptor,on.reads,bound,users),draw.memory);
    };
    const auto valid = view();
    check(valid.records == 15 && valid.stride == 16 && valid.bytes.size() == 240 &&
          valid.bytes.data() == storage.data());
    // Even all three words of record 14 omit W from the identity float4.
    for (unsigned size : {228u,236u,239u}) {
        memory[0].data = storage.first(size);
        check(bind_stage(on).at(0).data.size() == 228);
        invalid("missing_range",view);
    }
    // Contiguous addresses do not establish one allocation. A conflicting
    // tail alias also leaves the earlier scalar binding unaffected.
    Snapshot split[]{{0x1000,storage.first(228)},{0x1000+228,storage.subspan(228,12)}};
    draw.memory = split;
    invalid("missing_range",view);
    split[0].data = storage.first(240);
    invalid("overlapping_snapshot",view);
    draw.memory = memory;
    memory[0].data = storage.first(240);
    users[22] = 16; // stale record count, unchanged prefix and selector
    invalid("missing_range",view);
    memory[0].data = storage;
    check(view().records == 16);
    // Check both validators independently. The scalar path itself
    // requires an identity float4 descriptor, before the conditional read.
    auto typed_only = [&] {
        return indexed_view(xyz,descriptor<4>(xyz.descriptor,on.reads,{},users),draw.memory);
    };
    users[23] ^= 1; // same bytes, wrong descriptor routing
    invalid("unsupported_buffer_control",typed_only);
    invalid("unsupported_buffer_control",view);
    users[23] ^= 1;
    users[21] = 12u << 16;
    invalid("unsupported_buffer_stride",view);
    invalid("buffer_bounds",typed_only);
    users[21] = 16u << 16;
    users[22] = 15;
    memory[0].data = storage.first(228);
    data[55] = 0;
    invalid("stale_scalar_predicate",view);
    check(bind_stage(off).size() == 1);

    // A valid nonzero specialization survives 2 -> 3. It cannot guard
    // the selector-2-only fetch, which must skip for 3 and for high bits.
    const Code nested{
        0xf424088a,0xfa0000dc,wait,0x7e000280,
        0xbf072280,0x85a4807e,0xbeea0424,0xbf86000c,
        0xbf072281,0xbf84000a,0xbf072282,0xbf850008,
        0xf4201a8a,0xfa0000d0,wait,0x0600d4f9,0x868606f3,
        0xea6a2000,0x80050000,0xbf8c3f70,0xf800180f,0,0xbf810000};
    for (Word mode : {2u,3u,0x80000002u}) {
        data[55] = mode;
        memory[0].data = storage.first(mode == 2 ? 240 : 228);
        check(bind_stage(on).size() == 1);
        if (mode == 2) check(view().records == 15);
        else invalid("missing_range",view);
        try { lower(nested,draw); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("unproven conditional typed buffer view at byte 68"))
                throw;
            continue;
        }
        throw std::runtime_error("nonzero control incorrectly authorized selector-2 XYZ");
    }
}
