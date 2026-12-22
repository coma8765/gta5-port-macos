#include "observed_batch.hpp"
#include "observed_fixture.hpp"
#include "ordered_fixture.hpp"
#include "gpu/metal/ordered_frame.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected observed batch result");
}

static void reject(SubmissionCapture c, std::string_view reason) {
    try { ObservedBatch batch(c); }
    catch (const Error& e) { if (e.reason != reason) throw; return; }
    throw std::runtime_error("accepted malformed submission");
}

static void pixels(const std::vector<uint8_t>& rgba, Word expected) {
    check(rgba.size() == 320 * 180 * 4);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        Word pixel;
        std::memcpy(&pixel, rgba.data() + i, 4);
        check(pixel == expected);
    }
}

// V covers 0..180 in the first draw. Only the captured integer divisor
// changes how far through the modulation cycle that range travels.
static SubmissionCapture phase_fixture(Word divisor, float frequency, float phase) {
    auto capture = observed_fixture();
    auto replace = [&](Address address, auto values) {
        const auto it = std::ranges::find(capture.resources, address, &Resource::address);
        check(it != capture.resources.end() && it->bytes.size() == sizeof(values));
        std::memcpy(it->bytes.data(), values.data(), sizeof(values));
    };
    replace(0x14000, std::array<Word,2>{320, divisor});
    replace(0x16000, std::array<float,2>{0.125f, frequency});
    replace(0x15570, std::array<float,1>{phase});
    return decode_submission(encode_submission(capture));
}

static int phase_bounds(BatchRenderer& renderer, std::vector<uint8_t>& rgba) {
    const auto original = rgba;
    const auto translations = renderer.translations();
    const auto pipelines = renderer.pipelines();
    const auto allocations = renderer.allocations();
    auto unchanged = [&] {
        check(renderer.translations() == translations && renderer.pipelines() == pipelines);
        check(renderer.allocations() == allocations && rgba == original);
    };

    // With V <= 0.25, a frequency of 2000 reaches 500 radians.
    // The same scalar loads with a smaller divisor reach 2000 radians.
    const ObservedBatch quarter(phase_fixture(720, 2000, 0));
    if (int rc = quarter.run(renderer, rgba)) return rc;
    unchanged();
    auto reject_angle = [&](Word divisor, float frequency, float phase) {
        const ObservedBatch invalid(phase_fixture(divisor, frequency, phase));
        try {
            invalid.run(renderer, rgba);
        } catch (const Error& e) {
            if (std::string_view(e.reason) != "invalid_modulation_parameters") throw;
            unchanged();
            return;
        }
        throw std::runtime_error("accepted a phase outside the modulation domain");
    };
    reject_angle(180, 2000, 0);
    reject_angle(720, -2000, -1110);

    // A failed validation must leave the same renderer reusable.
    const ObservedBatch near_limit(phase_fixture(720, -2000, -1100));
    if (int rc = near_limit.run(renderer, rgba)) return rc;
    unchanged();
    return 0;
}

static void expect_failure(const SubmissionCapture& c, std::string_view reason, size_t index,
                           size_t offset, CommandKind kind = CommandKind::draw) {
    try {
        ObservedBatch batch(c);
    } catch (const Error& e) {
        const bool draw = kind == CommandKind::draw;
        if ((draw ? e.draw_index : e.prior_draws) != index || (draw ? e.prior_draws : e.draw_index) ||
            e.reason != reason || e.offset != offset ||
            e.word_address != c.commands.address + 4*offset) throw;
        return;
    }
    throw std::runtime_error("unexpected ordered batch success");
}

