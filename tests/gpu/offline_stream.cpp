#include "capture_stream.hpp"
#include "offline_fill_fixture.hpp"
#include "offline_blank_fixture.hpp"
#include "gpu/guest_surface_write.hpp"
#include <array>
#include <fstream>
#include "observed_fixture.hpp"

using namespace ps5::gpu;

static void deferred_capture(const std::filesystem::path& path, SubmissionCapture compute) {
    stream::Writer writer(path);
    auto rejects = [](std::string_view reason, auto&& operation) {
        try { operation(); }
        catch (const Error& error) {
            if (reason == error.reason) return;
            throw;
        }
        throw Error{"expected_capture_rejection", 0};
    };
    rejects("invalid_capture_defer", [&] { writer.defer(); });
    rejects("invalid_capture_resume", [&] { writer.resume(); });
    writer.submit(compute);
    writer.clock(10);
    writer.defer();
    ++compute.sequence;
    rejects("pending_deferred_capture", [&] { writer.finish(); });
    rejects("unexpected_capture_clock", [&] { writer.clock(11); });
    rejects("unexpected_capture_retire", [&] { writer.retire(); });
    rejects("invalid_capture_submit", [&] { writer.submit(compute); });
    rejects("invalid_capture_suspend", [&] { writer.suspend(compute.queue_id, compute.sequence); });
    writer.suspend(1, 1);
    auto graphics = compute;
    graphics.queue_id = 1;
    graphics.sequence = 2;
    writer.submit(graphics);
    rejects("invalid_capture_defer", [&] { writer.defer(); });
    rejects("invalid_capture_resume", [&] { writer.resume(); });
    writer.clock(20);
    writer.retire();
    writer.resume();
    writer.clock(30);
    writer.retire();
    rejects("invalid_capture_resume", [&] { writer.resume(); });
    writer.submit(compute);
    writer.clock(40);
    writer.retire();
    writer.finish();

    std::ifstream index(path / stream::index_name);
    std::string line;
    for (std::string_view expected : {"PS5GPU 1", "submit 1 33 4 ", "clock 10", "defer 1",
             "suspend 1 1", "submit 2 1 2 ", "clock 20", "retire 2", "resume 1", "clock 30",
             "retire 1", "submit 3 33 5 ", "clock 40", "retire 3", "end 3 "}) {
        stream::require(std::getline(index, line) &&
            (expected.back() == ' ' ? line.starts_with(expected) : line == expected), "capture_record_order");
    }
    stream::require(!std::getline(index, line), "extra_capture_records");
}

