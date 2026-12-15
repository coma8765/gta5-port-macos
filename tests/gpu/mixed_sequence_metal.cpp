#include "gpu/metal/observed_batch.hpp"
#include "mixed_sequence.hpp"

#include <iostream>
#include <string_view>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Analytic results in stored RGBA8. No translated shader or guest surface
// data is used in the oracle. All sample locations see uniform input.
Pixel expected(size_t draw, bool alternate, Word x, Word y) {
    switch (draw) {
    case 1: return alternate ? Pixel{128,96,255,255} : Pixel{255,64,128,255};
    // First mask zeroes green, the second also zeroes red.
    case 2: return alternate ? Pixel{128,0,255,176} : Pixel{255,0,128,160};
    case 3: return alternate ? Pixel{0,0,255,176} : Pixel{0,0,128,160};
    // Mask 14 keeps destination red. GBA are the three source alphas
    // in slot order 1,0,2. Both unit-sum filters preserve this color.
    case 4: case 5: case 6:
        return alternate ? Pixel{48,176,100,208} : Pixel{32,160,96,224};
    // Procedural exports opaque RGB, added to (10,20,30,0).
    case 18: return alternate ? Pixel{15,45,120,255} : Pixel{60,80,100,255};
    default:
        const Word tile = (y/180)*4 + x/320;
        if (tile > draw-7) return {0,0,255,255};
        const Word cell = (y%180)/60*8 + (x%320)/40;
        return {uint8_t(16+tile), uint8_t(32+cell), uint8_t(alternate ? 192 : 64), 255};
    }
}

SubmissionCapture generated(bool alternate, size_t draws) {
    const auto input = mixed_sequence::fixture(alternate, draws);
    auto c = decode_submission(encode_submission(input));
    check(c == input && c.origin == Origin::generated, "generated PS5S identity");
    return c;
}

int verify(BatchRenderer& renderer, bool alternate, size_t draws) {
    const auto capture = generated(alternate, draws);
    const bool grid = draws >= 7 && draws <= 17;
    const Word width = grid ? 1280 : 320, height = grid ? 720 : 180;
    const ObservedBatch batch(capture);
    check(batch.draw_count() == draws, "missing prefix draw");
    const auto& last = batch.dependencies(draws-1);
    const Word slot = draws <= 3 ? draws : draws == 5 ? 13 : draws <= 6 ? 12 : grid ? 14 : 6;
    check(last.after.address == mixed_sequence::image(slot), "wrong readback attachment");
    // Verify both dimensions independently, even for uniform attachments.
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words,memory},
                                                      capture.commands.address);
    const auto& command = std::get<CommandEvent>(frame.events.back());
    check(command.offset == last.after.offset &&
          tiled_target(command) == rgba_tiles(last.after.address, width, height), "target geometry");
    std::vector<uint8_t> rgba;
    if (int rc = batch.run(renderer, rgba)) return rc;
    check(rgba.size() == width*height*4, "readback byte count");
    for (Word y = 0; y < height; ++y) {
        for (Word x = 0; x < width; ++x) {
            const auto color = expected(draws, alternate, x, y);
            const auto actual = rgba.data() + 4*(y*width + x);
            if (!std::equal(color.begin(), color.end(), actual)) {
                std::cerr << "prefix=" << draws << " alternate=" << alternate
                          << " x=" << x << " y=" << y << " expected";
                for (auto channel : color) std::cerr << ' ' << unsigned(channel);
                std::cerr << " actual";
                for (size_t i = 0; i < 4; ++i) std::cerr << ' ' << unsigned(actual[i]);
                std::cerr << '\n';
                throw std::runtime_error("mixed draw pixel mismatch");
            }
        }
    }
    return 0;
}

// Corrupt only a runtime scalar after warming all six shader pairs. The
// last draw must still fail preflight without publishing a previous image.
void reject_invalid(BatchRenderer& renderer) {
    auto capture = generated(true, 18);
    auto& pair = mixed_sequence::resource(capture, 0x17000).bytes;
    check(pair.size() == 8, "procedural input shape");
    std::fill_n(pair.begin(), 4, 0);
    const ObservedBatch batch(capture);
    const std::vector<uint8_t> sentinel{1,3,7};
    auto output = sentinel;
    try {
        batch.run(renderer, output);
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "invalid_procedural_divisor" || e.draw_index != 17 ||
            !e.stage || std::string_view(e.stage) != "fragment" || e.offset != 2) throw;
        check(output == sentinel, "failed batch published an image");
        return;
    }
    throw std::runtime_error("invalid final draw was accepted");
}

int full_frames() {
    BatchRenderer renderer;
    uint64_t retained = 0;
    for (unsigned pass = 0; pass < 4; ++pass) {
        if (pass == 1) reject_invalid(renderer);
        if (int rc = verify(renderer, pass % 2, 18)) return rc;
        const auto s = renderer.stats();
        if (!pass) retained = s.retained_bytes;
        check(retained > 0 && retained == s.retained_bytes &&
              s.textures == 11 && s.buffers == 15 && s.translations == 6 &&
              s.render_pipelines == 6 && s.compute_pipelines == 1, "unexpected cache growth");
        // Only one compute program for 18 fills, six render programs for
        // 18 draws. First use of each in the cold batch is a miss.
        check(s.buffer_hits == pass*15 && s.texture_hits == pass*11 && s.shader_hits == pass*6 &&
              s.render_hits == pass*18+12 && s.compute_hits == pass*18+17, "incorrect cache hits");
        std::cout << "generated pass=" << pass << " completion_us=" << renderer.completion_us()
                  << " retained_bytes=" << retained << '\n';
    }
    return 0;
}
}

int main() try {
    if (int rc = full_frames()) return rc;
    BatchRenderer renderer;
    for (size_t draws = 1; draws <= 18; ++draws)
        for (bool alternate : {false, true})
            if (int rc = verify(renderer, alternate, draws)) return rc;
    std::cout << "generated prefixes=36 full_frames=4\n";
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << " draw=" << e.draw_index.value_or(99) << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
