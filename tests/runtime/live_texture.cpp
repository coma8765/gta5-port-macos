#include "agc_stream_views.hpp"
#include "agc_tail_copy.hpp"
#include "agc_primitive_frame.hpp"
#include "records.hpp"
#include "runtime/direct_service_calls.hpp"
#include "dcb.hpp"
#include "sync.hpp"
#include "embedded_sites.hpp"
#include "runtime/agc_flip.hpp"
#include "runtime/agc_linear_upload_capture.hpp"
#include "agc_indirect.hpp"
#include "agc_post_draw.hpp"
#include "agc_prim.hpp"
#include "agc_primitive_groups.hpp"
#include "agc_pixel.hpp"
#include "agc_prim_tail.hpp"
#include "post_pixel.hpp"
#include "static_guard.hpp"
#include "random.hpp"
#include "agc_direct.hpp"
#include "agc_draw_auto.hpp"
#include "agc_pixel_reservation.hpp"
#include "runtime/agc_update_guards.hpp"
#include "agc_post_sampler_uc.hpp"
#include "runtime/agc_post_sampler_uc_origin.hpp"
#include "post_sampler_uc_proof.hpp"
#include "post_sampler_uc_registration.hpp"
#include "post_sampler_uc_checkpoint.hpp"
#include "post_sampler_uc_execution.hpp"

inline void test_register_snapshots() {
    using namespace ps5;
    auto engine = cpu::unicorn();
    constexpr uint64_t src = 0x100000, dst = src + 512;
    engine->map(src, 16384, 6);
    engine->protect_data(src, 16384, 6);
    auto check = [&]<size_t N>(runtime::RegisterSnapshot<N> snapshot) {
        if (snapshot.matches(*engine, src) || !snapshot.pin(*engine, src) ||
            !snapshot.matches(*engine, src, dst) || snapshot.matches(*engine, dst))
            throw std::runtime_error("incorrect payload ownership");
        for (auto address : {src, src + N - 1, dst, dst + N - 1}) {
            engine->write(address, std::array<uint8_t, 1>{1});
            if (snapshot.matches(*engine, src, dst))
                throw std::runtime_error("changed payload accepted");
            engine->write(address, std::array<uint8_t, 1>{0});
        }
        engine->write(src, std::array<uint8_t, 1>{1});
        engine->write(dst, std::array<uint8_t, 1>{1});
        if (snapshot.matches(*engine, src, dst))
            throw std::runtime_error("matching mutations accepted");
        engine->write(src, std::array<uint8_t, 1>{0});
        engine->write(dst, std::array<uint8_t, 1>{0});
    };
    check(runtime::RegisterSnapshot<256>{});
    for (bool outer : {false, true}) {
        const auto primitive = src + (outer ? 0x50 : 0x40);
        const auto pixel = outer ? src + 0x10 : src - 0x20;
        if (runtime::writer_site(primitive, src, false, 0, false, false, outer) ||
            runtime::writer_site(primitive, src, false, primitive, false, false, !outer) ||
            !runtime::writer_site(primitive, src, false, primitive, false, false, outer) ||
            runtime::writer_site(pixel, src, true, 0, false, outer, false) ||
            runtime::writer_site(pixel, src, true, 0, true, !outer, false) ||
            !runtime::writer_site(pixel, src, true, 0, true, outer, false))
            throw std::runtime_error("special writer fell through to generic reservation");
    }
    runtime::NestedPublication payload;
    if (payload.consume(dst, dst)) throw std::runtime_error("UC restart before pixel payload");
    payload.end = dst;
    if (payload.consume(dst - 8, dst) || payload.consume(dst, dst - 8) ||
        !payload.consume(dst, dst) || payload.consume(dst, dst))
        throw std::runtime_error("stale or repeated nested UC restart");
    check(runtime::RegisterSnapshot<48>{});
    check(runtime::RegisterSnapshot<8>{});
}
#include "agc_payload.hpp"
#include "agc_event.hpp"
#include "agc_compute.hpp"
#include "agc_compute_guard.hpp"
#include "agc_viewport.hpp"
#include "agc_vertex_copy.hpp"
#include "agc_vertices.hpp"
#include "agc_pair.hpp"
#include "agc_uc_pair.hpp"
#include "agc_topology.hpp"
#include "agc_rebind.hpp"
#include "agc_pixel_frame.hpp"
#include "agc_acquire.hpp"
#include "agc_scratch.hpp"
#include "agc_relocate.hpp"
#include "agc_patch.hpp"
#include "agc_builder.hpp"
#include "agc_interpolant.hpp"
#include "agc_tables.hpp"
#include "agc_shaders.hpp"
#include "agc_buffers.hpp"
#include "stream_copy.hpp"
#include "agc_copy_guard.hpp"
#include "runtime/dynamic_import.hpp"
#include "runtime/libc_continuation.hpp"
#include "runtime/texture_continuation.hpp"
#include "runtime/shader_upload.hpp"
#include "runtime/sample_decoder.hpp"
#include "runtime/decoded_upload.hpp"
#include "runtime/nested_gain.hpp"
#include "services/memory.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t frame = 0x100000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void import_returns() {
    auto engine = cpu::unicorn();
    constexpr uint64_t base = 0x400000, slot = base + 0x3000;
    engine->map(base, 4096, 1);
    // Different return PCs, including a negative displacement to the PLT.
    constexpr auto plt = base + 0x100;
    std::array<uint8_t, 6> jump{0xff, 0x25};
    const auto disp = int32_t(slot - (plt + 6));
    std::memcpy(jump.data() + 2, &disp, 4);
    engine->write(plt, jump);
    for (const auto ret : {base + 5, base + 0x288}) {
        std::array<uint8_t, 5> call{0xe8};
        const auto rel = int32_t(plt - ret);
        std::memcpy(call.data() + 1, &rel, 4);
        engine->write(ret - 5, call);
        auto matches = [&](uint64_t target) {
            return service_guard::direct_return(*engine, base, base + 4096, ret, target);
        };
        check(matches(slot) && !matches(slot + 8), "wrong direct import identity");
        check(!service_guard::direct_return(*engine, base, ret, ret, slot), "off-image return");
        engine->write(ret - 5, std::array<uint8_t, 1>{0xe9});
        check(!matches(slot), "jump accepted as CALL");
    }
    check(!service_guard::direct_return(*engine, base, base + 4096, base + 4, slot),
          "truncated CALL accepted");
}

void dcb_profile() {
    auto engine = cpu::unicorn();
    constexpr uint64_t bias = 0x400000;
    engine->map(bias + 0x1d000, 0x1000, 1);
    engine->map(bias + 0x22000, 0x1000, 1);
    engine->map(bias + 0x26f000, 0x1000, 1);
    auto rel32 = [&](uint64_t end, uint64_t target) {
        engine->write(bias + end - 4, std::bit_cast<std::array<uint8_t, 4>>(uint32_t(target - end)));
    };
    auto call = [&](uint64_t pc, uint64_t target) {
        engine->write(bias + pc, std::array<uint8_t, 1>{0xe8});
        rel32(pc + 5, target);
    };
    call(0x1d27b, 0x1db70);
    call(0x1db9e, 0x22670);
    call(0x226ba, 0x26fa50);
    engine->write(bias + 0x26fa50, std::array<uint8_t, 2>{0xff, 0x25});
    rel32(0x26fa56, 0x2252a10);
    check(verify_dcb_chain(*engine, bias), "generated DCB call chain");
    constexpr uint64_t submit = 0x700000, slot = bias + 0x2252a10;
    auto bound = [&] { return verify_dcb_slot(engine->memory(), bias, submit); };
    check(!bound(), "accepted unmapped DCB slot");
    engine->map(slot & ~uint64_t{4095}, 4096, 6);
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(submit));
    check(bound(), "generated DCB slot");
    check(engine->memory().write(slot, std::bit_cast<std::array<uint8_t, 8>>(submit + 2)) ==
              cpu::CopyResult::ok && !bound(), "accepted changed DCB slot");
    check(!verify_dcb_chain(*engine, bias * 2) && !verify_dcb_chain(*engine, UINT64_MAX),
          "unmapped or wrapped DCB chain");
    for (auto pc : {0x1d27b, 0x1db9e, 0x226ba}) {
        engine->write(bias + pc, std::array<uint8_t, 1>{0xe9});
        check(!verify_dcb_chain(*engine, bias), "accepted jump instead of DCB call");
        engine->write(bias + pc, std::array<uint8_t, 1>{0xe8});
    }
    rel32(0x26fa56, 0x2252a18);
    check(!verify_dcb_chain(*engine, bias), "accepted different DCB slot");
    rel32(0x26fa56, 0x2252a10);
    call(0x1db9e, 0x22671);
    check(!verify_dcb_chain(*engine, bias), "accepted interior DCB wrapper");

    engine->map(frame, 4096, 6);
    constexpr uint64_t sp = frame + 8, end = sp + 0x68;
    cpu::Registers r{.rsp = sp, .rdi = sp + 8, .rsi = 0x200004, .rdx = 1, .rbp = sp + 0x28};
    auto put = [&](unsigned offset, uint64_t value) {
        engine->write(sp + offset, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    auto valid = [&] { return verify_dcb_frame(engine->memory(), r, bias, frame, end); };
    put(0, bias + 0x226bf);
    put(8, r.rsi);
    put(16, 0xffffff0000000001ull);
    put(0x28, sp + 0x58);
    put(0x30, bias + 0x1dba3);
    put(0x60, bias + 0x1d280);
    check(valid(), "generated DCB frame with nonzero padding");
    // Move the complete frame, keeping the descriptor 8-byte aligned but
    // violating the stack alignment at the guest call.
    auto shifted = r;
    shifted.rsp = frame + 0x100;
    shifted.rdi = shifted.rsp + 8;
    shifted.rbp = shifted.rsp + 0x28;
    std::array<uint8_t, 0x68> copy{};
    engine->read(sp, copy);
    engine->write(shifted.rsp, copy);
    engine->write(shifted.rbp, std::bit_cast<std::array<uint8_t, 8>>(shifted.rsp + 0x58));
    check(!verify_dcb_frame(engine->memory(), shifted, bias, frame, frame + 4096),
          "accepted misaligned DCB call");
    check(!verify_dcb_frame(engine->memory(), r, bias, sp + 1, end) &&
          !verify_dcb_frame(engine->memory(), r, bias, frame, end - 1), "unbounded DCB frame");
    for (unsigned offset : {0, 8, 16, 0x28, 0x30, 0x60}) {
        std::array<uint8_t, 8> saved{};
        engine->read(sp + offset, saved);
        put(offset, 0);
        check(!valid(), "accepted mismatched DCB frame word");
        engine->write(sp + offset, saved);
    }
    ++r.rdi;
    check(!valid(), "accepted displaced DCB descriptor");
    --r.rdi;

    loader::Binding binding{};
    binding.type = 7;
    binding.target = slot;
    binding.value = submit;
    binding.decision = loader::BindingDecision::bound;
    binding.symbol = "UglJIZjGssM#A#B";
    binding.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, binding.symbol};
    binding.selected = loader::Provider{binding.required, loader::ProviderSource::runtime, submit};
    const auto site = dcb_site(*engine, binding, submit, bias, frame, end);
    auto reject = [&](std::string_view reason, uint64_t address, size_t bytes) {
        try {
            site.ranges(r);
        } catch (const gpu::Error& e) {
            check(reason == e.reason && e.address == address && e.bytes == bytes &&
                  e.submit_pc == submit && e.queue_id == 1 && e.draw_index == 0,
                  "wrong live DCB diagnostic");
            return;
        }
        throw std::runtime_error("accepted invalid live DCB submission");
    };
    reject("invalid_dcb_slot", slot, 8);
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(submit));
    engine->map(0x200000, 16384, 6);
    engine->protect_data(0x200000, 16384, 6);
    check(site.ranges(r).commands.address == r.rsi, "valid live DCB command range");
    put(16, 2);
    reject("invalid_dcb_frame", sp, 104);
    put(16, 0x100000001);
    reject("unsupported_dcb_flags", r.rdi, 16);
    for (auto count : {0u, 65537u, 0xfffffu, 0x100000u}) {
        put(16, r.rdx = count);
        reject("invalid_dcb_range", r.rsi, count * 4);
    }
    put(16, r.rdx = 1);
    for (uint64_t base : std::array<uint64_t, 3>{0, 0x200001, UINT64_MAX - 3}) {
        put(8, r.rsi = base);
        reject("invalid_dcb_range", base, 4);
    }
}

