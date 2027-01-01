#include "checkpoint/archive.hpp"
#include "menu_probe.hpp"
#include "scoped_video.hpp"
#include "scoped_readback.hpp"
#include "services/video_attribute.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace ps5;
namespace live = ps5::runtime::live_profile;

namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("scoped_video_test_failed");
}

bool has(std::string_view text, std::string_view field) {
    return text.find(field) != std::string_view::npos;
}

void gpu_alias_registration(cpu::Engine& engine) {
    constexpr uint64_t slot = 0x100000, stack = slot + 24, attribute = slot + 64, entries = slot + 160;
    constexpr uint64_t tile = 65536, first = 0x9000000000, second = first + tile;
    constexpr uint64_t color = second + tile, other = color + tile;
    live::ScopedVideo video;
    auto mappings = services::ScopedMap::automatic();
    engine.map(slot, 0x4000, 6);
    auto store = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto map = [&](uint64_t address, uint64_t physical) {
        auto all = [](auto, auto) { return true; };
        store(slot, address);
        check(!mappings.map(engine, {.rdi=slot, .rsi=tile, .rdx=0x30, .rcx=0x10, .r8=physical}, all, all));
    };
    map(first, 0);
    map(second, 0);
    map(color, tile);
    map(other, 2 * tile);
    check(video.dispatch(engine, mappings, services::video_out_open_nid, {.rdi=255}) == 1);
    store(attribute, std::array<uint32_t, 20>{0, 0, 0, 128, 128, 0, 0, 0, 0, 0x80000000});
    auto register_pair = [&](uint64_t a, uint64_t b, uint64_t keys = 0) {
        store(stack + 8, std::array<uint64_t, 2>{keys ? 1u : 0u, 0});
        store(entries, std::array<uint64_t, 8>{a, keys, 0, 0, b, keys ? keys + 4096 : 0});
        return video.dispatch(engine, mappings, services::video_buffers_nid,
                              {.rsp=stack, .rdi=1, .rcx=entries, .r8=2, .r9=attribute});
    };
    auto reject = [&](uint64_t a, uint64_t b, uint64_t keys = 0) {
        try { register_pair(a, b, keys); throw std::logic_error("accepted aliased video plane"); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "aliased_video_buffer"); }
        check(!video.registration(1) && video.pins().empty());
    };
    reject(first, second);
    reject(color, second);
    reject(color, other, first + 4096);
    check(!register_pair(color, other) && video.pins().size() == 2);
}

struct ReadbackMemory final : cpu::GuestMemory {
    std::vector<uint8_t> guest;
    unsigned reads{}, comparisons{};
    bool supported{}, denied{};
    size_t compare_limit{SIZE_MAX};
    uint64_t expected_address{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        ++reads;
        check(address == expected_address && out.size() == guest.size());
        if (denied) return cpu::CopyResult::unmapped;
        std::ranges::copy(guest, out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("unexpected_readback_write");
    }
    std::optional<bool> compare_snapshot(uint64_t address, std::span<const uint8_t> prior) override {
        ++comparisons;
        const auto offset = address - expected_address;
        check(offset <= guest.size() && prior.size() <= guest.size() - offset);
        if (!supported || denied || offset >= compare_limit) return std::nullopt;
        return std::ranges::equal(std::span(guest).subspan(offset, prior.size()), prior);
    }
};

void zero_readback() {
    // Two full blocks plus one final row. Alternate addresses while checking
    // the last visible channel, a failed save, and unsupported tail reads.
    const gpu::OfflineDisplay display{1, 256, 513, {0x100000, 0x200000}, 1};
    ReadbackMemory memory;
    memory.supported = true;
    memory.guest.resize(display.allocation_size());
    live::ScopedReadback cache;
    unsigned flips{}, saves{};
    bool fail_save = false;
    auto capture = [&] {
        const auto index = flips++ % 2;
        memory.expected_address = display.addresses[index];
        cache.capture(display, index, flips, "zero", true, memory, [&](auto ppm, const auto& metadata) {
            check(!metadata.empty());
            if (ppm.empty()) return;
            check(ppm.back() == memory.guest[memory.guest.size() - 2]);
            if (fail_save) throw std::runtime_error("save_failed");
            ++saves;
        });
    };
    capture();
    capture();
    check(saves == 1 && memory.reads == 1 && memory.comparisons == 3);
    auto& blue = memory.guest[memory.guest.size() - 2];
    blue = 1;
    fail_save = true;
    try { capture(); throw std::logic_error("save fault ignored"); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "save_failed"); }
    fail_save = false;
    capture();
    check(saves == 2 && memory.reads == 3 && memory.comparisons == 9);
    capture();
    check(saves == 2 && memory.reads == 3 && memory.comparisons == 10);
    blue = 0;
    capture();
    check(saves == 3 && memory.reads == 4);
    memory.compare_limit = 2 * cpu::zero_snapshot().size();
    blue = 2;
    capture();
    check(saves == 4 && memory.reads == 5 && memory.comparisons == 14);
}