static void ordered_errors() {
    using ordered_fixture::Frame;
    Frame unsafe(1, 2, false);
    expect_failure(unsafe.capture, "missing_batch_release", 1, unsafe.dispatch, CommandKind::dispatch);
    // Both a sampled source and a written attachment remain in use.
    unsafe.capture.commands.words[unsafe.dispatch-8] = Word(ordered_fixture::b);
    expect_failure(unsafe.capture, "missing_batch_release", 1, unsafe.dispatch, CommandKind::dispatch);
    Frame independent(1, 2, true, true, true);
    check(ObservedBatch(independent.capture).image_count() == 2);
    Frame still_busy(1, 2, false, true, true);
    expect_failure(still_busy.capture, "missing_batch_release", 1, still_busy.dispatch, CommandKind::dispatch);
    Frame stale(1, 2, true, false);
    expect_failure(stale.capture, "missing_batch_acquire", 1, stale.middle);

    Frame f;
    auto c = f.capture;
    c.commands.words[f.dispatch-8] += 16;
    expect_failure(c, "partial_fill_alias", 1, f.dispatch, CommandKind::dispatch);
    // A later uniform dispatch must not hide the initial mixed payload.
    c = f.capture;
    c.commands.words[8+19] ^= 1;
    expect_failure(c, "nonuniform_clear", 0, f.first);
    // Nor may a later destination initialize the earlier sample.
    c = f.capture;
    c.commands.words[8+15] += 0x400000;
    expect_failure(c, "missing_tiled_clear", 0, f.first);
    c = f.capture;
    c.commands.words[f.dispatch-4] ^= 1;
    expect_failure(c, "nonuniform_clear", 1, f.dispatch, CommandKind::dispatch);

    constexpr Address shader = 0x300060000;
    c = f.capture;
    auto it = std::ranges::find(c.resources, shader, &Resource::address);
    check(it != c.resources.end());
    it->bytes[4*42] ^= 1;
    try {
        ObservedBatch invalid(c);
    } catch (const Error& e) {
        check(e.draw_index == 1 && e.offset == 42 && e.word_address == shader + 4*42 &&
              e.stage && std::string_view(e.stage) == "fragment");
        return;
    }
    throw std::runtime_error("accepted corrupted shader");
}

static void consecutive_attachment_draws() {
    using namespace ps5::gpu::metal;
    using ordered_fixture::a;
    using ordered_fixture::b;
    const ordered_fixture::Frame frame;
    auto duplicate = frame.capture;
    const auto& source = frame.capture.commands.words;
    auto& words = duplicate.commands.words;
    words.insert(words.end(), source.begin() + frame.last, source.begin() + frame.last + 3);
    const ReplayRegistration registration{1, 0, b, 320, 180, 1280};
    const auto samples = [&](const CommandEvent&, size_t draw, const FillBatch&, const ReplayWrites&) {
        SampledSurfaces result{};
        if (draw < 3) result[0] = rgba_tiles(draw == 1 ? b : a, 320, 180);
        return result;
    };
    // Resolve the same capture against a fresh registration each time.
    auto alternate = frame.capture;
    auto& packets = alternate.commands.words;
    packets[3] = 17;
    packets[4] = 2;
    packets.insert(packets.end(), {0xc0021018, 17, 0, 0});
    const ReplayRegistration third{17, 2, b, 320, 180, 1280};
    const OrderedFrameReplay accepted(alternate, third, samples);
    check(accepted.complete && accepted.flip_target.address == b &&
          accepted.flip_writer == accepted.draws.back().versions.after);
    auto reject_registration = [&](ReplayRegistration current, std::string_view reason) {
        try { OrderedFrameReplay invalid(alternate, current, samples); }
        catch (const Error& e) { if (e.reason != reason || e.offset != 2) throw; return; }
        throw std::runtime_error("accepted wrong flip registration");
    };
    auto wrong = third;
    wrong.slot = 1;
    reject_registration(wrong, "ordered_flip_registration_mismatch");
    wrong = third;
    wrong.handle = 1;
    reject_registration(wrong, "ordered_flip_registration_mismatch");
    wrong = third;
    wrong.address += 0x100000;
    reject_registration(wrong, "ordered_flip_target_not_rendered");
    packets[packets.size() - 3] = 1;
    reject_registration(third, "ordered_flip_registration_mismatch");

    const OrderedFrameReplay ordered(duplicate, registration, samples);
    check(ordered.draws.size() == 4 && ordered.draws[2].target == ordered.draws[3].target &&
          ordered.draws[3].versions.before == ordered.draws[2].versions.after &&
          ordered.flip_writer == ordered.draws[3].versions.after);

    auto reject_plan = [&](const auto& capture, std::string_view reason, size_t offset) {
        try { OrderedFrameReplay invalid(capture, registration, samples); }
        catch (const Error& e) { if (e.reason != reason || e.offset != offset) throw; return; }
        throw std::runtime_error("accepted invalid ordered attachment transition");
    };
    auto changed = frame.capture;
    auto& commands = changed.commands.words;
    const auto begin = commands.size();
    commands.insert(commands.end(), source.begin() + frame.middle - 15, source.begin() + frame.middle + 3);
    reject_plan(changed, "missing_batch_acquire", begin + 15);

    // The last draw did not sample A. An earlier draw still owns that read
    // until an acquire, so the fill cannot overwrite it here.
    const auto next_fill = words.size() + 23;
    words.insert(words.end(), source.begin() + frame.dispatch - 23, source.begin() + frame.dispatch + 5);
    reject_plan(duplicate, "missing_batch_release", next_fill);
}