void reset_queue() {
    constexpr uint64_t desc = 0x20000, buffer = 0x30000, up = buffer + 4;
    auto engine = cpu::unicorn();
    engine->map(desc, 16384, 6);
    engine->map(buffer, 16384, 6);
    auto& memory = engine->memory();
    using Descriptor = std::array<uint64_t, 7>;
    using Payload = std::array<uint32_t, 6>;
    const Descriptor initial{buffer, buffer + 24, up, 0, 1, 2, 0xaabbccdd00000001ull};
    auto store = [&](const Descriptor& d) {
        engine->write(desc, std::bit_cast<std::array<uint8_t, sizeof(d)>>(d));
    };
    auto read = [&]<typename T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        check(memory.read(address, bytes) == cpu::CopyResult::ok, "command readback");
        return std::bit_cast<T>(bytes);
    };
    cpu::Registers args{.rdi = desc, .rsi = 2, .rdx = 9};
    auto reject = [&] {
        const auto before = read(desc, Descriptor{});
        const auto data = read(buffer, Payload{});
        try {
            agc_reset_queue(*engine, args);
        } catch (const std::runtime_error&) {
            check(before == read(desc, Descriptor{}) && data == read(buffer, Payload{}),
                  "failed reset changed guest memory");
            return;
        }
        throw std::runtime_error("unexpected queue reset");
    };
    store(initial);
    reject(); // CPU-only destination
    engine->protect_data(buffer, 16384, 6);
    args.rdx = 16;
    reject();
    args.rdx = 9;
    args.rsi = 4096;
    reject();
    args.rsi = 2;
    for (auto [field, value] : std::array<std::array<uint64_t, 2>, 6>{{
             {0, up + 4}, {1, up - 4}, {2, up + 1}, {3, up - 4}, {3, buffer + 28}, {3, up + 8}}}) {
        auto bad = initial;
        bad[field] = value;
        store(bad);
        reject();
    }
    store({desc, desc + 56, desc + 16, 0, 0, 0, 0});
    engine->protect_data(desc, 16384, 6);
    reject(); // Cursor aliases the packet.
    store(initial);
    check(agc_reset_queue(*engine, args) == up, "wrong first packet address");
    args.rdx = 15;
    check(agc_reset_queue(*engine, args) == up + 8, "wrong second packet address");
    auto expected = initial;
    expected[2] += 16;
    check(read(desc, Descriptor{}) == expected &&
          read(buffer, Payload{}) == Payload{0, 0xc0001200, 9, 0xc0001200, 15, 0}, "wrong reset packets");
    reject(); // Only the reserved word remains, even with a callback installed.
    store(initial);
    store({buffer, buffer + 24, buffer, buffer + 24, 0, 0, 0});
    cpu::Registers flip{.rdi = desc, .rsi = 1, .rdx = 2, .rcx = 1, .r8 = 0x123456789abcdef0ull};
    check(agc_set_flip(*engine, flip) == buffer && read(desc, Descriptor{})[2] == buffer + 24 &&
          read(buffer, Payload{}) == Payload{0xc004105c, 1, 2, 1, 0x9abcdef0, 0x12345678}, "flip packet");
    store(initial);
    engine->protect_data(desc, 16384, 4);
    reject(); // Restore the previous packet if cursor publication fails.
}

void linear_sampled_capture() {
    using namespace ps5::gpu;
    constexpr Address atlas = services::DirectMemory::base;
    constexpr uint64_t size = 65536, page = 0x210000;
    auto engine = cpu::unicorn();
    engine->map(page, 4096, 6);
    services::DirectMemory direct;
    direct.allocate(engine->memory(), size, size, 12, page);
    direct.map_named(engine->memory(), page + 8, size, 0x32, 0, 0, size, page + 16,
                     [&](uint64_t, auto view) { view.install(*engine); });
    const std::vector<Word> words{
        0xc0087600, 0xc, Word(atlas >> 8), 0xc3800000, (255u << 14) | 15, 0xd0000fac,
        0, 0x700000, 0, 0,
        0xc0039f00, 0x110000, 0, 0x80000000, 8,
        0xc0012d00, 3, 2};
    const Word targets[] = {
        0x318, Word((atlas + 8 * size) >> 8), 0x31b, 0, 0x31c, 0x8028, 0x31d, 0,
        0x31e, 0x48, 0x390, 0, 0x3b0, 0, 0x3b8, 0x4dc6c000};
    const auto target_bytes = std::as_bytes(std::span(targets));
    const Snapshot target{0x110000, std::span(reinterpret_cast<const uint8_t*>(target_bytes.data()),
                                              target_bytes.size())};
    SubmissionCapture capture{Origin::live, 1, 1, 0x800000, {0x100000, words}};
    FrameCommands frame{};
    for (const auto& draw : CommandReducer{}.reduce({words, std::span(&target, 1)}))
        frame.events.emplace_back(draw);
    auto take = [&](uint64_t pitch) {
        return capture_linear_upload(*engine, direct, capture, frame, {{atlas, size}, pitch});
    };
    auto reject = [&](uint64_t pitch, std::string_view reason) {
        try {
            (void)take(pitch);
        } catch (const Error& e) {
            check(reason == e.reason, "wrong linear sampled capture rejection");
            return;
        }
        throw std::runtime_error("invalid linear sampled capture accepted");
    };
    check(take(256).has_value(), "matching linear pitch rejected");
    const auto fallback = capture_linear_upload(*engine, direct, capture, frame, {{atlas, size}, 256}, {}, true);
    check(fallback && !fallback->lease && fallback->payload().size() == size, "unshared atlas fallback");
    reject(512, "invalid_linear_texture_descriptor");
    frame.events.emplace_back(SyncEvent{SyncOp::standalone_release, 1, atlas - 8, 0, 0, 4u << 29});
    check(take(256).has_value(), "disjoint qword release rejected");
    std::get<SyncEvent>(frame.events.back()).address = atlas;
    reject(256, "replay_memory_write_alias");
    std::get<SyncEvent>(frame.events.back()).mask = 5u << 29;
    reject(256, "unsupported_replay_memory_write");

    constexpr Address second = atlas + size;
    direct.allocate(engine->memory(), 3 * size, size, 12, page);
    engine->write(page + 8, std::array<uint8_t, 8>{});
    direct.map_named(engine->memory(), page + 8, 3 * size, 0x32, 0, size, size, page + 16,
                     [&](uint64_t, auto view) { view.install(*engine); });
    engine->write(atlas, std::array<uint8_t, 4>{3, 4, 5, 6});
    engine->write(second, std::array<uint8_t, 4>{9, 8, 7, 6});
    auto both = words;
    both.insert(both.end(), words.begin(), words.end());
    both[words.size() + 2] = Word(second >> 8);
    const auto collect = [&](BufferRange dcb = {0x100000, 4096}) {
        FrameCommands frame{};
        auto draw_capture = capture;
        draw_capture.commands.words = both;
        for (const auto& draw : CommandReducer{}.reduce({both, std::span(&target, 1)}))
            frame.events.emplace_back(draw);
        return capture_linear_sampled_backings(*engine, direct, draw_capture, frame,
                                              LinearTextureUpload{{atlas, size}, 256}, dcb);
    };
    const auto captured = collect();
    check(captured.size() == 2 && captured[0].resource.address == atlas && captured[0].resource.bytes[0] == 3 &&
          captured[1].resource.address == second && captured[1].resource.bytes[0] == 9,
          "distinct sampled images did not preserve their live bytes");
    const auto interior = second + size / 2;
    both[words.size() + 2] = Word(interior >> 8);
    engine->write(interior, std::array<uint8_t, 4>{7, 6, 5, 4});
    const auto subview = collect();
    check(subview.size() == 2 && subview[1].resource.address == interior &&
          subview[1].resource.bytes.size() == size && subview[1].resource.bytes.front() == 7,
          "descriptor-derived texture inside one mapped allocation did not retain its exact bytes");
    try {
        (void)collect({second, size});
        throw std::runtime_error("accepted a texture overlapping the inactive DCB");
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "linear_texture_has_gpu_writer", "wrong DCB alias rejection");
    }
    both[words.size() + 2] = Word((second + 3 * size - size / 2) >> 8);
    try {
        (void)collect();
        throw std::runtime_error("accepted an unowned second image");
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "unowned_linear_texture_upload", "wrong multi-image rejection");
    }
}

void secondary_heap() {
    services::Heap heap;
    heap.enable_secondary_arena();
    constexpr uint64_t request = 8 * 1024 * 1024;
    constexpr uint64_t resident = services::Heap::capacity - 746928;
    const auto first = heap.malloc(resident);
    check(first == services::Heap::base, "secondary arena changed primary first-fit");
    const auto decoded = heap.malloc(request);
    check(decoded == services::Heap::secondary_base && heap.owns(decoded, request),
          "decoder allocation did not use secondary arena");
    check(heap.contains(decoded + request - 1, 1) && !heap.contains(decoded, request + 1),
          "secondary ownership crossed the allocation boundary");
    const auto scratch = heap.malloc(request);
    check(scratch == decoded + request && !heap.malloc(request), "secondary capacity not enforced");
    heap.free(decoded);
    heap.free(scratch);
    check(heap.malloc(services::Heap::secondary_capacity) == decoded, "secondary free ranges did not coalesce");
    check(!heap.contains(services::Heap::base + services::Heap::capacity, 1), "heap claimed the gap");
}

void expanded_heap() {
    using services::Heap;
    constexpr uint64_t remaining = 746928;
    constexpr uint64_t scratch = 8 * 1024 * 1024, decoded = scratch + 2048;
    constexpr auto end = Heap::secondary_base + Heap::expanded_capacity;
    static_assert(Heap::expanded_capacity == 64 * 1024 * 1024);
    for (const auto capacity : {Heap::secondary_capacity, Heap::expanded_capacity}) {
        Heap heap;
        heap.enable_secondary_arena(capacity);
        check(heap.malloc(Heap::capacity - remaining) == Heap::base, "unexpected resident allocation");
        const auto image = heap.malloc(decoded);
        check(image == Heap::secondary_base, "decoder did not spill to secondary heap");
        const auto temp = heap.malloc(scratch);
        if (capacity == Heap::secondary_capacity) {
            check(!temp && heap.owns(image, decoded) && !heap.overlaps_arena(image + capacity, 1),
                  "legacy secondary heap exceeded its limit");
            continue;
        }
        check(temp == image + decoded && heap.owns(temp, scratch), "expanded heap lost scratch space");
        check(heap.overlaps_arena(end - 1, 1) && !heap.overlaps_arena(end, 1) &&
              !heap.overlaps_arena(end - 1, 0), "expanded heap range mismatch");
        const auto tail = heap.malloc(capacity - decoded - scratch);
        check(tail == temp + scratch && heap.malloc(remaining) == Heap::base + Heap::capacity - remaining &&
              !heap.malloc(1), "expanded heap exhaustion");
        heap.free(image);
        heap.free(tail);
        heap.free(temp);
        check(!heap.malloc(capacity + 1) && heap.malloc(capacity) == image &&
              heap.contains(end - 1, 1) && !heap.contains(end, 1), "expanded heap coalescing or limit");
    }
}

void decoded_upload() {
    constexpr PlatformCall block{Service::sampler_block, 0x1000, 0x2000, frame - 232,
                                 frame - 184, 0, 0, frame - 80};
    constexpr PlatformCall play{Service::sampler_play, 0x1002, 0x3000, frame - 200, frame - 168, 0, 1};
    constexpr std::array sites{block, play};
    struct Voices {
        uint64_t playing{};
        bool sampler_ready(uint64_t id) const { return id == 0x10fe || id == 0x104d; }
        bool voice_playing(uint64_t id) const { return playing == id; }
    } voices;
    DecodedUpload upload;
    std::map<uint64_t, uint64_t> words{{block.output + 24, block.options}};
    auto select = [&](const PlatformCall& call, uint64_t voice, uint64_t depth = 0) {
        cpu::Exit exit{cpu::Reason::service,
            {.rip = call.trap_pc + 1, .rsp = call.rsp - depth, .rdi = voice,
             .rsi = call.output, .rdx = call.length}, {}, call.trap_pc};
        return upload.select(sites, exit, call.return_pc, voices,
                             [&](uint64_t address) { return words.at(address); });
    };
    constexpr uint64_t stereo = 0x600000, mono = 0x610000;
    upload.record(stereo, 40, 10);
    upload.record(mono, 32, 16);
    auto& data = words[block.output + 8];
    auto& bytes = words[block.options + 8];
    auto& frames = words[block.options + 24];
    data = stereo;
    bytes = 40;
    frames = 10;
    check(!select(play, 0x10fe) && !select(block, 0) && !select(block, 0x104e), "unprepared voice");
    check(!select(block, 0x10fe, 64), "wrong sample frame");
    words[block.output + 24] += 8;
    check(!select(block, 0x10fe), "moved block descriptor");
    words[block.output + 24] = block.options;
    data += 4;
    check(!select(block, 0x10fe), "interior PCM address");
    data = stereo;
    for (auto extent : {36, 44, 65536}) {
        bytes = extent;
        check(!select(block, 0x10fe), "inexact PCM extent");
    }
    bytes = 40;
    frames = 20;
    check(!select(block, 0x10fe), "stereo interpreted as mono");
    frames = 10;
    auto queued = select(block, 0x10fe).value();
    check(queued.source == 0x10fe && !select(play, 0x10fe), "advanced before block RET");
    upload.returned(queued);
    check(!select(block, 0x104d) && !select(play, 0x104d) && !select(play, 0x10fe, 64),
          "changed queued voice or play frame");
    auto run = select(play, 0x10fe).value();
    check(run.source == queued.source, "lost queued voice");
    upload.returned(run);
    voices.playing = run.source;
    check(!select(play, run.source) && !select(block, run.source), "replayed playing voice");
    data = mono;
    bytes = 32;
    frames = 16;
    queued = select(block, 0x104d).value();
    upload.returned(queued);
    run = select(play, 0x104d).value();
    check(queued.source == 0x104d && run.source == queued.source, "nonconsecutive guest voice");
    upload.returned(run);
    check(!select(play, 0x104d), "replayed completed PLAY");

    auto continuing = sites;
    continuing[0].parent_return = 0x8100;
    continuing[1].parent_return = 0x8120;
    constexpr uint64_t depth = 0x1800;
    const auto shifted_base = block.rsp - depth;
    const auto wrapper = shifted_base + 88;
    const auto shifted_command = block.output - depth;
    const auto shifted_descriptor = block.options - depth;
    words[wrapper] = shifted_base + 200;
    words[wrapper + 8] = continuing[0].parent_return;
    words[shifted_command + 8] = stereo;
    words[shifted_command + 24] = shifted_descriptor;
    words[shifted_descriptor + 8] = 40;
    words[shifted_descriptor + 24] = 10;
    voices.playing = 0;
    const char* rejection{};
    auto continuing_call = [&](const PlatformCall& site, uint64_t previous = 0, uint64_t voice = 0x104d) {
        rejection = nullptr;
        cpu::Exit exit{cpu::Reason::service,
            {.rip = site.trap_pc + 1, .rsp = site.rsp - depth, .rdi = voice,
             .rsi = site.output - depth, .rdx = site.length, .rbp = wrapper}, {}, site.trap_pc};
        return upload.select_continuing(continuing, exit, site.return_pc, frame - 16384, frame,
            previous, voices, [&](uint64_t address) { return words.at(address); }, &rejection);
    };
    check(!continuing_call(play, shifted_base), "late PLAY accepted without a checked block return");
    words[wrapper + 8] = 0x8200;
    check(!continuing_call(block), "unowned late sampler parent accepted");
    words[wrapper + 8] = continuing[0].parent_return;
    words[shifted_command + 8] = stereo + 4;
    check(!continuing_call(block) && rejection && std::string_view(rejection) == "invalid_continuing_sampler_extent",
          "unowned late sample address was not identified");
    words[shifted_command + 8] = stereo;
    voices.playing = 0x104d;
    check(!continuing_call(block) && rejection && std::string_view(rejection) == "invalid_continuing_sampler_voice",
          "late upload accepted or misreported a playing voice");
    voices.playing = 0;
    const auto late_block = continuing_call(block).value();
    check(late_block.output == shifted_command && late_block.options == shifted_descriptor,
          "late block used stale stack addresses");
    upload.returned(late_block);
    words[wrapper + 8] = continuing[1].parent_return;
    check(!continuing_call(play, shifted_base, 0x10fe), "late PLAY changed voice");
    check(!continuing_call(play, shifted_base - 16), "late PLAY accepted a different stack frame");
    const auto late_play = continuing_call(play, shifted_base).value();
    check(late_play.output == play.output - depth && late_play.source == late_block.source,
          "late PLAY used stale stack addresses");
    upload.returned(late_play);
}

