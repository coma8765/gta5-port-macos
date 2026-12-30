#include "checkpoint/archive.hpp"
#include "scoped_service_fixture.hpp"
#include "scoped_video.hpp"
#include "services/batch4.hpp"

using namespace ps5;
using namespace ps5::services;
namespace live = ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped video at " + std::to_string(line));
}
}

int main() {
    constexpr uint64_t page = 0x20000, end = page + 4096, high = 1ull << 32;
    constexpr uint32_t invalid = 0x80290001, address = 0x80290002, bad_handle = 0x8029000b;
    constexpr uint32_t bad_event = 0x8029000d, unsupported = 0x80290016, unknown = 0x8029001e;
    test::ServiceFixture engine;
    engine.map(page, 4096, 6);
    auto& memory = engine.memory();
    live::ScopedVideo video;
    live::QueueCompletion queue(3);
    ScopedMap mappings;
    auto call = [&](std::string_view id, cpu::Registers r) {
        return video.dispatch(engine, mappings, id, r, queue.flip_pending());
    };
    const auto& [configure, event, pending, supported, margins, peg, unpeg] = live::scoped_video_extra_nids;
    const auto& [output, close_port, status, unregister, wait] = live::scoped_video_nids;
    for (size_t i = 0; i < live::scoped_video_extra_nids.size(); ++i) {
        const auto id = live::scoped_video_extra_nids[i];
        const auto pc = live::traps + 2 * live::page + 0x610 + 2 * i;
        check(video.handles(pc, id) && !video.handles(pc + 1, id) && !video.handles(pc + 2, id));
    }
    auto closed = [&] {
        for (auto id : {configure, pending, supported, margins, peg, unpeg})
            check(call(id, {.rdi=1}) == bad_handle && call(id, {.rdi=UINT32_MAX}) == bad_handle);
    };
    closed();
    check(call(video_out_open_nid, {.rdi=255}) == 1);
    for (auto id : {configure, supported}) {
        check(call(id, {.rdi=2, .rsi=1, .rdx=end}) == bad_handle);
        check(call(id, {.rdi=1, .rsi=1, .rcx=high}) == invalid && call(id, {.rdi=1, .rsi=1, .r8=high}) == invalid);
        check(call(id, {.rdi=1, .rsi=high+1}) == unknown && call(id, {.rdi=1, .rsi=7}) == unsupported);
        check(call(id, {.rdi=1, .rsi=15}) == (id == configure ? unsupported : 0));
        const auto success = id == supported ? 1u : 0u;
        check(call(id, {.rdi=high+1, .rsi=1}) == success);
        std::array<uint32_t, 16> options{0x00ff0000, 0, 0, UINT32_MAX};
        const auto at = end - sizeof(options);
        check(scoped_io::put(memory, at, options));
        check(call(id, {.rdi=1, .rsi=1, .rdx=at}) == success);
        check(call(id, {.rdi=1, .rsi=1, .rdx=at+1}) == address);
        check(call(id, {.rdi=1, .rsi=1, .rdx=UINT64_MAX}) == address);
        check(scoped_io::put(memory, end-4, 1u) && call(id, {.rdi=1, .rsi=1, .rdx=at}) == invalid);
    }

    for (auto r : {cpu::Registers{.rdi=1, .rsi=high}, cpu::Registers{.rdi=1, .rdx=high}}) {
        try { call(peg, r); check(false); }
        catch (const std::runtime_error& error) { check(std::string_view(error.what()) == "unsupported_video_vrr_arguments"); }
    }
    check(!video.output_requests().pegged && !call(peg, {.rdi=1}) && !call(peg, {.rdi=1}));
    check(!call(margins, {.rdi=1, .rsi=high+42, .rdx=UINT32_MAX}));
    char file[] = "video-output-XXXXXX";
    const int fd = mkstemp(file);
    check(fd >= 0 && !close(fd) && !unlink(file));
    checkpoint::Archive{}.save(file, {}, [&](auto& ar) { ar(video); });
    live::ScopedVideo restored;
    checkpoint::Archive{}.load(file, {}, [&](auto& ar) { ar(restored); });
    check(!unlink(file));
    const auto& state = restored.output_requests();
    check(state.pegged && state.top == 42 && state.bottom == -1);
    check(!call(unpeg, {.rdi=1}) && !video.output_requests().pegged);
    check(!call(output, {.rdi=1, .rsi=page}));
    std::array<uint32_t, 12> report{};
    check(scoped_io::get(memory, page, report) && report == std::array<uint32_t, 12>{2, 1, 3});

    // A slot-zero ticket counts. A write-only submission or abandoned
    // ticket does not. The full flip status must agree with the short poll.
    auto poll = [&](uint32_t expected) {
        uint32_t count{};
        check(call(pending, {.rdi=1}) == expected && !call(status, {.rdi=1, .rsi=page}));
        check(scoped_io::get(memory, page+52, count) && count == expected);
    };
    poll(0);
    { auto write = queue.reserve(); poll(0); }
    { auto ticket = queue.reserve(0); poll(1); check(call(close_port, {.rdi=1}) == 0x80290009); }
    poll(0);
    auto ticket = queue.reserve(2);
    queue.publish(ticket, [&] { poll(1); });
    poll(0);

    // Read an actual retired flip through the same equeue used by the session.
    constexpr uint64_t at = end - 32;
    ScopedEqueue events;
    Counter clock;
    Batch4 batch;
    uint64_t eq{};
    check(!events.dispatch(scoped_equeue_nids[0], memory, {.rdi=page, .rsi=page+256}));
    check(scoped_io::get(memory, page, eq));
    auto display = [&](Batch4::Service id, cpu::Registers r) {
        return batch.display(id, memory, r, video, engine, mappings, clock, events);
    };
    check(!display(Batch4::AddFlip, {.rdi=eq, .rsi=1, .rdx=43}));
    check(!display(Batch4::SubmitFlip, {.rdi=1, .rsi=UINT32_MAX, .rdx=1}));
    poll(0);
    check(events.try_wait(memory, {.rdi=eq, .rsi=at, .rdx=1, .rcx=page+128}) == 0);
    check(!call(event, {.rdi=at}) && !events.can_resume(eq));
    check(!call(peg, {.rdi=1}) && !call(close_port, {.rdi=1}));
    batch.close_video(events);
    closed();
    check(!events.dispatch(scoped_equeue_nids[1], memory, {.rdi=eq}));
    for (uint64_t id : {0, 1, 2, 8, 16}) {
        check(scoped_io::put(memory, at, id) && call(event, {.rdi=at}) == id);
    }
    check(scoped_io::put(memory, at, high+1) && call(event, {.rdi=at}) == bad_event);
    check(scoped_io::put(memory, at, uint64_t{1}) && scoped_io::put(memory, at+8, int16_t{-14}));
    check(call(event, {.rdi=at}) == bad_event);
    for (auto p : std::array<uint64_t, 3>{0, at+1, UINT64_MAX}) check(call(event, {.rdi=p}) == address);
    check(call(video_out_open_nid, {.rdi=255}) == 1);
    check(!video.output_requests().pegged && !video.output_requests().top && !video.output_requests().bottom);
}
