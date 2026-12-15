#pragma once
#include "runtime/agc_tables.hpp"

#include <algorithm>
#include <stdexcept>

inline void test_agc_tables() {
    using namespace ps5;
    constexpr uint64_t base = 0x100020000ull, end = base + 49152;
    constexpr uint64_t cx = end - 4096, sh = end - 8192, uc = end - 12288;
    auto engine = cpu::unicorn();
    engine->map(base, end - base, 6);
    engine->protect_data(base, 16384, 6);
    gpu::SubmissionCapture original{gpu::Origin::generated, 1, 1, 0x4000};
    original.commands = {base, {
        0xc0001200, 4,
        0xc0039f00, uint32_t(cx), 1, 0x80000000, 1,
        0xc0036300, uint32_t(sh), 1, 0x80000000, 2,
        0xc0036400, uint32_t(uc), 1, 0x80000000, 512,
        0xc0036300, uint32_t(sh), 1, 0x80000000, 2,
        0xc004105c, 1, 0, 1, 0xc0039f00, 0 // Opaque flip payload, not a table.
    }};
    auto reject = [&](gpu::SubmissionCapture capture, uint64_t begin, uint64_t top) {
        const auto before = capture;
        std::vector<gpu::BufferRange> shaders{{0x1111, 7}};
        if (runtime::capture_agc_tables(*engine, capture, begin, top, &shaders) ||
            capture != before || shaders.size() != 1 || shaders[0].address != 0x1111 || shaders[0].bytes != 7)
            throw std::runtime_error("unsupported table capture changed the original snapshot");
    };
    reject(original, uc, end); // CPU-only tables.
    engine->protect_data(base + 16384, end - base - 16384, 6);
    reject(original, uc + 4, end);
    reject(original, base + 4, end); // Tail overlaps the submitted words.
    reject(original, uc, end - 4);
    reject(original, end, uc);
    for (auto [index, word] : std::array<std::array<uint32_t, 2>, 11>{{
             {2, 0xc0039f01}, {7, 0xc0026300}, {8, uint32_t(cx)}, {9, 0},
             {10, 0}, {11, 0}, {13, uint32_t(uc + 4)}, {16, 513},
             {21, 1}, {22, 0xc005105c}, {22, 0x80000000}}}) {
        auto bad = original;
        bad.commands.words[index] = word;
        reject(bad, uc, end);
    }
    const std::vector<uint8_t> context(8, 0x42), shader(16, 0x51), config(4096, 0x67);
    engine->write(cx, context);
    engine->write(sh, shader);
    engine->write(uc, config);
    auto capture = original;
    std::vector<gpu::BufferRange> shaders;
    if (!runtime::capture_agc_tables(*engine, capture, uc, end, &shaders) ||
        shaders.size() != 1 || shaders[0].address != sh || shaders[0].bytes != shader.size())
        throw std::runtime_error("missing indirect shader range");
    // Each post-draw restart begins immediately after the frozen range.
    // Replaying a previous packet must reuse the same snapshot.
    auto split = original;
    split.commands.words.insert(split.commands.words.end(), {
        0xc0012d00, 6, 2,
        0xc0039f00, uint32_t(cx + 8), 1, 0x80000000, 3,
        0xc0036300, uint32_t(sh + 16), 1, 0x80000000, 510,
        0xc0036300, uint32_t(sh), 1, 0x80000000, 2});
    const std::vector<uint8_t> more_context(24, 0x71), more_shader(4080, 0x72);
    engine->write(cx + 8, more_context);
    engine->write(sh + 16, more_shader);
    auto complete = split;
    if (!runtime::capture_agc_tables(*engine, complete, uc, end, &shaders) ||
        shaders.size() != 2 || shaders[0].address != sh || shaders[0].bytes != 16 ||
        shaders[1].address != sh + 16 || shaders[1].bytes != 4080)
        throw std::runtime_error("missing restarted tables");
    auto expected = split;
    expected.resources = {{cx, context}, {cx + 8, more_context}, {sh, shader},
                          {sh + 16, more_shader}, {uc, config}};
    if (complete != expected || gpu::decode_submission(gpu::encode_submission(complete)) != expected)
        throw std::runtime_error("restarted packet snapshots changed");
    for (auto [index, value] : std::array<std::array<uint32_t, 2>, 7>{{
             {32, uint32_t(cx + 16)}, {32, uint32_t(cx + 4)}, {35, 512},
             {37, uint32_t(sh + 8)}, {40, 511}, {42, uint32_t(sh + 16)}, {45, 1}}}) {
        auto bad = split;
        bad.commands.words.at(index) = value;
        reject(bad, uc, end);
    }
    // A sixteen-pair target update outgrows the six pairs remaining
    // in the initial page. Three descriptor blocks separate the pages.
    constexpr auto next = uc - 3 * 512 - 4096;
    auto relocated = original;
    auto& words = relocated.commands.words;
    words[6] = 412;
    words.insert(words.end(), {
        0xc0012d00, 12, 2,
        0xc0039f00, uint32_t(cx + 412 * 8), 1, 0x80000000, 94,
        0xc0039f00, uint32_t(next), 1, 0x80000000, 16,
        0xc0039f00, uint32_t(next + 128), 1, 0x80000000, 2,
        0xc0039f00, uint32_t(next), 1, 0x80000000, 16});
    const std::vector<uint8_t> first(412 * 8, 0x12), last(94 * 8, 0x13);
    const std::vector<uint8_t> target(128, 0x14), continuation(16, 0x15);
    engine->write(cx, first);
    engine->write(cx + first.size(), last);
    engine->write(next, target);
    engine->write(next + target.size(), continuation);
    auto snapshot = relocated;
    if (!runtime::capture_agc_tables(*engine, snapshot, next, end, &shaders))
        throw std::runtime_error("missing relocated context");
    auto relocated_expected = relocated;
    relocated_expected.resources = {{cx, first}, {cx + first.size(), last},
                                    {sh, shader}, {uc, config},
                                    {next, target}, {next + target.size(), continuation}};
    if (snapshot != relocated_expected || shaders.size() != 1 || shaders.front().address != sh ||
        gpu::decode_submission(gpu::encode_submission(snapshot)) != relocated_expected)
        throw std::runtime_error("relocated context snapshot changed");
    reject(relocated, next + 4, end);
    for (auto [index, value] : std::array<std::array<uint32_t, 2>, 9>{{
             {35, 93}, {35, 95}, {36, 0xc0036300}, {37, uint32_t(next + 8)},
             {37, uint32_t(next + 4096)}, {40, 15}, {42, uint32_t(next + 120)},
             {45, 497}, {50, 17}}}) {
        auto bad = relocated;
        bad.commands.words.at(index) = value;
        reject(bad, next, end);
    }
    auto stale = relocated;
    stale.commands.words.insert(stale.commands.words.end(), {
        0xc0039f00, uint32_t(end - 48), 1, 0x80000000, 1});
    reject(stale, next, end);
    // A duplicate of an earlier packet is still legal after relocation.
    auto duplicate = relocated;
    duplicate.commands.words.insert(duplicate.commands.words.end(), {
        0xc0039f00, uint32_t(cx), 1, 0x80000000, 412});
    if (!runtime::capture_agc_tables(*engine, duplicate, next, end) ||
        duplicate.resources != snapshot.resources)
        throw std::runtime_error("previous page identity lost");
    auto cross = relocated;
    auto& extra = cross.commands.words;
    extra.insert(extra.end(), {
        0xc0039f00, uint32_t(next + 144), 1, 0x80000000, 494});
    auto full_page = cross;
    if (!runtime::capture_agc_tables(*engine, full_page, next, end) ||
        full_page.resources.back().bytes.size() != 494 * 8)
        throw std::runtime_error("missing final context extent");
    extra.insert(extra.end(), {
        0xc0039f00, uint32_t(next + 4096), 1, 0x80000000, 1});
    reject(cross, next, end);
    auto unallocated = relocated;
    unallocated.commands.words.at(37) = uint32_t(next - 8);
    reject(unallocated, next - 8, end);
    // A later allocation can move the tail without moving either page.
    // Resolve relative to top even when the tail has moved again.
    auto later = relocated;
    if (!runtime::capture_agc_tables(*engine, later, next - 512, end) ||
        later.resources != snapshot.resources)
        throw std::runtime_error("later allocation moved the context page");
    auto borrowed = relocated;
    borrowed.commands.words.at(37) = uint32_t(next - 512);
    reject(borrowed, next - 512, end);
    auto out_of_order = relocated;
    auto& reordered = out_of_order.commands.words;
    std::swap_ranges(reordered.begin() + 31, reordered.begin() + 36, reordered.begin() + 36);
    reject(out_of_order, next, end);
    auto fake_page = relocated;
    fake_page.commands.words.at(38) = 0;
    reject(fake_page, next, end);
    auto late_error = relocated;
    late_error.commands.words.push_back(0xc0039f00);
    reject(late_error, next, end);
    // The interpolant packet cannot fit in the last 27 pairs of the
    // surface page. Its new page follows a fourth descriptor allocation.
    constexpr auto page = end - 0x5800;
    static_assert(page + 4096 + 512 == next);
    auto mapped = relocated;
    auto cx_packet = [](gpu::SubmissionCapture& input, uint64_t address, uint32_t count) {
        auto& data = input.commands.words;
        const auto offset = data.size();
        data.insert(data.end(), {0xc0039f00, uint32_t(address), uint32_t(address >> 32), 0x80000000, count});
        return offset;
    };
    const auto body = cx_packet(mapped, next + 18 * 8, 440);
    const auto closing = cx_packet(mapped, next + 458 * 8, 27);
    const auto fresh = cx_packet(mapped, page, 32);
    const std::vector<uint8_t> prior(440 * 8, 0x21), closing_pairs(27 * 8, 0x22);
    const std::vector<uint8_t> initial(32 * 8, 0x23), state(3 * 8, 0x24), sampled(62 * 8, 0x25);
    engine->write(next + 18 * 8, prior);
    engine->write(next + 458 * 8, closing_pairs);
    engine->write(page, initial);
    engine->write(page + initial.size(), state);
    engine->write(page + 35 * 8, sampled);
    auto published = mapped;
    auto expected_pages = relocated_expected.resources;
    expected_pages.push_back({next + 18 * 8, prior});
    expected_pages.push_back({next + 458 * 8, closing_pairs});
    expected_pages.push_back({page, initial});
    if (!runtime::capture_agc_tables(*engine, published, page, end, &shaders) ||
        published.resources != expected_pages || shaders.size() != 1 || shaders.front().address != sh ||
        gpu::decode_submission(gpu::encode_submission(published)) != published)
        throw std::runtime_error("missing interpolant page");
    reject(mapped, page + 4, end);
    for (auto [at, value] : std::array<std::pair<size_t, uint32_t>, 9>{{
             {closing + 4, 26}, {closing + 4, 28}, {fresh + 4, 31},
             {fresh + 1, uint32_t(page + 8)}, {fresh + 1, uint32_t(page - 512)},
             {fresh + 1, uint32_t(page + 4096)}, {fresh + 2, 0},
             {fresh, 0xc0036300}, {fresh, 0xc0036400}}}) {
        auto bad = mapped;
        bad.commands.words.at(at) = value;
        reject(bad, page - 512, end);
    }
    auto fragmented = mapped;
    fragmented.commands.words[closing + 4] = 26;
    fragmented.commands.words.insert(fragmented.commands.words.begin() + fresh,
        {0xc0039f00, uint32_t(next + 484 * 8), 1, 0x80000000, 1});
    reject(fragmented, page, end);
    auto wrong_split = mapped;
    auto& wrong_words = wrong_split.commands.words;
    ++wrong_words[body + 4];
    wrong_words[closing + 1] += 8;
    --wrong_words[closing + 4];
    reject(wrong_split, page, end); // Same 485 pairs, different final packet.
    auto premature = relocated;
    cx_packet(premature, page, 32);
    reject(premature, page, end);
    // Three state pairs join the first packet before the sampled pass.
    // An older packet from either frozen page can be referenced again.
    auto resumed = mapped;
    resumed.commands.words[fresh + 4] = 35;
    cx_packet(resumed, page + 35 * 8, 62);
    cx_packet(resumed, cx, 412);
    cx_packet(resumed, next + 458 * 8, 27);
    cx_packet(resumed, page, 35);
    auto replayed = resumed;
    expected_pages.back().bytes.insert(expected_pages.back().bytes.end(), state.begin(), state.end());
    expected_pages.push_back({page + 35 * 8, sampled});
    if (!runtime::capture_agc_tables(*engine, replayed, page - 13 * 512, end) ||
        replayed.resources != expected_pages || gpu::decode_submission(gpu::encode_submission(replayed)) != replayed)
        throw std::runtime_error("post-relocation packet boundaries changed");
    for (auto address : {cx + 506 * 8, next + 485 * 8, next + 458 * 8, page, page + 96 * 8,
                         page + 98 * 8, page - 512}) {
        auto bad = resumed;
        cx_packet(bad, address, 1);
        reject(bad, page - 512, end);
    }
    auto overflow = resumed;
    cx_packet(overflow, page + 97 * 8, 416);
    reject(overflow, page, end);
    overflow.commands.words.back() = 415;
    auto filled = overflow;
    if (!runtime::capture_agc_tables(*engine, filled, page, end) ||
        filled.resources.back().address != page + 97 * 8 || filled.resources.back().bytes.size() != 415 * 8)
        throw std::runtime_error("final interpolant page pair rejected");
    cx_packet(overflow, page + 4096, 1);
    reject(overflow, page, end);
    // The static draw ends at pair 478. Its successor consumes 27
    // entries before the interpolants outgrow the seven remaining slots.
    constexpr auto newest = end - 0x8400;
    static_assert(newest + 4096 == page - 14 * 512);
    auto after_static = resumed;
    const auto viewport = cx_packet(after_static, page + 97 * 8, 171);
    const auto draw = cx_packet(after_static, page + 268 * 8, 210);
    const auto close = cx_packet(after_static, page + 478 * 8, 27);
    const auto open = cx_packet(after_static, newest, 32);
    const auto follow = cx_packet(after_static, newest + 32 * 8, 3);
    auto expected_static = expected_pages;
    for (auto index : {viewport, draw, close, open, follow}) {
        const auto& input = after_static.commands.words;
        const auto address = uint64_t(input[index + 1]) | uint64_t(input[index + 2]) << 32;
        const std::vector<uint8_t> contents(input[index + 4] * 8, uint8_t(index));
        engine->write(address, contents);
        expected_static.push_back({address, contents});
    }
    auto captured = after_static;
    if (!runtime::capture_agc_tables(*engine, captured, newest, end, &shaders) ||
        captured.resources != expected_static || shaders.size() != 1 || shaders[0].address != sh ||
        shaders[0].bytes != shader.size() || gpu::decode_submission(gpu::encode_submission(captured)) != captured)
        throw std::runtime_error("static draw relocation changed captured ranges");
    reject(after_static, newest + 4, end);
    for (auto [index, value] : std::array<std::pair<size_t, uint32_t>, 10>{{
             {close + 4, 26}, {close + 4, 28}, {open, 0xc0036300}, {open, 0xc0036400},
             {open + 1, uint32_t(newest + 8)}, {open + 1, uint32_t(newest + 512)},
             {open + 1, uint32_t(newest - 512)}, {open + 2, 0},
             {follow + 1, uint32_t(newest + 31 * 8)}, {follow + 4, 481}}}) {
        auto bad = after_static;
        bad.commands.words.at(index) = value;
        reject(bad, newest - 512, end);
    }
    auto full_static = after_static;
    full_static.commands.words[follow + 4] = 480;
    if (!runtime::capture_agc_tables(*engine, full_static, newest, end) ||
        full_static.resources.back().address != newest + 32 * 8 ||
        full_static.resources.back().bytes.size() != 480 * 8)
        throw std::runtime_error("last CX pair on static page rejected");
    auto short_open = after_static;
    short_open.commands.words.resize(follow);
    short_open.commands.words[open + 4] = 31;
    reject(short_open, newest, end);
    auto wrong_close = after_static;
    ++wrong_close.commands.words[draw + 4];
    wrong_close.commands.words[close + 1] += 8;
    --wrong_close.commands.words[close + 4];
    reject(wrong_close, newest, end);
    auto pieces = after_static;
    pieces.commands.words[close + 4] = 26;
    pieces.commands.words.insert(pieces.commands.words.begin() + open,
        {0xc0039f00, uint32_t(page + 504 * 8), 1, 0x80000000, 1});
    reject(pieces, newest, end);
    auto skipped = resumed;
    cx_packet(skipped, newest, 32);
    reject(skipped, newest, end);
    for (auto address : {page + 505 * 8, next + 485 * 8, cx + 506 * 8, newest, newest - 512}) {
        auto bad = after_static;
        cx_packet(bad, address, 1);
        reject(bad, newest - 512, end);
    }
    auto repeated = after_static;
    cx_packet(repeated, page + 478 * 8, 27);
    cx_packet(repeated, newest, 32);
    cx_packet(repeated, next + 458 * 8, 27);
    cx_packet(repeated, cx, 412);
    if (!runtime::capture_agc_tables(*engine, repeated, newest - 512, end) ||
        repeated.resources != expected_static)
        throw std::runtime_error("frozen CX identities changed after static draw");
    engine->write(newest, std::array<uint8_t, 1>{0});
    if (captured.resources != expected_static) throw std::runtime_error("new CX page was borrowed");

    engine->write(page + 97 * 8 - 1, std::array<uint8_t, 1>{0});
    if (replayed.resources != expected_pages)
        throw std::runtime_error("interpolant page was borrowed");

    engine->write(next, std::array<uint8_t, 1>{0});
    if (snapshot != relocated_expected) throw std::runtime_error("relocated page was borrowed");
    // Count unique extents only. A late failure must not retain the
    // earlier snapshots or clear the caller's shader range output.
    auto many = original;
    many.commands.words.clear();
    auto append = [&](size_t index) {
        auto& words = many.commands.words;
        words.insert(words.end(), {0xc0036400, uint32_t(uc + index * 8), 1, 0x80000000, 1});
    };
    for (size_t i = 0; i < gpu::max_submission_resources; ++i) append(i);
    append(0);
    auto at_limit = many;
    if (!runtime::capture_agc_tables(*engine, at_limit, uc, end, &shaders) ||
        at_limit.resources.size() != gpu::max_submission_resources || !shaders.empty())
        throw std::runtime_error("repeated packet charged against resource limit");
    append(gpu::max_submission_resources);
    reject(many, uc, end);

    engine->write(sh, std::array<uint8_t, 1>{0}); // Snapshots must survive guest reuse.
    original.resources = {{cx, context}, {sh, shader}, {uc, config}};
    if (capture != original || gpu::decode_submission(gpu::encode_submission(capture)) != original)
        throw std::runtime_error("wrong indirect table extents or contents");
    reject(capture, uc, end); // Only command-only snapshots may be extended.
}
