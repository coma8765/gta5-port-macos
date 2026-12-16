#pragma once
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_acquire.hpp"
#include "agc_static_fill.hpp"
#include "runtime/agc_vertices.hpp"
#include "runtime/agc_buffers.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "gpu/vertex_views.hpp"

#include <bit>
#include <map>
#include <stdexcept>

inline void test_static_draw_sync() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x400000, top = base + 0x400000;
    constexpr uint64_t packet = base + 0x200, entry = top - 0x2d78;
    constexpr uint64_t tail = top - 0x8600, source = top - 0x7400;
    auto engine = cpu::unicorn();
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    constexpr uint64_t dcb = 0x20000;
    engine->map(dcb, 16384, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    StaticDrawSync frozen{packet, entry, tail};
    frozen.views.fill(0x31);
    put(packet, std::array<uint32_t, 3>{0xc0012d00, 6, 2});
    put(entry, uint64_t{0x24a});
    put(tail, frozen.views);
    put(source, frozen.views);
    RegisterList cx{base, tail + 512, 35}, sh{base + 20, top - 8192 + 64, 6}, uc{base + 40, entry - 24, 4};
    auto install = [&](RegisterList list, uint32_t header) {
        put(list.packet, indirect::Packet{header, uint32_t(list.table), 0, 0x80000000, uint32_t(list.count)});
        for (uint64_t i = 0; i < list.count; ++i)
            if (list.table + 8 * i != entry) put(list.table + 8 * i, (i << 32) | (0x240 + i));
    };
    install(cx, indirect::cx);
    install(sh, indirect::sh);
    install(uc, indirect::uc);
    auto valid = [&] { return frozen.intact(*engine, base, packet + 12, cx, sh, uc); };
    if (valid()) throw std::runtime_error("unpublished register lists accepted");
    for (auto* list : {&cx, &sh, &uc}) {
        ++list->count;
        if (frozen.pin(*engine, base, cx, sh, uc)) throw std::runtime_error("wrong register count accepted");
        --list->count;
        list->pending = 1;
        if (frozen.pin(*engine, base, cx, sh, uc)) throw std::runtime_error("pending register copy accepted");
        list->pending = 0;
    }
    if (!frozen.pin(*engine, base, cx, sh, uc) || !valid())
        throw std::runtime_error("static draw flush rejected");
    // Model guest execution between the draw, EVENT_WRITE(16) and
    // EVENT_WRITE(46). Header counts and addresses remain unchanged.
    put(dcb, std::array<uint64_t, 7>{base, top, packet + 12, tail, 0, 0, 0});
    auto event = [&](uint32_t type) {
        indirect::verify_list(*engine, cx.packet, indirect::cx, cx.table, cx.count);
        indirect::verify_list(*engine, sh.packet, indirect::sh, sh.table, sh.count);
        indirect::verify_list(*engine, uc.packet, indirect::uc, uc.table, uc.count);
        if (!valid()) return false;
        agc_event_write(*engine, {.rdi = dcb, .rsi = type});
        return true;
    };
    for (auto type : {16u, 46u}) {
        for (auto* list : {&cx, &sh, &uc}) {
            for (auto at : {list->table + 4, list->table + list->count * 8 - 1}) {
                std::array<uint8_t, 1> prior{};
                std::array<uint8_t, 8> up{}, after{};
                std::array<uint8_t, 16> events{}, checked{};
                engine->read(at, prior);
                engine->read(dcb + 16, up);
                engine->read(packet + 12, events);
                put(at, uint8_t(prior[0] ^ 1));
                if (event(type) || frozen.pin(*engine, base, cx, sh, uc))
                    throw std::runtime_error("changed live pairs authorized a flush");
                engine->read(dcb + 16, after);
                engine->read(packet + 12, checked);
                if (after != up || checked != events) throw std::runtime_error("rejected flush advanced DCB");
                put(at, prior);
            }
        }
        if (!event(type)) throw std::runtime_error("restored register lists rejected");
    }
    // Advance the DCB past global acquire, keeping the original draw end.
    put(dcb + 128, 0x190u);
    const auto acquire = agc_acquire(*engine, {.rsp=dcb + 120, .rdi=dcb, .rdx=0x7fc0,
        .rcx=0xc3a1, .r8=0x100, .r9=UINT64_MAX}, 0);
    cx.drawn = sh.drawn = uc.drawn = true;
    frozen.finish_flush(packet + 12, cx, sh, uc);
    auto upload = [&] {
        if (!frozen.retained(*engine, base)) return false;
        return agc_sh_upload(*engine, {.rsp=dcb + 120, .rdi=dcb, .rsi=0x240, .rdx=dcb + 256, .rcx=8})
               == acquire + 32;
    };
    for (auto* list : {&cx, &sh, &uc}) {
        const auto at = list->table + 4;
        std::array<uint8_t, 1> prior{};
        std::array<uint8_t, 8> cursor{};
        std::array<uint8_t, 40> commands{};
        engine->read(at, prior);
        put(at, uint8_t(prior[0] ^ 1));
        if (upload()) throw std::runtime_error("modified draw authorized compute upload");
        engine->read(dcb + 16, cursor);
        engine->read(acquire + 32, commands);
        if (std::bit_cast<uint64_t>(cursor) != acquire + 32 || commands != decltype(commands){})
            throw std::runtime_error("rejected upload changed DCB");
        put(at, prior);
    }
    if (!upload() || !frozen.retained(*engine, base))
        throw std::runtime_error("intact draw rejected after acquire");
    put(cx.table + cx.count * 8, uint8_t{1});
    put(sh.table + sh.count * 8, uint8_t{1});
    put(uc.table + uc.count * 8, uint8_t{1});
    if (!valid()) throw std::runtime_error("unreferenced register bytes pinned");
    for (auto address : {packet, packet + 4, packet + 8, entry, entry + 4,
                         tail, tail + 31, source, source + 31}) {
        std::array<uint8_t, 1> old{};
        engine->read(address, old);
        put(address, uint8_t(old[0] ^ 1));
        if (valid()) throw std::runtime_error("changed static draw accepted");
        put(address, old);
    }
    for (auto field : {&StaticDrawSync::packet, &StaticDrawSync::entry, &StaticDrawSync::tail}) {
        ++(frozen.*field);
        if (valid()) throw std::runtime_error("shifted static draw accepted");
        --(frozen.*field);
    }
    // Neither a valid pair in the previous UC slot nor an older draw
    // with the same opcode is sufficient for this transition.
    std::array<uint8_t, 8> old_pair{};
    engine->read(entry - 8, old_pair);
    put(entry - 8, uint64_t{0x24a});
    frozen.entry -= 8;
    if (valid()) throw std::runtime_error("earlier UC slot accepted");
    frozen.entry += 8;
    put(entry - 8, old_pair);
    put(packet - 12, std::array<uint32_t, 3>{0xc0012d00, 6, 2});
    frozen.packet -= 12;
    if (valid()) throw std::runtime_error("earlier draw accepted");
    frozen.packet += 12;
    put(packet + 4, uint32_t{144});
    if (valid()) throw std::runtime_error("viewport draw accepted as static");
    put(packet + 4, uint32_t{6});
    put(source + 32, uint8_t{1});
    put(tail + 32, uint8_t{1});
    if (!valid() || frozen.intact(*engine, base, packet + 16, cx, sh, uc) ||
        frozen.intact(*engine, UINT64_MAX - 4095, packet + 12, cx, sh, uc))
        throw std::runtime_error("wrong static draw bounds");

    const auto cursor = acquire + 32 + 40, suffix = cx.table + cx.count * 8;
    auto restart = [&](uint64_t end, bool syncing = false) {
        return frozen.retained(*engine, base) && frozen.accepts_restart(cursor, end, cx, sh, uc, syncing);
    };
    if (!restart(cursor) || restart(cursor, true)) throw std::runtime_error("wrong closed context");
    for (auto* list : {&cx, &sh, &uc}) {
        for (auto field : {&RegisterList::packet, &RegisterList::table, &RegisterList::count,
                           &RegisterList::capacity, &RegisterList::pending}) {
            ++(list->*field);
            if (restart(cursor)) throw std::runtime_error("changed restart metadata accepted");
            --(list->*field);
        }
    }
    cx.restart(*engine, {.rdi=dcb, .rsi=suffix}, indirect::cx, cursor);
    const auto end = cursor + sizeof(indirect::Packet);
    if (!restart(end) || restart(cursor) || restart(end + 4)) throw std::runtime_error("wrong CX restart extent");
    cx.pending = 16;
    put(suffix, uint32_t{0x318});
    if (!restart(end) || restart(end, true)) throw std::runtime_error("wrong pending surface");
    cx.pending = 15;
    if (restart(end)) throw std::runtime_error("short surface accepted");
    cx.pending = 0;
    cx.count = 16;
    indirect::add(*engine, {.rdi=cursor, .rsi=16}, indirect::cx);
    if (restart(end) || !restart(end, true)) throw std::runtime_error("wrong published surface");
    put(suffix - 1, uint8_t{1});
    if (restart(end, true)) throw std::runtime_error("modified CX prefix accepted during sync");
}

