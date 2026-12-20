#include "gpu/commands.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::gpu;

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void reject(std::string_view reason, auto&& action, const char* message) {
    try {
        action();
    } catch (const Error& error) {
        require(error.reason == reason, message);
        return;
    }
    throw std::runtime_error(message);
}

struct FrameFixture {
    std::vector<Word> words;
    std::array<Word, 2> uc_pair{};
    std::array<Snapshot, 1> snapshots{};

    FrameFixture(Word count, Word first) : uc_pair{0x24a, first} {
        constexpr Address table = 0x10000;
        snapshots[0] = {table, {reinterpret_cast<const uint8_t*>(uc_pair.data()), sizeof(uc_pair)}};
        words = {
            0xc0001200, 0,
            0xc004105c, 1, 0, 1, 0, 0,
            0xc0036400, uint32_t(table), uint32_t(table >> 32), 0x80000000, 1,
            0xc0012d00, count, 2};
    }
};

void test_generic_acceptance_and_default_isolation() {
    FrameFixture fixture(7, 0x123456);
    CommandReducer reducer;
    const auto frame = reducer.reduce_frame({fixture.words, fixture.snapshots}, 0x100000,
                                            FramePolicy::generic);
    require(frame.reset_state == 0 && frame.flip.handle == 1 && frame.flip.buffer == 0 &&
                frame.flip.mode == 1 && frame.events.size() == 1,
            "generic frame metadata or event count");
    const auto& draw = std::get<CommandEvent>(frame.events.back());
    require(draw.kind == CommandKind::draw && draw.count == 7 &&
                draw.first_vertex() == 0x123456 && draw.offset == 13,
            "generic first-vertex draw was not reduced");

    reject("unsupported_draw", [&] {
        CommandReducer{}.reduce_frame({fixture.words, fixture.snapshots}, 0x100000);
    }, "profiled default accepted generic draw range");
    FrameFixture valid_after_failure(3, 0);
    const auto recovered = reducer.reduce_frame({valid_after_failure.words, valid_after_failure.snapshots},
                                                0x100000, FramePolicy::generic);
    require(std::get<CommandEvent>(recovered.events.back()).first_vertex() == 0,
            "failed generic reduction leaked reducer state");
}

void test_flip_requests() {
    FrameFixture fixture(3, 0);
    auto& words = fixture.words;
    CommandReducer reducer;
    const auto decode = [&](FramePolicy policy = FramePolicy::generic) {
        return reducer.reduce_frame({words, fixture.snapshots}, 0x100000, policy);
    };
    words[3] = 17;
    reject("unsupported_frame_flip", [&] { decode(FramePolicy::profiled); },
           "profiled decoder accepted alternate port");
    words[4] = 2;
    const auto frame = decode();
    require(frame.flip.offset == 2 && frame.matches_flip_registration(17, 2) &&
                !frame.matches_flip_registration(1, 2) && !frame.matches_flip_registration(17, 0),
            "generic flip ignored selected registration");

    for (const auto [index, value] : std::array<std::pair<size_t, Word>, 6>{{
             {3, 0}, {3, UINT32_MAX}, {4, UINT32_MAX}, {5, 2}, {6, 1}, {7, 1}}}) {
        const auto saved = std::exchange(words[index], value);
        reject("unsupported_frame_flip", [&] { decode(); }, "malformed generic flip accepted");
        words[index] = saved;
    }
    words.erase(words.begin(), words.begin() + 2);
    words[1] = 8;
    words[2] = 1;
    const auto next = decode();
    require(next.flip.offset == 0 && next.matches_flip_registration(8, 1) &&
                !next.matches_flip_registration(17, 2), "resetless frame reused prior flip");
}

void test_geometry_skips_dispatch_events() {
    const auto capture = observed_fixture();
    const auto requirements = draw_detail::collect_geometry(capture);
    require(requirements.draws.size() == 3,
            "geometry collection treated dispatch events as draws");
}

