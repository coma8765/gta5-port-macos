#include "gpu/metal/observed_batch.hpp"
#include "mixed_sequence.hpp"

#include <iostream>
#include <string_view>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Independent fixed-point oracle for color.s. The last quad samples
// (1/4,1/4) with scales (2,4), phase 0. U < V in scaled coordinates.
// ramp = fract(1/16 - (high ? 1/4 : 0)), delta = 1/2 - ramp.
// The stripe gain (3/4*abs(delta) + 1/8 + bias^2)*9/4 is exactly
// representable in half, including multiplication by every RGB lane.
Pixel expected(bool alternate, bool high) {
    const int delta16 = high ? -5 : 7;
    const int bias8 = high ? 2 : 1;
    const int gain256 = (3*std::abs(delta16) + 8 + bias8*bias8)*9;
    const Pixel color8 = alternate ? Pixel{4,2,1,8} : Pixel{1,2,4,8};
    Pixel previous = alternate ? Pixel{15,45,120,255} : Pixel{60,80,100,255};
    for (unsigned i = 0; i < 3; ++i) {
        const int addition = (255*gain256*color8[i] + 1024)/2048;
        previous[i] = std::min(255,previous[i]+addition);
    }
    return previous;
}

void dependencies(const SubmissionCapture& c, const ObservedBatch& batch) {
    const auto plan = draw_requirements(c);
    check(plan.draws.size() == 19 && batch.draw_count() == 19, "wrong draw count");
    const auto& inputs = plan.draws.back();
    const auto& vector = plan.ranges.at(inputs.color.value());
    check(vector.captured && vector.address == 0x154e0 && vector.size == 16 &&
          inputs.parameters && inputs.parameters == plan.draws[17].parameters &&
          inputs.phase && inputs.phase == plan.draws[17].phase && !inputs.filter_step,
          "wrong final scalar loads");
    for (size_t i = 0; i < 18; ++i) check(!plan.draws[i].color,"unexpected color load");
    const auto& last = batch.dependencies(18);
    const auto& layer = last.sampled[0];
    check(layer && *layer == batch.dependencies(3).sampled[0] &&
          layer->address == mixed_sequence::image(mixed_sequence::layer) &&
          layer->writer == SurfaceWriter::clear && layer->version == 1 &&
          !last.sampled[1] && !last.sampled[2], "wrong layer version");
    check(last.before == batch.dependencies(17).after &&
          last.before.address == mixed_sequence::image(mixed_sequence::output) &&
          last.before.version == 2 && last.after.version == 3 &&
          last.after.address == last.before.address && last.after.offset == inputs.offset,
          "wrong additive attachment history");
}

void trailing_clear() {
    using namespace mixed_sequence;
    const auto prefix = fixture(false,19);
    auto c = decode_submission(encode_submission(color_frame(false)));
    check(c.commands.words.size() > prefix.commands.words.size() &&
          std::equal(prefix.commands.words.begin(),prefix.commands.words.end(),c.commands.words.begin()),
          "changed 19-draw prefix");
    const FillBatch fills(c,FillScope::all);
    check(fills.dispatches() == 19 && fills.destinations() == 16, "missing final dispatch");
    const auto step = fills.step(18);
    check(step.prior_draws == 19 && step.slot == 15 && step.extent.address == image(trailing) &&
          step.extent.records == 24576 && step.extent.size == 24576*16 &&
          step.expected == std::array<Word,4>{}, "wrong trailing clear");
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address,r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({c.commands.words,memory},c.commands.address);
    check(frame.events.size() >= 2, "incomplete trailing sequence");
    const auto& barrier = std::get<SyncEvent>(frame.events[frame.events.size()-2]);
    const auto& dispatch = std::get<CommandEvent>(frame.events.back());
    check(barrier.kind == SyncOp::acquire_global && barrier.offset >= prefix.commands.words.size() &&
          dispatch.kind == CommandKind::dispatch && dispatch.offset == step.offset &&
          dispatch.offset > barrier.offset, "missing final acquire");
    const ObservedBatch batch(c);
    dependencies(c,batch);
    check(batch.image_count() == 11, "compute-only destination became a texture");

    auto reject = [](const SubmissionCapture& bad, std::string_view reason) {
        try {
            ObservedBatch accepted(bad);
        } catch (const Error& e) {
            if (e.reason != reason || e.draw_index || e.prior_draws != 19 ||
                e.offset != bad.commands.words.size()-5)
                throw;
            return;
        }
        throw std::runtime_error("accepted unsafe trailing overwrite");
    };
    // A nominally new ID inside the large grid would partially overwrite
    // that allocation even with a complete barrier.
    auto overlap = prefix;
    acquire(overlap);
    clear(overlap,grid+1,0);
    reject(overlap,"partial_fill_alias");
    // Independent writes need no release, so force a genuine hazard by
    // reusing the most recent draw's source or destination without one.
    for (auto slot : {layer,output}) {
        auto hazard = prefix;
        clear(hazard,slot,0);
        reject(hazard,"missing_batch_release");
    }
}

