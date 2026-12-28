#include "scoped_indexed_raster_queue.hpp"
#include "scoped_indexed_raster.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("indexed raster assertion " + std::to_string(line));
}

void reject(std::string_view reason, auto action, int line = __builtin_LINE()) {
    try { action(); }
    catch (const gpu::Error& error) {
        check(reason == error.reason,line);
        return;
    }
    check(false,line);
}

gpu::SubmissionCapture submission(uint32_t sequence, std::vector<uint32_t> words) {
    return {.origin=gpu::Origin::live, .queue_id=1, .sequence=sequence, .submit_pc=0x4000,
            .commands={0x10000,std::move(words)}};
}

void table(gpu::SubmissionCapture& c, uint64_t address, std::vector<uint32_t> words) {
    auto& r = c.resources.emplace_back();
    r.address = address;
    r.bytes.resize(words.size()*4);
    std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
}
}

int main() try {
    // Apply direct and indirect CX in issue order. SH and UC can name
    // identical offsets and even contain header-shaped data.
    auto setup = submission(1,{
        0xc0036900,0x203,0x10,0x01080000,0x240,
        0xc0039f00,0x20000,1,0x80000000,6,
        0xc0017600,0x8c,0xc0039f00,
        0xc0036400,0x30000,0,0x80000000,1,
        0xc0046900,0x10f,0x42000000,0x42000000,0xc1800000,0x41800000,
        0xc0016900,0x95,0x200030});
    table(setup,0x100020000ull,{0x205,0x242,0x205,0x246,0x2d5,0x02002000,
                               0x95,0x200020,0x318,0xdead,0x8e,15});
    table(setup,0x30000,{0x8c,0});
    const auto fresh = IndexedRasterQueue::initial();
    auto queue = fresh.pending(setup);
    check(fresh.inherited(setup).at(0x205) == 0);
    auto second = submission(2,{0xc0039f00,0,0,0x80000000,0,0xc0017600,0x8c,0});
    const auto& inherited = queue.inherited(second);
    check(!inherited.contains(0x318) && !inherited.contains(0x8e));
    IndexedPassBindings pass{.draw=19,.index={.count=3},.cx={{0x8e,15},{0x8f,15},{0x1c5,4}},
                             .uc={{0x242,4}}};
    pass.cx.insert(initial_scissors.begin(),initial_scissors.end());
    const gpu::IndexedAttachment target{.width=64,.height=32};
    auto resolve = [&](const auto& cx) { return indexed_pass_raster(pass,target,cx); };
    const auto draw = resolve(inherited);
    check(draw.clockwise && draw.cull_back && draw.raster.width == 64 && draw.raster.height == 32 &&
          draw.raster.scissor_width == 48 && draw.raster.scissor_height == 32);
    pass.cx[0x205] = 0x240;
    pass.cx[0x95] = 0x200010;
    const auto local = resolve(inherited);
    check(!local.clockwise && !local.cull_back && local.raster.scissor_width == 16);
    pass.cx.erase(0x205);
    pass.cx.erase(0x95);

    const auto carried = queue.pending(second);
    auto third = submission(3,{0xc0033500,3,0,3,0,0xc0039f00,0x20000,0,0x80000000,1});
    table(third,0x20000,{0x30e,0});
    check(carried.inherited(third) == inherited);
    const auto pending = carried.pending(third);
    // A trailing restore affects only the successor. An unsupported
    // inherited sample mask must survive until overwritten or reset.
    check(resolve(carried.inherited(third)).clockwise);
    auto fourth = submission(4,{0xc0016900,0x81,0x80000001});
    reject("unsupported_indexed_raster",[&] { resolve(pending.inherited(fourth)); });
    pass.cx[0x30e] = UINT32_MAX;
    check(resolve(pending.inherited(fourth)).clockwise);
    const auto clipped = pending.pending(fourth);
    auto fifth = submission(5,{0xc0004600,0x407});
    reject("unsupported_indexed_raster",[&] { resolve(clipped.inherited(fifth)); });
    const auto resumed = IndexedRasterQueue::after_suspend(4);
    check(resumed.inherited(fifth) == fresh.inherited(setup));
    reject("invalid_indexed_raster_suspend",[] { IndexedRasterQueue::after_suspend(0); });

    constexpr auto unverified = "unverified_indexed_raster_queue";
    const IndexedRasterQueue unknown;
    reject(unverified,[&] { unknown.inherited(setup); });
    reject(unverified,[&] { queue.inherited(setup); });
    reject(unverified,[&] { fresh.inherited(second); });
    reject(unverified,[&] { pending.inherited(third); });
    auto wrong = second;
    wrong.queue_id = 2;
    reject(unverified,[&] { (void)queue.pending(wrong); });
    wrong = second;
    wrong.origin = gpu::Origin::generated;
    reject(unverified,[&] { (void)queue.pending(wrong); });
    wrong = second;
    wrong.sequence = 0;
    reject(unverified,[&] { (void)queue.pending(wrong); });

    constexpr auto unsupported = "unsupported_indexed_raster_history";
    auto invalid = [&](std::vector<uint32_t> words, std::string_view reason) {
        auto bad = submission(2,std::move(words));
        table(bad,0x20000,{0x205,0x240,0x400,1});
        reject(reason,[&] { (void)queue.pending(bad); });
        check(queue.inherited(second).at(0x205) == 0x246);
    };
    invalid({0xc0039f00,0x20000,0,0x80000000,2},unsupported);
    invalid({0xc0039f00,0x20000,0,0x80000000,3},"missing_range");
    invalid({0xc0039f00,0x20000,0,0,1},"unsupported_table");
    invalid({0xc0039f00,0x20000,0,0x80000000,0},"unsupported_table");
    invalid({0xc0026900,0x3ff,0,1},unsupported);
    invalid({0xc0016900,0x205,0x240,0xc0039f00},"truncated_packet");
    invalid({0xc0055000,0x40000000,0,0,0x20000,0,4},unsupported);
    invalid({0xc0001200,0},unsupported);
    invalid({0xc0023f00,0,0,0},unsupported);
    invalid({0xc0016901,0x205,0x246},unsupported);
    // No speculative inheritance through a missing or taken child.
    auto jump = submission(2,{0xc0022000,0x31100,0x20000,0,0xc0023f01,0x30000,0,0x0f200003,
                              0xc0022000,0x1100,0,0});
    reject("missing_range",[&] { (void)queue.pending(jump); });
    table(jump,0x20000,{0,1});
    table(jump,0x30000,{0xc0016900,0x205,0});
    reject(unsupported,[&] { (void)queue.pending(jump); });
    jump.resources.front().bytes.assign(8,0);
    const auto skipped = queue.pending(jump);
    check(skipped.inherited(third) == inherited);

    // Adjacent snapshots cannot jointly prove a single CX table.
    auto split = submission(2,{0xc0039f00,0x20000,0,0x80000000,2});
    table(split,0x20000,{0x205,0x240});
    table(split,0x20008,{0x30f,0});
    reject("missing_range",[&] { (void)queue.pending(split); });
    split.resources.back().address -= 4;
    reject("overlapping_submission_buffers",[&] { (void)queue.pending(split); });
    auto broken = second;
    broken.commands.words.pop_back();
    try {
        (void)queue.pending(broken);
        check(false);
    } catch (const gpu::Error& error) {
        check(error.offset == 5 && std::string_view(error.reason) == "truncated_packet");
    }
    return 0;
} catch (const gpu::Error& error) {
    std::cerr << error.reason << " at " << error.offset << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