void test_arithmetic_and_table_budget() {
    FrameFixture overflow(7, UINT32_MAX - 3);
    CommandReducer reducer;
    reject("unsupported_draw", [&] {
        reducer.reduce_frame({overflow.words, overflow.snapshots}, 0x100000,
                             FramePolicy::generic);
    }, "generic draw range overflow accepted");
    FrameFixture recovered(3, 0);
    const auto after_failure = reducer.reduce_frame({recovered.words, recovered.snapshots},
                                                    0x100000, FramePolicy::generic);
    require(std::get<CommandEvent>(after_failure.events.back()).first_vertex() == 0,
            "failed generic reduction leaked reducer state");

    FrameFixture over_budget((1u << 24) + 1, 0);
    reject("unsupported_draw", [&] {
        CommandReducer{}.reduce_frame({over_budget.words, over_budget.snapshots}, 0x100000,
                                       FramePolicy::generic);
    }, "generic vertex budget was not enforced");

    constexpr Word count = 0x3fff;
    constexpr size_t bytes = size_t(count) * 8;
    std::vector<std::vector<uint8_t>> storage(3, std::vector<uint8_t>(bytes));
    std::vector<Snapshot> snapshots;
    std::vector<Word> words;
    for (size_t i = 0; i < storage.size(); ++i) {
        const auto address = 0x20000ull + i * 0x20000;
        snapshots.push_back({address, storage[i]});
        words.insert(words.end(), {0xc0036400, uint32_t(address), uint32_t(address >> 32),
                                   0x80000000, count});
    }
    reject("table_limit", [&] { CommandReducer{}.reduce({words, snapshots}); },
           "table expansion budget was not enforced");
}

std::vector<Word> sync_frame(std::vector<Word> body) {
    std::vector<Word> words{0xc0001200, 0,
                            0xc004105c, 1, 0, 1, 0, 0};
    words.insert(words.end(), body.begin(), body.end());
    return words;
}

std::array<Word, 8> generic_release() {
    return {0xc0064900, 0x0422062f, 0x41030000, 0x56789ab8, 0x1234,
            0x55667788, 0x11223344, 0x01234567};
}

std::array<Word, 8> generic_acquire() {
    return {0xc0065800, 0x00000040, 0x00000123, 0x00000023, 0x00003456,
            0x00012345, 0x00003456, 0x0005e345};
}

std::array<Word, 7> payload(const std::array<Word, 8>& packet) {
    std::array<Word, 7> result{};
    std::copy_n(packet.begin() + 1, result.size(), result.begin());
    return result;
}

