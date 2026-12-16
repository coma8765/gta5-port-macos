#include "gpu/metal/observed_batch.hpp"
#include "streamed_viewports.hpp"

#include <iostream>
#include <string_view>

namespace {
using namespace ps5::gpu;
using namespace streamed_viewports;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

using Pixel = std::array<uint8_t,4>;
Pixel expected(Word x, Word y, bool warm, bool rebound, bool large) {
    if (large && x < 316 && y >= 12 && y < 44) {
        // At pixel centers the diagonal of a 4x8 quad never hits a tie.
        const Word row = (y-12)%16;
        const Word half = 2*(x%4) + row%8 >= 7;
        const Word triangle = 2*(79*(row/8) + x/4) + half;
        return {uint8_t(triangle), uint8_t(triangle >> 8), uint8_t(warm ? 208 : 80), 255};
    }
    if (x < 8 && y < 8) return {0,255,0,255};
    if (x >= 312 && x < 320 && y >= 172 && y < 180) return {255,0,0,255};
    Word tile = (y/180)*4 + x/320;
    if (rebound && (tile == 3 || tile == 8)) tile = 11 - tile;
    if (tile >= 11) return {0,0,255,255};
    return {uint8_t(16+tile), uint8_t(32 + (y%180)/60*8 + (x%320)/40),
            uint8_t(warm ? 192 : 64), 255};
}

void reject_truncated_slice(Address final_slice, size_t count, size_t index) {
    auto c = restored_fixture();
    resource(c, final_slice).bytes.pop_back();
    try {
        const ObservedBatch bad(decode_submission(encode_submission(c)));
    } catch (const Error& e) {
        if (std::string_view(e.reason) == "missing_range" && e.address == final_slice &&
            e.bytes == count*32 && e.draw_index == index) return;
        throw;
    }
    throw std::runtime_error("accepted truncated final slice");
}
}

int main() try {
    reject_truncated_slice(stream + 2544*32, 144, 12);
    reject_truncated_slice(restored, 948, 14);
    BatchRenderer renderer;
    uint64_t small_bytes = 0, large_bytes = 0, prior_hits = 0;
    for (unsigned pass = 0; pass < 5; ++pass) {
        const bool large = pass >= 3;
        const bool warm = pass != 0 && pass != 3, rebound = pass == 2;
        auto capture = large ? restored_fixture(warm) : fixture(warm);
        if (rebound) {
            // Keep every vertex byte and viewport fixed. Exchange only the
            // two UC base writes at the end of row one and start of row three.
            resource(capture, 0x44100).bytes.swap(resource(capture, 0x49100).bytes);
        }
        const auto data = encode_submission(capture);
        const auto decoded = decode_submission(data);
        check(decoded == capture && decoded.origin == Origin::generated, "PS5S round trip");
        const ObservedBatch batch(decoded);
        if (large)
            for (size_t i : {14,15})
                check(batch.dependencies(i).before == batch.dependencies(i-1).after, "lost target history");
        check(batch.draw_count() == (large ? 16 : 14) && batch.image_count() == 4, "incorrect batch");
        std::vector<uint8_t> rgba;
        if (int rc = batch.run(renderer, rgba)) return rc;
        check(rgba.size() == width*height*4, "wrong viewport target extent");
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const auto pixel = expected(x, y, warm, rebound, large);
                if (!std::equal(pixel.begin(), pixel.end(), rgba.begin() + 4*(width*y+x))) {
                    std::cerr << "pass=" << pass << " x=" << x << " y=" << y << '\n';
                    throw std::runtime_error("wrong streamed viewport color");
                }
            }
        const auto stats = renderer.stats();
        check(stats.textures == 4 && stats.buffers == (large ? 6 : 4) && stats.translations == 2 &&
              stats.compute_pipelines == 1 && stats.render_pipelines == 3,
              "dynamic slice recompiled or reallocated");
        if (!large) small_bytes = stats.retained_bytes;
        else if (pass == 3) {
            large_bytes = stats.retained_bytes;
            check(large_bytes >= small_bytes + 2*948*20, "unaccounted large vertices");
            prior_hits = stats.buffer_hits;
        } else {
            check(stats.retained_bytes == large_bytes, "warm vertex storage grew");
            check(stats.buffer_hits == prior_hits + 6, "expected four fill and two vertex hits");
        }
        std::cout << "pass=" << pass << " buffers=" << stats.buffers
                  << " retained_bytes=" << stats.retained_bytes << " completion_us=" << renderer.completion_us() << '\n';
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << " address=" << e.address << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