int frames(bool first) {
    BatchRenderer renderer;
    std::vector<uint8_t> out;
    uint64_t retained = 0;
    unsigned passes = 0;
    auto stats = [&] {
        const auto s = renderer.stats();
        check(retained && retained == s.retained_bytes && s.translations == 7 &&
              s.render_pipelines == 7 && s.compute_pipelines == 1 &&
              s.textures == 11 && s.buffers == 15, "cache growth");
        check(s.shader_hits == 7*(passes-1) && s.render_hits == 19*passes-7 &&
              s.compute_hits == 18*passes-1 && s.buffer_hits == 15*(passes-1) &&
              s.texture_hits == 11*(passes-1), "incorrect cache reuse");
    };
    for (unsigned i = 0; i < 5; ++i) {
        bool alternate = first != bool(i%2);
        auto capture = mixed_sequence::fixture(alternate,19);
        // Cross the threshold in the layer clear only, then restore it.
        // Both ordinary variants have alpha below 128.
        const bool high = i == 3;
        if (high) {
            const FillBatch fills(capture,FillScope::all);
            const auto layer = fills.step(12);
            check(layer.extent.address == mixed_sequence::image(mixed_sequence::layer) &&
                  layer.prior_draws == 3 && layer.offset >= 4, "wrong layer clear");
            std::fill_n(capture.commands.words.begin()+layer.offset-4,4,0xff000000u);
        }
        const auto c = decode_submission(encode_submission(capture));
        check(c == capture && c.origin == Origin::generated,"PS5S round trip");
        const ObservedBatch batch(c);
        dependencies(c,batch);
        if (int rc = batch.run(renderer,out)) return rc;
        if (++passes == 1) retained = renderer.stats().retained_bytes;
        stats();
        const auto pixel = expected(alternate,high);
        check(out.size() == 320*180*4, "wrong final extent");
        for (size_t offset = 0; offset < out.size(); offset += 4)
            check(std::equal(pixel.begin(),pixel.end(),out.data()+offset), "wrong additive pixel");
        if (i != 1) continue;

        const auto previous = out;
        auto& rgba = mixed_sequence::resource(capture,0x154e0).bytes;
        std::fill_n(rgba.begin()+12,4,0xff);
        try {
            ObservedBatch(capture).run(renderer,out);
            throw std::runtime_error("accepted invalid last vector");
        } catch (const Error& e) {
            if (std::string_view(e.reason) != "invalid_color_vector" || e.draw_index != 18 ||
                !e.stage || std::string_view(e.stage) != "fragment" || e.offset != 9) throw;
            check(out == previous,"rejected draw published pixels");
            stats();
        }
    }
    return 0;
}
}

int main() try {
    check(mixed_sequence::fixture() == mixed_sequence::fixture(false,18),"default prefix changed");
    trailing_clear();
    if (int rc = frames(false)) return rc;
    return frames(true);
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