void readback_evidence() {
    const gpu::OfflineDisplay display{7, 2, 1, {0x10000}, 1, 3, 0x22000000, 4};
    ReadbackMemory memory;
    memory.expected_address = display.address(4);
    memory.supported = true;
    memory.guest = {12,23,34,0, 12,23,34,1, 0,0,0,0};
    live::ScopedReadback cache;
    unsigned records{}, saves{};
    auto capture = [&](uint64_t sequence, bool changes_only = true, bool fail = false) {
        std::string result;
        cache.capture(display, 4, sequence, "session", changes_only, memory, [&](auto ppm, const auto& metadata) {
            if (fail) {
                check(!ppm.empty() && !metadata.empty());
                throw std::runtime_error("save_failed");
            }
            saves += !ppm.empty();
            records += !metadata.empty();
            result = metadata;
        });
        return result;
    };
    const std::string identity = R"("solid_rgb":true,"rgb_sha256":"5f15cffb3738c00b79c7ac79f9a785b01375a9066b81fcd31078c104beec3d65")";
    check(capture(2) == R"({"retired_sequence":2,"slot":4,"handle":7,"width":2,"height":1,)"
                        R"("mode":1,"pitch":3,"format":570425344,"frame":"flip-2.ppm","duplicate":false,)"
                        + identity + "}\n");
    for (auto stale : {0, 1, 2}) {
        try { capture(stale); throw std::logic_error("accepted stale observation"); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "invalid_scoped_readback"); }
    }
    check(memory.reads == 1 && !memory.comparisons);
    memory.guest[3] = 99;
    memory.guest.back() = 17;
    const auto duplicate = capture(5);
    check(has(duplicate, identity) && has(duplicate, R"("frame":"flip-2.ppm","duplicate":true)"));
    ++memory.guest[0];
    const auto changed = capture(6);
    check(has(changed, R"("frame":"flip-6.ppm","duplicate":false,"solid_rgb":false)") &&
          !has(changed, "5f15cffb"));
    for (unsigned i = 7; i <= cache.record_limit + 4; ++i) capture(i);
    check(records == cache.record_limit && saves == 2 && memory.reads == 3);
    uint64_t sequence = cache.record_limit + 4;
    for (unsigned i = 0; i < 32; ++i) check(capture(++sequence).empty());
    check(memory.reads == 3 && saves == 2);

    // Return to the first RGB value after a long run of duplicates.
    --memory.guest[0];
    sequence = 1309;
    try { capture(sequence, true, true); throw std::logic_error("save fault ignored"); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "save_failed"); }
    check(capture(sequence) == R"({"retired_sequence":1309,"slot":4,"handle":7,"width":2,"height":1,)"
                               R"("mode":1,"pitch":3,"format":570425344,"frame":"flip-1309.ppm","duplicate":false,)"
                               + identity + "}\n");
    check(capture(++sequence).empty() && memory.reads == 5 && saves == 3);
    ++memory.guest[3]; // Alpha alone must not spend a changed-image record.
    check(capture(++sequence).empty() && saves == 3);
    check(capture(++sequence, false).empty() && saves == 4);

    for (unsigned i = 1; i < cache.late_change_limit; ++i) {
        ++memory.guest[0];
        check(!capture(++sequence).empty());
    }
    ++memory.guest[0];
    check(capture(++sequence).empty());
    check(records == cache.record_limit + cache.late_change_limit && saves == 4 + cache.late_change_limit);
}

void readback_layout() {
    const std::string header = "P6\n3 2\n255\n";
    for (auto mode : {0u, 1u}) for (auto format : {0u, 0x22000000u}) {
        const gpu::OfflineDisplay display{1, 3, 2, {0x10000, 0x20000}, mode, mode ? 5u : 0u, format};
        ReadbackMemory memory;
        auto& guest = memory.guest;
        guest.resize(display.allocation_size(), 0xee);
        std::vector<uint8_t> expected(header.begin(), header.end());
        std::vector<uint8_t> rgba;
        const auto surface = gpu::rgba_tiles(display.addresses[1], 3, 2);
        for (uint32_t y = 0; y < 2; ++y) for (uint32_t x = 0; x < 3; ++x) {
            const auto offset = mode ? (y * 5 + x) * 4 : gpu::guest_surface_offset(surface, x, y);
            const uint8_t red = 10 * y + x;
            guest[offset] = format ? red : 90;
            guest[offset + 1] = 60;
            guest[offset + 2] = format ? 90 : red;
            expected.insert(expected.end(), {red, 60, 90});
            rgba.insert(rgba.end(), {red, 60, 90, 0xee});
        }
        check(live::scoped_readback_ppm(display, 1, guest) == expected);
        check(live::scoped_display_pixels<live::DisplayOutput::rgba>(display, 1, guest) == rgba);

        live::ScopedReadback cache;
        unsigned saves{}, flips{};
        auto capture = [&](bool changes = true, std::string_view dir = "session") {
            const auto index = flips++ % 2;
            memory.expected_address = display.addresses[index];
            cache.capture(display, index, flips, dir, changes, memory, [&](auto ppm, const auto& metadata) {
                check(has(metadata, R"("solid_rgb":false)"));
                if (ppm.empty()) {
                    check(has(metadata, R"("frame":"flip-1.ppm","duplicate":true)"));
                    return;
                }
                check(std::ranges::equal(ppm, expected));
                ++saves;
            });
        };
        capture();
        capture();
        check(memory.reads == 2 && memory.comparisons == 1);
        memory.supported = true;
        capture();
        check(memory.reads == 2 && memory.comparisons == 2 && saves == 1);
        guest[3] ^= 1; // alpha
        guest.back() ^= 1; // row or tile padding
        capture();
        check(saves == 1 && memory.reads == 3);
        capture(); // Padding-only changes update the raw snapshot.
        check(memory.reads == 3 && memory.comparisons == 4);
        const auto red = format ? 0u : 2u;
        guest[red] ^= 1;
        expected[header.size()] ^= 1;
        capture();
        guest[red] ^= 1;
        expected[header.size()] ^= 1;
        capture();
        check(saves == 3 && memory.reads == 5); // A -> B -> A
        memory.denied = true;
        bool unreadable = false;
        try { capture(); }
        catch (const std::runtime_error& e) { unreadable = std::string_view(e.what()) == "unreadable_scoped_surface"; }
        check(unreadable && memory.reads == 6 && memory.comparisons == 7 && saves == 3);
        memory.denied = false;
        capture(true, "other");
        capture(false);
        capture(false);
        check(saves == 6 && memory.reads == 9 && memory.comparisons == 7);
        guest.pop_back();
        bool rejected = false;
        try { (void)live::scoped_readback_ppm(display, 1, guest); }
        catch (const std::runtime_error& e) { rejected = std::string_view(e.what()) == "invalid_scoped_readback"; }
        check(rejected);
    }
}
}