// Supply an actual RELEASE_MEM timestamp, then require the written label in a
// different queue. No first-frame data is assumed.
int main(int argc, char** argv) try {
    const std::string_view mode = argc == 3 ? argv[2] : "";
    const bool restored = mode == "restored";
    const bool blank = mode == "blank" || mode == "wrong-blank";
    const bool pair = blank || mode == "post-flip" || mode == "pair" || mode == "repeat" || mode == "changed" ||
                      mode == "active-write" || mode == "other-queue";
    if (restored || mode == "compute" || pair) {
        using namespace fill_fixture;
        stream::Writer writer(argv[1]);
        auto c = fixture(false);
        c.sequence = restored ? 18 : 1;
        const OfflineDisplay d{1, 129, 3, {0x200300000, 0x200400000}, 0, 0, 0};
        auto& w = c.commands.words;
        w.insert(w.begin(), {0xc0064900, 0x528, 0x60000000, 0x4000, 0, 0, 0, 0});
        c.resources.push_back({0x4000, std::vector<uint8_t>(8)});
        // The second fill consumes the first output as its constant. The
        // intervening acquire preserves the bound program and thread grid.
        constexpr Address next = target + 0x10000;
        c.resources.push_back({next, std::vector<uint8_t>(768)});
        w.insert(w.end(), {
            0xc0087600, 0x240, Word(next), (4u << 16) | Word(next >> 32), 192, 0x14204,
            Word(target), (16u << 16) | Word(target >> 32), 1, 0x4dfac,
            0xc0004600, 0x407, 0xc0065800, 0, UINT32_MAX, 255, 0, 0, 0x19, 0x103c0,
            0xc0031500, 3, 1, 1, 0x41,
            0xc0021018, 1, 0, 0, 0xc004105c, 1, 0, 1, 1, 0});
        auto tile = rgba_tiles(d.addresses[0], d.width, d.height);
        std::vector<uint8_t> bgra(129*3*4);
        for (size_t i=0; i<bgra.size(); ++i) bgra[i] = uint8_t(i);
        Resource surface{tile.address, std::vector<uint8_t>(tile.size, 0xee)};
        write_guest_surface(tile, bgra, surface.bytes);
        c.resources.push_back(std::move(surface));
        writer.submit(c, {}, {}, &d, restored);
        writer.clock(77);
        writer.retire();
        if (pair) {
            // Rebind only the output, its length and the low constant address.
            // Program, grid and remaining descriptor words must survive on this
            // queue. No new observation of "next" can supply the fill value.
            const bool other = mode == "other-queue";
            if (blank) {
                SubmissionCapture reset{Origin::generated, 1, 2, 0x3000, {}, {}, {}, {}};
                reset.commands = {0x1000, offline::blank_fixture(0x1000, mode == "blank" ? 1 : 7)};
                reset.resources = {{0x2000, std::vector<uint8_t>(40)}};
                writer.submit(reset, {}, {}, &d);
                writer.clock(100);
                writer.clock(101);
                writer.retire();
            }
            c.queue_id = other ? 33 : 1;
            c.sequence = other ? 1 : blank ? 3 : 2;
            const Word slot = blank || mode == "repeat" ? 0 : 1;
            const Address output = d.addresses[mode == "active-write" ? 0 : slot];
            c.resources = {c.resources[0], c.resources[1], {output, std::vector<uint8_t>(tile.size)}};
            w = {0xc0064900, 0x528, 0x60000000, 0x4000, 0, 0, 0, 0,
                 0xc0037600, 0x240, Word(output), (4u << 16) | Word(output >> 32), Word(tile.size/4),
                 0xc0017600, 0x244, Word(next)};
            if (!other) w.insert(w.end(), {0xc0021018, 1, slot, 0});
            w.insert(w.end(), {0xc0031500, Word(tile.size/256), 1, 1, 0x41});
            if (!other) w.insert(w.end(), {0xc004105c, 1, slot, 1, 2, 0});
            if (mode == "post-flip")
                w.insert(w.end(), {0xc0064900, 0x528, 0x40000000, Word(output), Word(output >> 32), 0, 0, 0});
            auto registration = d;
            if (mode == "changed") registration.format = 0x22000000;
            writer.submit(c, {}, {}, &registration);
            writer.clock(78);
            writer.retire();
        }
        writer.finish();
        return 0;
    }
    if (mode == "display") {
        stream::Writer writer(argv[1]);
        const OfflineDisplay display{1, 320, 180, {0x200300000, 0x200400000}};
        writer.submit(observed_fixture(), {}, {}, &display);
        writer.retire();
        writer.finish();
        return 0;
    }
    if (argc != 2) return 2;
    stream::Writer writer(argv[1]);
    SubmissionCapture release{Origin::generated, 33, 4, 0x100001040};
    release.commands = {0x4000, {0xc0064900, 0x528, 0x60000000, 0x2000, 1, 0, 0, 0}};
    deferred_capture(std::filesystem::path(argv[1]) / "deferred", release);
    std::array<Resource, 1> label{{{0x100002000, std::vector<uint8_t>(8)}}};
    writer.submit(release, label);
    writer.clock(0x803cf014803c28dc);
    writer.retire();
    writer.suspend(1, 1);
    release.queue_id = 1;
    release.sequence = 2;
    release.commands.words[2] = 0x40000000;
    writer.submit(release); // prior label is the sole observation of this address
    writer.retire();
    release.sequence = 3;
    release.commands.words[0] = 0xc006fe00;
    writer.submit(release); // captured but not retired
    writer.finish();
    return 0;
} catch (const Error&) { return 1; }