static void offscreen_operations() {
    using namespace ps5::gpu::metal;
    using ordered_fixture::Frame;
    using ordered_fixture::a;
    using ordered_fixture::b;
    const auto samples = [](const CommandEvent&, size_t draw, const FillBatch&, const ReplayWrites&) {
        SampledSurfaces result{};
        result[0] = rgba_tiles(draw == 1 ? b : a, 320, 180);
        return result;
    };
    // Keep all command-relative scratch references at their original
    // addresses when taking the operation body without reset and flip.
    auto body = [](SubmissionCapture input, size_t skip = 8) {
        auto& commands = input.commands;
        commands.words.erase(commands.words.begin(), commands.words.begin() + skip);
        commands.address += skip * sizeof(Word);
        return input;
    };
    const Frame source;
    const auto capture = body(source.capture);
    const OrderedSubmissionReplay plan(capture, samples);
    check(plan.complete && plan.draws.size() == 3 && plan.groups.size() == 2 &&
          plan.fills.dispatches() == 3 && plan.groups[1].prior_draws == 1);
    const auto& middle = plan.draws[1].versions;
    check(middle.sampled[0] == plan.draws[0].versions.after &&
          middle.before == SurfaceState{a,2,SurfaceWriter::clear,source.dispatch-8} &&
          plan.draws[2].versions.sampled[0] == middle.after &&
          plan.final_writers.at(a) == middle.after && plan.final_writers.at(b) == plan.draws[2].versions.after);

    auto clears = capture;
    clears.commands.words.resize(56);
    const OrderedSubmissionReplay filled(clears, samples);
    check(filled.complete && filled.draws.empty() && filled.fills.dispatches() == 2 &&
          filled.final_writers.at(a).writer == SurfaceWriter::clear);

    // The next submission can reuse the two verified initial surfaces
    // without manufacturing any fill dispatches or presenting either.
    auto draw = body(source.capture, 64);
    draw.commands.words.resize(source.first + 3 - 64);
    const std::array initial{rgba_tiles(a, 320, 180), rgba_tiles(b, 320, 180)};
    const OrderedSubmissionReplay loaded(draw, samples, initial);
    check(loaded.complete && loaded.draws.size() == 1 && !loaded.fills.dispatches() &&
          loaded.draws[0].versions.before.writer == SurfaceWriter::initial);

    auto reject_offscreen = [&](const SubmissionCapture& input, std::string_view reason) {
        try { OrderedSubmissionReplay invalid(input, samples); }
        catch (const Error& e) { if (e.reason != reason) throw; return; }
        throw std::runtime_error("accepted invalid offscreen operations");
    };
    reject_offscreen(draw, "missing_tiled_clear");
    reject_offscreen(body(Frame(1,2,false).capture), "missing_batch_release");
    reject_offscreen(body(Frame(1,2,true,false).capture), "missing_batch_acquire");
    auto overlap = capture;
    overlap.commands.words[source.dispatch-16] += 16;
    reject_offscreen(overlap, "partial_fill_alias");
    auto flip = body(source.capture, 2);
    reject_offscreen(flip, "unsupported_operation");
    flip.commands.words[1] = 0;
    reject_offscreen(flip, "unsupported_operation");
    const ReplayRegistration registration{1, 0, b, 320, 180, 1280};
    auto reject_frame = [&](const SubmissionCapture& input, std::string_view reason) {
        try { OrderedFrameReplay invalid(input, registration, samples); }
        catch (const Error& e) { if (e.reason != reason) throw; return; }
        throw std::runtime_error("accepted invalid presentation");
    };
    reject_frame(capture, "unsupported_frame_reset");
    reject_frame(flip, "unsupported_frame_flip");
}