inline void test_nested_restart_owner() {
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, owner = 0x100000, sp = 0x200008, queue = bias + 0x1000;
    constexpr NestedSurface before{sp, bias + 12, bias + 24, bias + 36, owner};
    constexpr NestedSurface after{sp, before.resume, bias + 48, bias + 60, owner};
    SamplerProfile profile{.queue=0x1000, .target_slot=0x340, .outer_return=0x300};
    std::map<uint64_t, uint64_t> words{
        {owner + profile.target_slot, before.target}, {sp + 0xd8, sp + 0xf8}, {sp + 0xe8, queue},
        {sp + 0xf0, after.target}, {sp + 0xf8, sp + 0x128}, {sp + 0x100, after.resume},
        {sp + 0x108, 0x16ull << 32}, {sp + 0x110, after.target}, {sp + 0x118, owner},
        {sp + 0x128, sp + 0x198}, {sp + 0x130, after.parent_resume}, {sp + 0x178, owner},
        {sp + 0x180, owner}, {sp + 0x198, sp + 0x218}, {sp + 0x1a0, bias + profile.outer_return}};
    auto frame = [&](bool syncing) {
        return nested_restart_owner(before, after, queue, bias, profile, 0x16,
                                    [&](uint64_t a) { return words.at(a); }, syncing);
    };
    if (!frame(false) || !frame(true)) throw std::runtime_error("missing static target caller");
    for (auto& [at, word] : words) {
        word ^= at == sp + 0x108 ? 1ull << 32 : 1;
        if (frame(false) || frame(true) != (at >= sp + 0xd8 && at <= sp + 0xf0))
            throw std::runtime_error("wrong target frame lifetime");
        word ^= at == sp + 0x108 ? 1ull << 32 : 1;
    }
}