void test_generic_sync_metadata() {
    const auto release = generic_release();
    const auto acquire = generic_acquire();
    auto words = sync_frame(std::vector<Word>(release.begin(), release.end()));
    words.insert(words.end(), acquire.begin(), acquire.end());
    CommandReducer reducer;
    const auto frame = reducer.reduce_frame({words, {}}, 0x200000, FramePolicy::generic);
    require(frame.events.size() == 2, "generic standalone event count");
    const auto& release_event = std::get<SyncEvent>(frame.events[0]);
    require(release_event.kind == SyncOp::standalone_release &&
                release_event.address == 0x123456789ab8ull &&
                release_event.standalone_value == 0x1122334455667788ull &&
                release_event.action == release[1] && release_event.mask == release[2] &&
                release_event.standalone_words == payload(release),
            "generic release metadata or raw words");
    const auto& acquire_event = std::get<SyncEvent>(frame.events[1]);
    require(acquire_event.kind == SyncOp::standalone_acquire &&
                acquire_event.address == ((0x12345ull << 32) | 0x3456ull) << 8 &&
                acquire_event.bytes == ((0x23ull << 32) | 0x123ull) << 8 &&
                acquire_event.value == 0x3456 && acquire_event.mask == 0x5e345 &&
                acquire_event.action == 0x40 &&
                acquire_event.standalone_words == payload(acquire),
            "generic acquire metadata or raw words");

    reject("unsupported_sync", [&] {
        CommandReducer{}.reduce_frame({words, {}}, 0x200000);
    }, "profiled reducer accepted generic standalone packets");

    auto bad_release = release;
    bad_release[1] = (bad_release[1] & ~(0xfffu << 12)) | (0x100u << 12);
    auto bad_words = sync_frame(std::vector<Word>(bad_release.begin(), bad_release.end()));
    reject("invalid_standalone_release", [&] {
        CommandReducer{}.reduce_frame({bad_words, {}}, 0x200000, FramePolicy::generic);
    }, "generic release control normalization accepted");

    auto bad_interrupt = release;
    bad_interrupt[2] = 0x44030000; // interrupt 4 must carry zero address/value.
    bad_words = sync_frame(std::vector<Word>(bad_interrupt.begin(), bad_interrupt.end()));
    reject("invalid_standalone_release", [&] {
        CommandReducer{}.reduce_frame({bad_words, {}}, 0x200000, FramePolicy::generic);
    }, "generic release interrupt override accepted");

    auto bad_acquire = acquire;
    bad_acquire[1] |= 0x04000000; // whole-range bit without the required form.
    bad_words = sync_frame(std::vector<Word>(bad_acquire.begin(), bad_acquire.end()));
    reject("invalid_standalone_acquire", [&] {
        CommandReducer{}.reduce_frame({bad_words, {}}, 0x200000, FramePolicy::generic);
    }, "generic acquire reserved whole-range form accepted");

    auto bad_ds5 = release;
    bad_ds5[1] = 0xa1000000; // dataSelect=5, interrupt=1
    bad_ds5[2] = 0x56789ab9; // nonzero address remains misaligned
    bad_ds5[3] = 0x1234;
    bad_ds5[4] = 0xabcd;
    bad_ds5[5] = 0;
    bad_words = sync_frame(std::vector<Word>(bad_ds5.begin(), bad_ds5.end()));
    reject("invalid_standalone_release", [&] {
        CommandReducer{}.reduce_frame({bad_words, {}}, 0x200000, FramePolicy::generic);
    }, "generic DS5 misaligned address accepted");
}

void test_generic_rendering_wait_and_active_sync_isolation() {
    constexpr Word wait_header = 0xc0021018;
    const std::vector<Word> wait{wait_header, 0x12345678, 7, 0};
    auto words = sync_frame(wait);
    const auto frame = CommandReducer{}.reduce_frame({words, {}}, 0x240000,
                                                      FramePolicy::generic);
    require(frame.rendering_wait && frame.rendering_wait->offset == 8 &&
                frame.rendering_wait->handle == 0x12345678 &&
                frame.rendering_wait->index == 7 && frame.events.empty(),
            "generic terminal rendering wait metadata");

    auto bad = wait;
    bad.back() = 1;
    reject("invalid_rendering_wait", [&] {
        CommandReducer{}.reduce_frame({sync_frame(bad), {}}, 0x240000,
                                       FramePolicy::generic);
    }, "nonzero rendering-wait reserved word accepted");

    auto nonterminal = wait;
    const auto release = generic_release();
    nonterminal.insert(nonterminal.end(), release.begin(), release.end());
    reject("unsupported_operation", [&] {
        CommandReducer{}.reduce_frame({sync_frame(nonterminal), {}}, 0x240000,
                                       FramePolicy::generic);
    }, "nonterminal rendering wait was treated as terminal");

    auto duplicate = wait;
    duplicate.insert(duplicate.end(), wait.begin(), wait.end());
    reject("unsupported_operation", [&] {
        CommandReducer{}.reduce_frame({sync_frame(duplicate), {}}, 0x240000,
                                       FramePolicy::generic);
    }, "duplicate terminal rendering wait accepted");

    // A strict wait sequence puts SyncState in its active scratch phase; the
    // generic standalone packet must not bypass that strict decoder.
    const std::vector<Word> active_wait{0xc0004600, 0x410};
    auto active = active_wait;
    active.insert(active.end(), release.begin(), release.end());
    reject("unsupported_sync", [&] {
        CommandReducer{}.reduce_frame({sync_frame(active), {}}, 0x240000,
                                       FramePolicy::generic);
    }, "generic standalone packet bypassed active strict sync");
}

