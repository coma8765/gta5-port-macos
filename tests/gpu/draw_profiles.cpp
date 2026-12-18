// Supply generated PS5S inputs to the audit process. No guest or GPU access.
#include "alpha_submission.hpp"
#include "color_submission.hpp"
#include "filter_submission.hpp"
#include "procedural_submission.hpp"
#include "streamed_viewports.hpp"
#include "mixed_sequence.hpp"

#include <cmath>
#include <iostream>
#include <numbers>
#include <string_view>

using namespace ps5::gpu;

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const std::string_view mode = argv[1];
    if (mode == "ordered_frame" || mode == "ordered_manifest_rows" ||
        mode == "ordered_sampled_release" || mode == "ordered_target_release" ||
        mode == "ordered_unknown_release" || mode == "ordered_slot1" ||
        mode == "ordered_stale_flip") {
        const bool manifest_rows = mode == "ordered_manifest_rows";
        auto ordered = mixed_sequence::fixture(false, manifest_rows ? 1 : 6,
                                               mode == "ordered_sampled_release", manifest_rows);
        if (mode == "ordered_slot1") ordered.commands.words[4] = 1;
        if (mode == "ordered_stale_flip") {
            mixed_sequence::acquire(ordered);
            mixed_sequence::clear(ordered, mixed_sequence::combined, 0x001e140a);
        }
        if (mode == "ordered_target_release" || mode == "ordered_unknown_release") {
            const auto target = mixed_sequence::image(mixed_sequence::combined);
            const Word control = mode == "ordered_unknown_release" ? 0xa0000000 : 0x20000000;
            ordered.commands.words.insert(ordered.commands.words.end(),
                {0xc0064900, 0x52d, control, static_cast<Word>(target), static_cast<Word>(target >> 32), 1, 0, 0});
        }
        const auto bytes = encode_submission(ordered);
        std::cout.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return std::cout ? 0 : 1;
    }
    auto c = observed_fixture();
    auto bytes = [&](Address address) -> auto& {
        auto r = std::ranges::find(c.resources, address, &Resource::address);
        if (r == c.resources.end()) throw std::runtime_error("fixture resource");
        return r->bytes;
    };
    auto set = [&](Address table, Word index, Word value) {
        auto& data = bytes(table);
        for (size_t pos = 0; pos + 8 <= data.size(); pos += 8) {
            Word reg;
            std::memcpy(&reg, data.data()+pos, 4);
            if (reg != index) continue;
            std::memcpy(data.data()+pos+4, &value, 4);
            return;
        }
        throw std::runtime_error("fixture register");
    };
    auto scalar = [&](Address base, size_t offset, float value) {
        auto& data = bytes(base);
        if (offset + sizeof(value) > data.size()) throw std::runtime_error("fixture scalar");
        std::memcpy(data.data()+offset, &value, sizeof(value));
    };
    auto drop = [&](Address base) {
        std::erase_if(c.resources, [&](const auto& r){ return r.address == base; });
    };
    if (mode == "restored" || mode == "restored_short" || mode == "restored_missing") {
        c = streamed_viewports::restored_fixture();
        if (mode == "restored_short") bytes(streamed_viewports::restored).pop_back();
        if (mode == "restored_missing") drop(streamed_viewports::restored);
    } else if (mode.starts_with("color")) {
        set_color_submission(c);
        if (mode == "color_zero") std::fill_n(bytes(0x16000).begin()+4, 4, 0);
        if (mode == "color_phase") std::ranges::fill(bytes(0x15570), 0xff);
        if (mode == "color_alpha") std::fill_n(bytes(0x154e0).begin()+12, 4, 0xff);
        if (mode == "color_corrupt") bytes(0x300040000)[10*4] ^= 4;
        if (mode == "color_range") scalar(0x154e0, 0, 0x1p121f);
        if (mode == "color_product" || mode == "color_no_viewport") {
            // The scale is in range until multiplied by the final active U.
            scalar(0x16000, 0, 0x1p120f);
            scalar(0x1000000, 5*32+8, -640);
            if (mode == "color_no_viewport") drop(0x13000);
        }
        if (mode == "color_partial") {
            drop(0x154e0);
            scalar(0x15570, 0, NAN);
        }
        if (mode == "color_short") bytes(0x154e0).resize(12);
        if (mode == "color_missing") {
            std::erase_if(c.resources, [](const auto& r) {
                return r.address == 0x154e0 || r.address == 0x15570 || r.address == 0x16000;
            });
        }
    } else if (mode == "procedural" || mode.starts_with("procedural_")) {
        set_procedural_submission(c);
        if (mode == "procedural_zero") std::fill_n(bytes(0x16000).begin(), 4, 0);
        if (mode == "procedural_bad_y") std::fill_n(bytes(0x16000).begin()+4, 4, 0xff);
        if (mode == "procedural_nonfinite_phase") std::ranges::fill(bytes(0x15570), 0xff);
        if (mode == "procedural_range") scalar(0x15570, 0, 0x1p121f);
        if (mode == "procedural_reciprocal") scalar(0x16000, 0, 0x1p-121f);
        if (mode == "procedural_no_vertices") drop(0x1000000);
    } else if (mode == "interpolated" || mode == "interpolated_uv") {
        // LLVM 19 gfx1030, tests/gpu/interpolation.s
        constexpr Word entry[]{
            0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
            0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
            0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
            0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
            0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
        };
        std::memcpy(bytes(0x300060000).data(), entry, sizeof(entry));
    } else if (mode.starts_with("filter_")) {
        set_filter_submission(c, mode == "filter_y" ? FilterAxis::vertical : FilterAxis::horizontal);
        if (mode == "filter_missing")
            std::erase_if(c.resources, [](const auto& r){ return r.address == 0x15584; });
        if (mode == "filter_nan") std::ranges::fill(bytes(0x15584), 0xff);
        if (mode == "filter_corrupt") bytes(0x300040000)[12] ^= 4;
    } else if (mode.starts_with("alpha")) {
        set_alpha_submission(c);
        if (mode == "alpha_bad_sampler") set(0x30000, 0x24, 0);
        if (mode == "alpha_bad_image") set(0x30000, 0x17, 0);
        if (mode == "alpha_unbound")
            for (Word index = 0x14; index < 0x1c; ++index) set(0x30000, index, 0);
        if (mode == "alpha_feedback") set(0x30000, 0x1c, 0x2001000);
        if (mode == "alpha_history" || mode == "alpha_overwrite") {
            // Rebind the same program at the final draw. Slots 1 and 2
            // sample the two previous targets. Keep the streamed vertex view.
            auto& sh = bytes(0x36000);
            sh = bytes(0x30000);
            set(0x36000, 0x94, 0x11000);
            set(0x36000, 0x1c, 0x2001000);
            auto& words = c.commands.words;
            auto address = std::ranges::find(words, 0x36000);
            if (words.end()-address < 4 || address == words.begin() || address[-1] != 0xc0036300)
                throw std::runtime_error("missing SH packet");
            address[3] = sh.size()/8;
            set(0x37000, 0x191, 1);
            set(0x37000, 0x1b6, 1);
            if (mode == "alpha_overwrite") {
                // Repeat the second initial dispatch without releasing
                // the final draw. Only its third sampled slot uses this ID.
                constexpr size_t dispatch = 8 + 28;
                const std::vector<Word> overwrite(words.begin()+dispatch, words.begin()+dispatch+28);
                words.insert(words.end(), overwrite.begin(), overwrite.end());
            }
        }
    } else if (mode == "bad_parameters") std::ranges::fill(bytes(0x16000), 0);
    else if (mode.starts_with("mod_")) {
        if (mode == "mod_nan") scalar(0x16000, 0, NAN);
        else if (mode == "mod_tiny") scalar(0x16000, 0, 0x1p-121f);
        else if (mode == "mod_huge") scalar(0x16000, 0, 0x1p121f);
        else if (mode == "mod_frequency") scalar(0x16000, 4, INFINITY);
        else if (mode == "mod_phase") scalar(0x15570, 0, NAN);
        else if (mode == "mod_no_vertices") {
            drop(0x1000000);
            drop(0x15570);
            scalar(0x16000, 0, -1);
        } else if (mode == "mod_no_dimensions") {
            drop(0x14000);
            drop(0x16000);
            scalar(0x15570, 0, -2000);
        } else if (mode == "mod_uv") scalar(0x1000000, 5*32+12, -16.5f*180);
        else if (mode == "mod_edge" || mode == "mod_angle") {
            // Only the last active record reaches |V|=1/4. A 20-byte
            // stride would miss it. Ignore the nonfinite padding lane.
            for (size_t i = 0; i < 6; ++i) {
                scalar(0x1000000, i*32+12, i == 5 ? -45 : 0);
                scalar(0x1000000, i*32+20, NAN);
            }
            scalar(0x16000, 4, -6000);
            // Consecutive binary32 phases straddle 512*pi - 1500.
            constexpr float edge = float(512*std::numbers::pi - 1500);
            static_assert(edge < 512*std::numbers::pi - 1500);
            scalar(0x15570, 0, mode == "mod_edge" ? -edge : std::nextafter(-edge, -INFINITY));
        } else return 1;
    } else if (mode == "replay" || mode == "second_mask" || mode == "second_shader") {
        c.queue_id = 17;
        c.sequence = 93;
        if (mode == "second_mask") set(0x34000, 0x8f, 14);
        if (mode == "second_shader") bytes(0x300060000)[42 * sizeof(Word)] ^= 1;
    } else if (mode == "frame" || mode == "frame_tagged") {
        // Red top-left rectangle over translucent blue. Changing only the
        // origin field cannot turn this generated control into live evidence.
        set(0x37000, 0x95, (71u << 16) | 137u);
        std::ranges::replace(c.commands.words, 0xffff0000u, 0x7fff0000u);
        if (mode == "frame_tagged") c.origin = Origin::live;
    } else if (mode == "fill_overflow") {
        // First destination ends above the 48-bit address limit.
        c.commands.words.at(23) = 0xfffffffc;
        c.commands.words.at(24) = 0x0010ffff;
    } else if (mode == "masked_uv" || mode == "masked_nan" || mode == "masked_padding") {
        // Only draw 3 fetches this record (12 at base 24). Its twelve
        // padding bytes are outside both vertex attributes.
        scalar(0x2000000, 35*32 + (mode == "masked_padding" ? 20 : 12),
               mode == "masked_uv" ? 17*180 : NAN);
    } else if (mode == "invalid_vertex") bytes(0x300020000)[0] ^= 1;
    else if (mode == "partial_mask") c = observed_fixture(false,14);
    else if (mode == "invalid_mask") c = observed_fixture(false,15,14);
    else return 1;
    if (mode == "color_uv" || mode == "procedural_uv" || mode == "filter_uv" || mode == "alpha_uv")
        scalar(0x1000000, 5*32+12, 17*180);
    if (mode == "interpolated_uv") scalar(0x2000000, 23*32+12, -17*180);
    if (mode == "color_vertex") scalar(0x1000000, 5*32, INFINITY);
    const auto packed = encode_submission(c);
    std::cout.write(reinterpret_cast<const char*>(packed.data()), packed.size());
    return std::cout.flush() ? 0 : 1;
}