static int interleaved() {
    using namespace ordered_fixture;
    BatchRenderer renderer;
    std::vector<uint8_t> rgba;
    for (bool warm : {false, true}) {
        const Word initial = warm ? 0xff00ff00 : 0xff0000ff;
        const Word clear = warm ? 0xff00ffff : 0xffff0000;
        const ordered_fixture::Frame f(initial, clear);
        const ObservedBatch batch(decode_submission(encode_submission(f.capture)));
        check(batch.draw_count() == 3 && batch.image_count() == 2);
        const auto& first = batch.dependencies(0);
        const auto& middle = batch.dependencies(1);
        const auto& last = batch.dependencies(2);
        check(first.sampled[0] == SurfaceState{a,1,SurfaceWriter::clear,8+23});
        check(first.before == SurfaceState{b,1,SurfaceWriter::clear,8+28+23});
        check(first.after == SurfaceState{b,2,SurfaceWriter::draw,f.first});
        check(middle.sampled[0] == first.after && middle.before == SurfaceState{a,2,SurfaceWriter::clear,f.dispatch});
        check(middle.after == SurfaceState{a,3,SurfaceWriter::draw,f.middle});
        check(last.sampled[0] == middle.after && !last.sampled[1] && !last.sampled[2]);
        check(last.before == first.after && last.after == SurfaceState{b,3,SurfaceWriter::draw,f.last});
        if (int rc = batch.run(renderer, rgba)) return rc;
        check(rgba.size() == 320*180*4);
        for (size_t i = 0; i < 320*180; ++i) {
            Word pixel;
            std::memcpy(&pixel, rgba.data()+4*i, 4);
            check(pixel == (i % 320 < 160 ? initial : clear));
        }
        const auto stats = renderer.stats();
        check(stats.textures == 2 && stats.buffers == 2 && stats.translations == 2 &&
              stats.render_pipelines == 3 && stats.compute_pipelines == 1);
    }
    return 0;
}

int main(int argc, char** argv) try {
    using namespace std::chrono;
    const auto encoded = encode_submission(observed_fixture());
    if (argc == 2 && std::string_view(argv[1]) == "--fixture") {
        std::cout.write(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        return std::cout.flush() ? 0 : 1;
    }
    for (Address address : {0x12000,0x13000,0x14000,0x15570,0x16000}) {
        auto c = observed_fixture();
        std::erase_if(c.resources, [&](const auto& r){ return r.address == address; });
        reject(std::move(c), "missing_range");
    }
    // The last target starts blue. An unsupported mask must never allow
    // a full-channel red write, even after two valid draws.
    for (Word mask : {0u, 7u, 0x1fu}) {
        reject(observed_fixture(false, mask), "unsupported_color_mask");
        reject(observed_fixture(false, 15, mask), "unsupported_color_mask");
    }
    auto c = observed_fixture();
    auto& words = c.commands.words;
    const auto start = std::ranges::find(words, 0xc0004600u);
    const auto end = std::ranges::find(words, 0xc0036300u);
    check(start < end && end != words.end());
    words.erase(start,end);
    words.erase(std::ranges::find(words, 0xc0012d00u) + 3, words.end());
    reject(std::move(c), "missing_batch_acquire");
    c = observed_fixture();
    c.commands.words.insert(c.commands.words.end(), {0xc0031500,24576,1,1,0x61});
    expect_failure(c, "missing_fill_binding", 3, c.commands.words.size()-5, CommandKind::dispatch);
    ordered_errors();
    consecutive_attachment_draws();
    offscreen_operations();
    if (argc == 2 && std::string_view(argv[1]) == "--planning-only") return 0;
    if (int rc = interleaved()) return rc;

    // Source storage dies before the first encoder reads the batch.
    const ObservedBatch batch(decode_submission(encoded));
    check(batch.image_count() == 4 && batch.draw_count() == 3);
    BatchRenderer renderer;
    std::vector<uint8_t> rgba;
    std::vector<int64_t> warm;
    for (unsigned i = 0; i <= 20; ++i) {
        const auto begin = steady_clock::now();
        if (int rc = batch.run(renderer, rgba)) return rc;
        const auto us = duration_cast<microseconds>(steady_clock::now()-begin).count();
        if (!i) std::cout << "cold_us=" << us;
        else warm.push_back(us);
        pixels(rgba, 0xff0000ff);
        check(renderer.translations() == 2 && renderer.allocations() == 4 && renderer.pipelines() == 3);
    }
    std::ranges::sort(warm);
    std::cout << " warm_median_us=" << (warm[9]+warm[10])/2
              << " warm_p95_us=" << warm[18] << " pipelines=" << renderer.pipelines() << '\n';

    if (int rc = phase_bounds(renderer, rgba)) return rc;
    const ObservedBatch unbound(observed_fixture(true));
    check(!unbound.dependencies(2).sampled[0]);
    if (int rc = unbound.run(renderer, rgba)) return rc;
    pixels(rgba, 0);
    if (int rc = batch.run(renderer, rgba)) return rc;
    pixels(rgba, 0xff0000ff);
    check(renderer.translations() == 2);
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
}
