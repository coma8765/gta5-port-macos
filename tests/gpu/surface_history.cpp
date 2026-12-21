#include "gpu/surface_history.hpp"
#include "observed_fixture.hpp"

#include <iostream>
#include <source_location>
#include <string_view>

namespace {
using namespace ps5::gpu;
constexpr Address a = 0x200000000, b = a + 0x100000, c = b + 0x100000;
constexpr size_t size = 6*65536;
constexpr std::array<Word,4> solid{1,1,1,1}, mixed{1,1,2,1};
const auto left = rgba_tiles(a, 320, 180), right = rgba_tiles(b, 320, 180);
constexpr BufferExtent extent(Address address) { return {address, 16, size/16, size}; }
constexpr SyncEvent global(size_t offset) {
    return {SyncOp::acquire_global, offset, 256, (Address{1} << 48) - 512, 0, 0x320};
}

void check(bool value, std::source_location at = std::source_location::current()) {
    if (!value) {
        std::cerr << "check failed at " << at.line() << '\n';
        throw std::runtime_error("incorrect surface history");
    }
}

void reject(std::string_view reason, size_t offset, auto action) {
    try {
        action();
    } catch (const Error& e) {
        if (reason == e.reason && offset == e.offset) return;
        throw;
    }
    throw std::runtime_error("accepted invalid dependency");
}

void ping_pong() {
    SurfaceHistory history;
    const auto first = history.clear(extent(a), solid, 0);
    const auto second = history.clear(extent(b), solid, 1);
    check(first == SurfaceState{a, 1, SurfaceWriter::clear, 0});
    check(second == SurfaceState{b, 1, SurfaceWriter::clear, 1});
    reject("missing_batch_acquire", 2, [&]{ history.draw({left}, right, 2); });
    history.acquire(global(2));
    const auto forward = history.draw({left}, right, 3);
    check(forward.sampled[0] == first && forward.before == second);
    check(forward.after == SurfaceState{b, 2, SurfaceWriter::draw, 3});
    // The previous acquire cannot make a later render visible, even for
    // an unbound shader that only loads the attachment.
    reject("missing_batch_acquire", 4, [&]{ history.draw({right}, left, 4); });
    reject("missing_batch_acquire", 4, [&]{ history.draw({}, right, 4); });
    reject("surface_order", 2, [&]{ history.acquire(global(2)); });
    history.acquire(global(4));
    const auto reverse = history.draw({right}, left, 5);
    check(reverse.sampled[0] == forward.after && reverse.before == first);
    check(reverse.after == SurfaceState{a, 2, SurfaceWriter::draw, 5});
    reject("nonuniform_clear", 6, [&]{ history.clear(extent(a), mixed, 6); });
    const auto overwritten = history.clear(extent(a), solid, 6);
    check(overwritten == SurfaceState{a, 3, SurfaceWriter::clear, 6});
    reject("missing_batch_acquire", 7, [&]{ history.draw({left}, right, 7); });
    history.acquire(global(7));
    const auto again = history.draw({left}, right, 8);
    check(again.sampled[0] == overwritten && again.before == forward.after);
    check(again.after.version == 3 && forward.sampled[0] == first && forward.before == second);

    SurfaceHistory fresh;
    reject("missing_tiled_clear", 0, [&]{ fresh.draw({}, left, 0); });
    check(fresh.clear(extent(a), solid, 0) == first);
}

void coverage() {
    SurfaceHistory history;
    history.clear(extent(a), solid, 1);
    history.clear(extent(b), solid, 2);
    reject("unsupported_sync", 3, [&]{ history.acquire({SyncOp::acquire_range, 3, a, size}); });
    reject("buffer_overflow", 3, [&]{ history.acquire({SyncOp::acquire_global, 3, UINT64_MAX, 2}); });
    // The sampled image is visible. The final padded byte of the attachment
    // is missing. A separate acquire of just the tail cannot fix that.
    history.acquire({SyncOp::acquire_global, 3, a, b-a+size-1});
    history.acquire({SyncOp::acquire_global, 4, b+size-1, 1});
    reject("missing_batch_acquire", 5, [&]{ history.draw({left}, right, 5); });
    history.acquire({SyncOp::acquire_global, 5, b, size});
    reject("surface_feedback", 6, [&]{ history.draw({left}, left, 6); });
    reject("partial_fill_alias", 6, [&]{ history.clear(extent(a+16), solid, 6); });
    reject("partial_fill_alias", 6, [&]{ history.clear(extent(a-16), solid, 6); });
    reject("partial_surface_alias", 6, [&]{ history.draw({rgba_tiles(a+65536, 320, 180)}, right, 6); });
    reject("missing_tiled_clear", 6, [&]{ history.draw({left}, rgba_tiles(c, 320, 180), 6); });
    // A failed lookup of the target must not bind the sampled geometry.
    const auto changed = rgba_tiles(a, 300, 170);
    const auto valid = history.draw({changed}, right, 6);
    check(valid.sampled[0] && valid.sampled[0]->version == 1 && valid.before.version == 1);
    history.acquire(global(7));
    reject("incompatible_surface_view", 8, [&]{ history.draw({left}, right, 8); });
    reject("incompatible_surface_view", 8, [&]{ history.draw({}, left, 8); });
    auto forged = right;
    forged.size -= 16;
    reject("tiled_extent", 8, [&]{ history.draw({}, forged, 8); });
    const auto draw = history.draw({}, right, 8);
    check(!draw.sampled[0] && draw.before == valid.after);
}

void initial_attachments() {
    SurfaceHistory retained;
    retained.initial(left);
    retained.clear(extent(b), solid, 1);
    retained.acquire({SyncOp::acquire_global, 2, b, size});
    reject("missing_batch_acquire", 3, [&]{ retained.draw({left}, right, 3); });
    retained.acquire(global(3));
    for (auto offset : {4u, 6u}) {
        const auto draw = retained.draw({left}, right, offset);
        check(draw.sampled[0] == SurfaceState{a, 0, SurfaceWriter::initial, 0});
        check(draw.after.address == b && draw.after.writer == SurfaceWriter::draw);
        retained.acquire(global(offset + 1));
    }

    SurfaceHistory history;
    history.initial(left);
    reject("invalid_initial_attachment", 0, [&]{ history.initial(rgba_tiles(a + 65536, 320, 180)); });
    reject("missing_batch_acquire", 1, [&]{ history.draw({}, left, 1); });
    history.acquire({SyncOp::acquire_global, 1, a, size - 1});
    reject("missing_batch_acquire", 2, [&]{ history.draw({}, left, 2); });
    history.acquire({SyncOp::acquire_global, 2, a, size});
    const auto first = history.draw({}, left, 3);
    check(first.before == SurfaceState{a, 0, SurfaceWriter::initial, 0});
    check(first.after == SurfaceState{a, 1, SurfaceWriter::draw, 3});
    reject("invalid_initial_attachment", 0, [&]{ history.initial(right); });
    history.acquire({SyncOp::acquire_global, 4, a, size});
    const auto second = history.draw({}, left, 5);
    check(second.before == first.after && second.after.version == 2);
}

void three_sources() {
    SurfaceHistory history;
    const auto third = rgba_tiles(c, 320, 180);
    const auto target = rgba_tiles(c+size, 320, 180);
    const auto first_write = history.clear(extent(a), solid, 0);
    const auto second_write = history.clear(extent(b), solid, 1);
    history.clear(extent(target.address), solid, 2);
    history.acquire(global(3));
    const auto changed = rgba_tiles(a, 300, 170);
    reject("missing_tiled_clear", 4, [&]{ history.draw({left,right,third}, target, 4); });
    reject("surface_feedback", 4, [&]{ history.draw({left,right,target}, target, 4); });
    reject("incompatible_surface_view", 4, [&]{ history.draw({left,right,changed}, target, 4); });
    const auto third_write = history.clear(extent(c), solid, 4);
    reject("missing_batch_acquire", 5, [&]{ history.draw({left,right,third}, target, 5); });
    history.acquire(global(5));
    const auto all = history.draw({changed,right,third}, target, 6);
    check(all.sampled[0] == first_write && all.sampled[1] == second_write &&
          all.sampled[2] == third_write && all.after.version == 2);
    history.acquire(global(7));
    const auto duplicate = history.draw({target,std::nullopt,target}, right, 8);
    check(duplicate.sampled[0] == all.after && !duplicate.sampled[1] &&
          duplicate.sampled[2] == all.after);
}

void clears() {
    for (const auto bad : {BufferExtent{a,32,size/32,size}, BufferExtent{a,16,1,size},
                           BufferExtent{a,16,(size-16)/16,size-16}}) {
        SurfaceHistory history;
        history.clear(bad, solid, 0);
        history.acquire(global(1));
        reject("tiled_extent", 2, [&]{ history.draw({}, left, 2); });
    }
    SurfaceHistory history;
    history.clear(extent(a), mixed, 0);
    history.acquire(global(1));
    reject("nonuniform_clear", 2, [&]{ history.draw({}, left, 2); });
    history.clear(extent(a), mixed, 2);
    const auto last = history.clear(extent(a), solid, 3);
    check(last.version == 3);
    history.acquire(global(4));
    check(history.draw({}, left, 5).before == last);

    SurfaceHistory bounded;
    for (size_t i = 0; i < max_fill_steps; ++i)
        bounded.clear(extent(a + size*i), solid, i);
    reject("fill_batch_limit", max_fill_steps, [&]{
        bounded.clear(extent(a + size*max_fill_steps), solid, max_fill_steps);
    });
}

// Feed the same events the Metal adapter receives, without linking Metal.
void reduced() {
    const auto capture = decode_submission(encode_submission(observed_fixture()));
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                     capture.commands.address);
    SurfaceHistory history;
    std::optional<SurfaceState> source;
    size_t draws = 0;
    for (const auto& event : frame.events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            if (sync->kind == SyncOp::acquire_global) history.acquire(*sync);
            continue;
        }
        const auto& cmd = std::get<CommandEvent>(event);
        if (cmd.kind == CommandKind::dispatch) {
            const FillDispatch fill(cmd);
            // All four lanes match for each generated dispatch.
            const auto written = history.clear(fill.destination(), fill.payload(), cmd.offset);
            if (!source) source = written;
        } else {
            std::array<Word,8> image;
            std::array<Word,4> sampler;
            for (Word i = 0; i < 8; ++i) image[i] = cmd.require(0x2c0c+i);
            for (Word i = 0; i < 4; ++i) sampler[i] = cmd.require(0x2c14+i);
            const auto deps = history.draw({tiled_image(image, sampler)}, tiled_target(cmd), cmd.offset);
            check(deps.sampled[0] == source && deps.before.writer == SurfaceWriter::clear);
            check(deps.after.version == 2 && deps.after.offset == cmd.offset);
            source = deps.after;
            ++draws;
        }
    }
    check(draws == 3);
}
}

int main() try {
    ping_pong();
    coverage();
    initial_attachments();
    three_sources();
    clears();
    reduced();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