int main() try {
    if (cpu::fexcore_primary_available()) gpu_alias_registration(*cpu::fexcore());
    readback_evidence();
    readback_layout();
    zero_readback();
    constexpr auto open = services::video_out_open_nid;
    constexpr auto attr = services::video_attribute_nid;
    constexpr auto group = services::video_buffers_nid;
    live::ScopedVideo video;
    constexpr std::array<std::string_view, 5> nids{"utPrVdxio-8", "uquVH4-Du78", "SbU3dwp80lQ",
                                                   "N5KDtkIjjJ4", "j6RaAUlaLv0"};
    check(live::scoped_video_nids == nids);
    const auto& [output_status, close_port, flip_status, unregister, wait_vblank] = nids;
    for (size_t i = 0; i < nids.size(); ++i) {
        const auto pc = live::traps + 2 * live::page + 0x600 + 2 * i;
        check(video.handles(pc, nids[i]) && !video.handles(pc + 1, nids[i]) &&
              !video.handles(pc, nids[(i + 1) % nids.size()]));
    }
    check(video.handles(live::video_trap, open) && !video.handles(live::video_trap + 1, open));
    check(video.handles(live::user_trap + 86, attr) && video.handles(live::user_trap + 88, group));
    check(!video.handles(live::user_trap + 86, group) && !video.handles(live::user_trap + 88, attr));
    check(!video.handles(live::video_trap, group) && !video.handles(live::user_trap, "unknown"));

    constexpr uint64_t slot = 0x100000, stack = slot + 24, attribute = slot + 64, entries = slot + 160;
    constexpr uint64_t base = 0x9000000000, size = services::VideoBuffers::buffer_size;
    auto engine = cpu::unicorn();
    engine->map(slot, 0x4000, 6);
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto call = [&](std::string_view nid, const cpu::Registers& r) {
        return video.dispatch(*engine, mappings, nid, r);
    };
    auto reject = [&](std::string_view nid, cpu::Registers r, std::string_view reason) {
        try { call(nid, r); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason);
            return;
        }
        throw std::runtime_error("accepted_invalid_video_call");
    };
    cpu::Registers set{.rsp = stack, .rax = 0xabc, .rdi = attribute, .rsi = 0x8000000022000000ULL,
                       .rcx = 3840, .r8 = 2160};
    store(stack + 8, std::array<uint64_t, 2>{});
    reject(attr, set, "invalid_video_attribute");
    reject(open, {.rdi = 1}, "unsupported_video_out_configuration");
    constexpr uint32_t address_error = 0x80290002, handle_error = 0x8029000b;
    constexpr uint64_t end = slot + 0x4000, read_only = end + 0x1000;
    engine->map(read_only, 4096, 4);
    auto closed = [&] {
        check(call(close_port, {.rdi = 1}) == handle_error);
        check(call(unregister, {.rdi = 1}) == handle_error);
        check(video.validate_wait_vblank(1) == handle_error && call(wait_vblank, {.rdi=1}) == handle_error);
        for (auto nid : {output_status, flip_status}) {
            check(call(nid, {.rdi = 1}) == address_error);
            check(call(nid, {.rdi = 1, .rsi = end - 128}) == handle_error);
        }
    };
    // VideoOutOpen may take a 16-byte service-thread header with an
    // optional eight-byte affinity mask. Failed opens leave the port free.
    using Settings = std::array<uint32_t, 6>;
    auto try_open = [&](uint64_t address) {
        return cpu::Registers{.rdi=255, .rcx=address};
    };
    auto bad_open = [&](uint64_t address) {
        reject(open, try_open(address), "unsupported_video_out_configuration");
    };
    for (auto address : std::array<uint64_t, 3>{end-15, UINT64_MAX-14, UINT64_MAX})
        bad_open(address);
    for (auto settings : {Settings{24}, Settings{16, 2}, Settings{16, 0, 0, 0x101},
                          Settings{16, 1, 255}, Settings{16, 1, 768}, Settings{16, 0, 0, 1},
                          Settings{16, 0, 0, 1, 0x2000}, Settings{16, 0, 0, 1, 0, 1}}) {
        store(end-24, settings);
        bad_open(end-24);
    }
    store(end-16, std::array<uint32_t, 4>{16, 0, 0, 1});
    bad_open(end-16);
    closed();
    for (auto settings : {Settings{16, 1, 256, 1, 1}, Settings{16, 1, 767, 1, 0x1fff}}) {
        store(end-24, settings);
        check(call(open, try_open(end-24)) == 1);
        reject(open, try_open(end-24), "video_out_already_open");
        check(!call(close_port, {.rdi=1}));
    }
    store(end-16, std::array<uint32_t, 4>{16, 0, UINT32_MAX, 0});
    check(call(open, try_open(end-16)) == 1);
    check(!call(close_port, {.rdi=1}));
    closed();
    engine->protect_data(slot, 0x4000, 6);
    constexpr uint64_t buffer = slot + 512, words = slot + 768;
    store(buffer, std::array<uint64_t, 7>{words, words + 512, words, words + 512});
    const cpu::Registers flip{.rdi = buffer, .rsi = 1, .rdx = 2, .rcx = 3, .r8 = 0x123456789abcdef0};
    check(!video.record_flip(*engine, flip, {}) && !video.record_wait(*engine, flip));
    const auto handle = call(open, {.rdi = 255});
    check(handle == 1);
    {
        constexpr auto frame = slot + 0x8000, start = frame + 24, acb = frame + 64;
        engine->map(frame, 0x4000, 6);
        store(acb, std::array<uint64_t, 7>{start, start + 16, start, start + 16, 0x401000});
        const cpu::Registers wait{.rsp=frame, .rdi=acb, .rsi=handle, .rdx=2};
        check(video.record_wait(*engine, wait, {frame, frame + 0x4000}) == start);
        std::array<uint8_t, 16> bytes{};
        engine->read(start, bytes);
        check(std::bit_cast<std::array<uint32_t, 4>>(bytes) == std::array<uint32_t, 4>{0xc0021018, 1, 2, 0});
    }
    check(video.record_flip(*engine, flip, {}) == words && video.record_wait(*engine, flip) == words + 24);
    const std::array<uint32_t, 10> packets{0xc004105c, 1, 2, 3, 0x9abcdef0, 0x12345678,
                                           0xc0021018, 1, 2, 0};
    std::array<uint8_t, sizeof(packets)> raw{};
    check(engine->memory().read(words, raw) == cpu::CopyResult::ok &&
          std::bit_cast<decltype(packets)>(raw) == packets);
    reject(open, {.rdi = 255}, "video_out_already_open");
    auto status = [&](std::string_view nid, auto expected) {
        constexpr auto bytes = sizeof(expected);
        std::array<uint8_t, bytes + 8> poison, observed{};
        poison.fill(0xa5);
        const auto address = end - bytes;
        engine->write(address - 8, poison);
        check(call(nid, {.rdi = 2, .rsi = address}) == handle_error);
        for (auto dest : std::array<uint64_t, 4>{0, address + 1, read_only, UINT64_MAX - 1})
            check(call(nid, {.rdi = handle, .rsi = dest}) == address_error);
        engine->read(address - 8, observed);
        check(observed == poison);
        check(call(nid, {.rdi = 0x100000000ULL | handle, .rsi = address}) == 0);
        engine->read(address - 8, observed);
        const auto raw = std::bit_cast<std::array<uint8_t, bytes>>(expected);
        std::copy(raw.begin(), raw.end(), poison.begin() + 8);
        check(observed == poison);
    };
    // The virtual output is 2160p SDR at 59.94 Hz. No flip has completed.
    const std::array<uint32_t, 12> display{2, 1, 3};
    std::array<uint32_t, 32> idle{};
    idle[6] = idle[7] = UINT32_MAX; // flipArg = -1
    idle[14] = UINT32_MAX;          // currentBuffer = -1
    status(output_status, display);
    status(flip_status, idle);
    check(call(close_port, {.rdi = 2}) == handle_error);
    check(video.blank_handle() == handle);
    video.retire_blank(services::Counter::frequency());
    auto blank = idle;
    blank[0] = 1;
    blank[2] = 1000000;
    blank[6] = blank[7] = 0;
    blank[10] = services::Counter::frequency();
    status(flip_status, blank);
    check(!call(close_port, {.rdi = handle}));
    check(!video.blank_handle());
    closed();
    reject(attr, set, "invalid_video_attribute");
    check(call(open, {.rdi = 255}) == handle && !video.registration(1));
    status(output_status, display);
    status(flip_status, idle);
    auto bad = set;
    bad.rsp = UINT64_MAX - 7;
    reject(attr, bad, "init_stack_unreadable");
    bad.rsp = slot + 0x4000 - 16;
    reject(attr, bad, "init_stack_unreadable");
    // AnyPS5 Buffer.cpp SetBufferAttribute2 copies an 80-byte value.
    // Only tiling, width, height and DCC control use the low 32 bits.
    constexpr cpu::Registers generic{.rsp=stack, .rax=0x1337, .rdi=attribute,
        .rsi=0xfedcba9876543210, .rdx=0xaaaaaaaa00000002,
        .rcx=0xbbbbbbbb00000780, .r8=0xcccccccc00000438, .r9=0x123456789abcdef0};
    store(stack + 8, std::array<uint64_t, 2>{0xdddddddd11223344, 0x8877665544332211});
    using Guarded = std::array<uint32_t, 24>;
    Guarded poison{}, observed{};
    poison.fill(0xa5a5a5a5);
    store(attribute - 8, poison);
    check(call(attr, generic) == generic.rax);
    auto read_attribute = [&] {
        std::array<uint8_t, sizeof(Guarded)> data{};
        engine->read(attribute - 8, data);
        return std::bit_cast<Guarded>(data);
    };
    observed = read_attribute();
    check(observed == Guarded{
        0xa5a5a5a5, 0xa5a5a5a5,
        0, 2, 0, 1920, 1080, 0, 0x9abcdef0, 0x12345678, 0x76543210, 0xfedcba98,
        0x44332211, 0x88776655, 0x11223344, 0, 0, 0, 0, 0, 0, 0,
        0xa5a5a5a5, 0xa5a5a5a5});
    for (auto dest : std::array<uint64_t, 5>{0, attribute + 1, read_only, end - 72, UINT64_MAX - 7}) {
        bad = generic;
        bad.rdi = dest;
        reject(attr, bad, "video_attribute_unwritable");
    }
    bool strict_rejected = false;
    try {
        services::video_attribute(engine->memory(), attribute, set.rsi, 0, 3840, 2160, 0, 0, 1);
    } catch (const std::runtime_error& e) {
        strict_rejected = std::string_view(e.what()) == "unsupported_video_attribute";
    }
    check(strict_rejected && read_attribute() == observed);
    store(stack + 8, std::array<uint64_t, 2>{});
    cpu::Registers reg{.rsp = stack, .rdi = handle, .rcx = entries, .r8 = 2, .r9 = attribute};
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + size});
    reject(group, reg, "unsupported_video_buffer_attribute");
    check(!video.registration(1) && read_attribute() == observed);
    check(call(attr, set) == set.rax);
    bad = reg;
    bad.rdi = 2;
    reject(group, bad, "invalid_video_port");
    store(stack + 8, uint64_t{1});
    reject(group, reg, "unsupported_video_buffer_group");
    store(stack + 8, uint64_t{0});
    auto all = [](uint64_t, uint64_t) { return true; };
    auto map = [&](uint64_t offset, uint64_t prot = 0x32) {
        store(slot, base + offset);
        check(!mappings.map(*engine, {.rdi = slot, .rsi = size, .rdx = prot, .rcx = 0x10, .r8 = offset},
                            all, all));
    };
    map(0);
    reject(group, reg, "video_buffer_unmapped");
    check(!video.registration(1));
    map(2 * size, 2);
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + 2 * size});
    check(mappings.owns_virtual(base + 2 * size, size) && !engine->gpu_readable(base + 2 * size, size));
    reject(group, reg, "video_buffer_unmapped");
    check(!video.registration(1));
    store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + size});
    map(size);
    check(call(group, reg) == 0);
    const auto* registered = video.registration(1);
    check(registered && registered->addresses == std::vector<uint64_t>{base, base + size});
    check(!video.registration(2) && !live::ScopedVideo{}.registration(1));
    services::ScopedDirect direct;
    check(!direct.dispatch(services::scoped_direct_nids[1], engine->memory(),
                           {.rdi=2*size, .rdx=3, .rcx=slot}));
    constexpr auto page_bytes = services::ScopedDirect::page;
    auto release = [&](uint64_t offset) {
        return mappings.release_direct(*engine, direct, offset, page_bytes, video.pins());
    };
    const auto generation = mappings.generation();
    check(release(size-page_bytes) == 0x80020010u && release(size) == 0x80020010u);
    check(mappings.generation() == generation);
    reject(group, reg, "video_buffers_already_registered");
    check(call(close_port, {.rdi = handle}) == 0x80290009 && video.registration(1) == registered);
    status(flip_status, idle);
    reject(open, {.rdi = 255}, "video_out_already_open");

    // An 8x8 tiled BGRA8 image still occupies one 128x128 tile. Give each
    // image its own exact 64 KiB mapping, independent of the 4K port above.
    live::ScopedVideo small;
    constexpr uint64_t tile = 65536, start = base + 3 * size;
    auto small_call = [&](std::string_view nid, const cpu::Registers& args) {
        return small.dispatch(*engine, mappings, nid, args);
    };
    check(small_call(open, {.rdi=255}) == handle);
    auto bgra = set;
    bgra.rsi = 0x8000000000000000ULL;
    auto configure = [&](uint64_t width, uint64_t height, uint64_t second) {
        bgra.rcx = width;
        bgra.r8 = height;
        check(small_call(attr, bgra) == bgra.rax);
        store(entries, std::array<uint64_t, 8>{start, 0, 0, 0, second});
    };
    auto reject_small = [&](std::string_view reason) {
        try { small_call(group, reg); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && !small.registration(handle));
            return;
        }
        throw std::runtime_error("accepted_invalid_tiled_group");
    };
    auto map_tile = [&](uint64_t address, uint64_t bytes) {
        store(slot, address);
        check(!mappings.map(*engine, {.rdi=slot, .rsi=bytes, .rdx=0x32, .rcx=0x10, .r8=address-base},
                            all, all));
    };
    map_tile(start, tile);
    map_tile(start + tile, tile);
    map_tile(start + 2 * tile, 0x4000);
    configure(0, 8, start + tile);
    reject_small("unsupported_video_buffer_attribute");
    configure(8, 0, start + tile);
    reject_small("unsupported_video_buffer_attribute");
    configure(8, 8, start + 2 * tile);
    reject_small("video_buffer_unmapped");
    configure(8, 8, start);
    reject_small("overlapping_video_buffers");
    configure(129, 8, start + tile);
    reject_small("overlapping_video_buffers");
    configure(8, 8, start + tile);
    auto wide = reg;
    for (auto field : {&wide.rdi, &wide.rsi, &wide.rdx, &wide.r8})
        *field |= 0xfedcba9800000000ULL;
    check(!small_call(group, wide));
    const auto* tiled = small.registration(handle);
    check(tiled && tiled->addresses == std::vector<uint64_t>{start, start + tile});
    using Attribute = std::array<uint32_t, 20>;
    check(std::bit_cast<Attribute>(tiled->attribute) == Attribute{0, 0, 0, 8, 8, 0, 0, 0, 0, 0x80000000});
    check(video.registration(handle) == registered && registered->addresses ==
          std::vector<uint64_t>{base, base + size});

    // A retired blank has no displayed surface or pending buffer. Removing
    // the group preserves both the output status and the guest's mappings.
    video.retire_blank(services::Counter::frequency());
    constexpr uint32_t invalid_value = 0x80290001;
    constexpr uint64_t high = 0x9876543200000000ULL;
    check(video.validate_wait_vblank(high | handle) == 0);
    check(call(wait_vblank, {.rdi=high | handle}) == 0);
    check(video.validate_wait_vblank(2) == handle_error && call(wait_vblank, {.rdi=2}) == handle_error);
    check(call(unregister, {.rdi=2, .rsi=UINT32_MAX}) == handle_error);
    for (auto index : {1u, 3u, UINT32_MAX, 0x80000000u})
        check(call(unregister, {.rdi=handle, .rsi=high | index}) == invalid_value);
    reject(unregister, {.rdi=handle, .rsi=high | 4}, "invalid_video_buffer_index");
    check(video.registration(handle) == registered &&
          registered->addresses == std::vector<uint64_t>{base, base + size});
    status(flip_status, blank);
    check(!call(unregister, {.rdi=high | handle, .rsi=high}));
    check(!video.registration(handle) && small.registration(handle) == tiled);
    check(call(unregister, {.rdi=handle}) == invalid_value);
    status(flip_status, blank);
    status(output_status, display);
    check(mappings.owns_virtual(base, size) && mappings.owns_virtual(base + size, size));
    check(!release(size-page_bytes) && !mappings.owns_virtual(base, size));
    check(!call(group, reg));
    const auto* replacement = video.registration(handle);
    check(replacement && replacement->addresses == tiled->addresses && replacement->attribute == tiled->attribute);
    status(flip_status, blank);
    for (const uint32_t bad : {2u, UINT32_MAX}) {
        bool rejected = false;
        try { video.validate_first_flip(*engine, mappings, handle, bad); }
        catch (const std::runtime_error& e) { rejected = std::string_view(e.what()) == "invalid_scoped_surface_flip"; }
        check(rejected && video.fresh_graphics());
    }
    video.validate_first_flip(*engine, mappings, handle, 1);
    live::QueueCompletion completions{replacement->addresses.size()};
    struct Frame { uint32_t handle, index; uint64_t argument; };
    const Frame first_frame{uint32_t(handle), 1, high | 7};
    unsetenv("PS5_SCOPED_READBACK_DIR");
    live::ScopedReadback readback;
    unsigned presentations{};
    auto output = [&](Frame frame, bool visible) {
        live::output_scoped_flip(*engine, video, frame.handle, frame.index, readback, visible,
            [&](uint32_t width, uint32_t height, const auto& rgba) {
                check(width == 8 && height == 8 && rgba.size() == 8 * 8 * 4);
                ++presentations;
            });
    };
    auto complete = [&](Frame frame, auto write) {
        video.complete_graphics(completions, frame, services::Counter::frequency(), write);
        output(frame, true);
    };
    try {
        complete(first_frame, [] { throw std::runtime_error("failed_write"); });
        throw std::logic_error("failed flip retired");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "failed_write" && video.fresh_graphics());
    }
    status(flip_status, blank);
    check(!presentations);
    char directory[] = "scoped-readback-XXXXXX";
    check(mkdtemp(directory) && !setenv("PS5_SCOPED_READBACK_DIR", directory, 1));
    check(!setenv("PS5_SCOPED_READBACK_CHANGES", "1", 1));
    const std::filesystem::path root(directory);
    auto reject_output = [&](std::string_view reason) {
        try { output(first_frame, false); throw std::logic_error("accepted invalid readback"); }
        catch (const std::runtime_error& e) { check(e.what() == reason); }
    };
    reject_output("invalid_scoped_readback");
    check(std::filesystem::is_empty(root));
    video.complete_graphics(completions, first_frame, services::Counter::frequency(), [] {});
    const auto sidecar = root / "flip-2.json";
    const auto image = root / "flip-2.ppm";
    std::ofstream(sidecar) << "existing";
    reject_output("capture_create_failed");
    check(!std::filesystem::exists(image) && std::filesystem::file_size(sidecar) == 8);
    check(std::filesystem::remove(sidecar));
    output(first_frame, true);
    check(presentations == 1 && std::filesystem::exists(image));
    std::string record;
    std::getline(std::ifstream(sidecar), record);
    check(has(record, R"("retired_sequence":2,"slot":1,"handle":1)") &&
          has(record, R"("frame":"flip-2.ppm","duplicate":false)"));
    reject_output("invalid_scoped_readback");
    // A subsequent offscreen submission must not replay the active slot.
    complete({0, 1, 0}, [] {});
    check(presentations == 1);
    check(video.retired_surface_sequence(1) == 2 && !video.retired_surface_sequence(0));
    auto reject_wait = [&](uint32_t port, uint32_t index, std::string_view reason) {
        try { video.validate_render_wait(*engine, mappings, port, index); }
        catch (const std::runtime_error& e) {
            check(reason == e.what());
            return;
        }
        throw std::runtime_error("accepted_invalid_render_wait");
    };
    reject_wait(handle, 1, "scoped_render_would_block");
    reject_wait(handle, 2, "invalid_scoped_surface_flip");
    reject_wait(2, 0, "invalid_scoped_surface_flip");
    check(video.validate_render_wait(*engine, mappings, handle, 0) == start);
    auto active = blank;
    active[0] = 2;
    active[6] = 7;
    active[7] = high >> 32;
    active[14] = 1;
    status(flip_status, active);
    check(!video.fresh_graphics() && call(unregister, {.rdi=handle}) == 0x80290009u);
    // An outstanding submission keeps the previously retired image visible.
    bool rejected_repeat = false;
    try { video.validate_first_flip(*engine, mappings, handle, 0); }
    catch (const std::runtime_error& e) {
        rejected_repeat = std::string_view(e.what()) == "invalid_scoped_surface_flip";
    }
    check(rejected_repeat);
    video.validate_surface(*engine, mappings, handle, 0);
    status(flip_status, active);
    check(video.retired_surface_sequence(1) == 2 && !video.retired_surface_sequence(0));
    complete({uint32_t(handle), 0, high | 8}, [&] { status(flip_status, active); });
    check(presentations == 2);
    std::getline(std::ifstream(root / "flip-3.json"), record);
    check(has(record, R"("retired_sequence":3,"slot":0)") &&
          has(record, R"("frame":"flip-2.ppm","duplicate":true)") &&
          !std::filesystem::exists(root / "flip-3.ppm"));
    reject_output("invalid_scoped_readback"); // Superseded slot.
    unsetenv("PS5_SCOPED_READBACK_DIR");
    unsetenv("PS5_SCOPED_READBACK_CHANGES");
    std::filesystem::remove_all(root);
    active[0] = 3;
    active[6] = 8;
    active[14] = 0;
    status(flip_status, active);
    check(video.retired_surface_sequence(0) == 3 && !video.retired_surface_sequence(1));
    reject_wait(handle, 0, "scoped_render_would_block");
    check(video.validate_render_wait(*engine, mappings, handle, 1) == start + tile);
    video.retire_blank(services::Counter::frequency());
    check(!video.retired_surface_sequence(1) && !video.retired_surface_sequence(UINT32_MAX));
    blank[0] = 4;
    status(flip_status, blank);
    check(!call(unregister, {.rdi=handle}));

    for (auto [first, count] : std::array<std::pair<uint32_t, uint32_t>, 6>{
            {{0, 0}, {0, 17}, {16, 1}, {15, 2}, {UINT32_MAX, 1}, {1, UINT32_MAX}}}) {
        auto invalid = reg;
        invalid.rdx = first;
        invalid.r8 = count;
        reject(group, invalid, "unsupported_video_buffer_group");
        check(video.pins().empty());
    }
    reg.rdx = 15;
    reg.r8 = 1;
    check(!call(group, reg));
    check(video.validate_render_wait(*engine, mappings, handle, 15) == start);
    reject_wait(handle, 16, "invalid_scoped_surface_flip");
    check(!call(unregister, {.rdi=handle}));

    // Guest slots 2..4 use three packed descriptors. A bad final descriptor
    // must not leave a partial group or pin any of its predecessors.
    reg.rdx = 2;
    reg.r8 = 3;
    auto triple = [&](uint64_t third) {
        store(entries, std::array<uint64_t, 12>{start, 0, 0, 0, start + tile, 0, 0, 0, third});
    };
    triple(start + 2 * tile); // Only the first 16 KiB of this tile is mapped.
    reject(group, reg, "video_buffer_unmapped");
    check(!video.registration(handle) && video.pins().empty());
    triple(start);
    reject(group, reg, "overlapping_video_buffers");
    check(!video.registration(handle) && video.pins().empty());
    constexpr auto third = start + 3 * tile;
    map_tile(third, tile);
    triple(third);
    check(!call(group, reg));
    const auto pins = video.pins();
    const std::array<uint64_t, 3> expected{start, start + tile, third};
    check(pins.size() == expected.size());
    for (uint32_t i = 0; i < expected.size(); ++i) {
        check(pins[i].address == expected[i] && pins[i].size == tile);
        check(video.validate_render_wait(*engine, mappings, handle, 2 + i) == expected[i]);
    }
    for (auto index : {0u, 1u, 5u, UINT32_MAX})
        reject_wait(handle, index, "invalid_scoped_surface_flip");
    status(output_status, display);
    live::QueueCompletion triple_queue{5};
    const Frame last_slot{uint32_t(handle), 4, high | 9};
    video.validate_surface(*engine, mappings, handle, last_slot.index);
    video.complete_graphics(triple_queue, last_slot, services::Counter::frequency(), [&] {
        const auto offset = gpu::guest_surface_offset(gpu::rgba_tiles(third, 8, 8), 0, 0);
        store(third + offset, std::array<uint8_t, 4>{11, 22, 33, 44});
    });
    live::output_scoped_flip(*engine, video, handle, last_slot.index, readback, true,
        [&](uint32_t width, uint32_t height, const auto& rgba) {
            check(width == 8 && height == 8 && rgba.size() == 8 * 8 * 4);
            check(rgba[0] == 33 && rgba[1] == 22 && rgba[2] == 11 && rgba[3] == 44);
            ++presentations;
        });
    check(presentations == 3 && video.retired_surface_sequence(4) == 5);
    // Restore the guest slot (4), not its descriptor offset (2). A valid
    // archive cannot grant ownership if the restored map lacks the surfaces.
    char path[] = "scoped-video-XXXXXX";
    const int fd = mkstemp(path);
    check(fd >= 0 && ::close(fd) == 0 && unlink(path) == 0);
    services::ScopedPad pad, resumed_pad;
    auto& memory = engine->memory();
    check(!pad.dispatch(services::pad_init_nid, memory, {}));
    check(pad.dispatch(services::pad_open_nid, memory, {.rdi = services::ScopedUser::initial_user}) == 1);
    checkpoint::Archive{}.save(path, {}, [&](auto& ar) { ar(video, pad); });
    live::ScopedVideo restored;
    checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(restored, resumed_pad); });
    check(unlink(path) == 0);
    restored.validate_checkpoint(*engine, mappings);
    check(restored.retired_flips() == 5 && resumed_pad.connected(1));

    // Compare a continuation and a restore. Turn the actual guest PadData
    // into the next pixel so equal counts alone cannot satisfy the test.
    auto run_menu = [&](live::ScopedVideo display, services::ScopedPad controller, bool resume, bool custom) {
        live::MenuProbe menu;
        if (custom) check(menu.parse_buttons("cross,down,up"));
        check(menu.parse(custom ? "6,7,8,9" : "6,7,8") && menu.valid_schedule());
        menu.start(controller, resume ? display.retired_flips() : 0);
        if (resume) {
            try {
                menu.select(display.retired_surface_sequence(4), [] { check(false); });
                throw std::logic_error("accepted archived scanout");
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "menu_probe_stale_surface" && !menu.fresh_surfaces);
            }
        }
        auto dir = root / (resume ? "restore" : "cold");
        if (custom) dir += "-custom";
        check(!setenv("PS5_SCOPED_READBACK_DIR", dir.c_str(), 1));
        live::ScopedReadback output;
        live::QueueCompletion queue{5};
        auto poll = [&](std::string_view nid, uint32_t expected_buttons) {
            auto result = controller.dispatch(nid, memory, {.rdi = 1, .rsi = buffer, .rdx = 1});
            check(result == (nid == services::pad_read_nid ? 1u : 0u));
            menu.observe_read(controller, 1, nid, result);
            std::array<uint8_t, 4> data{};
            engine->read(buffer, data);
            check(std::bit_cast<uint32_t>(data) == expected_buttons);
            return data;
        };
        const std::vector<uint32_t> masks = custom ? std::vector<uint32_t>{0, 0x4000, 0x40, 0x10}
                                                   : std::vector<uint32_t>{0, 0x40, 0x4000};
        std::vector<std::string> images(masks.size());
        for (unsigned i = 0; i < masks.size(); ++i) {
            constexpr std::string_view read = services::pad_read_nid, state = services::scoped_pad_nids[1];
            const auto pixel = poll(i == 1 ? state : read, masks[i]);
            poll(i == 1 ? read : state, 0);
            const Frame frame{uint32_t(handle), 2 + i % 3, 0};
            const auto at = display.validate_render_wait(*engine, mappings, handle, frame.index);
            const auto address = at + gpu::guest_surface_offset(gpu::rgba_tiles(at, 8, 8), 0, 0);
            store(address, UINT32_MAX); // The previous run cannot supply this pixel.
            display.complete_graphics(queue, frame, services::Counter::frequency(), [&] {
                store(address, pixel);
            });
            check(menu.select(display.retired_surface_sequence(frame.index), [&] {
                live::output_scoped_flip(*engine, display, handle, frame.index, output, false,
                                         [](auto&&...) { check(false); });
            }));
            std::ifstream ppm(dir / ("flip-" + std::to_string(6 + i) + ".ppm"), std::ios::binary);
            images[i].assign(std::istreambuf_iterator<char>(ppm), {});
            check(images[i].size() == 11 + 8 * 8 * 3);
            check(images[i].substr(11, 3) == std::string({char(pixel[2]), char(pixel[1]), char(pixel[0])}));
        }
        check(menu.complete() && menu.deliveries == 2 * (masks.size() - 1) && menu.fresh_surfaces == masks.size());
        std::ostringstream events;
        menu.print_input(events);
        return std::pair{images, events.str()};
    };
    check(std::filesystem::create_directory(root));
    for (bool custom : {false, true}) {
        const auto continued = run_menu(video, pad, false, custom);
        check(continued == run_menu(restored, resumed_pad, true, custom));
        const auto& images = continued.first;
        for (size_t i = 1; i < images.size(); ++i) check(images[i - 1] != images[i]);
    }
    unsetenv("PS5_SCOPED_READBACK_DIR");
    std::filesystem::remove_all(root);
    // Construct a checksummed but invalid registration. Reject the count
    // before resizing the descriptor list or consuming any addresses.
    checkpoint::Archive{}.save(path, {}, [&](auto& ar) {
        uint32_t port = 1, first = 2, count = UINT32_MAX;
        auto layout = video.registration(handle)->attribute;
        ar(port, first, count, layout);
    });
    bool rejected_count = false;
    try {
        services::VideoBuffers::Registration invalid;
        checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(invalid); });
    } catch (const std::runtime_error& e) {
        rejected_count = std::string_view(e.what()) == "invalid_video_registration_checkpoint";
    }
    check(unlink(path) == 0 && rejected_count);
    restored.validate_checkpoint(*engine, mappings);
    check(restored.retired_surface_sequence(4) == 5 && restored.pins().size() == 3 &&
          restored.validate_render_wait(*engine, mappings, handle, 2) == start);
    auto bad_restore = [&](const services::ScopedMap& map, std::string_view reason) {
        try { restored.validate_checkpoint(*engine, map); }
        catch (const std::runtime_error& error) {
            check(error.what() == reason);
            return;
        }
        throw std::runtime_error("accepted_invalid_video_checkpoint");
    };
    bad_restore({}, "unowned_scoped_surface");
    restored.retire_validated_flip(1, 0, 0);
    bad_restore(mappings, "invalid_video_checkpoint");

    active[0] = 5;
    active[6] = 9;
    active[14] = 4;
    status(flip_status, active);
    reject_wait(handle, 4, "scoped_render_would_block");
    check(video.validate_render_wait(*engine, mappings, handle, 2) == start);
    check(call(unregister, {.rdi=handle}) == 0x80290009u);
    video.retire_blank(services::Counter::frequency());
    check(!call(unregister, {.rdi=handle}) && video.pins().empty());

    // Each tiled display slot has its own color plane and DCC metadata.
    // The metadata can be a subrange of a larger mapping.
    constexpr auto keys = start + 4 * tile;
    const auto colors_only = mappings;
    map_tile(keys, tile);
    auto compressed = [&](uint64_t last) {
        store(entries, std::array<uint64_t, 12>{start, keys, 0, 0, start + tile, keys + 4096, 0, 0, third, last});
    };
    store(stack + 8, std::array<uint64_t, 2>{0x208, 0});
    auto dcc_attr = set;
    dcc_attr.rcx = dcc_attr.r8 = 8;
    check(call(attr, dcc_attr) == dcc_attr.rax);
    store(stack + 8, std::array<uint64_t, 2>{1, 0});
    auto reject_metadata = [&](uint64_t last, std::string_view reason) {
        compressed(last);
        reject(group, reg, reason);
        check(!video.registration(handle) && video.pins().empty());
    };
    reject_metadata(0, "unsupported_video_buffer_group");
    reject_metadata(keys+1, "invalid_video_metadata");
    reject_metadata(UINT64_MAX-4095, "invalid_video_metadata");
    reject_metadata(start, "overlapping_video_buffers");
    reject_metadata(keys, "overlapping_video_buffers");
    reject_metadata(keys+tile, "video_metadata_unmapped");
    compressed(keys+8192);
    store(entries+16, uint64_t{1});
    reject(group, reg, "unsupported_video_buffer");
    store(entries+16, uint64_t{});
    store(attribute+48, uint32_t{0xffffffff});
    reject(group, reg, "unsupported_video_buffer_attribute");
    store(attribute+48, uint32_t{0x208});
    store(attribute+4, uint32_t{1});
    reject(group, reg, "unsupported_video_buffer_attribute");
    store(attribute+4, uint32_t{});
    check(!call(group, reg));
    const auto dcc_pins = video.pins();
    check(dcc_pins.size() == 6);
    for (uint32_t i = 0; i != 3; ++i) {
        check(dcc_pins[i].address == expected[i] && dcc_pins[i].size == tile);
        check(dcc_pins[i+3].address == keys + i*4096 && dcc_pins[i+3].size == 4096);
    }
    reject_wait(handle, 2, "unsupported_compressed_video_surface");
    checkpoint::Archive{}.save(path, {}, [&](auto& ar) { ar(video); });
    checkpoint::Archive{}.load(path, {}, [&](auto& ar) { ar(restored); });
    check(unlink(path) == 0);
    check(restored.registration(handle) && *restored.registration(handle) == *video.registration(handle));
    restored.validate_checkpoint(*engine, mappings);
    bad_restore(colors_only, "unowned_scoped_surface");
    check(!call(unregister, {.rdi=handle}) && video.pins().empty());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