inline void test_agc_vertices() {
    test_static_draw_sync();
    test_nested_restart_owner();
    using namespace ps5;
    using namespace ps5::gpu;
    constexpr Address scratch = 0x80000, base = services::DirectMemory::base;
    constexpr Address size = 4 * 1024 * 1024, top = base + size;
    constexpr Address tail = top - 3 * 4096 - 512, vertices = top + 65536;
    auto engine = cpu::unicorn();
    engine->map(scratch, 4096, 6);
    services::DirectMemory direct;
    auto map = [&](Address physical, Address bytes) {
        auto& memory = engine->memory();
        direct.allocate(memory, bytes, 65536, 12, scratch);
        engine->write(scratch + 8, std::array<uint8_t, 8>{});
        direct.map_named(memory, scratch + 8, bytes, 0x32, 0, physical, 65536, scratch + 16,
            [&](Address address, auto data) { engine->map(address, data.size(), 6); });
    };
    map(0, size);
    map(size, 65536);
    map(size + 65536, 65536);
    constexpr Address stream = vertices + 65536, mapping = 38 * 65536;
    map(size + 2 * 65536, mapping);
    engine->protect_data(base, size, 6);
    const auto descriptors = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{
        (32ull << 48) | vertices, 0xf00d00000006ull,
        (32ull << 48) | (vertices + 16), 0xabcd00000006ull
    });
    std::array<uint8_t, 192> records{};
    for (size_t i = 0; i < records.size(); ++i) records[i] = uint8_t(13 * i + 5);
    engine->write(vertices, records);
    engine->write(tail, descriptors);
    SubmissionCapture original{Origin::live, 1, 1, 0x2000};
    original.commands = {base, {0xc0001200, 1, 0xc0012d00, 6, 2}};
    const auto& words = original.commands.words;
    engine->write(base, {reinterpret_cast<const uint8_t*>(words.data()), words.size() * 4});
    original.resources.push_back({top - 4096, std::vector<uint8_t>(8, 0x33)});

    runtime::AgcVertices pending;
    auto remember = [&] {
        pending = {};
        pending.remember(*engine, direct, base, base + 8, tail, vertices, descriptors);
    };
    auto reject = [&](SubmissionCapture input, Address down = tail) {
        auto before = input;
        if (pending.append(*engine, direct, input, down, top) || input != before)
            throw std::runtime_error("published unchecked or partial vertex data");
    };
    reject(original); // A draw packet alone never authorizes a read.
    remember();
    engine->protect_data(vertices, 65536, 6);
    reject(original); // Data was not GPU-readable at draw time.
    remember();
    auto capture = original;
    if (!pending.append(*engine, direct, capture, tail - 64, top))
        throw std::runtime_error("verified vertex ranges missing");
    auto expected = original;
    expected.resources.push_back({tail, {descriptors.begin(), descriptors.end()}});
    expected.resources.push_back({vertices, {records.begin(), records.end()}});
    if (capture != expected || decode_submission(encode_submission(capture)) != expected)
        throw std::runtime_error("wrong vertex resource extents");
    reject(capture);
    reject(original, tail + 4);
    reject(original, base + 16);

    auto changed = original;
    changed.commands.words[3] = 3;
    reject(changed);
    changed = original;
    changed.commands.words[0] = 0xc0031000; // Fake draw in an opaque packet.
    reject(changed);
    changed = original;
    changed.commands.words.insert(changed.commands.words.end(), {0xc0012d00, 6, 2});
    reject(changed);
    changed = original;
    changed.origin = Origin::generated;
    reject(changed);
    changed = original;
    changed.resources.push_back({vertices + 191, {0x99}});
    reject(changed);
    changed = original;
    changed.fragment = {tail + 4, {0}};
    reject(changed);

    engine->write(vertices + 191, std::array<uint8_t, 1>{0});
    reject(original);
    engine->write(vertices, records);
    auto substituted = descriptors;
    substituted[31] ^= 1; // Same addresses and strides, new control word.
    engine->write(tail, substituted);
    reject(original);
    engine->write(tail, descriptors);
    if (capture != expected) throw std::runtime_error("capture borrowed guest bytes");

    pending.remember(*engine, direct, base, base + 8, tail, vertices, descriptors);
    reject(original); // No per-draw versions in PS5S v1.
    pending = {};
    pending.remember(*engine, direct, base, base + 8, tail, top, descriptors);
    reject(original); // Descriptor disagrees with trusted startup allocation.
    pending = {};
    services::DirectMemory foreign;
    pending.remember(*engine, foreign, base, base + 8, tail, vertices, descriptors);
    reject(original);
    pending = {};
    reject(original);

    // Run the actual draw builder and both paused capture stages. The UC
    // slot must survive while the two interleaved views share one upload.
    constexpr Address uc = top - 3 * 4096, cursor = base + 7 * 4;
    const auto typed = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{
        (32ull << 48) | vertices, (0x4dfacull << 32) | 6,
        (32ull << 48) | (vertices + 16), (0x38facull << 32) | 6});
    engine->write(tail, typed);
    engine->write(uc, std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x242, 4}));
    engine->write(base, std::bit_cast<std::array<uint8_t, 28>>(std::array<Word, 7>{
        0xc0001200, 1, 0xc0036400, Word(uc), Word(uc >> 32), 0x80000000, 1}));
    engine->write(scratch, std::bit_cast<std::array<uint8_t, 56>>(
        std::array<Address, 7>{base, top, cursor, tail, 0, 0, 0}));
    cpu::Registers args{};
    args.rdi = scratch;
    args.rsi = 6;
    args.rdx = 0x40000000;
    const auto packet = runtime::agc_draw_auto(*engine, args, cursor);
    pending.remember(*engine, direct, base, packet, tail, vertices, typed);
    SubmissionCapture combined{Origin::live, 1, 1, 0x2000};
    combined.commands = {base, std::vector<Word>(10)};
    if (engine->memory().read(base, {reinterpret_cast<uint8_t*>(combined.commands.words.data()), 40})
        != cpu::CopyResult::ok) throw std::runtime_error("missing generated DCB");
    services::Shader shaders;
    runtime::capture_agc_resources(*engine, shaders, combined, tail, top);
    if (combined.resources.size() != 1 || combined.resources.front().address != uc ||
        !pending.append(*engine, direct, combined, tail, top))
        throw std::runtime_error("combined vertex capture failed");
    const auto saved = decode_submission(encode_submission(combined));
    std::vector<Snapshot> snapshots;
    for (const auto& r : saved.resources) snapshots.push_back({r.address, r.bytes});
    const auto packed = resolve_vertex_views(tail, snapshots).attributes();
    for (size_t i = 0; i < 120; ++i)
        if (packed[i] != records[(i / 20) * 32 + i % 20])
            throw std::runtime_error("unexpected packed vertex attribute");

    // The next draw restarts the UC list and uses another reserved slot.
    // The descriptor capacity is much larger than the active 24 records.
    constexpr Address second_tail = tail - 512;
    const auto views = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{
        (32ull << 48) | stream, (0x4dfacull << 32) | 76800,
        (32ull << 48) | (stream + 16), (0x38facull << 32) | 76800});
    std::array<uint8_t, 768> active{};
    for (size_t i = 0; i < active.size(); ++i) active[i] = uint8_t(17 * i + 3);
    engine->write(stream, active);
    engine->write(second_tail, views);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(second_tail));
    engine->write(uc + 8, std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 0}));
    const auto list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(uc + 8), Word(uc >> 32), 0x80000000u, 1u});
    args.rsi = 24;
    const auto next = runtime::agc_draw_auto(*engine, args, list + 20, runtime::DrawSource::streamed);
    SubmissionCapture two{Origin::live, 1, 1, 0x2000};
    two.commands = {base, std::vector<Word>(18)};
    engine->read(base, {reinterpret_cast<uint8_t*>(two.commands.words.data()), 72});
    runtime::capture_agc_resources(*engine, shaders, two, second_tail, top);
    if (two.resources.size() != 2 || two.resources.back().address != uc + 8)
        throw std::runtime_error("missing restarted table");

    const auto initial = pending;
    auto stage = [&] {
        pending = initial;
        pending.remember_stream(*engine, direct, base, next, second_tail, stream, views);
    };
    stage();
    engine->protect_data(stream, mapping, 6);
    reject(two, second_tail); // GPU visibility cannot be established retroactively.
    stage();
    engine->write(stream + 768, std::array<uint8_t, 1>{0xee}); // Unused capacity.
    auto both = two;
    if (!pending.append(*engine, direct, both, second_tail, top))
        throw std::runtime_error("two-draw capture rejected");
    auto complete = two;
    complete.resources.push_back({tail, {typed.begin(), typed.end()}});
    complete.resources.push_back({vertices, {records.begin(), records.end()}});
    complete.resources.push_back({second_tail, {views.begin(), views.end()}});
    complete.resources.push_back({stream, {active.begin(), active.end()}});
    if (both != complete || decode_submission(encode_submission(both)) != complete)
        throw std::runtime_error("wrong active stream extent");

    // The 24-record snapshot starts at zero. A UC pair selecting record
    // 24 would point beyond the staged extent even with valid descriptors.
    const auto shifted = std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 24});
    engine->write(uc + 8, shifted);
    changed = two;
    changed.resources.back().bytes.assign(shifted.begin(), shifted.end());
    reject(changed, second_tail);
    engine->write(uc + 8, two.resources.back().bytes);

    reject(two, tail);
    reject(original, second_tail);
    changed = two;
    changed.commands.words[16] = 6;
    reject(changed, second_tail);
    changed = two;
    changed.resources.push_back({stream + 767, {0}});
    reject(changed, second_tail);
    changed = two;
    changed.commands.words.insert(changed.commands.words.end(), {0xc0012d00, 24, 2});
    reject(changed, second_tail);
    engine->write(stream + 767, std::array<uint8_t, 1>{0});
    reject(two, second_tail);
    engine->write(stream, active);
    engine->write(second_tail + 31, std::array<uint8_t, 1>{0xff});
    reject(two, second_tail);
    engine->write(second_tail, views);
    // A stale first descriptor invalidates both stages. The two register
    // snapshots collected before append must remain byte-for-byte intact.
    auto stale = typed;
    stale[0] ^= 1;
    engine->write(tail, stale);
    reject(two, second_tail);
    engine->write(tail, typed);
    auto restored = two;
    if (!pending.append(*engine, direct, restored, second_tail, top) || restored != complete)
        throw std::runtime_error("restored initial descriptor rejected");
    engine->write(vertices + 1, std::array<uint8_t, 1>{0});
    reject(two, second_tail);
    engine->write(vertices, records);
    if (both != complete) throw std::runtime_error("stream capture borrowed guest bytes");

    pending.remember_stream(*engine, direct, base, next, second_tail, stream, views);
    reject(two, second_tail); // Repeated publication.
    pending = {};
    pending.remember_stream(*engine, direct, base, next, second_tail, stream, views);
    reject(two, second_tail);
    for (const auto byte : {0u, 6u, 7u, 8u, 16u, 22u, 23u, 24u}) {
        auto wrong = views;
        wrong[byte] ^= byte % 16 == 7 ? 0x80 : 1;
        engine->write(second_tail, wrong);
        pending = initial;
        pending.remember_stream(*engine, direct, base, next, second_tail, stream, wrong);
        reject(two, second_tail);
    }
    engine->write(second_tail, views);
    pending = initial;
    pending.remember_stream(*engine, direct, base, next, tail, stream, views);
    reject(two, second_tail);
    pending = initial;
    pending.remember_stream(*engine, direct, base, next, second_tail, vertices, views);
    reject(two, second_tail);

    // The third draw installs a fresh copy below the first two and uses
    // the next twelve records of the same stream via the restarted UC list.
    constexpr Address third_tail = second_tail - 512, start = stream + 768, entry = uc + 16;
    std::array<uint8_t, 12 * 32> following{};
    for (size_t i = 0; i < following.size(); ++i) following[i] = uint8_t(31 * i + 7);
    engine->write(start, following);
    engine->write(third_tail, views);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(third_tail));
    const auto offset = std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 24});
    engine->write(entry, offset);
    const auto restart = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(entry), Word(entry >> 32), 0x80000000u, 1u});
    args.rsi = 12;
    const auto third = runtime::agc_draw_auto(*engine, args, restart + 20, runtime::DrawSource::following);
    SubmissionCapture three{Origin::live, 1, 1, 0x2000};
    three.commands = {base, std::vector<Word>(26)};
    engine->read(base, {reinterpret_cast<uint8_t*>(three.commands.words.data()), 104});
    runtime::capture_agc_resources(*engine, shaders, three, third_tail, top);
    if (three.resources.size() != 3 || three.resources.back().address != entry)
        throw std::runtime_error("missing following UC table");

    stage();
    const auto second = pending;
    auto publish = [&](Address installed = third_tail) {
        pending.remember_stream(*engine, direct, base, third, installed, stream, views,
                                runtime::DrawSource::following, entry);
    };
    publish();
    auto all = three;
    engine->write(start + following.size(), std::array<uint8_t, 1>{0xdd});
    if (!pending.append(*engine, direct, all, third_tail, top))
        throw std::runtime_error("following streamed draw rejected");
    auto full = three;
    full.resources.insert(full.resources.end(), complete.resources.begin() + 2, complete.resources.end());
    full.resources.push_back({third_tail, {views.begin(), views.end()}});
    full.resources.push_back({start, {following.begin(), following.end()}});
    if (all != full || decode_submission(encode_submission(all)) != full)
        throw std::runtime_error("wrong following stream capture");

    // The fourth draw uses another descriptor slot but the original bytes.
    constexpr Address fourth_tail = third_tail - 4096 - 512, reset = entry + 16;
    const auto prior = pending;
    engine->write(fourth_tail, typed);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(fourth_tail));
    // The final entry selects the vertex base even in a multi-pair UC list.
    engine->write(reset - 8, std::bit_cast<std::array<uint8_t, 8>>((4ull << 32) | 0x242));
    engine->write(reset, std::bit_cast<std::array<uint8_t, 8>>(uint64_t{0x24a}));
    const auto fourth_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(reset - 8), Word((reset - 8) >> 32), 0x80000000u, 2u});
    args.rsi = 6;
    const auto fourth = runtime::agc_draw_auto(*engine, args, fourth_list + 20);
    SubmissionCapture four{Origin::live, 1, 1, 0x2000};
    four.commands = {base, std::vector<Word>(34)};
    engine->read(base, {reinterpret_cast<uint8_t*>(four.commands.words.data()), 136});
    runtime::capture_agc_resources(*engine, shaders, four, fourth_tail, top);
    auto bind_direct = [&] {
        pending.remember_direct(*engine, direct, base, fourth, fourth_tail, vertices, typed, reset);
    };
    bind_direct();
    const auto published = pending;
    auto four_expected = four;
    four_expected.resources.insert(four_expected.resources.end(), full.resources.begin() + 3, full.resources.end());
    four_expected.resources.push_back({fourth_tail, {typed.begin(), typed.end()}});
    auto result = four;
    if (!pending.append(*engine, direct, result, fourth_tail, top) || result != four_expected ||
        decode_submission(encode_submission(result)) != four_expected)
        throw std::runtime_error("wrong static vertex reuse");
    reject(three, fourth_tail);
    reject(four, third_tail);
    changed = four;
    changed.commands.words[27] = Word(entry);
    reject(changed, fourth_tail);
    changed = four;
    changed.resources.back().bytes[12] = 24;
    reject(changed, fourth_tail);
    for (auto address : {fourth_tail, fourth_tail + 31, vertices + 191, reset + 4}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        engine->write(address, std::array{uint8_t(byte[0] ^ 1)});
        reject(four, fourth_tail);
        pending = prior;
        bind_direct();
        engine->write(address, byte);
        reject(four, fourth_tail);
        pending = published;
    }
    // The second static reuse crosses the interpolant page. It must
    // have a distinct UC reset and slot but share the same six records.
    constexpr Address fifth_tail = fourth_tail - 4096 - 512, next_reset = reset + 8;
    engine->write(fifth_tail, typed);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(fifth_tail));
    engine->write(next_reset, std::bit_cast<std::array<uint8_t, 8>>(uint64_t{0x24a}));
    const auto fifth_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(next_reset), Word(next_reset >> 32), 0x80000000u, 1u});
    const auto fifth = runtime::agc_draw_auto(*engine, args, fifth_list + 20);
    SubmissionCapture five{Origin::live, 1, 1, 0x2000};
    five.commands = {base, std::vector<Word>(42)};
    engine->read(base, {reinterpret_cast<uint8_t*>(five.commands.words.data()), 168});
    runtime::capture_agc_resources(*engine, shaders, five, fifth_tail, top);
    auto fifth_bind = [&](Address slot, Address pair) {
        pending.remember_direct(*engine, direct, base, fifth, slot, vertices, typed, pair);
    };
    fifth_bind(fifth_tail, next_reset);
    auto five_expected = five;
    five_expected.resources.insert(five_expected.resources.end(),
                                   four_expected.resources.begin() + 4, four_expected.resources.end());
    five_expected.resources.push_back({fifth_tail, {typed.begin(), typed.end()}});
    auto final_capture = five;
    if (!pending.append(*engine, direct, final_capture, fifth_tail, top) ||
        final_capture != five_expected || decode_submission(encode_submission(final_capture)) != five_expected)
        throw std::runtime_error("wrong nested static reuse capture");
    const auto after_fifth = pending;
    constexpr Address sixth_tail = fifth_tail - 512, last_reset = next_reset + 8;
    engine->write(sixth_tail, typed);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(sixth_tail));
    engine->write(last_reset, std::bit_cast<std::array<uint8_t, 8>>(uint64_t{0x24a}));
    const auto sixth_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(last_reset), Word(last_reset >> 32), 0x80000000u, 1u});
    const auto sixth = runtime::agc_draw_auto(*engine, args, sixth_list + 20);
    SubmissionCapture six{Origin::live, 1, 1, 0x2000};
    six.commands = {base, std::vector<Word>(50)};
    engine->read(base, {reinterpret_cast<uint8_t*>(six.commands.words.data()), 200});
    runtime::capture_agc_resources(*engine, shaders, six, sixth_tail, top);
    auto bind_sixth = [&](Address tail, Address address) {
        pending.remember_direct(*engine, direct, base, sixth, tail, vertices, typed, address);
    };
    bind_sixth(sixth_tail, last_reset);
    auto six_expected = six;
    six_expected.resources.insert(six_expected.resources.end(),
                                  five_expected.resources.begin() + 5, five_expected.resources.end());
    six_expected.resources.push_back({sixth_tail, {typed.begin(), typed.end()}});
    auto six_result = six;
    if (!pending.append(*engine, direct, six_result, sixth_tail, top) || six_result != six_expected ||
        decode_submission(encode_submission(six_result)) != six_expected)
        throw std::runtime_error("wrong adjacent static reuse");
    // The next stream slice is separated from the first 36 records by
    // a large unused range. Replay must not require those skipped bytes.
    const auto after_sixth = pending;
    constexpr Address outer_tail = sixth_tail - 512, outer_entry = last_reset + 8;
    constexpr Address outer_data = stream + 1104 * 32;
    std::array<uint8_t, 144 * 32> outer_records{};
    for (size_t i = 0; i < outer_records.size(); ++i) outer_records[i] = uint8_t(3 * i + 9);
    engine->write(outer_data, outer_records);
    engine->write(outer_tail, views);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(outer_tail));
    engine->write(outer_entry, std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 1104}));
    const auto outer_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(outer_entry), Word(outer_entry >> 32), 0x80000000u, 1u});
    args.rsi = 144;
    const auto seventh = runtime::agc_draw_auto(*engine, args, outer_list + 20, runtime::DrawSource::outer);
    args.rsi = 6;
    // The flush uses the earlier compute wrapper, but its input is
    // the newly published draw and its last vertex base register.
    const runtime::OuterDrawSync sync{seventh, outer_entry, outer_tail};
    // The entry is still in memory when a shortened list excludes it.
    // Reject the packet before appending event 16 or opening another CX list.
    std::array<uint8_t, 16> before_sync{}, after_sync{};
    engine->read(scratch + 16, before_sync);
    engine->write(outer_list + 16, std::bit_cast<std::array<uint8_t, 4>>(Word{0}));
    try {
        runtime::indirect::verify_list(*engine, outer_list, runtime::indirect::uc, outer_entry, 1);
        throw std::runtime_error("short UC packet admitted after draw");
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "changed_register_list") throw;
    }
    engine->read(scratch + 16, after_sync);
    if (before_sync != after_sync) throw std::runtime_error("changed draw sync cursor");
    engine->write(outer_list + 16, std::bit_cast<std::array<uint8_t, 4>>(Word{1}));
    runtime::indirect::verify_list(*engine, outer_list, runtime::indirect::uc, outer_entry, 1);
    auto intact = [&](const runtime::OuterDrawSync& candidate) {
        return candidate.intact(*engine, base, seventh + 12);
    };
    if (!intact(sync) || intact({}) || intact({seventh - 4, outer_entry, outer_tail}) ||
        intact({seventh, last_reset, outer_tail}) ||
        intact({seventh, outer_entry + 4, outer_tail}) ||
        intact({seventh, outer_entry, sixth_tail}) ||
        intact({seventh, base + 0x3fcff8, outer_tail}) ||
        intact({seventh, base + 0x3fe000, outer_tail}) ||
        sync.intact(*engine, base, seventh + 8) ||
        sync.intact(*engine, base, seventh + 16) ||
        sync.intact(*engine, UINT64_MAX - 1024, seventh + 12))
        throw std::runtime_error("post-draw sync bounds");
    for (auto address : {seventh, seventh + 4, seventh + 8, outer_entry, outer_entry + 4}) {
        std::array<uint8_t, 4> before{};
        engine->read(address, before);
        for (size_t i = 0; i < before.size(); ++i) {
            auto modified = before;
            modified[i] ^= 1;
            engine->write(address, modified);
            if (intact(sync)) throw std::runtime_error("modified post-draw input accepted");
            engine->write(address, before);
        }
    }
    if (!intact(sync)) throw std::runtime_error("restored post-draw input rejected");
    const auto unaligned = runtime::OuterDrawSync{seventh + 1, outer_entry, outer_tail};
    if (unaligned.intact(*engine, base, seventh + 13))
        throw std::runtime_error("unaligned post-draw packet");
    const auto changed_slot = runtime::OuterDrawSync{seventh, outer_entry, outer_tail - 512};
    if (intact(changed_slot))
        throw std::runtime_error("unrelated post-draw descriptor");
    if (sync.intact(*engine, base + 4, seventh + 12))
        throw std::runtime_error("shifted post-draw allocation");
    auto relocated = sync;
    relocated.packet = outer_tail - 8;
    if (relocated.intact(*engine, base, outer_tail + 4))
        throw std::runtime_error("post-draw command overlaps descriptor");
    relocated.packet = base - 4;
    if (relocated.intact(*engine, base, base + 8))
        throw std::runtime_error("post-draw command before allocation");

    SubmissionCapture seven{Origin::live, 1, 1, 0x2000};
    seven.commands = {base, std::vector<Word>(58)};
    engine->read(base, {reinterpret_cast<uint8_t*>(seven.commands.words.data()), 232});
    runtime::capture_agc_resources(*engine, shaders, seven, outer_tail, top);
    auto bind_outer = [&](Address address) {
        pending.remember_stream(*engine, direct, base, seventh, outer_tail, stream, views,
                                runtime::DrawSource::outer, address);
    };
    bind_outer(outer_entry);
    auto seven_result = seven;
    if (!pending.append(*engine, direct, seven_result, outer_tail, top) ||
        seven_result.resources.size() != six_result.resources.size() + 3)
        throw std::runtime_error("outer stream capture");
    const auto decoded_outer = decode_submission(encode_submission(seven_result));
    std::vector<Snapshot> outer_snapshots;
    for (const auto& resource : decoded_outer.resources)
        outer_snapshots.push_back({resource.address, resource.bytes});
    const auto resolved = resolve_vertex_attributes(std::bit_cast<std::array<Word, 8>>(views),
                                                    outer_snapshots, 144, 1104);
    if (decoded_outer != seven_result || resolved.address != outer_data ||
        !std::ranges::equal(resolved.bytes, outer_records))
        throw std::runtime_error("outer stream replay range");
    const auto after_seventh = pending;
    constexpr Address second_slot = outer_tail - 512, second_entry = outer_entry + 8;
    constexpr Address second_data = stream + 1248 * 32;
    std::array<uint8_t, 144 * 32> second_records{};
    for (size_t i = 0; i < second_records.size(); ++i) second_records[i] = uint8_t(7 * i + 5);
    engine->write(second_data, second_records);
    engine->write(second_slot, views);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(second_slot));
    engine->write(second_entry, std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 1248}));
    const auto second_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(second_entry), Word(second_entry >> 32), 0x80000000u, 1u});
    args.rsi = 144;
    const auto eighth = runtime::agc_draw_auto(*engine, args, second_list + 20, runtime::DrawSource::outer);
    args.rsi = 6;
    SubmissionCapture eight{Origin::live, 1, 1, 0x2000};
    eight.commands = {base, std::vector<Word>(66)};
    engine->read(base, {reinterpret_cast<uint8_t*>(eight.commands.words.data()), 264});
    runtime::capture_agc_resources(*engine, shaders, eight, second_slot, top);
    auto bind_eighth = [&](Address slot_address, Address register_address) {
        pending.remember_stream(*engine, direct, base, eighth, slot_address, stream, views,
                                runtime::DrawSource::outer, register_address);
    };
    bind_eighth(second_slot, second_entry);
    auto eight_result = eight;
    if (!pending.append(*engine, direct, eight_result, second_slot, top) ||
        eight_result.resources.size() != seven_result.resources.size() + 3)
        throw std::runtime_error("second stream slice missing");
    const auto decoded_eight = decode_submission(encode_submission(eight_result));
    std::vector<Snapshot> slice_snapshots;
    for (const auto& resource : decoded_eight.resources)
        slice_snapshots.push_back({resource.address, resource.bytes});
    const auto descriptors8 = std::bit_cast<std::array<Word, 8>>(views);
    auto slice = [&](Word first) { return resolve_vertex_attributes(descriptors8, slice_snapshots, 144, first); };
    if (decoded_eight != eight_result || slice(1248).address != second_data ||
        !std::ranges::equal(slice(1104).bytes, outer_records) ||
        !std::ranges::equal(slice(1248).bytes, second_records))
        throw std::runtime_error("stream slices confused");
    const auto after_eighth = pending;
    constexpr Address third_slot = second_slot - 512, third_entry = second_entry + 8;
    constexpr Address third_data = stream + 1392 * 32;
    engine->write(third_data, outer_records);
    engine->write(third_slot, views);
    engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(third_slot));
    engine->write(third_entry, std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x24a, 1392}));
    const auto third_list = runtime::append_agc_packet(*engine, scratch,
        std::array{0xc0036400u, Word(third_entry), Word(third_entry >> 32), 0x80000000u, 1u});
    args.rsi = 144;
    const auto ninth = runtime::agc_draw_auto(*engine, args, third_list + 20, runtime::DrawSource::outer);
    args.rsi = 6;
    SubmissionCapture nine{Origin::live, 1, 1, 0x2000};
    nine.commands = {base, std::vector<Word>(74)};
    engine->read(base, {reinterpret_cast<uint8_t*>(nine.commands.words.data()), 296});
    runtime::capture_agc_resources(*engine, shaders, nine, third_slot, top);
    pending.remember_stream(*engine, direct, base, ninth, third_slot, stream, views,
                            runtime::DrawSource::outer, third_entry);
    auto nine_result = nine;
    if (!pending.append(*engine, direct, nine_result, third_slot, top) ||
        nine_result.resources.size() != eight_result.resources.size() + 3 ||
        decode_submission(encode_submission(nine_result)) != nine_result)
        throw std::runtime_error("third stream slice capture");
    reject(eight, third_slot);
    engine->write(third_data, std::array{uint8_t(outer_records.front() ^ 1)});
    reject(nine, third_slot);
    engine->write(third_data, outer_records);
    // Finish all eleven tiles, then return to the original six vertices.
    // The final UC pair resets the stream base. Only the descriptor is new.
    auto emit_base = [&](Address installed, Address address, Word first_vertex) {
        engine->write(scratch + 24, std::bit_cast<std::array<uint8_t, 8>>(installed));
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(
            std::array<Word, 2>{0x24a, first_vertex}));
        return runtime::append_agc_packet(*engine, scratch,
            std::array{0xc0036400u, Word(address), Word(address >> 32), 0x80000000u, 1u});
    };
    for (Word tile = 3; tile < 11; ++tile) {
        const auto installed = outer_tail - tile * 512;
        const auto address = outer_entry + tile * 8;
        const auto first_vertex = 1104 + 144 * tile;
        engine->write(installed, views);
        engine->write(stream + first_vertex * 32, second_records);
        const auto uc_packet = emit_base(installed, address, first_vertex);
        args.rsi = 144;
        const auto tile_draw = runtime::agc_draw_auto(*engine, args, uc_packet + 20, runtime::DrawSource::outer);
        pending.remember_stream(*engine, direct, base, tile_draw, installed, stream, views,
                                runtime::DrawSource::outer, address);
    }
    const auto after_tiles = pending;
    constexpr Address static_tail = top - 0x7400, static_entry = outer_entry + 11 * 8;
    static_assert(static_tail == outer_tail - 11 * 512);
    engine->write(static_tail, typed);
    const auto final_list = emit_base(static_tail, static_entry, 0);
    args.rsi = 6;
    const auto static_draw = runtime::agc_draw_auto(*engine, args, final_list + 20);
    SubmissionCapture eighteen{Origin::live, 1, 1, 0x2000};
    eighteen.commands = {base, std::vector<Word>((static_draw + 12 - base) / 4)};
    engine->read(base, {reinterpret_cast<uint8_t*>(eighteen.commands.words.data()), static_draw + 12 - base});
    runtime::capture_agc_resources(*engine, shaders, eighteen, static_tail, top);
    auto bind_static = [&](Address installed, Address address) {
        pending.remember_direct(*engine, direct, base, static_draw, installed, vertices, typed, address);
    };
    reject(eighteen, static_tail);
    bind_static(static_tail, static_entry);
    auto returned = eighteen;
    if (!pending.append(*engine, direct, returned, static_tail, top) ||
        returned.resources.size() != nine_result.resources.size() + 8 * 3 + 2 ||
        returned.resources.back().address != static_tail ||
        decode_submission(encode_submission(returned)) != returned)
        throw std::runtime_error("post-tile static capture");
    std::vector<Snapshot> replay;
    for (const auto& resource : returned.resources) replay.push_back({resource.address, resource.bytes});
    if (resolve_vertex_views(static_tail, replay).attributes() != packed)
        throw std::runtime_error("static vertex attributes changed after tiles");
    // The second static return crosses a 4 KiB CX page and uses a
    // different UC reset. Both descriptors reference the first six records.
    const auto after_eighteen = pending;
    constexpr Address relocated_tail = top - 0x8600, relocated_entry = static_entry + 8;
    static_assert(relocated_tail + 512 + 4096 == static_tail);
    engine->write(relocated_tail, typed);
    test_static_fill(*engine, direct, pending, eighteen, top, relocated_tail, relocated_entry, vertices, typed);
    const auto relocated_list = emit_base(relocated_tail, relocated_entry, 0);
    const auto relocated_draw = runtime::agc_draw_auto(*engine, args, relocated_list + 20);
    SubmissionCapture nineteen{Origin::live, 1, 1, 0x2000};
    nineteen.commands = {base, std::vector<Word>((relocated_draw + 12 - base) / 4)};
    engine->read(base, {reinterpret_cast<uint8_t*>(nineteen.commands.words.data()), relocated_draw + 12 - base});
    runtime::capture_agc_resources(*engine, shaders, nineteen, relocated_tail, top);
    auto bind_relocated = [&](Address draw, Address tail, Address entry) {
        pending.remember_direct(*engine, direct, base, draw, tail, vertices, typed, entry);
    };
    reject(nineteen, relocated_tail);
    bind_relocated(relocated_draw, relocated_tail, relocated_entry);
    reject(eighteen, relocated_tail);
    reject(nineteen, relocated_tail + 4);
    auto complete_static = nineteen;
    if (!pending.append(*engine, direct, complete_static, relocated_tail, top))
        throw std::runtime_error("missing relocated static draw");
    // Returning to the same six records consumes a single descriptor
    // resource per draw. Exercise the exact remaining resource budget.
    const auto staged_count = complete_static.resources.size() - nineteen.resources.size();
    changed = nineteen;
    while (changed.resources.size() < max_submission_resources - staged_count)
        changed.resources.push_back({0x20000 + changed.resources.size(), {0}});
    auto at_limit = changed;
    if (!pending.append(*engine, direct, at_limit, relocated_tail, top) ||
        at_limit.resources.size() != max_submission_resources)
        throw std::runtime_error("relocated vertex snapshot charged for repeated records");
    changed.resources.push_back({0x20000 + changed.resources.size(), {0}});
    reject(changed, relocated_tail);
    auto decoded_static = decode_submission(encode_submission(complete_static));
    if (decoded_static != complete_static || decoded_static.resources.size() != returned.resources.size() + 2 ||
        decoded_static.resources.back().address != relocated_tail ||
        decoded_static.resources.back().bytes != returned.resources.back().bytes)
        throw std::runtime_error("relocated static snapshot changed");
    std::vector<Snapshot> static_views;
    for (const auto& resource : decoded_static.resources) static_views.push_back({resource.address, resource.bytes});
    for (auto address : {static_tail, relocated_tail})
        if (resolve_vertex_views(address, static_views).attributes() != packed)
            throw std::runtime_error("relocated static attributes changed");
    changed = nineteen;
    changed.commands.words[changed.commands.words.size() - 7] = Word(static_entry);
    reject(changed, relocated_tail);
    changed = nineteen;
    changed.resources.back().bytes[4] = 1;
    reject(changed, relocated_tail);
    changed = nineteen;
    changed.commands.words[changed.commands.words.size() - 2] = 24;
    reject(changed, relocated_tail);
    bind_relocated(relocated_draw, relocated_tail, relocated_entry);
    reject(nineteen, relocated_tail);
    pending = after_tiles;
    bind_relocated(relocated_draw, relocated_tail, relocated_entry);
    reject(nineteen, relocated_tail);
    for (auto wrong : {static_tail, static_tail - 512, relocated_tail + 512, relocated_tail - 512}) {
        pending = after_eighteen;
        bind_relocated(relocated_draw, wrong, relocated_entry);
        reject(nineteen, relocated_tail);
        reject(eighteen, static_tail);
    }
    pending = after_eighteen;
    bind_relocated(static_draw, relocated_tail, relocated_entry);
    reject(nineteen, relocated_tail);
    pending = after_eighteen;
    bind_relocated(relocated_draw, relocated_tail, static_entry);
    reject(nineteen, relocated_tail);
    for (auto at : {static_tail + 31, relocated_tail, relocated_tail + 31, static_entry + 4,
                    relocated_entry + 4, vertices + 191}) {
        std::array<uint8_t, 1> saved_byte{};
        engine->read(at, saved_byte);
        pending = after_eighteen;
        bind_relocated(relocated_draw, relocated_tail, relocated_entry);
        engine->write(at, std::array{uint8_t(saved_byte.front() ^ 1)});
        reject(nineteen, relocated_tail);
        pending = after_eighteen;
        bind_relocated(relocated_draw, relocated_tail, relocated_entry);
        engine->write(at, saved_byte);
        reject(nineteen, relocated_tail); // Repair after the draw is too late.
    }
    pending = after_eighteen;
    reject(eighteen, static_tail + 4);
    for (auto address : {static_tail + 31, static_entry + 4, vertices + 191, outer_tail - 10 * 512}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        engine->write(address, std::array{uint8_t(byte[0] ^ 1)});
        reject(eighteen, static_tail);
        engine->write(address, byte);
    }
    changed = eighteen;
    changed.commands.words[changed.commands.words.size() - 2] = 144;
    reject(changed, static_tail);
    changed = eighteen;
    changed.resources.back().bytes[4] = 1;
    reject(changed, static_tail);
    bind_static(static_tail, static_entry);
    reject(eighteen, static_tail);
    pending = after_tiles;
    bind_static(static_tail + 512, static_entry);
    reject(eighteen, static_tail);
    pending = after_tiles;
    bind_static(static_tail, static_entry - 8);
    reject(eighteen, static_tail);
    pending = after_tiles;
    engine->write(vertices, std::array{uint8_t(records.front() ^ 1)});
    bind_static(static_tail, static_entry);
    engine->write(vertices, records);
    reject(eighteen, static_tail);
    pending = after_eighth;
    reject(seven, second_slot);
    reject(eight, outer_tail);
    changed = eight;
    changed.commands.words[64] = 12;
    reject(changed, second_slot);
    changed = eight;
    changed.resources.back().bytes[4] ^= 1;
    reject(changed, second_slot);
    for (auto address : {outer_entry + 4, second_entry + 4, second_slot + 31, outer_data,
                         second_data - 1, second_data, second_data + second_records.size() - 1}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        reject(eight, second_slot);
        engine->write(address, before);
    }
    pending = after_seventh;
    bind_eighth(outer_tail, second_entry);
    reject(eight, second_slot);
    pending = after_seventh;
    bind_eighth(second_slot, outer_entry);
    reject(eight, second_slot);
    pending = after_seventh;
    reject(six, outer_tail);
    reject(seven, sixth_tail);
    changed = seven;
    changed.commands.words[56] = 12;
    reject(changed, outer_tail);
    changed = seven;
    changed.resources.back().bytes[4] ^= 1;
    reject(changed, outer_tail);
    for (auto address : {outer_entry + 4, outer_tail + 31, outer_data, outer_data + outer_records.size() - 1}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        reject(seven, outer_tail);
        engine->write(address, before);
    }
    bind_outer(outer_entry);
    reject(seven, outer_tail);
    pending = after_sixth;
    bind_outer(last_reset);
    reject(seven, outer_tail);
    pending = after_sixth;
    reject(five, sixth_tail);
    reject(six, fifth_tail);
    changed = six;
    changed.commands.words[43] = Word(next_reset);
    reject(changed, sixth_tail);
    engine->write(sixth_tail + 31, std::array{uint8_t(typed.back() ^ 1)});
    reject(six, sixth_tail);
    engine->write(sixth_tail, typed);
    bind_sixth(sixth_tail, last_reset);
    reject(six, sixth_tail);
    pending = after_fifth;
    bind_sixth(sixth_tail - 4096, last_reset);
    reject(six, sixth_tail);
    pending = after_fifth;
    reject(four, fifth_tail);
    reject(five, fourth_tail);
    changed = five;
    changed.commands.words[35] = Word(reset);
    reject(changed, fifth_tail);
    changed = five;
    changed.commands.words[40] = 24;
    reject(changed, fifth_tail);
    changed = five;
    changed.resources.back().bytes[4] = 24;
    reject(changed, fifth_tail);
    for (auto address : {fourth_tail, fifth_tail, fifth_tail + 31, vertices + 191, reset, next_reset + 4}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        engine->write(address, std::array{uint8_t(byte[0] ^ 1)});
        reject(five, fifth_tail);
        engine->write(address, byte);
    }
    auto recovered_five = five;
    if (!pending.append(*engine, direct, recovered_five, fifth_tail, top) || recovered_five != final_capture)
        throw std::runtime_error("restored fifth draw changed resource ownership");
    fifth_bind(fifth_tail, next_reset);
    reject(five, fifth_tail);
    pending = published;
    fifth_bind(fourth_tail, next_reset);
    reject(five, fifth_tail);
    pending = published;
    fifth_bind(fifth_tail, reset);
    reject(five, fifth_tail);
    pending = prior;
    fifth_bind(fifth_tail, next_reset);
    reject(five, fifth_tail);
    pending = published;
    bind_direct();
    reject(four, fourth_tail);
    pending = second;
    bind_direct();
    reject(four, fourth_tail);
    pending = prior;

    reject(two, third_tail);
    reject(three, second_tail);
    reject(all, third_tail);
    changed = three;
    changed.commands.words[24] = 24;
    reject(changed, third_tail);
    changed = three;
    changed.commands.words[18] = 0xc0031000; // Drop the UC packet but retain its table.
    reject(changed, third_tail);
    changed = three;
    changed.commands.words[19] = Word(uc + 8);
    reject(changed, third_tail);
    changed = three;
    changed.resources.pop_back();
    reject(changed, third_tail);
    for (auto byte : {0, 4}) {
        changed = three;
        changed.resources.back().bytes[byte] ^= 1;
        reject(changed, third_tail);
    }
    changed = three;
    changed.resources.push_back({start + following.size() - 1, {1}});
    reject(changed, third_tail);
    changed = three;
    while (changed.resources.size() <= max_submission_resources - 6)
        changed.resources.push_back({0x20000 + changed.resources.size(), {0}});
    reject(changed, third_tail);

    // Recheck each pinned range after the guest has resumed. Failure in
    // the last record must leave the three UC tables and no vertices.
    for (const auto address : {tail, second_tail, third_tail, vertices, stream,
                               start, start + following.size() - 1, entry + 4}) {
        std::array<uint8_t, 1> saved_byte{};
        engine->read(address, saved_byte);
        engine->write(address, std::array<uint8_t, 1>{uint8_t(saved_byte[0] ^ 1)});
        reject(three, third_tail);
        engine->write(address, saved_byte);
    }
    auto recovered = three;
    if (!pending.append(*engine, direct, recovered, third_tail - 512, top) ||
        recovered != full || all != full)
        throw std::runtime_error("three-draw capture changed after rollback");

    // A missing, repeated or out-of-order installation poisons publication.
    publish();
    reject(three, third_tail);
    pending = initial;
    publish();
    reject(three, third_tail);
    reject(original, third_tail);
    pending = second;
    publish(second_tail);
    reject(three, third_tail);
    reject(two, third_tail);
    pending = second;
    engine->write(third_tail, std::array<uint8_t, 32>{});
    publish();
    engine->write(third_tail, views);
    reject(three, third_tail); // Restoring a missing descriptor after staging is too late.
    pending = second;
    engine->write(entry, std::array<uint8_t, 8>{});
    publish();
    engine->write(entry, offset);
    reject(three, third_tail);
    // A different UC register holding 24 cannot authorize a base vertex.
    // Keep the live pair and captured table identical during this attempt.
    pending = second;
    const auto unrelated = std::bit_cast<std::array<uint8_t, 8>>(std::array<Word, 2>{0x18a, 24});
    engine->write(entry, unrelated);
    publish();
    changed = three;
    changed.resources.back().bytes.assign(unrelated.begin(), unrelated.end());
    reject(changed, third_tail);
    reject(two, second_tail);
    engine->write(entry, offset);
    reject(three, third_tail); // Correcting the pair afterward cannot recover the draw.
    pending = second;
    pending.remember_stream(*engine, foreign, base, third, third_tail, stream, views,
                            runtime::DrawSource::following, entry);
    reject(three, third_tail);
    pending = second;
    pending.remember_stream(*engine, direct, base, third, third_tail, stream, views,
                            runtime::DrawSource::streamed, entry);
    reject(three, third_tail);
    reject(two, second_tail);

    // A distinct readable allocation with valid V#s is not a continuation.
    constexpr Address other = stream + mapping;
    engine->write(scratch + 16, std::array<uint8_t, 1>{0});
    map(size + 2 * 65536 + mapping, mapping);
    engine->protect_data(other, mapping, 6);
    const auto replacement = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{
        (32ull << 48) | other, (0x4dfacull << 32) | 76800,
        (32ull << 48) | (other + 16), (0x38facull << 32) | 76800});
    engine->write(third_tail, replacement);
    pending = second;
    pending.remember_stream(*engine, direct, base, third, third_tail, other, replacement,
                            runtime::DrawSource::following, entry);
    reject(three, third_tail);
    reject(two, second_tail);
}
