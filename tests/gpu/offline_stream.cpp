#include "capture_stream.hpp"
#include "offline_fill_fixture.hpp"
#include "offline_blank_fixture.hpp"
#include "gpu/guest_surface_write.hpp"
#include <array>
#include "observed_fixture.hpp"

using namespace ps5::gpu;

// Supply an actual RELEASE_MEM timestamp, then require the written label in a
// different queue. No first-frame data is assumed.
int main(int argc, char** argv) try {
    const std::string_view mode = argc == 3 ? argv[2] : "";
    const bool restored = mode == "restored";
    const bool blank = mode == "blank" || mode == "wrong-blank";
    const bool pair = blank || mode == "post-flip" || mode == "pair" || mode == "repeat" || mode == "changed" ||
                      mode == "active-write" || mode == "other-queue";
    if (restored || mode == "compute" || mode == "triple" || pair) {
        using namespace fill_fixture;
        stream::Writer writer(argv[1]);
        auto c = fixture(false);
        c.sequence = restored ? 18 : 1;
        OfflineDisplay d{1, 129, 3, {0x200300000, 0x200400000}, 0, 0, 0};
        if (mode == "triple") {
            d.start = 4;
            d.addresses.push_back(0x200500000);
        }
        const Word first_slot = mode == "triple" ? 6 : 0;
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
            0xc0021018, 1, first_slot, 0, 0xc004105c, 1, first_slot, 1, 1, 0});
        auto tile = rgba_tiles(d.address(first_slot), d.width, d.height);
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
    const bool gap = mode == "gap", limited = mode == "limited";
    const bool reject = gap || limited || mode == "reject" || mode == "missing" || mode == "mismatch" || mode == "success";
    if (argc != 2 && !reject && mode != "no-root" && mode != "prefix") return 2;
    stream::Writer writer(argv[1], limited ? 0 : SIZE_MAX, gap);
    if (mode == "no-root") {
        writer.finish();
        writer.rejected("packet", "invalid_descriptor");
        return 0;
    }
    SubmissionCapture release{Origin::generated, 33, 4, 0x100001040};
    release.commands = {0x4000, {0xc0064900, 0x528, 0x60000000, 0x2000, 1, 0, 0, 0}};
    std::array<Resource, 1> label{{{0x100002000, std::vector<uint8_t>(8)}}};
    if (!writer.submit(release, label)) {
        if (!limited) return 1;
        writer.finish();
        writer.rejected("execute", "original_failure");
        return 0;
    }
    writer.clock(0x803cf014803c28dc);
    writer.retire();
    writer.suspend(1, 1);
    release.queue_id = 1;
    release.sequence = 2;
    release.commands.words[2] = 0x40000000;
    writer.submit(release); // prior label is the sole observation of this address
    writer.retire();
    release.sequence = 3;
    if (mode != "success") release.commands.words[0] = 0xc006fe00;
    if (reject || mode == "prefix") {
        writer.finish();
        if (reject) {
            std::array<BufferRange, 1> absent{{{0x5000, 8}}};
            writer.rejected("packet", mode == "mismatch" ? "different_failure" : "unsupported_operation",
                            &release, true, {}, std::span(absent).first(mode == "missing" ? 1 : 0));
        }
        return 0;
    }
    writer.submit(release); // captured but not retired
    writer.finish();
    return 0;
} catch (const Error&) { return 1; }
