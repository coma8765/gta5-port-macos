#include "archive_pixel.hpp"
#include <source_location>
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ps5::gpu;
using ShaderRecompiler::RdnaInstructionDecoder;

int main() {
    constexpr Address base = (Address{1} << 40) + 0x70000;
    SubmissionCapture capture{};
    capture.origin = Origin::generated;
    capture.fragment = {0x20000,{
        0x7e0002f2,0x7e020280,0x7e040280,0x7e0602f2,0x7e080280,0x7e0a0280,
        0xf0200f08,0x00020004,0xf800180f,0x03020100,0xbf810000
    }};
    const PixelWriteback image(capture,base,OutputKind::image);
    const auto program = RdnaInstructionDecoder{}.Decode(capture.fragment.words);
    const std::array<Word,8> view{Word(base>>8),Word(base>>40) | (56u<<20),1u<<31,0x90000fac,63,0,0,0};
    // The first descriptor remains valid even as the selected second view changes.
    auto selected = view;
    unsigned count = 16;
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (reg == 0x2c0b) return count << 1;
        const unsigned n = reg - 0x2c0c;
        if (n < 8) return view[n];
        if (n < 16) return selected[n-8];
        return {};
    };
    PixelRequest request;
    request.linked = true;
    request.formats = 9;
    auto translate = [&] { return pixel_msl(program,request,&image).source; };
    auto rejected = [](auto operation) {
        try { operation(); }
        catch (const Error&) { return true; }
        catch (const std::runtime_error&) { return true; }
        return false;
    };
    auto check = [](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw std::runtime_error("image rebind mismatch at line " + std::to_string(at.line()));
    };
    request.resources(get,{});
    const auto expected = translate();
    check(expected.contains("if (!simd_is_helper_thread()) destination.write("));
    for (auto [index,value] : {std::pair{1u,view[1]^1u}, // high address
                               {1u,view[1] | (1u<<30)}, {2u,view[2] | (1u<<14)}, // width, height
                               {3u,0x90000f2eu}, {4u,127u}}) { // swizzle, pitch
        selected[index] = value;
        request.resources(get,{});
        check(rejected(translate));
        selected = view;
    }
    selected[3] = 0xd0000fac; // 2D array, only layer 1 selected
    selected[4] = (1u<<16) | 1u;
    request.resources(get,{});
    check(rejected(translate));
    selected = view;
    count = 15;
    request.resources(get,{});
    check(rejected(translate));
    count = 16;
    request.resources(get,{});
    check(translate() == expected);

    // Empty EXEC suppresses the entire store. Restoring EXEC cannot turn
    // the same read-only view into a destination, even after a VM drain.
    auto masked = capture.fragment.words;
    masked.insert(masked.begin()+6,0xbe8c2480);
    masked.insert(masked.begin()+9,{0xbefe040c,0xbf8c3f70});
    const auto empty = pixel_msl(RdnaInstructionDecoder{}.Decode(masked),request);
    check(!empty.source.contains("destination") && empty.samples.empty() && empty.reads.empty());
    masked.insert(masked.begin()+11,{0xf0200f08,0x00020004});
    try {
        (void)pixel_msl(RdnaInstructionDecoder{}.Decode(masked),request);
        throw std::runtime_error("accepted active store after empty EXEC");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unproven writable image and store ordering at byte 44");
    }

    // Only the rebound snapshots change. Test the entire padded row and
    // exact adjacency on both sides, including a non-first snapshot.
    const uint8_t bytes[4]{};
    auto bind = [&](Address start) {
        const Snapshot memory[]{{0x50000,bytes},{start,bytes}};
        request.resources(get,memory);
        bool result = false;
        try { (void)translate(); }
        catch (const Error& error) {
            check(std::string_view(error.reason) == "output_alias");
            result = true;
        }
        request.resources(get,{});
        check(translate() == expected);
        return result;
    };
    check(!bind(base-4) && !bind(base+256));
    unsigned accepted = 0;
    for (Address start : {base-3,base,base+4,base+255})
        if (!bind(start)) ++accepted;
    if (accepted)
        throw std::runtime_error("accepted " + std::to_string(accepted) + " overlapping image bindings");
}