SubmissionCapture fragment_table_fixture() {
    constexpr Address table = 0x510000;
    constexpr Address entry = (0x56ull << 40) | (0x123450ull << 8);
    constexpr std::size_t selected_pairs = 600;
    std::vector<Word> pairs;
    pairs.reserve((selected_pairs + 2) * 2);
    pairs.insert(pairs.end(), {7, 0xdeadbeef}); // guard before the interior table
    pairs.insert(pairs.end(), {8, Word(entry >> 8), 9, Word(entry >> 40)});
    for (std::size_t i = 2; i < selected_pairs; ++i)
        pairs.insert(pairs.end(), {0, 0});
    pairs.insert(pairs.end(), {7, 0xcafebabe}); // guard after the interior table
    Resource resource{table, std::vector<uint8_t>(pairs.size() * sizeof(Word))};
    for (std::size_t i = 0; i < pairs.size(); ++i)
        for (unsigned byte = 0; byte < sizeof(Word); ++byte)
            resource.bytes[i * sizeof(Word) + byte] = uint8_t(pairs[i] >> (byte * 8));
    return {Origin::generated, 1, 1, 0x4000,
            {0x10000, {0xc0036300, uint32_t(table + 8), uint32_t((table + 8) >> 32),
                       0x80000000, uint32_t(selected_pairs), 0xc0012d00, 3, 2}},
            {}, {}, {std::move(resource)}};
}

void test_generic_fragment_table_containment() {
    const auto expected = fragment_resource::Binding{Word(0x123450), Word(0x56), 0};
    auto capture = fragment_table_fixture();
    const auto binding = fragment_resource::binding(capture, 0, FramePolicy::generic);
    require(binding.lo == expected.lo && binding.hi == expected.hi &&
                binding.entry() == expected.entry(),
            "generic contained fragment table binding");
    reject("invalid_fragment_table", [&] {
        fragment_resource::binding(capture, 0, FramePolicy::profiled);
    }, "profiled binding accepted a coalesced interior table");

    auto missing = capture;
    missing.commands.words[1] = 0x610000;
    reject("missing_range", [&] {
        fragment_resource::binding(missing, 0, FramePolicy::generic);
    }, "missing generic fragment table was not rejected");

    auto out_of_range = capture;
    out_of_range.commands.words[1] = 0x514000;
    reject("missing_range", [&] {
        fragment_resource::binding(out_of_range, 0, FramePolicy::generic);
    }, "out-of-range generic fragment table was not rejected");

    auto unaligned = capture;
    unaligned.commands.words[1] = 0x510002;
    reject("unsupported_table", [&] {
        fragment_resource::binding(unaligned, 0, FramePolicy::generic);
    }, "unaligned generic fragment table accepted");

    for (Word first : {8u, 9u}) {
        auto malformed = capture;
        const auto offset = first == 8 ? 16 : 8;
        malformed.resources[0].bytes[offset] = uint8_t(first == 8 ? 0 : 9);
        reject("invalid_fragment_binding", [&] {
            fragment_resource::binding(malformed, 0, FramePolicy::generic);
        }, "incomplete fragment LO/HI pair accepted");
    }
}
}

int main() {
    test_generic_acceptance_and_default_isolation();
    test_flip_requests();
    test_geometry_skips_dispatch_events();
    test_arithmetic_and_table_budget();
    test_generic_sync_metadata();
    test_generic_rendering_wait_and_active_sync_isolation();
    test_generic_fragment_table_containment();
}