void sample_decoder() {
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    constexpr uint64_t fs = 0x400000, stack = fs + 0x2000, input = 0x800000;
    static constexpr uint64_t size = 16384;
    engine->map(stack, size, 6);
    engine->map(input, 4096, 4); // Zero-filled malformed stream.
    services::DirectMemory direct;
    direct.allocate(memory, size, size, 12, stack);
    constexpr auto output = services::DirectMemory::base;
    direct.map_named(memory, stack + 8, size, 2, 0, 0, size, stack + 16,
                     [&](uint64_t, auto view) { view.install(*engine); }, true);
    constexpr std::array<uint8_t, 8> sentinel{1, 2, 3, 4, 5, 6, 7, 8};
    engine->write(output, sentinel);
    SampleDecoder site{0x1000, 0x1010, 0x1020, input, input + 32,
        [](cpu::Engine&, uint64_t entry, uint64_t caller) { return entry == 0x1000 && caller == 0x1020; }};
    cpu::Registers r{.rip = site.entry, .rsp = stack + 136, .fs = fs, .rdi = 0x50000000,
                     .rsi = 2, .rdx = output, .rcx = 4, .rbp = stack + 256};
    auto put = [&](unsigned offset, auto value) {
        engine->write(r.rbp - offset, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(120, site.caller);
    put(104, output);
    put(96, 8u);
    put(92, 2u);
    put(88, r.rdi);
    put(68, 32u);
    put(64, input);
    put(36, 48000u);
    put(32, 2u);
    using Clock = std::chrono::steady_clock;
    auto reject = [&](std::string_view reason, uint64_t extent = size, std::stop_token cancel = {},
                      Clock::time_point deadline = Clock::time_point::max()) {
        try {
            decode_samples(*engine, site, r, fs, output, extent, direct, cancel, deadline);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            std::array<uint8_t, 8> after{};
            check(memory.read(output, after) == cpu::CopyResult::ok && after == sentinel,
                  "failed sample decode published output");
            return;
        }
        throw std::runtime_error("accepted invalid sample decode");
    };
    ++r.fs;
    reject("invalid_decoder_frame");
    --r.fs;
    put(120, site.caller + 1);
    reject("invalid_decoder_frame");
    put(120, site.caller);
    ++r.rdi;
    reject("invalid_decoder_arguments");
    --r.rdi;
    put(68, 33u);
    reject("invalid_decoder_arguments");
    put(68, 32u);
    put(92, 3u);
    reject("invalid_decoder_arguments");
    put(92, 2u);
    reject("invalid_decoder_arguments", sentinel.size() - 1);
    reject("invalid_decoder_arguments", size + 1);
    std::stop_source stop;
    stop.request_stop();
    reject("cancelled", size, stop.get_token());
    reject("deadline", size, {}, Clock::now());
    reject(services::vorbis_available() ? "invalid_vorbis_stream" : "vorbis_unavailable");

    SampleStream stream;
    services::Heap heap;
    r.rdi = input;
    r.rsi = 32;
    r.rdx = r.rbp - 12;
    r.rcx = 0;
    put(12, 0x12345678u);
    auto reject_open = [&](std::string_view reason, std::stop_token cancel = {}) {
        try {
            stream.invoke(*engine, site, r, fs, heap, 0, 0, direct, cancel,
                          std::chrono::steady_clock::time_point::max());
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            std::array<uint8_t, 4> error{};
            check(!stream.active() && !stream.index() && !heap.owns(services::Heap::base) &&
                  memory.read(r.rbp - 12, error) == cpu::CopyResult::ok &&
                  std::bit_cast<uint32_t>(error) == 0x12345678u, "failed decoder open published success");
            return;
        }
        throw std::runtime_error("accepted invalid decoder open");
    };
    for (auto reg : {&r.rdi, &r.rsi, &r.rdx, &r.rcx}) {
        ++*reg;
        reject_open("invalid_decoder_arguments");
        --*reg;
    }
    ++r.rip;
    reject_open("invalid_decoder_frame");
    --r.rip;
    auto verified = site.verified;
    site.verified = nullptr;
    reject_open("invalid_decoder_frame");
    site.verified = verified;
    --site.source_end;
    reject_open("invalid_decoder_arguments");
    ++site.source_end;
    std::stop_source cancelled;
    cancelled.request_stop();
    reject_open("cancelled", cancelled.get_token());
    reject_open(services::vorbis_available() ? "invalid_vorbis_stream" : "vorbis_unavailable");
}

// The optional CTest fixture is a 256 ms, 48 kHz stereo tone.
void sample_stream(const char* path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> tone(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    constexpr uint64_t stack = 0x404000, input = 0x800000, size = 65536;
    constexpr uint32_t frames = 12288, samples = frames * 2, bytes = samples * 2;
    constexpr auto output = services::DirectMemory::base;
    check(!tone.empty() && tone.size() <= size, "invalid generated tone");
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(stack, 16384, 6);
    engine->map(input, size, 4);
    engine->write(input, tone);
    services::Heap heap;
    services::DirectMemory direct;
    direct.allocate(memory, size, size, 12, stack);
    direct.map_named(memory, stack + 8, size, 2, 0, 0, size, stack + 16,
                     [&](uint64_t, auto view) { view.install(*engine); }, true);
    SampleStream stream;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (unsigned pass : {0u, 1u}) {
        // Reopen on a different worker frame to detect stale ownership.
        const auto fs = stack - 0x2000 - pass * 4096, base = stack + 256 + pass * 256;
        cpu::Registers r{.rsp = base - 120, .fs = fs, .rbp = base};
        auto put = [&](unsigned offset, auto value) {
            engine->write(base - offset, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
        };
        auto read = [&](uint64_t address, auto& value) {
            check(memory.read(address, {reinterpret_cast<uint8_t*>(&value), sizeof(value)}) == cpu::CopyResult::ok,
                  "unreadable sample result");
        };
        auto invoke = [&] {
            const uint64_t entry = 0x1000 + 32 * stream.index();
            SampleDecoder site{entry, entry + 8, entry + 16, input, input + tone.size(),
                [](cpu::Engine&, uint64_t pc, uint64_t caller) { return caller == pc + 16; }};
            r.rip = entry;
            put(120, site.caller);
            return stream.invoke(*engine, site, r, r.fs, heap, output, size, direct, {}, deadline);
        };
        auto step = [&](unsigned index) {
            check(stream.index() == index, "wrong decoder stage");
            const auto result = invoke();
            stream.returned();
            return result;
        };
        auto reject_handle = [&] {
            try {
                invoke();
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "invalid_decoder_handle") throw;
                check(stream.active() && stream.index() == 1, "invalid handle advanced decoder");
                return;
            }
            throw std::runtime_error("accepted foreign decoder handle");
        };
        put(64, input);
        put(68, uint32_t(tone.size()));
        put(12, 99u);
        r.rdi = input;
        r.rsi = tone.size();
        r.rdx = base - 12;
        const auto token = step(0);
        uint32_t error{};
        read(base - 12, error);
        check(!error && stream.active() && heap.owns(token, 16), "decoder open");
        put(88, token);
        r.rdi = base - 36;
        r.rsi = token + 16;
        reject_handle();
        r.rsi = token;
        put(88, token + 16);
        reject_handle();
        put(88, token);
        r.fs = fs - 4096;
        reject_handle();
        r.fs = fs;
        check(step(1) == base - 36, "decoder info pointer");
        std::array<uint32_t, 6> info{};
        read(base - 36, info);
        check(info[0] == 48000 && info[1] == 2 && std::ranges::all_of(info, [](auto x) { return x != 0; }),
              "decoder info words");
        r.rdi = token;
        check(step(2) == 0 && step(3) == frames, "decoder status or length");
        put(92, frames);
        put(96, bytes);
        put(104, output);
        r.rsi = info[1];
        r.rdx = output;
        r.rcx = samples;
        std::array<int16_t, samples + 1> pcm;
        pcm.fill(12345);
        engine->write(output, {reinterpret_cast<const uint8_t*>(pcm.data()), sizeof(pcm)});
        check(step(4) == frames, "decoder frame count");
        read(output, pcm);
        check(pcm.back() == 12345, "decoder overran output");
        for (unsigned i = 0; i < samples; i += 8192) {
            const auto [lo, hi] = std::ranges::minmax(std::span(pcm).subspan(i, 8192));
            check(lo < -100 && hi > 100 && hi < 12345, "missing decoded samples");
        }
        check(step(5) == 0 && step(6) == 0 && !stream.active() && !stream.index() && !heap.owns(token),
              "decoder close did not release guest handle");
    }
}

void layout() {
    Result result;
    result.allocation = pixel_address;
    auto& r = result.exit.state;
    r = {.rdi = 1835008, .rsi = 65536, .rdx = 12, .rcx = frame - 280};
    check(verify_texture_layout(result, frame), "valid layout");
    for (auto* field : {&r.rdi, &r.rsi, &r.rdx, &r.rcx}) {
        *field ^= 1;
        check(!verify_texture_layout(result, frame), "invalid layout argument");
        *field ^= 1;
    }
    result.allocation.reset();
    check(!verify_texture_layout(result, frame), "missing pixel allocation");
}

void mapping() {
    auto engine = cpu::unicorn();
    engine->map(frame - 16384, 16384, 6);
    engine->map(texture_address, texture_size, 6);
    auto locals = [&](uint32_t row, uint32_t pitch) {
        engine->write(frame - 192, std::bit_cast<std::array<uint8_t, 8>>(std::array{row, pitch}));
    };
    cpu::Registers r{.rdi = texture_address, .rsi = pixel_address, .rdx = 3200};
    auto valid = [&] { return verify_texture_map(*engine, r, frame); };
    locals(0, 832);
    check(!valid(), "CPU-only texture");
    engine->protect_data(texture_address, texture_size - 16384, 6);
    check(!valid(), "last page lacks GPU visibility");
    engine->protect_data(texture_address + texture_size - 16384, 16384, 6);
    check(valid(), "valid mapping");
    locals(0, 800);
    check(!valid(), "unpadded pitch");
    locals(1, 832);
    check(!valid(), "wrong first row");
    locals(0, 832);
    for (auto* field : {&r.rdi, &r.rsi, &r.rdx}) {
        *field ^= 1;
        check(!valid(), "invalid first-row copy argument");
        *field ^= 1;
    }
    check(!verify_texture_map(*engine, r, frame + 16384), "unreadable locals");
}

void scalar_heap_calls() {
    constexpr uint64_t pc = 0x4000, ret = 0x802345;
    const LibcContinuation ranges{0x800000, 0x810000, frame - 4096, frame, services::Heap::base};
    cpu::Exit exit{cpu::Reason::service, {.rip = pc + 1, .rsp = frame - 56}, {}, pc};
    services::Heap heap;
    std::set<uint64_t> objects;
    auto binding = [](std::string nid) {
        loader::Binding b;
        b.symbol = nid + "#B#Z";
        b.type = 7;
        b.value = pc;
        b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
        b.decision = loader::BindingDecision::bound;
        return b;
    };
    LiveHeapPhase phase{true, true, 3, 3, 2, 2};
    auto select = [&](const loader::Binding& b, uint64_t caller = 0x802345) {
        return scalar_heap_call(phase, ranges, heap, objects, b, exit, caller);
    };
    auto alloc = binding(services::operator_new_nid);
    auto release = binding(services::operator_delete_nid);
    auto& r = exit.state;
    r.rdi = 8;
    phase.recording = false;
    check(!select(alloc), "allocation in frame prelude");
    phase.recording = true;
    ++phase.returned;
    check(!select(alloc), "allocation between submit and suspension");
    ++phase.suspended;
    ++phase.parked;
    check(!select(alloc), "allocation with outstanding worker");
    ++phase.joined;
    check(select(alloc).value().length == r.rdi, "missing allocation during dynamic recording");
    for (auto size : std::array<uint64_t, 6>{0, 1, 8, 65, services::Heap::capacity, UINT64_MAX}) {
        r.rdi = size;
        const auto call = select(alloc);
        check(call && call->service == Service::operator_new && call->trap_pc == pc &&
              call->rsp == r.rsp && call->return_pc == ret && call->length == size, "wrong scalar new argument");
    }
    check(!select(binding("hdm0YfMa7TQ")) && !select(binding("3yxLpdKD0RA")) &&
          !select(binding("ryUxD-60bKM")), "new overload mismatch");
    r.rdi = 0;
    for (auto b : {alloc, release}) {
        check(!select(b, ranges.image_begin - 1) && !select(b, ranges.image_end), "invalid heap return");
        r.rsp += 8;
        check(!select(b), "misaligned heap frame");
        r.rsp -= 8;
        auto reserved = ranges;
        reserved.allocator = PlatformCall{Service::callback_allocate, pc, ret, r.rsp, 0};
        check(!scalar_heap_call(phase, reserved, heap, objects, b, exit, ret), "reserved allocator callback");
        b.deferred = true;
        check(!select(b), "deferred heap binding");
        b.deferred = false;
        b.selected->identity.module = "unrelated.prx";
        check(!select(b), "foreign heap provider");
        b.selected->identity = b.required;
        ++b.value;
        check(!select(b), "wrong heap trap");
    }
    check(select(release).value().service == Service::operator_delete, "delete nullptr");
    r.rdi = heap.malloc(15);
    check(!select(release), "delete of malloc storage");
    r.rdi = heap.operator_new(16);
    check(!select(release), "delete of unrelated scalar object");
    objects.insert(r.rdi);
    check(select(release).value().output == r.rdi, "wrong scalar delete argument");
    ++r.rdi;
    check(!select(release), "interior scalar delete");
    --r.rdi;
    heap.free(r.rdi);
    check(!select(release), "stale scalar delete");
}

void libc_calls() {
    constexpr uint64_t pc = 0x4000;
    services::Heap heap;
    const auto reserved = heap.malloc(8192);
    std::array<uint64_t, 16> callables;
    for (auto& slot : callables) slot = heap.operator_new(16);
    const auto temporary = heap.malloc(32);
    LibcContinuation ranges{0x800000, 0x810000, frame - 4096, frame, temporary};
    cpu::Exit exit{cpu::Reason::service, {.rip = pc + 1, .rsp = frame - 56}, {}, pc};
    auto& r = exit.state;
    std::vector<PlatformCall> updates;
    auto resolve = [&](std::string symbol, bool deferred = false) {
        loader::Binding b;
        b.symbol = symbol;
        b.type = 7;
        b.value = pc;
        b.deferred = deferred;
        b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
        b.decision = loader::BindingDecision::bound;
        const auto cached = dynamic_import(b, pc);
        const auto call = next_libc_call(ranges, heap, b, exit, 0x800123, updates);
        if (scalar_import(b, pc)) {
            check(cached.binding == &b && cached.matches && cached.scalar && call &&
                  cached.service == call->service && cached.operation == call->output,
                  "cached scalar dispatch must match checked continuation");
            check(!dynamic_import(b, pc + 1).matches, "reject wrong scalar trap");
            b.selected->identity.module = "unrelated.prx";
            check(!dynamic_import(b, pc).matches, "reject wrong scalar provider");
            b.selected->identity = b.required;
            b.required.module = "unrelated.prx";
            check(!dynamic_import(b, pc).matches, "reject wrong scalar requirement");
        }
        if (deferred) check(!cached.matches && !cached.scalar, "deferred import must not enter scalar cache");
        return call;
    };
    {
        auto engine = cpu::unicorn();
        engine->map(frame - 4096, 4096, 6);
        const auto saved = r;
        r.rsp = frame - 0x308;
        r.rdi = frame - 0x100;
        r.rsi = frame - 0x200;
        std::array<uint8_t, sizeof(scratch_words)> source{}, before{}, after{};
        source.fill(0x55);
        before.fill(0xaa);
        r.rdx = source.size();
        engine->write(r.rsi, source);
        engine->write(r.rdi, before);
        check(resolve("Q3VBxCXhUHs#D#E").value().service == Service::copy, "ordinary stack copy");
        updates = {{Service::scratch_copy, pc, 0x800123, r.rsp - 16, 0},
                   {Service::scratch_copy, pc, 0x800123, r.rsp + 16, 0}};
        const auto fallback = resolve("Q3VBxCXhUHs#D#E");
        if (fallback) services::guest_memcpy(engine->memory(), r.rdi, r.rsi, r.rdx);
        check(engine->memory().read(r.rdi, after) == cpu::CopyResult::ok && after == before && !fallback,
              "wrong-depth scratch frame fell back to stack copy");
        updates.clear();
        r = saved;
    }
    heap.retire_callable(callables.front());
    check(!heap.owns(callables.front()), "deleted callable still live");
    r.rdi = 16;
    auto allocation = resolve("gQX+4GDQjpM#D#E").value();
    r.rdi = heap.malloc(allocation.length);
    r.rdx = 16;
    check(r.rdi >= temporary && resolve("8zTFvBIAIN8#D#E").value().service == Service::fill,
          "temporary fill after callable delete");
    r.rsi = temporary;
    check(resolve("Q3VBxCXhUHs#D#E").value().service == Service::copy, "temporary copy after delete");
    check(resolve("tIhsqj0qsFE#D#E").value().service == Service::deallocate, "temporary free after delete");
    heap.free(r.rdi);
    r.rsi = 0;
    for (size_t i = 1; i < callables.size(); ++i) {
        r.rdi = callables[i];
        check(heap.owns(r.rdi, 16) && !resolve("8zTFvBIAIN8#D#E") && !resolve("tIhsqj0qsFE#D#E"),
              "parked callable exposed to libc");
    }
    r.rdi = r.rdx = 0;
    check(resolve("Q4rRL34CEeE#D#E").value().service == Service::sinf, "scalar sine");
    check(resolve("-P6FNMzk2Kc#D#E").value().service == Service::cosf, "scalar cosine");
    check(resolve("88Vv-AzHVj8#D#E").value().service == Service::fmodf, "scalar remainder");
    check(!resolve("88Vv-AzHVj8#D#E", true), "deferred scalar remainder");
    check(resolve("eS+MVq+Lltw#D#E").value().service == Service::remainderf, "nearest-even scalar remainder");
    check(!resolve("eS+MVq+Lltw#D#E", true), "deferred nearest-even scalar remainder");
    for (size_t i = 0; i < services::float_math_imports.size(); ++i) {
        const auto symbol = std::string(services::float_math_imports[i].nid) + "#D#E";
        const auto resolved = resolve(symbol);
        check(resolved && resolved->service == Service::float_math && resolved->output == i,
              "typed float math service");
        check(!resolve(symbol, true), "deferred float math service");
    }
    r.rdi = 32;
    check(resolve("gQX+4GDQjpM#D#E").value().service == Service::allocate, "malloc");
    check(!resolve("gQX+4GDQjpM#D#E", true), "deferred malloc");
    r.rdi = 0;
    r.rsi = 565107;
    auto fresh = resolve("Y7aJ1uydPMo#D#E");
    check(fresh && fresh->service == Service::reallocate && fresh->length == 565107, "fresh realloc");
    r.rsi = 0;
    check(!resolve("Y7aJ1uydPMo#D#E"), "zero realloc");
    r.rsi = services::Heap::capacity + 1;
    check(!resolve("Y7aJ1uydPMo#D#E"), "oversized realloc");
    const auto decoder = heap.malloc(8192);
    r.rdi = decoder;
    r.rsi = 16384;
    auto resize = [&] { return resolve("Y7aJ1uydPMo#D#E"); };
    check(!resize(), "unqualified resize");
    ranges.resize = PlatformCall{Service::reallocate, pc, 0x800123, r.rsp, 0, 0, 16384};
    auto grown = resize();
    check(grown && grown->output == decoder && grown->length == 16384, "decoder resize");
    ++r.rdi;
    check(!resize(), "interior resize");
    r.rdi = reserved;
    check(!resize(), "persistent resize");
    r.rdi = decoder;
    for (auto size : {8192u, 16383u, 16385u, 32768u}) {
        r.rsi = size;
        check(!resize(), "changed resize length");
    }
    r.rsi = 16384;
    ++ranges.resize->return_pc;
    check(!resize(), "changed resize return");
    --ranges.resize->return_pc;
    r.rsp -= 16;
    check(!resize(), "changed resize frame");
    r.rsp += 16;
    ranges.nested_decoder_depth = 96;
    r.rsp -= 96;
    check(resize().value().rsp == r.rsp, "nested resize");
    ++r.rdi;
    check(!resize(), "interior nested resize");
    --r.rdi;
    r.rsp += 16;
    check(!resize(), "incorrect nested resize depth");
    r.rsp += 80;
    ++ranges.resize->trap_pc;
    check(!resize(), "changed resize trap");
    --ranges.resize->trap_pc;
    heap.free(decoder);
    check(!resize(), "stale decoder resize");
    r.rdi = heap.malloc(16384);
    r.rsi = 32768;
    check(resize().value().length == 32768, "second decoder growth");
    r.rdi = heap.malloc(8191);
    r.rsi = 16384;
    check(!resize(), "aligned padding included");
    r.rdi = heap.malloc(12288);
    r.rsi = 24576;
    check(!resize(), "non-power-of-two growth");
    r.rdi = heap.malloc(4096);
    r.rsi = 8192;
    check(!resize(), "below decoder minimum");
    r.rdi = temporary;
    r.rsi = services::Heap::capacity * 2;
    check(!resize(), "above heap limit");
    r.rsi = 0x810000 - 32;
    r.rdx = 32;
    check(resolve("Q3VBxCXhUHs#D#E").value().service == Service::copy, "copy");
    ranges.buffer_copy = PlatformCall{Service::copy, pc, 0x800123, r.rsp, 0, 0, 65536};
    check(!resolve("Q3VBxCXhUHs#D#E"), "buffer update fell back to generic heap copy");
    ranges.buffer_copy.reset();
    ++r.rsi;
    check(!resolve("Q3VBxCXhUHs#D#E"), "image overrun");
    r.rsi = r.rsp;
    check(!resolve("Q3VBxCXhUHs#D#E"), "return slot");
    r.rsi = 0;
    check(resolve("8zTFvBIAIN8#D#E").value().service == Service::fill, "fill");
    ++r.rdx;
    check(!resolve("8zTFvBIAIN8#D#E"), "heap overrun");
    check(resolve("tIhsqj0qsFE#D#E").value().service == Service::deallocate, "free");
    heap.free(temporary);
    check(!resolve("tIhsqj0qsFE#D#E"), "stale allocation");
    r.rsi = 16384;
    check(!resize(), "stale realloc");
    r.rdi = reserved;
    check(!resolve("tIhsqj0qsFE#D#E"), "persistent allocation");

    ranges.stack_begin = frame - 16384;
    ranges.stack_fill_run = decoder_fill_run(0x800123 - 0x19a075, frame);
    ranges.stack_fill_run->trap_pc = pc;
    r.rsp = frame - 8872;
    r.rdi = frame - 8768 + 180;
    r.rsi = 15;
    r.rdx = 138;
    auto fill = [&] { return resolve("8zTFvBIAIN8#D#E"); };
    check(fill().value().service == Service::fill_run, "decoder run");
    ++r.rdi;
    check(!fill(), "table overrun");
    r.rdi = frame - 8768;
    ++r.rdx;
    check(!fill(), "long run");
    --r.rdx;
    ++r.rsi;
    check(!fill(), "invalid code length");
    r.rsi = 0;
    check(fill().value().service == Service::fill_run, "zero length code run");
    --r.rdi;
    check(!fill(), "zero fill outside decoder table");
    ++r.rdi;
    r.rsp += 16;
    check(!fill(), "unqualified decoder frame");

    r.rsp -= 112;
    r.rdi -= 96;
    const auto nested = fill().value();
    check(nested.output == r.rdi && nested.rsp == r.rsp, "nested table start");
    r.rdi += 181;
    check(!fill(), "nested table overrun");
    ranges.stack_fill_run.reset();
    ranges.allocator = allocator_site(0x800123 - 0x100d60, frame - 88, services::Heap::capacity, 0x901000);
    ranges.allocator->trap_pc = pc;
    r.rax = pc;
    r.rsp = frame - 88;
    auto callback = [&] { return resolve("gQX+4GDQjpM#D#E"); };
    for (auto size : {15110u, 32880u, 37u}) {
        r.rdi = size;
        const auto call = callback().value();
        check(call.service == Service::callback_allocate && call.length == size &&
              call.options == ranges.allocator->options && call.source == ranges.allocator->source &&
              call.output == ranges.allocator->output, "qualified callback size or load chain");
    }
    r.rdi = 0;
    check(!callback(), "zero callback allocation");
    r.rdi = services::Heap::capacity + 1;
    check(!callback(), "oversized callback allocation");
    r.rdi = 32880;
    r.rsp += 16;
    check(!callback(), "changed callback frame");
    r.rsp -= 16;
    ++r.rax;
    check(!callback(), "changed callback register");

    ranges.allocator.reset();
    ranges.section_name = PlatformCall{Service::compare, pc, 0x800123, r.rsp, 0x800200, 0x800300};
    auto name = [&] { return resolve("Ovb2dSJOAuE#D#E"); };
    r.rdi = 0x800400;
    for (auto key : {0x800200, 0x800300}) {
        r.rsi = key;
        auto call = name().value();
        check(call.service == Service::compare && call.output == r.rdi && call.source == r.rsi,
              "shader section comparison");
    }
    ++r.rsi;
    check(!name(), "unexpected section key");
    --r.rsi;
    r.rsp -= 16;
    check(!name(), "wrong section frame");
    r.rsp += 16;
    r.rdi = ranges.image_end;
    check(!name(), "section name outside image");
}

void repeated_lookup() {
    std::vector<PlatformCall> calls;
    append_save_lookup(calls, 0x800000, frame + 96);
    append_save_lookup(calls, 0x800000, frame - 195152);
    check(calls.size() == 6 && calls[3].rsp == frame - 195736, "nested lookup frame");
    for (size_t i = 0; i < 3; ++i) {
        const auto& first = calls[i];
        const auto& next = calls[i + 3];
        check(next.return_pc == first.return_pc && next.trap_pc == first.trap_pc &&
              next.rsp + 195248 == first.rsp, "changed lookup site");
    }
    check(calls[0].output == calls[3].output && calls[3].output == calls[4].options &&
          calls[4].output == calls[5].source && calls[1].output != calls[4].output,
          "shared mount with separate path buffers");
}

void save_lookup_frames() {
    constexpr uint64_t template_mount = 0x7ffe0978;
    constexpr uint64_t path = template_mount + 0x1f8;
    const std::array lookup{
        PlatformCall{Service::format, 0x7000005e, 0x81dc88, template_mount + 0x140, path, 0x900000, 64, 0x920000},
        PlatformCall{Service::save_stat, 0x70000060, 0x81e2a0, template_mount + 0x160, template_mount + 0x180, path},
    };
    LibcContinuation stack{};
    stack.stack_begin = 0x7ff90000;
    stack.stack_end = 0x7fff0000;
    constexpr uint64_t deeper_mount = 0x7ffb9938;
    const auto caller = deeper_mount + 0x248;
    const auto calls = rebase_save_lookup(lookup, template_mount, deeper_mount, caller, stack);
    check(calls && calls->front().rsp == deeper_mount + 0x140 && calls->front().output == deeper_mount + 0x1f8 &&
          calls->back().rsp == deeper_mount + 0x160 && calls->back().output == deeper_mount + 0x180 &&
          calls->back().source == calls->front().output && calls->front().options == lookup.front().options,
          "save lookup changed a fixed argument or used stale stack storage");
    check(!rebase_save_lookup(lookup, template_mount, deeper_mount, caller + 16, stack),
          "save lookup accepted a different caller frame");
    const auto truncated_mount = stack.stack_end - 0x248;
    check(!rebase_save_lookup(lookup, template_mount, truncated_mount, stack.stack_end, stack),
          "save lookup admitted an out-of-stack caller frame");
}

void update_copy() {
    const auto [read, write] = update_copy_sites(0x800000, frame);
    check(read.source == application_storage + 0x754a0 + 0x32fb4 && write.output == read.source &&
          read.length == 36 && write.length == read.length && read.output == frame - 0x120 &&
          write.source == read.rsp + 8 && write.source == write.rsp + 24 &&
          write.source + write.length <= read.output, "update record stack layout");
    const LibcContinuation ranges{0x800000, 0xa00000, frame - 4096, frame, image_data};
    services::Heap heap;
    heap.malloc(application_storage - services::Heap::base);
    check(heap.malloc(first_worker_data - application_storage) == application_storage, "update storage");
    auto engine = cpu::unicorn();
    engine->map(frame - 4096, 4096, 6);
    engine->map(read.source & ~uint64_t{4095}, 4096, 6);
    auto& memory = engine->memory();
    std::array<uint8_t, 36> record{};
    for (size_t i = 0; i < record.size(); ++i) record[i] = uint8_t(i);
    std::array<uint8_t, 38> sentinel{}, result{};
    sentinel.fill(0xa5);
    for (const auto& site : {read, write}) {
        // The guest changes its by-value copy before writing it back.
        for (auto& byte : record) ++byte;
        engine->write(site.source, record);
        engine->write(site.output - 1, sentinel);
        cpu::Registers args{.rsp = site.rsp, .rdi = site.output, .rsi = site.source, .rdx = site.length};
        auto copy = [&] {
            return matches_update_copy(site, args, ranges, heap) &&
                   services::guest_memcpy(memory, args.rdi, args.rsi, args.rdx) == site.output;
        };
        for (auto field : {&args.rsp, &args.rdi, &args.rsi, &args.rdx}) {
            ++*field;
            check(!copy() && memory.read(site.output - 1, result) == cpu::CopyResult::ok &&
                  result == sentinel, "mutated update copy changed destination");
            --*field;
        }
        heap.free(application_storage);
        check(!copy() && memory.read(site.output - 1, result) == cpu::CopyResult::ok &&
              result == sentinel, "released update record accepted");
        check(heap.malloc(read.source - application_storage + read.length - 1) == application_storage &&
              !copy() && memory.read(site.output - 1, result) == cpu::CopyResult::ok &&
              result == sentinel, "short update allocation accepted");
        heap.free(application_storage);
        check(heap.malloc(first_worker_data - application_storage) == application_storage, "restore storage");
        check(copy() && memory.read(site.output - 1, result) == cpu::CopyResult::ok &&
              result.front() == sentinel.front() && result.back() == sentinel.back() &&
              std::equal(record.begin(), record.end(), result.begin() + 1), "update record copy");
    }
}

void state_copy(const PlatformCall& site) {
    if (site.return_pc == 0x919fe9)
        check(site.source == site.rsp + 264 && site.source + site.length == frame + 86 &&
              site.output == application_storage + 0x93668, "state copy layout");
    else
        check(site.return_pc == 0x91a83e && site.source == site.rsp + 32 &&
              site.source + site.length == frame - 35352 && site.output == application_storage + 1048,
              "second state copy layout");
    check(site.service == Service::copy, "state copy service");
    auto engine = cpu::unicorn();
    engine->map(frame - 0x30000, 0x31000, 6);
    engine->map(site.output & ~uint64_t{4095}, 0x29000, 6);
    std::vector<uint8_t> data(site.length);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i + 1);
    engine->write(site.source, data);
    auto& memory = engine->memory();
    check(services::guest_memcpy(memory, site.output, site.source, site.length) == site.output,
          "state copy return");
    std::vector<uint8_t> readback(data.size() + 2);
    check(memory.read(site.output - 1, readback) == cpu::CopyResult::ok &&
          !readback.front() && !readback.back() && std::equal(data.begin(), data.end(), readback.begin() + 1),
          "state copy range");
}

void nested_gain() {
    constexpr uint64_t bias = 0x800000, rsp = frame - 0x8aa8;
    const auto site = nested_gain_site(bias, frame);
    check(site.service == Service::sampler_gain, "wrong nested service");
    cpu::Exit exit{cpu::Reason::service,
        {.rip = user_trap + 31, .rsp = rsp, .rdi = 0x1056, .rsi = frame - 0x8a88, .rdx = 1,
         .rbp = rsp + 56}, {}, user_trap + 30};
    auto engine = cpu::unicorn();
    auto ret = bias + 0x184be;
    bool ready = true;
    auto matches = [&] {
        return matches_nested_gain(site, exit, ret, engine->memory(),
                                   [&](uint64_t voice) { return ready && (voice == 0x1056 || voice == 0x104f); });
    };
    check(!matches(), "unmapped nested gain frame");
    engine->map(frame - 0x9000, 4096, 6);
    auto put = [&](uint64_t offset, uint64_t value) {
        engine->write(rsp + offset, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    put(24, 0x1056);
    put(64, bias + 0x1794a);
    check(matches(), "valid nested sampler gain");
    ready = false;
    check(!matches(), "unconfigured nested voice");
    ready = true;
    auto& r = exit.state;
    for (auto field : {&exit.trap_pc, &ret, &r.rip, &r.rsp, &r.rbp, &r.rsi, &r.rdx}) {
        ++*field;
        check(!matches(), "wrong nested gain site or frame");
        --*field;
    }
    put(24, 0x1057);
    check(!matches(), "wrong saved sampler");
    r.rdi = 0x1057;
    check(!matches(), "accepted an unconfigured sampler");
    r.rdi = 0x104f;
    put(24, r.rdi);
    check(matches(), "second configured nested sampler");
    r.rdi = 0x1056;
    put(24, r.rdi);
    put(64, bias + 0x17aef);
    check(!matches(), "accepted mixer caller at nested sampler site");
    const auto mixer = nested_mixer_site(bias, frame);
    check(mixer.service == Service::mixer_gain && mixer.rsp == rsp + 64, "nested mixer layout");
    r.rsp += 64;
    r.rbp += 64;
    r.rsi += 64;
    r.rdi = 0x2002;
    put(64 + 24, r.rdi);
    put(64 + 64, bias + 0x17aef);
    auto mixed = [&] {
        return matches_nested_gain(mixer, exit, ret, engine->memory(),
                                   [](uint64_t voice) { return voice == 0x2002; });
    };
    check(mixed() && !matches(), "valid nested mixer");
    put(64 + 64, bias + 0x1794a);
    check(!mixed(), "accepted sampler caller at nested mixer site");
}

void sampler_sync_callers() {
    constexpr uint64_t bias = 0x800000, dcb = 0x900000, base = 0x100030000ull;
    unsigned activations = 0;
    SyncSites sites(bias, dcb, [&](auto, uint64_t, const char*) {
        return user_trap + 2 * ++activations;
    });
    std::vector<PlatformCall> calls;
    sites.append_sampler(calls, frame);
    constexpr size_t group = 13;
    check(activations == 9 && calls.size() == 2 * group, "missing nested sampler synchronization");

    auto engine = cpu::unicorn();
    engine->map(dcb, 4096, 6);
    engine->map(base, 16384, 6);
    engine->protect_data(base, 16384, 6);
    auto store = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto verify = [&](uint64_t address, const auto& value) {
        std::array<uint8_t, sizeof(value)> actual{};
        engine->read(address, actual);
        check(actual == std::bit_cast<decltype(actual)>(value), "sampler event packet or cursor");
    };
    for (size_t index : {0u, 1u}) {
        const auto sp = frame - (index ? 0x5b8 : 0x588);
        const auto parent = sp + 0xb8;
        const auto resume = bias + (index ? 0x1a371 : 0x35fa);
        const auto first = index * group;
        const auto builder = sp - 8;
        const auto& copy = calls[first + 6];
        check(copy.service == Service::scratch_copy && copy.source == builder - 0x468 &&
              copy.output == dcb && copy.callers && copy.callers->parent == builder,
              "sampler scratch relocation");
        constexpr std::array patches{PatchOp::payload, PatchOp::write, PatchOp::wait, PatchOp::release};
        for (size_t i = 0; i < patches.size(); ++i) {
            const auto& patch = calls[first + 7 + i];
            check(patch.service == Service::scratch_patch && patch.length == uint64_t(patches[i]) &&
                  patch.output == builder - 0x478 && patch.source == dcb && patch.callers &&
                  patch.callers->rbp == builder && patch.callers->parent == sp + 0x78,
                  "sampler patch order or frame");
        }
        const auto& range = calls[first + 11];
        check(range.service == Service::acquire && range.source == 1 && range.callers &&
              range.callers->rbp == builder && range.callers->parent_resume == bias + 0x1a2f0,
              "sampler range acquire");
        for (size_t i = 0; i < group; ++i) {
            const auto& site = calls[first + i];
            const auto& other = calls[(1 - index) * group + i];
            check(site.surface_sync && site.service == other.service && site.trap_pc == other.trap_pc &&
                  site.return_pc == other.return_pc && site.rsp + (index ? 0x30 : 0) == calls[i].rsp,
                  "sampler sync layout");
        }

        // Preserve a previous command and one reserved word around the two events.
        std::array<uint32_t, 6> words{};
        words.fill(0xa5a5a5a5);
        std::array<uint64_t, 7> state{base, base + sizeof(words), base + 4, 0, 0, 0, 1};
        store(dcb, state);
        store(base, words);
        std::map<uint64_t, uint64_t> saved{
            {sp + 0x78, parent}, {sp + 0x80, bias + 0x1a2f0}, {parent + 8, resume}};
        for (size_t i : {0u, 1u, 12u}) {
            const auto& call = calls[first + i];
            check(call.output == dcb && call.callers.has_value(), "sampler DCB owner");
            cpu::Registers args{.rsp = call.rsp, .rdi = dcb, .rsi = call.source, .rbp = sp + 0x78};
            auto matches = [&](const PlatformCall& site) {
                return site.callers->matches(args, [&](uint64_t p) { return saved.at(p); });
            };
            check(matches(call) && !matches(calls[(1 - index) * group + i]), "crossed sampler caller");
            for (auto& entry : saved) {
                ++entry.second;
                check(!matches(call), "changed sampler caller");
                --entry.second;
            }
            if (i == 12) {
                check(call.service == Service::acquire && !call.source && call.rsp == sp - 16,
                      "sampler global acquire");
                continue;
            }
            check(call.service == Service::event_write && call.rsp == sp &&
                  call.source == (i ? 46u : 16u), "sampler event type");
            check(agc_event_write(*engine, args) == state[2], "sampler event return");
            words[1 + 2 * i] = 0xc0004600;
            words[2 + 2 * i] = i ? 0x2e : 0x410;
            state[2] += 8;
            verify(dcb, state);
            verify(base, words);
        }
    }
}

void sync_callers() {
    constexpr uint64_t bias = 0x800000;
    unsigned activations = 0;
    SyncSites sites(bias, 0x900000, [&](auto mode, uint64_t, const char*) {
        check(mode == Through::launch, "unexpected sync activation");
        return user_trap + 2 * ++activations;
    });
    std::vector<PlatformCall> calls;
    const auto first = frame - 0x558, second = frame - 0x5f8;
    sites.append(calls, first, first + 0xf8, 0x1cffe, 0x261efd);
    sites.append(calls, second, second + 0x138, 0x1d527, 0x1c8c4);
    check(activations == 9 && calls.size() == 28, "shared sync import count");
    for (size_t i = 0; i < 14; ++i) {
        const auto& a = calls[i];
        const auto& b = calls[i + 14];
        check(a.service == b.service && a.return_pc == b.return_pc && a.trap_pc == b.trap_pc &&
              a.rsp - b.rsp == first - second, "sync call layout");
    }
    check(calls[14].callers->parent == second + 0x138 &&
          calls[22].callers->parent_resume == bias + 0x1d527 &&
          calls.back().callers->parent_resume == bias + 0x1c8c4, "sync caller identity");

    calls.clear();
    const NestedSurface nested{frame - 0x5c8, bias + 0x1234, bias + 0x2345, 0x400000, 0x500000};
    sites.append_surfaces(calls, frame, nested);
    check(activations == 9 && calls.size() == 26, "missing nested surface synchronization");
    for (size_t i : {0u, 1u, 12u}) {
        const auto& regular = calls[i];
        const auto& inner = calls[13 + i];
        check(regular.callers && inner.callers && inner.surface_sync &&
              regular.rsp == inner.rsp + 0x30 && regular.callers->parent_resume == bias + 0x2621f6 &&
              inner.callers->parent_resume == nested.resume && inner.callers->resume == bias + 0x1c945 &&
              inner.callers->rbp == nested.sp + 0xd8 && inner.callers->parent == nested.sp + 0xf8,
              "wrong surface synchronization owner");
    }
}

void post_pixel_calls() {
    constexpr uint64_t bias = 0x800000;
    std::vector<PlatformCall> calls;
    append_post_pixel(calls, bias, frame);
    check(calls.size() == 11, "incomplete post-pixel calls");
    constexpr std::array wrappers{0x266fa0, 0x26a3f0, 0x26b131};
    constexpr std::array parents{0x1a4d7, 0x1a4f5, 0x1a505};
    for (size_t i = 0; i < calls.size(); ++i) {
        const auto& call = calls[i];
        if (i == 6 || i == 7) {
            check(i == 6 ? call.service == Service::pixel_direct && call.rsp == frame - 248 :
                           call.service == Service::payload && call.rsp == frame - 216,
                  "wrong PS reservation site");
            continue;
        }
        const bool cx = i < 6;
        const auto sp = frame - (cx ? 184 : 72);
        check(call.rsp == sp && call.callers.has_value(), "wrong post-pixel stack");
        if (cx) {
            check(call.length == bias + wrappers[i / 2] &&
                  (i % 2 ? call.service == Service::cx_add :
                   call.service == Service::cx_copy && call.output == 1 && call.source == sp + 80),
                  "wrong single-pair CX append");
        } else {
            constexpr std::array offsets{0xb01680, 0xb01828, 0xb019d4};
            check(call.service == Service::fill && call.length == 424 && !call.source &&
                  call.output == bias + 0x2272580 + offsets[i - 8], "wrong game update clear");
        }
        cpu::Registers r{.rsp = sp, .rbp = sp + (cx ? 56 : 24)};
        const auto parent = sp + (cx ? 104 : 56);
        std::map<uint64_t, uint64_t> saved{
            {r.rbp, parent}, {r.rbp + 8, bias + (cx ? wrappers[i / 2] : 0x100d15)},
            {parent + 8, bias + (cx ? parents[i / 2] : 0x19013)}};
        auto valid = [&] { return call.callers->matches(r, [&](uint64_t p) { return saved.at(p); }); };
        check(valid(), "valid post-pixel callers rejected");
        for (auto& entry : saved) {
            ++entry.second;
            check(!valid(), "accepted changed post-pixel caller");
            --entry.second;
        }
        ++r.rbp;
        check(!valid(), "accepted changed frame pointer");
    }
}

void frame_call_order() {
    constexpr PlatformCall clock{Service::counter_read, 0x1004, 0x5000, frame - 8, 0};
    constexpr PlatformCall pad{Service::pad_read, 0x1006, 0x6000, frame - 56, 0x20000, 0, 1};
    constexpr std::array launch{
        PlatformCall{Service::hide_splash, 0x1002, 0x4000, frame - 8, 0},
        PlatformCall{Service::counter_read, clock.trap_pc, 0x4005, clock.rsp, 0},
        PlatformCall{Service::copy, 0x1008, 0x7000, frame - 72, frame}};
    auto lookup = launch.begin();
    unsigned platform{}, libc{};
    auto accepts = [&](const PlatformCall& call) {
        return matches_frame_call(call, call.return_pc, call.rsp, launch.begin(), lookup);
    };
    finish_continuation(*lookup, true, lookup, platform, libc);
    check(!accepts(clock) && !accepts(pad), "frame calls before first clock returned");
    finish_continuation(*lookup, true, lookup, platform, libc);
    check(accepts(clock) && accepts(pad) && lookup != launch.end(), "frame calls blocked after first clock");
    check(!matches_frame_call(pad, pad.return_pc, pad.rsp + 16, launch.begin(), lookup) &&
          !matches_frame_call(clock, launch[1].return_pc, clock.rsp, launch.begin(), lookup),
          "wrong frame call site");
}

void voice_return_counts() {
    constexpr PlatformCall pitch{Service::sampler_pitch, 0x1000, 0x2000, frame - 136, frame - 104, 0x104d};
    constexpr PlatformCall master{Service::voice_control, 0x1000, 0x3000, frame - 104, frame - 72, 0x4001};
    constexpr std::array launch{PlatformCall{Service::copy, 0x1002, 0x4000, frame - 72, frame}};
    auto lookup = launch.begin();
    Result result;
    auto returned = [&](const std::optional<PlatformCall>& next, bool pinned = false) {
        finish_continuation(next, pinned, lookup, result.continued_platform_calls, result.continued_libc_calls);
    };
    returned(std::nullopt); // Fixed voice_control in the startup list.
    returned(pitch);
    returned(master);
    check(result.continued_platform_calls == 2 && !result.continued_libc_calls && lookup == launch.begin(),
          "pitch or mastering gain miscounted as libc or advanced launch");
    returned(launch.front(), true);
    returned(launch.front()); // Same service, now selected by the libc continuation.
    check(result.continued_platform_calls == 3 && result.continued_libc_calls == 1 && lookup == launch.end(),
          "launch and libc returns not counted separately");
    returned(PlatformCall{Service::counter_read, 0x1004, 0x5000, frame - 8, 0});
    returned(PlatformCall{Service::pad_read, 0x1006, 0x6000, frame - 56, 0x20000, 0, 1});
    returned(PlatformCall{Service::pad_info, 0x1008, 0x6010, frame - 56, 0x20000 - 28});
    returned(PlatformCall{Service::dialog_update, 0x1010, 0x6020, frame - 8, 0});
    returned(PlatformCall{Service::port_info, 0x1012, 0x6030, frame - 72, frame - 32});
    returned(PlatformCall{Service::pad_vibration, 0x1014, 0x6040, frame - 56, frame - 26});
    check(result.continued_platform_calls == 9 && result.continued_libc_calls == 1 && lookup == launch.end(),
          "clock and pad samples changed the ordered launch sequence");
}

void continuation() {
    constexpr uint64_t bias = 0x800000;
    std::vector<PlatformCall> calls;
    auto activate = [](Through step) {
        return std::ranges::find(adapters, step, &Adapter::since)->trap;
    };
    for (auto through : {Through::texture_upload, Through::launch}) {
        calls.clear();
        records(calls, through, bias, frame, 0x901000, activate);
        const bool launch = through == Through::launch;
        auto registration = std::ranges::find(calls, Service::uds_register, &PlatformCall::service);
        check(registration != calls.end() && registration->observe_frame && !registration->return_pc && !registration->rsp &&
              registration->batch_after_return == (launch ? 4096 : 0),
              "launch-only graphics setup quantum");
        auto resource = std::ranges::find(calls, 1804320, &PlatformCall::length);
        check(resource != calls.end() && resource->service == Service::allocate &&
              resource->observe_frame && !resource->return_pc && !resource->rsp &&
              resource->batch_after_return == (launch ? 16384 : 4096),
              "resource processing quantum");
        for (const auto& call : calls)
            if (call.service == Service::thread_pad_launch || call.service == Service::thread_pad_release)
                check(!call.batch_after_return, "quantum change during worker handoff");
    }
    auto release = std::ranges::find(calls, &verify_texture_release, &PlatformCall::before_free);
    check(release != calls.end() && release->output == pixel_address &&
          release->service == Service::deallocate && release->trap_pc == free_trap &&
          release->return_pc == bias + 0x168995 && release->rsp == frame - 56, "release site");
    check(++release != calls.end() && release->service == Service::allocate &&
          release->trap_pc == allocation_trap && release->length == 565184 &&
          release->observe_frame && !release->return_pc && !release->rsp, "allocation site");
}

void shader_upload() {
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(frame - 16384, 16384, 6);
    services::DirectMemory direct;
    ShaderUpload upload;
    const auto sites = pixel_shader_sites(0x800000, frame);
    auto event = [](const PlatformCall& site) {
        return cpu::Exit{cpu::Reason::service, {.rip = site.trap_pc + 1, .rsp = site.rsp,
            .rdi = site.output, .rsi = site.source, .rdx = site.length}, {}, site.trap_pc};
    };
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        check(memory.read(address, bytes) == cpu::CopyResult::ok, "shader result word");
        return std::bit_cast<uint64_t>(bytes);
    };
    constexpr uint64_t base = 0x800000;
    engine->map(base, 4096, 6);
    LibcContinuation ranges{base, base + 4096, frame - 16384, frame, services::Heap::base};
    auto put = [&](uint64_t offset, auto value) {
        engine->write(base + offset, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(0, 0x464c457fu);
    put(4, uint16_t{0x0102});
    put(40, 2048ull);
    put(58, uint16_t{64});
    put(60, uint16_t{6});
    put(62, uint16_t{5});
    auto section = [&](size_t i, unsigned name, unsigned kind, uint64_t offset, uint64_t length) {
        const auto pos = 2048 + 64 * i;
        put(pos, name);
        put(pos + 4, kind);
        put(pos + 24, offset);
        put(pos + 32, length);
    };
    section(1, 1, 1, 256, 400);
    section(2, 14, 1, 640, 368);
    section(5, 44, 3, 1600, 64);
    check(!upload.begin(memory, ranges, base), "overlapping shader sections");
    section(2, 14, 1, 704, 368);
    auto short_range = ranges;
    short_range.image_end = base + 2048 + 383;
    check(!upload.begin(memory, short_range, base), "truncated shader table");
    put(1601, uint8_t{65});
    put(1614, uint8_t{66});
    section(5, 44, 3, 1600, 15);
    check(!upload.begin(memory, ranges, base), "truncated section name");
    section(5, 44, 3, 1600, 64);
    check(upload.begin(memory, ranges, base), "checked shader sections");
    auto first = event(sites.front());
    first.state.rsp -= 64;
    check(!upload.accepts(sites, first, sites.front().return_pc), "texture confused with shader");
    // Reserve an unrelated offset so even the first map must use the returned physical address.
    direct.allocate(memory, 65536, 65536, 12, frame - 8);
    uint64_t physical{}, header{}, code{};
    for (const auto& site : sites) {
        auto exit = event(site);
        auto& r = exit.state;
        auto select = [&] { return upload.select(sites, exit, site.return_pc); };
        check(upload.accepts(sites, exit, site.return_pc), "lost shader sequence");
        r.rsp -= 16;
        check(!select(), "wrong shader frame");
        r.rsp += 16;
        auto reject = [&](uint64_t& reg) {
            ++reg;
            check(!select(), "invalid shader argument");
            --reg;
        };
        if (site.service == Service::direct_map) {
            r.r8 = physical;
            reject(r.r8);
        } else if (site.service == Service::copy) {
            r.rdi = code ? code : header;
            r.rsi = base + (code ? 256 : 704);
            r.rdx = code ? 400 : 368;
            reject(r.rdi);
            reject(r.rsi);
            reject(r.rdx);
        } else if (site.service == Service::compare) {
            r.rdi += base + 1600;
            reject(r.rdi);
        } else if (site.service == Service::shader) {
            r.rsi = header;
            r.rdx = code;
            reject(r.rsi);
            reject(r.rdx);
        }
        auto call = select().value();
        uint64_t returned{};
        if (call.service == Service::direct_allocate) {
            direct.allocate(memory, call.length, call.source, 12, call.output);
            returned = physical = word(call.output);
        } else if (call.service == Service::direct_map) {
            engine->write(call.output, std::array<uint8_t, 8>{});
            direct.map_named(memory, call.output, call.length, 0x32, 0, r.r8, call.source, call.options,
                             [&](uint64_t, auto view) { view.install(*engine); });
            returned = word(call.output);
            (header ? code : header) = returned;
        } else if (call.service == Service::copy) {
            check(call.output == r.rdi && call.length == (code ? 400 : 368), "shader copy selection");
        } else if (call.service == Service::shader) {
            check(header && code && header != code && call.source == header && call.length == code &&
                  call.output == frame - 16, "shader register selection");
        }
        upload.returned(call, returned, direct, *engine);
    }
    first = event(sites.front());
    check(!upload.active() && !upload.select(sites, first, sites.front().return_pc),
          "reused stale shader state");
    check(upload.begin(memory, ranges, base), "fresh shader sequence");
}

void stack_buffer_copy(cpu::Engine& engine, const MappedBuffers& buffers, const services::DirectMemory& direct) {
    constexpr uint64_t sp = frame - 0x408, descriptor = sp + 0x100, dst = services::DirectMemory::base;
    PlatformCall site{Service::copy, 0x4040, 0x800020, sp, 0, sp + 0x388, 16};
    site.parent_return = 0x800030;
    cpu::Exit exit{cpu::Reason::service, {.rip = site.trap_pc + 1, .rsp = sp, .rdi = dst,
        .rsi = site.source, .rdx = 16, .rbp = sp + 40}, {}, site.trap_pc};
    services::Heap heap;
    auto store = [&](uint64_t address, uint64_t value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    const std::array<std::array<uint64_t, 2>, 7> fields{{
        {sp + 8, descriptor}, {sp + 16, 16ull << 32}, {sp + 24, site.source},
        {sp + 32, descriptor}, {sp + 40, sp + 0x3a8}, {sp + 48, site.parent_return},
        {descriptor, (0x2345ull << 48) | dst}}};
    for (auto [address, value] : fields) store(address, value);
    std::array<uint8_t, 16> data{};
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i + 1);
    engine.write(site.source, data);
    std::array<uint8_t, 17> sentinel{}, result{};
    sentinel.fill(0xa5);
    engine.write(dst, sentinel);
    auto select = [&] { return buffers.copy(site, exit, heap, direct, engine, true); };
    // Keep both saved pointers and the mapped bytes intact across free.
    heap.malloc(4096);
    const auto dynamic = heap.malloc(8);
    engine.map(dynamic, 4096, 6);
    store(dynamic, dst);
    store(sp + 8, dynamic);
    store(sp + 32, dynamic);
    check(select().has_value(), "live heap descriptor for stack update rejected");
    heap.free(dynamic);
    check(!select(), "released descriptor for stack update accepted");
    check(heap.malloc(7) == dynamic && !select(), "partial descriptor for stack update accepted");
    store(sp + 8, descriptor);
    store(sp + 32, descriptor);
    check(!buffers.copy(site, exit, heap, direct, engine), "stack source outside update");
    check(!buffers.copy(site, exit, heap, services::DirectMemory{}, engine, true), "missing update mapping");
    for (auto [address, value] : fields) {
        store(address, value ^ (address == sp + 16 ? 1ull << 32 : 1ull));
        check(!select(), "changed stack buffer field");
        store(address, value);
    }
    for (auto field : {&site.length, &site.source, &exit.state.rdx, &exit.state.rdi, &exit.state.rbp}) {
        ++*field;
        check(!select(), "changed update copy arguments");
        --*field;
    }
    const auto source = site.source;
    for (auto address : {heap.malloc(16), sp + 48, sp + 0x3a8 - 15}) {
        exit.state.rsi = site.source = address;
        store(sp + 24, address);
        check(!select(), "update source outside parent locals");
    }
    exit.state.rsi = site.source = source;
    store(sp + 24, source);
    auto& memory = engine.memory();
    check(memory.read(dst, result) == cpu::CopyResult::ok && result == sentinel, "rejected update wrote bytes");
    const auto copy = select().value();
    check(services::guest_memcpy(memory, copy.output, copy.source, copy.length) == dst &&
          memory.read(dst, result) == cpu::CopyResult::ok && result.back() == sentinel.back() &&
          std::equal(data.begin(), data.end(), result.begin()), "checked stack buffer copy");
}

void heap_buffer_copy(cpu::Engine& engine, const MappedBuffers& buffers, const services::DirectMemory& direct) {
    constexpr uint64_t sp = frame - 0x108, dst = services::DirectMemory::base, bytes = 1456;
    services::Heap heap;
    heap.enable_secondary_arena();
    engine.map(services::Heap::base, 4096, 6);
    const auto slot = heap.malloc(8), descriptor = heap.malloc(16), source = heap.malloc(bytes);
    PlatformCall site{Service::copy, 0x4040, 0x800020, sp, 0, source, bytes, slot};
    site.parent_return = 0x800030;
    cpu::Exit exit{cpu::Reason::service, {.rip = site.trap_pc + 1, .rsp = sp, .rdi = dst,
        .rsi = source, .rdx = bytes, .rbp = sp + 40}, {}, site.trap_pc};
    auto store = [&](uint64_t address, uint64_t value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    const std::array<std::array<uint64_t, 2>, 8> fields{{
        {sp + 8, descriptor}, {sp + 16, bytes << 32}, {sp + 24, source}, {sp + 32, descriptor},
        {sp + 40, sp + 0x58}, {sp + 48, site.parent_return}, {slot, descriptor},
        {descriptor, (0x1234ull << 48) | dst}}};
    for (auto [address, value] : fields) store(address, value);
    std::array<uint8_t, bytes> data{};
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i + 1);
    engine.write(source, data);
    std::array<uint8_t, bytes + 1> sentinel{}, result{};
    sentinel.fill(0xa5);
    engine.write(dst, sentinel);
    auto select = [&] { return buffers.copy(site, exit, heap, direct, engine, true); };
    for (auto [address, value] : fields) {
        store(address, value ^ (address == sp + 16 ? 1ull << 32 : 1ull));
        check(!select(), "changed heap update field");
        store(address, value);
    }
    store(descriptor + 8, dst);
    store(sp + 8, descriptor + 8);
    store(sp + 32, descriptor + 8);
    check(!select(), "substituted heap update descriptor");
    store(sp + 8, descriptor);
    store(sp + 32, descriptor);
    exit.state.rdx = bytes - 16;
    store(sp + 16, exit.state.rdx << 32);
    check(!select(), "short heap update length");
    store(sp + 16, bytes << 32);
    exit.state.rdx = bytes | (1ull << 32);
    check(!select(), "truncated heap update length");
    exit.state.rdx = bytes;
    ++site.source;
    check(!select(), "wrong heap update profile source");
    --site.source;
    exit.state.rsi = site.source = source + 1;
    store(sp + 24, site.source);
    check(!select(), "short heap update source");
    exit.state.rsi = site.source = source;
    store(sp + 24, source);
    auto& memory = engine.memory();
    check(memory.read(dst, result) == cpu::CopyResult::ok && result == sentinel, "rejected heap update wrote bytes");
    const auto copy = select().value();
    check(copy.output == dst && copy.source == source && copy.length == bytes &&
          services::guest_memcpy(memory, copy.output, copy.source, copy.length) == dst &&
          memory.read(dst, result) == cpu::CopyResult::ok && result.back() == sentinel.back() &&
          std::equal(data.begin(), data.end(), result.begin()), "checked heap buffer copy");
    engine.write(dst, sentinel);
    for (auto released : {slot, descriptor}) {
        auto stale = heap;
        stale.free(released);
        check(!buffers.copy(site, exit, stale, direct, engine, true),
              released == slot ? "released heap descriptor slot" : "released heap descriptor");
        check(memory.read(dst, result) == cpu::CopyResult::ok && result == sentinel,
              "stale heap update wrote bytes");
    }
    // The descriptor can live in the image even though the source and
    // the slot pointing to it belong to the session heap.
    constexpr uint64_t image = 0x120000, owner = image + 0x58;
    engine.map(image, 4096, 6);
    auto bind = [&](uint64_t address) {
        store(slot, address);
        store(sp + 8, address);
        store(sp + 32, address);
    };
    bind(owner);
    constexpr uint64_t view = (16ull << 48) | dst;
    constexpr uint64_t records = (0x1234ull << 32) | (bytes / 16);
    store(owner, view);
    store(owner + 8, records);
    check(!select(), "unprofiled image descriptor");
    site.image_descriptor = owner;
    check(select().has_value(), "pinned image descriptor rejected");

    // Even unanimous pointers to a different, valid-looking record must fail.
    store(owner + 16, view);
    store(owner + 24, records);
    bind(owner + 16);
    check(!select(), "substituted image descriptor");
    bind(descriptor);
    check(!select(), "heap descriptor substituted for pinned image record");
    bind(owner);
    for (auto address : {slot, sp + 8, sp + 32}) {
        store(address, owner + 16);
        check(!select(), "inconsistent image descriptor");
        store(address, owner);
    }
    store(owner, view + 16);
    check(!select(), "wrong image descriptor destination");
    store(owner, view);
    for (uint64_t stride : {0u, 8u, 32u}) {
        store(owner, (stride << 48) | dst);
        check(!select(), "wrong image record stride");
    }
    store(owner, view);
    for (auto count : {0u, 90u, 92u, UINT32_MAX}) {
        store(owner + 8, count);
        check(!select(), "wrong image record count");
    }
    store(owner + 8, records);
    site.image_descriptor = descriptor;
    bind(descriptor);
    store(descriptor, view);
    store(descriptor + 8, records);
    check(!select(), "heap address used as an image record");
    auto expanded = heap;
    constexpr auto extra = services::Heap::secondary_base;
    engine.map(extra, 4096, 6);
    store(extra, view);
    store(extra + 8, records);
    site.image_descriptor = extra;
    bind(extra);
    check(!buffers.copy(site, exit, expanded, direct, engine, true),
          "unused secondary heap accepted as an image record");
    check(expanded.malloc(services::Heap::capacity / 2) != 0 &&
          expanded.malloc(services::Heap::capacity / 2) == extra,
          "secondary descriptor test setup failed");
    check(!buffers.copy(site, exit, expanded, direct, engine, true),
          "live secondary heap accepted as an image record");
    site.image_descriptor = 0;
    check(buffers.copy(site, exit, expanded, direct, engine, true).has_value(),
          "live secondary heap descriptor rejected");
    expanded.free(extra);
    check(!buffers.copy(site, exit, expanded, direct, engine, true),
          "released secondary heap descriptor accepted");
    bind(owner);
    site.image_descriptor = owner;
    for (auto released : {slot, source}) {
        auto stale = heap;
        stale.free(released);
        check(!buffers.copy(site, exit, stale, direct, engine, true),
              "image record accepted stale heap data");
    }
    store(image + 4088, view);
    bind(image + 4088);
    site.image_descriptor = image + 4088;
    check(!select(), "truncated image descriptor");
    bind(image + 4096);
    site.image_descriptor = image + 4096;
    check(!select(), "unreadable image descriptor");
    bind(owner);
    site.image_descriptor = owner;
    check(memory.read(dst, result) == cpu::CopyResult::ok && result == sentinel,
          "image descriptor validation wrote bytes");
    const auto upload = select().value();
    check(upload.output == dst && upload.source == source && upload.length == bytes &&
          services::guest_memcpy(memory, upload.output, upload.source, upload.length) == dst &&
          memory.read(dst, result) == cpu::CopyResult::ok && result.back() == sentinel.back() &&
          std::equal(data.begin(), data.end(), result.begin()), "image descriptor upload");

    // The adjacent updates use a single element of the same format.
    site.length = exit.state.rdx = 16;
    store(sp + 16, 16ull << 32);
    check(!select(), "single element accepted multi-record descriptor");
    store(owner + 8, 1);
    check(select().has_value(), "single element image record rejected");
}

void standalone_mapping(uint64_t variant) {
    MainCall main{};
    main.texture = texture_sites(0x800000, frame);
    main.alternate_textures = {standalone_sites(0x800000, frame), standalone_sites(0x800000, frame - 16),
                               direct_sites(0x800000, frame)};
    const auto& layout = main.alternate_textures.at(variant);
    const auto& site = layout.allocate;
    auto engine = cpu::unicorn();
    engine->map(frame - 16384, 16384, 6);
    services::Heap heap;
    services::DirectMemory direct;
    TextureUpload upload;
    auto select = [&](const PlatformCall& call, cpu::Registers regs) {
        regs.rsp = call.rsp;
        regs.rip = call.trap_pc + 1;
        cpu::Exit exit{cpu::Reason::service, regs, {}, call.trap_pc};
        return upload.dispatch(upload.layout(main, regs.rsp), *engine, heap, direct, 0, 0, exit,
                               call.return_pc, {}, std::chrono::steady_clock::time_point::max());
    };
    cpu::Registers args{.rdi = 65535, .rsi = 65536, .rdx = 12, .rcx = site.output};
    check(!select(site, args), "wrong mapping extent");
    if (variant == 2) {
        args.rdi = 131072;
        check(!select(site, args), "oversized aligned buffer allocation");
    }
    args.rdi = variant == 2 ? 65536 : variant ? 3932160 : 393216;
    auto allocate = select(site, args).value();
    direct.allocate(engine->memory(), allocate.length, allocate.source, 12, allocate.output);
    upload.returned(*engine, allocate, 0, 0);
    check(!select(main.alternate_textures[variant ? 0 : 1].label, {}), "changed surface frame");
    upload.returned(*engine, select(layout.label, {}).value(), 0, 0);
    if (variant == 2)
        check(!select(layout.map, {.rsi = 131072}), "oversized aligned buffer mapping");
    auto map = select(layout.map, {.rsi = args.rdi}).value();
    direct.map_named(engine->memory(), map.output, map.length, 0x32, 0, 0, map.source, map.options,
                     [&](uint64_t, auto view) { view.install(*engine); });
    upload.returned(*engine, map, 0, 0);
    MappedBuffers buffers;
    if (variant == 2) buffers.record(upload.mapped_buffer(), upload.extent());
    else check(!upload.mapped_buffer(), "surface accepted as buffer");
    const auto& reg = *layout.registration;
    if (variant != 2) {
        check(!select(reg.limit, {.rdi = reg.limit.output}), "standalone skipped owner");
        upload.returned(*engine, select(reg.owner, {.rdi = reg.owner.output}).value(), 0, 0);
        upload.returned(*engine, select(reg.limit, {.rdi = reg.limit.output}).value(), 0, 0);
        check(!select(reg.owner, {.rdi = reg.owner.output}), "repeated surface registration");
    }
    check(upload.awaiting_view(), "missing view registration");
    check(!select(reg.view_limit, {.rdi = reg.view_limit.output}), "skipped view owner");
    upload.returned(*engine, select(reg.view_owner, {.rdi = reg.view_owner.output}).value(), 0, 0);
    auto limit = select(reg.view_limit, {.rdi = reg.view_limit.output}).value();
    upload.returned(*engine, limit, 0, 0);
    if (variant == 2) {
        const PlatformCall site{Service::copy, 0x4040, 0x800020, frame - 120, 0, 0, 65536};
        const auto src = heap.malloc(32);
        cpu::Exit copy{cpu::Reason::service, {.rip = site.trap_pc + 1, .rsp = site.rsp,
            .rdi = services::DirectMemory::base, .rsi = src, .rdx = 16, .rbp = site.rsp + 40}, {}, site.trap_pc};
        auto accepts = [&] { return buffers.copy(site, copy, heap, direct, *engine); };
        check(!accepts(), "missing saved buffer arguments");
        engine->write(copy.state.rbp - 20, std::bit_cast<std::array<uint8_t, 4>>(16u));
        engine->write(copy.state.rbp - 16, std::bit_cast<std::array<uint8_t, 8>>(src));
        check(!MappedBuffers{}.copy(site, copy, heap, direct, *engine), "queries alone authorized buffer");
        check(!buffers.copy(site, copy, heap, services::DirectMemory{}, *engine), "missing direct mapping");
        MappedBuffers wrong;
        wrong.record(copy.state.rdi, 32768);
        check(!wrong.copy(site, copy, heap, direct, *engine), "mismatched mapping extent");
        check(accepts().value().length == 16, "mapped buffer copy");
        ++copy.state.rdi;
        check(!accepts(), "interior buffer destination");
        --copy.state.rdi;
        heap.free(src);
        check(!accepts(), "stale buffer source");
        stack_buffer_copy(*engine, buffers, direct);
        heap_buffer_copy(*engine, buffers, direct);
    }
    check(!upload.active() && direct.mapped(services::DirectMemory::base, args.rdi), "mapping lifetime");
}

void continued_upload(uint64_t depth, bool mapping = false) {
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(frame - 16384, 16384, 6);
    engine->map(services::Heap::base, 16384, 6);
    services::Heap heap;
    services::DirectMemory direct;
    TextureUpload upload;
    MainCall main{};
    main.texture = texture_sites(0x800000, frame);
    main.alternate_textures = {texture_sites(0x800000, frame - 96), mapping_sites(0x800000, frame)};
    constexpr uint64_t size = 65536, bytes = 24;
    const auto storage = heap.malloc(mapping ? 128 : bytes);
    const auto source = mapping ? storage + 32 : storage;
    auto& reg = *main.alternate_textures.back().registration;
    reg.pixels = source;
    reg.width = 12;
    reg.rows = 2;
    const auto sites = mapping ? main.alternate_textures.back() : texture_sites(0x800000, frame - depth);
    std::stop_source cancel;
    auto deadline = std::chrono::steady_clock::time_point::max();
    cpu::Exit exit{};
    auto select = [&](const PlatformCall& site, cpu::Registers r = {}) {
        r.rsp = site.rsp;
        r.rip = site.trap_pc + 1;
        exit = {cpu::Reason::service, r, {}, site.trap_pc};
        const auto& selected = upload.layout(main, site.rsp);
        return upload.dispatch(selected, *engine, heap, direct, mapping ? 0 : source, mapping ? 0 : bytes, exit,
                               site.return_pc, cancel.get_token(), deadline);
    };
    auto returned = [&](const PlatformCall& call) { upload.returned(*engine, call, source, mapping ? 0 : bytes); };
    cpu::Registers args{.rdi = size, .rsi = size, .rdx = 12, .rcx = frame - depth - 280};
    if (mapping) {
        check(!select(main.texture->allocate, args), "upload without source");
        args.rcx = frame - 152;
    }
    auto allocate = select(sites.allocate, args).value();
    check(allocate.length == size, "guest allocation size");
    direct.allocate(memory, size, size, 12, allocate.output);
    returned(allocate);
    check(!select(sites.allocate, args), "overlapping upload");
    auto other = texture_sites(0x800000, depth ? frame : frame - 96);
    check(!select(other.label), "changed upload frame");
    returned(select(sites.label).value());
    args = {.rsi = size, .r8 = size};
    check(!select(sites.map, args), "wrong allocation offset");
    args.r8 = 0;
    auto map = select(sites.map, args).value();
    uint64_t base{};
    direct.map_named(memory, map.output, map.length, 0x32, 0, 0, size, map.options,
                     [&](uint64_t address, auto data) {
                         base = address;
                         engine->map(base, data.size(), 6);
                     });
    returned(map);
    if (mapping) {
        const auto& owner = reg.owner;
        const auto& limit = reg.limit;
        check(!select(owner, {.rdi = owner.output}), "unprotected mapping");
        engine->protect_data(base, size, 6);
        check(!select(limit, {.rdi = limit.output}), "skipped mapping owner");
        check(!select(owner, {.rdi = owner.output + 4}), "wrong owner output");
        returned(select(owner, {.rdi = owner.output}).value());
        check(!select(limit, {.rdi = limit.output + 4}), "wrong name limit output");
        returned(select(limit, {.rdi = limit.output}).value());
        engine->write(sites.row_pitch + 56, std::bit_cast<std::array<uint8_t, 8>>(std::array{2u, 3u}));
    }
    returned(select(sites.clear).value());
    auto locals = [&](uint32_t y, uint32_t pitch) {
        engine->write(sites.row_pitch, std::bit_cast<std::array<uint8_t, 8>>(std::array{y, pitch}));
    };
    for (uint32_t y = 0; y < 2; ++y) {
        args = {.rdi = base + 16 * y, .rsi = source + 12 * y, .rdx = 12};
        locals(y, 4);
        if (!y && !mapping) {
            check(!select(sites.copy, args), "CPU-only destination");
            engine->protect_data(base, size, 6);
        }
        check(!select(sites.release, {.rdi = source}), "early source release");
        locals(y + 1, 4);
        check(!select(sites.copy, args), "skipped row");
        locals(y, 2);
        check(!select(sites.copy, args), "pitch too short");
        locals(y, 4);
        ++args.rdi;
        check(!select(sites.copy, args), "wrong row destination");
        --args.rdi;
        auto copy = select(sites.copy, args).value();
        engine->write(copy.source, std::array<uint8_t, 1>{uint8_t(11 + y)});
        services::guest_memcpy(memory, copy.output, copy.source, copy.length);
        returned(copy);
    }
    if (mapping) {
        engine->write(base + 31, std::array<uint8_t, 1>{1});
        check(!upload.finish_borrowed(*engine, exit, cancel.get_token(), deadline) &&
              exit.detail == "texture_upload_mismatch", "borrowed row padding");
        engine->write(base + 31, std::array<uint8_t, 1>{0});
        exit = {cpu::Reason::stopped};
        check(upload.finish_borrowed(*engine, exit, cancel.get_token(), deadline) &&
              !upload.active() && heap.owns(storage, 128) && direct.mapped(base, size), "borrowed lifetime");
        return;
    }
    auto rejected = [&](cpu::Reason reason, std::string_view detail) {
        return !select(sites.release, {.rdi = source}) && exit.reason == reason && exit.detail == detail &&
               exit.trap_pc == sites.release.trap_pc && upload.active() && heap.owns(source, bytes);
    };
    engine->write(base + 31, std::array<uint8_t, 1>{1});
    check(!select(sites.label) && exit.reason == cpu::Reason::service, "unsupported site");
    check(rejected(cpu::Reason::fault, "texture_upload_mismatch"), "corrupt padding");
    cancel.request_stop();
    check(rejected(cpu::Reason::cancelled, "cancelled"), "release during cancellation");
    cancel = std::stop_source{};
    deadline = std::chrono::steady_clock::now();
    check(rejected(cpu::Reason::cancelled, "deadline"), "release after deadline");
    deadline = std::chrono::steady_clock::time_point::max();
    engine->write(base + 31, std::array<uint8_t, 1>{0});
    engine->write(base + 27, std::array<uint8_t, 1>{1});
    check(rejected(cpu::Reason::fault, "texture_upload_mismatch"), "corrupt row");
    engine->write(base + 27, std::array<uint8_t, 1>{0});
    auto release = select(sites.release, {.rdi = source}).value();
    heap.free(release.output);
    returned(release);
    check(!upload.active() && direct.mapped(base, size) && engine->gpu_readable(base, size),
          "texture lifetime");
    check(!select(sites.allocate, {.rdi = size, .rsi = size, .rdx = 12, .rcx = frame - depth - 280}),
          "released source reused");
}

void upload() {
    auto engine = cpu::unicorn();
    const auto start = pixel_address & ~(page - 1);
    const auto end = (pixel_address + 540 * 3200 + page - 1) & ~(page - 1);
    engine->map(start, end - start, 6);
    engine->map(texture_address, texture_size, 6);
    auto& memory = engine->memory();
    std::array<uint8_t, 3200> pixels{};
    for (uint64_t y = 0; y < 540; ++y) {
        for (size_t x = 0; x < pixels.size(); ++x)
            pixels[x] = static_cast<uint8_t>(x + (x % 2 ? y : y >> 8));
        engine->write(pixel_address + y * 3200, pixels);
        engine->write(texture_address + y * 3328, pixels);
    }
    check(verify_texture_rows(memory), "valid upload");
    constexpr auto size = 540 * 3200;
    auto release = [&] { return verify_texture_release(*engine, pixel_address, size); };
    check(!release(), "release without GPU visibility");
    engine->protect_data(texture_address, texture_size, 6);
    check(!verify_texture_release(*engine, pixel_address + 16, size), "wrong allocation");
    check(!verify_texture_release(*engine, pixel_address, size - 1), "short allocation");
    check(release(), "valid release");
    const auto last = texture_address + 539 * 3328;
    engine->write(last + 3199, std::array<uint8_t, 1>{uint8_t(pixels.back() ^ 1)});
    check(!verify_texture_rows(memory), "last pixel byte mismatch");
    engine->write(last + 3199, std::array<uint8_t, 1>{pixels.back()});
    engine->write(last + 3327, std::array<uint8_t, 1>{1});
    check(!verify_texture_rows(memory), "last padding byte mismatch");
    check(!release(), "release with corrupt padding");
    engine->write(last + 3327, std::array<uint8_t, 1>{0});
    check(verify_texture_rows(memory), "restored upload");

    // Return an error even though the output bytes match. This isolates the
    // read-status check from any incidental mismatch in a stale row.
    struct FailedRead final : cpu::GuestMemory {
        cpu::GuestMemory& source;
        uint64_t fail_at;
        FailedRead(cpu::GuestMemory& source, uint64_t address) : source(source), fail_at(address) {}
        cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
            auto status = source.read(address, bytes);
            return address == fail_at ? cpu::CopyResult::protected_access : status;
        }
        cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
            throw std::logic_error("verification must be read-only");
        }
    };
    FailedRead unreadable_source(memory, pixel_address + 539 * 3200);
    FailedRead unreadable_texture(memory, last);
    check(!verify_texture_rows(unreadable_source), "ignored source read failure");
    check(!verify_texture_rows(unreadable_texture), "ignored destination read failure");

    services::Heap heap;
    heap.malloc(pixel_address - services::Heap::base);
    const auto source = heap.malloc(size);
    check(source == pixel_address && release(), "owned upload source");
    heap.free(source);
    check(!heap.contains(source, 1), "source still owned");
    check(heap.malloc(size) == source, "source not reusable");
    engine->write(source + size - 1, std::array<uint8_t, 1>{uint8_t(pixels.back() ^ 1)});
    std::array<uint8_t, 3200> retained{};
    check(engine->gpu_readable(texture_address, texture_size) &&
          memory.read(last, retained) == cpu::CopyResult::ok && retained == pixels,
          "reusing source modified destination");
}
}

int main(int argc, char** argv) try {
    if (argc == 2) {
        sample_stream(argv[1]);
        return 0;
    }
    if (argc != 1) return 2;
    sample_decoder();
    import_returns();
    dcb_profile();
    reset_queue();
    test_agc_indirect();
    test_post_draw_list();
    test_primitive_frame();
    test_tail_copy();
    test_stream_views();
    test_agc_prim();
    test_primitive_groups();
    test_agc_pixel();
    for (unsigned pair : {0u, 1u}) test_agc_pixel(pair);
    test_agc_prim_tail();
    test_agc_direct();
    test_draw_auto();
    test_pixel_reservation();
    test_register_snapshots();
    {
        using namespace ps5::runtime;
        live_profile::SyncSites sites(0x800000, 0x900000, [](auto, uint64_t address, const char*) { return address; });
        std::vector<PlatformCall> calls;
        sites.append_sampler(calls, 0x100000);
        sites.append_surfaces(calls, 0x100000, NestedSurface{0x100000 - 0x5c8, 0xa61d85});
        sites.append(calls, 0x100000 - 0x558, 0x100000 - 0x460, 0x1cffe, 0x261efd);
        sites.append(calls, 0x100000 - 0x5f8, 0x100000 - 0x4c0, 0x1d527, 0x1c8c4);
        size_t index{};
        for (auto profile : {0x35fa, 0x1a371, 0x2621f6, 0x261d85, 0x261efd, 0x1c8c4}) {
            const auto first = index;
            const bool sampler = profile != 0x261efd && profile != 0x1c8c4;
            PixelSyncOrder order;
            while (index < calls.size() && calls[index].sync_profile == uint64_t(profile)) {
                const auto& expected = calls[index];
                for (auto other : {0x35fa, 0x1a371, 0x2621f6, 0x261d85, 0x261efd, 0x1c8c4}) {
                    if (other != profile && order.accepts_profile(expected, other, sampler))
                        throw std::runtime_error("crossed synchronization callers");
                }
                if (!order.accepts_profile(expected, profile, sampler))
                    throw std::runtime_error("unexpected synchronization order");
                order.returned(expected);
                ++index;
            }
            if (index - first != (profile == 0x261efd || profile == 0x1c8c4 ? 14u : 13u) ||
                calls[first].source != 16 || calls[index - 1].service != Service::acquire ||
                calls[index - 1].source)
                throw std::runtime_error("lost synchronization profile through global acquire");
        }
        if (index != calls.size()) throw std::runtime_error("unexpected sync services");
        PixelSyncOrder target;
        const auto& event = calls[26];
        for (uint64_t parent : {0x2629b2, 0x262a47, 0x262a7f}) {
            for (uint64_t live : {0x2629b2, 0x262a47, 0x262a7f})
                if (target.accepts_target(event, parent, live) != (parent == live))
                    throw std::runtime_error("crossed post-loop surface callers");
            if (target.accepts_target(calls.front(), parent, parent))
                throw std::runtime_error("sampler substituted for surface");
        }
    }
    test_agc_payload();
    test_agc_event();
    test_agc_compute();
    test_agc_compute_guard();
    test_agc_viewport();
    test_vertex_copy();
    test_agc_vertices();
    test_agc_pair();
    test_agc_uc_pair();
    agc_post_sampler_uc_test();
    test_post_sampler_uc_proof();
    test_post_sampler_uc_registration();
    test_post_sampler_uc_checkpoint();
    test_post_sampler_uc_execution();
    test_agc_topology();
    test_agc_rebind();
    test_agc_pixel_frame();
    test_agc_acquire();
    test_agc_scratch();
    test_agc_relocate();
    test_agc_patch();
    test_agc_builder();
    test_agc_interpolant();
    test_agc_tables();
    test_agc_shaders();
    test_agc_buffers();
    test_stream_copy();
    test_agc_copy_guard();
    secondary_heap();
    expanded_heap();
    linear_sampled_capture();
    decoded_upload();
    layout();
    mapping();
    scalar_heap_calls();
    libc_calls();
    sync_callers();
    sampler_sync_callers();
    test_embedded_sites();
    post_pixel_calls();
    test_static_guard();
    test_guest_rand();
    frame_call_order();
    voice_return_counts();
    repeated_lookup();
    save_lookup_frames();
    update_copy();
    for (const auto& site : state_copy_sites(0x800000, frame)) state_copy(site);
    nested_gain();
    continuation();
    shader_upload();
    standalone_mapping(0);
    standalone_mapping(1);
    standalone_mapping(2);
    continued_upload(0);
    continued_upload(96);
    continued_upload(0, true);
    upload();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
