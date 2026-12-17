#pragma once
#include "runtime/agc_static_sample_copy.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_payload.hpp"

#include <string_view>
#include <map>

inline void test_clear_sampler() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x200008, bias = 0x800000, dcb = 0x100000;
    constexpr uint64_t target = 0x300000, storage = 0x400000, source = 0x500000;
    constexpr NestedSurface surface{sp, bias + 0x261d85, bias + 0x262ac2, target, storage};
    std::map<uint64_t, uint64_t> words{
        {storage + 0x680, source}, {storage + 0x6d8, target},
        {sp + 0xa0, dcb}, {sp + 0xa8, source}, {sp + 0xb8, source},
        {sp + 0xc8, sp + 0xf8}, {sp + 0xd0, bias + 0x1a371}, {sp + 0xe8, source},
        {sp + 0xf8, sp + 0x128}, {sp + 0x100, bias + 0x35ca}, {sp + 0x110, source},
        {sp + 0x118, 0}, {sp + 0x128, sp + 0x198}, {sp + 0x130, bias + 0x262aa5},
        {sp + 0x148, (0x42b40000ull << 32) | 11}, {sp + 0x150, 144ull << 32},
        {sp + 0x158, (11ull << 32) | 2544}};
    auto word = [&](uint64_t a) { return words.at(a); };
    auto matches = [&] { return clear_sampler(sp, bias, dcb, source, surface, word); };
    if (!matches() || clear_sampler(sp + 8, bias, dcb, source, surface, word) ||
        clear_sampler(sp, bias, dcb, target, surface, word) ||
        clear_sampler(sp, UINT64_MAX, dcb, source, surface, word))
        throw std::runtime_error("wrong post-clear sampler frame");
    for (auto& [address, value] : words) {
        ++value;
        if (matches()) throw std::runtime_error("changed post-clear sampler accepted");
        --value;
    }
    auto changed = surface;
    ++changed.parent_resume;
    if (clear_sampler(sp, bias, dcb, source, changed, word))
        throw std::runtime_error("wrong post-clear parent");
    changed = surface;
    changed.storage = UINT64_MAX - 0x6d8;
    if (clear_sampler(sp, bias, dcb, source, changed, word))
        throw std::runtime_error("wrapped post-clear owner");
}

inline void test_nested_sample_writer() {
    test_clear_sampler();
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, bias = 0x800000, dcb = 0x200000;
    constexpr uint64_t target = 0x300000, storage = 0x400000;
    constexpr NestedSurface surface{sp, bias + 0x261d85, bias + 0x262786, target, storage};
    std::map<uint64_t, uint64_t> words{
        {sp + 0xa0, dcb}, {sp + 0xa8, target}, {sp + 0xb8, target},
        {sp + 0xc8, sp + 0xf8}, {sp + 0xd0, bias + 0x1a371}, {sp + 0xe8, target},
        {sp + 0xf8, sp + 0x128}, {sp + 0x100, bias + 0x35ca}, {sp + 0x110, target},
        {sp + 0x118, storage}, {sp + 0x128, sp + 0x198}, {sp + 0x130, bias + 0x26279e}};
    auto word = [&](uint64_t a) {
        return words.contains(a) ? words.at(a) : uint64_t{};
    };
    auto owner = [&] { return nested_sample_owner(sp, bias, dcb, surface, word); };
    constexpr auto writer = sp - 32;
    auto valid = [&] { return nested_sample_writer(writer, bias, dcb, surface, word); };
    if (!owner() || valid()) throw std::runtime_error("nested sampler confused with writer");
    for (auto& [address, value] : words) {
        ++value;
        if (owner()) throw std::runtime_error("changed sampler owner");
        --value;
    }
    words[writer + 0x68] = writer + 0xa8;
    words[writer + 0x70] = bias + 0x256e3;
    words[writer + 0xa8] = writer + 0xe8;
    words[writer + 0xb0] = bias + 0x1a33c;
    words[writer + 0xb8] = target + 4;
    if (!valid()) throw std::runtime_error("nested sample writer rejected");
    for (auto& [address, value] : words) {
        value ^= 8;
        if (valid()) throw std::runtime_error("changed nested sample writer");
        value ^= 8;
    }
    if (nested_sample_writer(sp, bias, dcb, surface, word) ||
        nested_sample_writer(writer, bias, dcb + 8, surface, word) ||
        nested_sample_writer(UINT64_MAX - 16, bias, dcb, surface, word) ||
        nested_sample_writer(writer, UINT64_MAX - 8, dcb, surface, word))
        throw std::runtime_error("invalid nested writer extent");

    using namespace ps5;
    constexpr uint64_t base = 0x500000, src = base + 64, dst = base + 256;
    auto engine = cpu::unicorn();
    engine->map(base, 16384, 6);
    engine->protect_data(base, 16384, 6);
    SampleCopy copy{src, dst};
    std::array<uint8_t, 64> original{};
    for (size_t i = 0; i < original.size(); ++i) original[i] = uint8_t(i + 1);
    engine->write(src + 8, original);
    words[src] = words[dst] = (12ull << 32) | 0xc0107600;
    words[sp + 8] = dst;
    words[sp + 16] = dst + 8;
    cpu::Registers args{.rsp = sp, .rdi = dst + 8, .rsi = src + 8, .rdx = 64, .rbp = sp + 0x48};
    auto matches = [&] { return copy.matches(*engine, args, bias, dcb, surface, dst + 72, word); };
    if (matches() || copy.pin(*engine, base, src + 71) || !copy.pin(*engine, base, src + 72) ||
        !matches() || copy.matches(*engine, args, bias, dcb, surface, dst + 68, word))
        throw std::runtime_error("incorrect sampler clone extent");
    for (auto address : {src, dst, sp + 8, sp + 16, sp + 0x110}) {
        ++words[address];
        if (matches()) throw std::runtime_error("changed sample clone frame or header");
        --words[address];
    }
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rbp, &cpu::Registers::rsp}) {
        ++(args.*field);
        if (matches()) throw std::runtime_error("changed sampler copy argument");
        --(args.*field);
    }
    engine->write(src + 71, std::array<uint8_t, 1>{0});
    if (matches()) throw std::runtime_error("changed sampler copy source");
    engine->write(src + 8, original);
    if (!matches()) throw std::runtime_error("restored sampler clone rejected");

    // The next draw synchronizes the restored target and then another
    // sampler in its caller. The owner has a mode in the upper dword.
    words[sp + 0x118] = storage | (4ull << 32);
    words[sp + 0x178] = storage;
    words[sp + 0x130] = bias + 0x2627d6;
    auto restored = [&] { return nested_sample_owner(sp, bias, dcb, surface, word, true); };
    if (!restored() || owner()) throw std::runtime_error("wrong restored sample route");
    for (auto offset : {0x118, 0x178, 0x130, 0xa8, 0xb8}) {
        ++words[sp + offset];
        if (restored()) throw std::runtime_error("changed restored sample owner");
        --words[sp + offset];
    }
    words[sp + 0x118] = storage;
    if (restored()) throw std::runtime_error("missing restored sample mode");
    constexpr auto outer = sp + 0x30, resource = bias + 0x2d74c5c;
    words = {{outer + 0xa0, dcb}, {outer + 0xa8, resource}, {outer + 0xb8, resource},
             {outer + 0xc8, outer + 0xf8}, {outer + 0xd0, bias + 0x35fa},
             {outer + 0xe0, resource}, {outer + 0xe8, storage}, {outer + 0xf8, outer + 0x168},
             {outer + 0x100, bias + 0x2627f8}};
    auto acquired = [&] { return outer_sample_owner(outer, bias, dcb, surface, word); };
    if (!acquired() || restored() || owner())
        throw std::runtime_error("incorrect outer sample owner");
    for (auto& [address, value] : words) {
        ++value;
        if (acquired()) throw std::runtime_error("changed outer sample frame");
        --value;
    }
    const auto prior = words;
    NestedSurface inputs{sp, bias + 0x261d85, bias + 0x262c3a, bias + 0x2d7635c, storage};
    auto input_owner = [&] { return input_sample_owner(outer, bias, dcb, inputs, word); };
    words[storage + 0x6f0] = inputs.target;
    words[outer + 0x148] = words[outer + 0x150] = storage;
    words[outer + 0x168] = outer + 0x1e8;
    words[outer + 0x170] = bias + 0x263b32;
    if (input_owner()) throw std::runtime_error("input sampler reused earlier return");
    words[outer + 0x100] = bias + 0x262c52;
    if (!input_owner() || acquired()) throw std::runtime_error("wrong input sampler route");
    for (auto& [address, value] : words) {
        ++value;
        if (input_owner()) throw std::runtime_error("changed input sampler frame accepted");
        --value;
    }
    for (auto field : {&NestedSurface::sp, &NestedSurface::storage, &NestedSurface::resume,
                       &NestedSurface::parent_resume}) {
        ++(inputs.*field);
        if (input_owner()) throw std::runtime_error("changed input sampler profile accepted");
        --(inputs.*field);
    }
    constexpr auto frame = outer - 32;
    auto install_writer = [&] {
        words[frame + 0x68] = frame + 0xa8;
        words[frame + 0x70] = bias + 0x256e3;
        words[frame + 0xa8] = frame + 0xe8;
        words[frame + 0xb0] = bias + 0x1a33c;
        words[frame + 0xb8] = resource + 4;
    };
    auto input_writer = [&] { return nested_sample_writer(frame, bias, dcb, inputs, word, true, true); };
    if (input_writer()) throw std::runtime_error("input acquire accepted without writer");
    install_writer();
    if (!input_writer() || nested_sample_writer(frame, bias, dcb, inputs, word, true))
        throw std::runtime_error("wrong input sample writer route");
    for (auto& [address, value] : words) {
        value ^= 8;
        if (input_writer()) throw std::runtime_error("changed input writer frame accepted");
        value ^= 8;
    }
    constexpr auto input_src = base + 512, input_dst = base + 640;
    SamplerPayload<30> payload{input_src, input_dst};
    std::array<uint8_t, 120> bytes{};
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = uint8_t(i + 1);
    engine->write(input_src + 8, bytes);
    words[input_src] = words[input_dst] = (12ull << 32) | 0xc01e7600;
    words[outer + 8] = input_dst;
    words[outer + 16] = input_dst + 8;
    cpu::Registers input_args{.rsp = outer, .rdi = input_dst + 8, .rsi = input_src + 8,
                              .rdx = 120, .rbp = outer + 0x48};
    auto input_copy = [&] {
        return payload.matches(*engine, input_args, bias, dcb, inputs, input_dst + 128, word, true);
    };
    if (input_copy() || payload.pin(*engine, base, input_src + 127) ||
        !payload.pin(*engine, base, input_src + 128) || payload.data != bytes || !input_copy())
        throw std::runtime_error("wrong input sampler payload extent");
    for (auto address : {input_src, input_dst}) {
        words[address] = (12ull << 32) | 0xc0107600;
        if (input_copy()) throw std::runtime_error("short sampler header accepted for inputs");
        words[address] = (12ull << 32) | 0xc01e7600;
    }
    input_args.rdx = 119;
    if (input_copy()) throw std::runtime_error("short input sampler copy accepted");
    input_args.rdx = 120;
    engine->write(input_src + 127, std::array<uint8_t, 1>{0});
    if (input_copy()) throw std::runtime_error("changed final input sampler byte accepted");
    engine->write(input_src + 8, bytes);
    if (!input_copy()) throw std::runtime_error("restored input sampler payload rejected");
    words[outer + 0x100] = bias + 0x2627f8;
    if (input_writer() || input_copy()) throw std::runtime_error("earlier outer writer accepted for inputs");
    words[outer + 0x100] = bias + 0x262c52;
    words[storage + 0x6f0] = inputs.target = bias + 0x2d76134;
    if (input_owner() || input_writer()) throw std::runtime_error("static target reused for input sampler");
    words = prior;
    install_writer();
    auto outer_writer = [&] { return nested_sample_writer(frame, bias, dcb, surface, word, true); };
    if (!outer_writer() || nested_sample_writer(frame, bias, dcb, surface, word))
        throw std::runtime_error("outer sample writer rejected");
    for (auto& [address, value] : words) {
        value ^= 8;
        if (outer_writer()) throw std::runtime_error("changed outer writer frame");
        value ^= 8;
    }
    if (outer_sample_owner(outer + 8, bias, dcb, surface, word) ||
        outer_sample_owner(outer, bias, dcb + 8, surface, word) ||
        outer_sample_owner(outer, UINT64_MAX - 16, dcb, surface, word))
        throw std::runtime_error("unbounded outer sample owner");
    words[src] = words[dst] = (12ull << 32) | 0xc0107600;
    words[outer + 8] = dst;
    words[outer + 16] = dst + 8;
    args.rsp = outer;
    args.rbp = outer + 0x48;
    auto outer_copy = [&] {
        return copy.matches(*engine, args, bias, dcb, surface, dst + 72, word, true);
    };
    if (!outer_copy() || matches()) throw std::runtime_error("wrong sampler copy caller");
    words[outer + 0xe0] = target;
    if (outer_copy()) throw std::runtime_error("changed sampler copy target");
}

inline void test_sixteen_word_pixel() {
    test_nested_sample_writer();
    using namespace ps5;
    constexpr uint64_t base = 0x180000, dcb = 0x160000, page = 16384;
    constexpr uint64_t end = base + page, packet = end - 72;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    put(dcb, std::array<uint64_t, 7>{base, end, packet, end, 0, 0, 0});
    std::array<uint32_t, 18> words{};
    words.fill(0xabcdef00);
    put(packet, words);
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 16};
    auto reject = [&](const cpu::Registers& input, std::string_view reason) {
        try {
            runtime::agc_pixel_reserve<16>(*engine, input);
            throw std::runtime_error("accepted invalid sixteen-word reservation");
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
        }
        std::array<uint8_t, sizeof(words)> data{};
        std::array<uint8_t, 8> cursor{};
        engine->read(packet, data);
        engine->read(dcb + 16, cursor);
        if (data != std::bit_cast<decltype(data)>(words) || std::bit_cast<uint64_t>(cursor) != packet)
            throw std::runtime_error("failed pixel reservation modified DCB");
    };
    for (auto field : {&cpu::Registers::rdx, &cpu::Registers::rcx, &cpu::Registers::rsi}) {
        auto bad = args;
        ++(bad.*field);
        reject(bad, "unsupported_agc_sh_direct");
    }
    put(dcb + 24, end - 4);
    reject(args, "unsupported_agc_command_capacity");
    put(dcb + 24, end);
    engine->protect_data(dcb, page, 4);
    reject(args, "agc_cursor_unwritable");
    engine->protect_data(dcb, page, 6);
    if (runtime::agc_pixel_reserve<16>(*engine, args) != packet)
        throw std::runtime_error("wrong sixteen-word packet address");
    words[0] = 0xc0107600;
    words[1] = 12;
    std::array<uint8_t, sizeof(words)> bytes{};
    engine->read(packet, bytes);
    if (bytes != std::bit_cast<decltype(bytes)>(words)) throw std::runtime_error("pixel payload overwritten");
    std::array<uint8_t, 8> ptr{};
    engine->read(dcb + 16, ptr);
    if (std::bit_cast<uint64_t>(ptr) != end) throw std::runtime_error("wrong sixteen-word extent");

    constexpr uint64_t out = dcb + 64;
    const cpu::Registers lookup{.rdi = out, .rsi = packet, .rdx = 1};
    put(out, UINT64_MAX);
    put(packet, 0xc00c7600u);
    try {
        runtime::agc_payload<16>(*engine, lookup, 12);
        throw std::runtime_error("accepted shorter pixel packet");
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "unsupported_agc_payload_packet") throw;
    }
    engine->read(out, ptr);
    if (std::bit_cast<uint64_t>(ptr) != UINT64_MAX) throw std::runtime_error("published stale payload");
    put(packet, words[0]);
    if (runtime::agc_payload<16>(*engine, lookup, 12)) throw std::runtime_error("pixel lookup failed");
    engine->read(out, ptr);
    if (std::bit_cast<uint64_t>(ptr) != packet + 8) throw std::runtime_error("wrong pixel address");
}

inline void test_pixel_cursor() {
    using namespace ps5;
    constexpr uint64_t base = 0x200000, dcb = 0x160000, size = 4 * 1024 * 1024;
    constexpr uint64_t start = base + 128, table = base + size - 4 * 4096 - 3 * 512;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, size, 6);
    engine->protect_data(base, size, 6);
    auto put = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    put(dcb, std::array<uint64_t, 7>{base, base + size, start, table, 0, 0, 0});
    runtime::PixelCursor cursor{start, table};
    cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 12};
    for (auto offset : {0, 56}) {
        if (cursor.reserve(*engine, args, base, 12) != start + offset)
            throw std::runtime_error("wrong post-compute pixel address");
    }
    put(dcb + 24, table + 4096);
    if (cursor.owns_payload(*engine, dcb, base, start + 56, 12))
        throw std::runtime_error("released page accepted at tracked 12-word lookup");
    put(dcb + 24, table);
    if (!cursor.owns_payload(*engine, dcb, base, start + 56, 12))
        throw std::runtime_error("lost tracked 12-word pixel reservation");
    constexpr auto next = start + 112;
    args.rcx = 16;
    std::array<uint8_t, 184> before{}, after{};
    engine->read(start, before);
    for (auto up : {start, start + 56, next + 4}) {
        put(dcb + 16, up);
        try {
            cursor.reserve(*engine, args, base, 16);
            throw std::runtime_error("accepted changed post-compute cursor");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "changed_pixel_cursor") throw;
        }
        engine->read(start, after);
        std::array<uint8_t, 8> live{};
        engine->read(dcb + 16, live);
        if (before != after || std::bit_cast<uint64_t>(live) != up || cursor.end != next)
            throw std::runtime_error("rewind changed packet or cursor");
    }
    put(dcb + 16, next);
    if (cursor.reserve(*engine, args, base, 16) != next || cursor.end != next + 72 ||
        !runtime::valid_command_buffer(*engine, dcb, base, next + 72, false, table))
        throw std::runtime_error("wrong end of post-compute pixel packet");
    constexpr uint64_t views = 0x100008;
    if (runtime::direct_config_ready(views - 16, views, 0, 0) ||
        runtime::direct_config_ready(views - 16, views, 1, 0) ||
        runtime::direct_config_ready(views - 16, views, 0, 1) ||
        !runtime::direct_config_ready(views - 16, views, 1, 1) ||
        !runtime::direct_config_ready(views - 64, views, 0, 0))
        throw std::runtime_error("direct configuration escaped its upload phase");
    runtime::PixelPublication publication;
    if (publication.can_sample() || !publication.can_reserve())
        throw std::runtime_error("cursor enabled sampler before payload");
    publication.ready = true;
    if (!publication.can_sample() || publication.can_reserve())
        throw std::runtime_error("replacement writer accepted after publication");
    constexpr auto out = dcb + 64;
    put(out, UINT64_MAX);
    put(dcb + 24, table + 4096);
    if (cursor.owns_payload(*engine, dcb, base, next, 16))
        throw std::runtime_error("released CX page accepted at pixel lookup");
    std::array<uint8_t, 8> unchanged{};
    engine->read(out, unchanged);
    if (std::bit_cast<uint64_t>(unchanged) != UINT64_MAX)
        throw std::runtime_error("published rejected pixel payload");
    put(dcb + 24, table);
    if (!cursor.owns_payload(*engine, dcb, base, next, 16))
        throw std::runtime_error("lost tracked pixel payload");
}

template<uint32_t Count>
inline void test_pixel_follow_reservation() {
    using namespace ps5;
    constexpr uint64_t base = 0x200000, dcb = 0x100000, size = 4 * 1024 * 1024;
    constexpr uint64_t table = base + size - 4 * 4096 - 3 * 512;
    constexpr uint32_t other = Count == 28 ? 30 : 28;
    constexpr uint64_t packet = table - (Count + 2) * 4, out = dcb + 64;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, size, 6);
    engine->protect_data(base, size, 6);
    auto put = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    auto verify = [&](uint64_t address, const auto& expected) {
        std::array<uint8_t, sizeof(expected)> data{};
        engine->read(address, data);
        if (data != std::bit_cast<decltype(data)>(expected))
            throw std::runtime_error("unexpected pixel packet mutation");
    };
    std::array<uint32_t, Count + 4> words{};
    words.fill(0xfedcba98);
    put(packet - 4, words);
    put(out, UINT64_MAX);
    std::array<uint64_t, 7> buffer{base, base + size, packet, table, 0, 0, 0};
    runtime::PixelCursor cursor{packet, table};
    cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = Count};
    auto reject = [&](std::string_view expected) {
        put(dcb, buffer);
        try {
            cursor.reserve(*engine, args, base, Count);
            throw std::runtime_error("invalid pixel reservation accepted");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != expected) throw;
        }
        verify(dcb, buffer);
        verify(packet - 4, words);
        if (cursor.end != packet) throw std::runtime_error("failed reservation advanced expected cursor");
    };
    buffer[2] -= 4;
    reject("changed_pixel_cursor");
    buffer[2] = packet;
    buffer[6] = 1;
    reject("unsupported_agc_command_capacity");
    buffer[6] = 0;
    args.rdx = out;
    reject("unsupported_agc_sh_direct");
    args.rdx = 0;
    args.rcx = Count - 1;
    reject("unsupported_agc_sh_direct");
    args.rcx = Count + 1;
    reject("unsupported_agc_sh_direct");
    args.rcx = 16;
    reject("unsupported_agc_sh_direct");
    args.rcx = Count;
    if (cursor.reserve(*engine, args, base, Count) != packet || cursor.end != table)
        throw std::runtime_error("wrong pixel extent");
    words[1] = Count == 24 ? 0xc0187600u : Count == 30 ? 0xc01e7600u : 0xc01c7600u;
    words[2] = 12;
    buffer[2] = table;
    verify(dcb, buffer);
    verify(packet - 4, words);
    const cpu::Registers lookup{.rdi = out, .rsi = packet, .rdx = 1};
    put(dcb + 24, table + 4096);
    if (cursor.owns_payload(*engine, dcb, base, packet, Count))
        throw std::runtime_error("released page accepted at payload lookup");
    verify(out, UINT64_MAX);
    put(dcb + 24, table);
    if (!cursor.owns_payload(*engine, dcb, base, packet, Count))
        throw std::runtime_error("valid packet extent rejected");
    if (cursor.owns_payload(*engine, dcb, base, packet, other))
        throw std::runtime_error("mismatched pixel width accepted");
    auto reject_lookup = [&](uint32_t offset) {
        put(packet - 4, words);
        try {
            runtime::agc_payload<Count>(*engine, lookup, offset);
            throw std::runtime_error("substituted pixel packet accepted");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "unsupported_agc_payload_packet") throw;
        }
        verify(out, UINT64_MAX);
        verify(dcb, buffer);
        verify(packet - 4, words);
    };
    const auto header = words[1];
    words[1] = 0xc0107600u;
    reject_lookup(12);
    words[1] = 0xc0007600u | (other << 16);
    reject_lookup(12);
    words[1] = header;
    words[2] = 0x8c;
    reject_lookup(0x8c);
    words[2] = 12;
    put(packet - 4, words);
    if (runtime::agc_payload<Count>(*engine, lookup, 12)) throw std::runtime_error("pixel lookup failed");
    verify(out, packet + 8);
    verify(packet - 4, words);
}

inline void test_static_sample_copy() {
    using namespace ps5;
    constexpr uint64_t base = 0x100040000, src = base + 0x100, draw = src + 88 + 20 + 56;
    constexpr uint64_t dst = base + 0x500, sp = 0x800008, end = dst + 88;
    auto engine = cpu::unicorn();
    engine->map(base, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint8_t, 80> data{};
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i + 1);
    for (auto address : {src, dst, base})
        put(address, std::array<uint32_t, 2>{0xc0147600, 12});
    put(src + 8, data);
    put(base + 8, data);
    runtime::StaticSampleCopy copy;
    if (copy.pin(*engine, base, src, draw)) throw std::runtime_error("CPU-only sampler accepted");
    engine->protect_data(base, 16384, 6);
    if (copy.pin(*engine, base, base, draw) || copy.pin(*engine, base, src, draw - 4) ||
        copy.pin(*engine, src + 4, src, draw) || !copy.pin(*engine, base, src, draw))
        throw std::runtime_error("wrong static pixel source extent");
    std::map<uint64_t, uint64_t> stack{{sp + 8, dst}, {sp + 16, dst + 8}};
    cpu::Registers args{.rsp = sp, .rdi = dst + 8, .rsi = src + 8, .rdx = 80, .rbp = sp + 0x48};
    auto matches = [&](uint64_t cursor = end) {
        return copy.matches(*engine, args, cursor, [&](uint64_t a) { return stack.at(a); });
    };
    if (matches()) throw std::runtime_error("unreserved static sampler");
    copy.destination = dst;
    if (!matches() || matches(end - 4) || matches(end + 4) || copy.copied(*engine))
        throw std::runtime_error("wrong static sampler publication");
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rbp, &cpu::Registers::rsp}) {
        ++(args.*field);
        if (matches()) throw std::runtime_error("changed static copy argument");
        --(args.*field);
    }
    for (auto& [address, value] : stack) {
        value += 8;
        if (matches()) throw std::runtime_error("wrong static copy pointer");
        value -= 8;
    }
    copy.source = base;
    args.rsi = base + 8;
    if (matches()) throw std::runtime_error("substituted static source");
    copy.source = src;
    args.rsi = src + 8;
    put(dst + 8, data);
    if (!copy.copied(*engine)) throw std::runtime_error("complete static payload rejected");
    for (auto at : {src, src + 4, src + 8, src + 72, src + 87, dst, dst + 4, dst + 8, dst + 87}) {
        std::array<uint8_t, 1> old{};
        engine->read(at, old);
        put(at, uint8_t(old[0] ^ 1));
        if (copy.copied(*engine) || (at < dst + 8 && matches()))
            throw std::runtime_error("mutated static sampler");
        put(at, old);
    }
    for (auto bad : {src, dst + 2, UINT64_MAX - 3}) {
        copy.destination = bad;
        stack[sp + 8] = bad;
        stack[sp + 16] = args.rdi = bad + 8;
        if (matches(bad + 88) || copy.copied(*engine))
            throw std::runtime_error("invalid static destination extent");
    }
    stack[sp + 8] = copy.destination = dst;
    stack[sp + 16] = args.rdi = dst + 8;
    put(dst + 88, uint8_t{1});
    if (!matches() || !copy.copied(*engine)) throw std::runtime_error("read past static sampler");
    put(src, 0xc0107600u);
    if (copy.pin(*engine, base, src, draw)) throw std::runtime_error("accepted sixteen-word sampler");
    put(src, 0xc0147600u);
    copy.destination = dst;
    if (matches() || copy.copied(*engine)) throw std::runtime_error("reused stale static sampler");
}

inline void test_pixel_reservation() {
    test_static_sample_copy();
    test_pixel_follow_reservation<24>();
    test_pixel_follow_reservation<28>();
    test_pixel_follow_reservation<30>();
    test_pixel_cursor();
    test_sixteen_word_pixel();
    using namespace ps5;
    constexpr uint64_t dcb = 0x20000, out = dcb + 64, base = 0x100020000ull;
    constexpr uint64_t page = 16384, packet = base + page - 88;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto verify = [&](uint64_t address, const auto& value) {
        std::array<uint8_t, sizeof(value)> bytes{};
        engine->read(address, bytes);
        if (bytes != std::bit_cast<decltype(bytes)>(value))
            throw std::runtime_error("pixel reservation changed unexpected bytes");
    };
    std::array<uint64_t, 7> state{base, base + page, packet, 0, 0, 0, 0};
    std::array<uint32_t, 23> words{};
    for (unsigned i = 0; i < words.size(); ++i) words[i] = 0x89000000 + i;
    constexpr uint64_t sentinel = 0xfeedbabedeadcafe;
    put(out, sentinel);
    put(packet - 4, words);
    put(dcb, state);
    auto reject = [&](auto action, std::string_view reason) {
        try {
            action();
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            verify(packet - 4, words);
            verify(dcb, state);
            verify(out, sentinel);
            return;
        }
        throw std::runtime_error("accepted invalid pixel reservation");
    };
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 20};
    auto reserve = [&](auto input) { return runtime::agc_pixel_reserve(*engine, input); };
    reject([&] { runtime::agc_sh_direct(*engine, args); }, "unsupported_agc_sh_direct");
    for (auto field : {&cpu::Registers::rdx, &cpu::Registers::rcx, &cpu::Registers::rsi}) {
        auto wrong = args;
        ++(wrong.*field);
        reject([&] { reserve(wrong); }, "unsupported_agc_sh_direct");
    }
    auto swapped = args;
    swapped.rsi = 0x8c;
    reject([&] { reserve(swapped); }, "unsupported_agc_sh_direct");
    state[6] = 1;
    put(dcb, state);
    reject([&] { reserve(args); }, "unsupported_agc_command_capacity");
    state[6] = 0;
    put(dcb, state);
    engine->protect_data(dcb, page, 4);
    reject([&] { reserve(args); }, "agc_cursor_unwritable");
    engine->protect_data(dcb, page, 6);
    constexpr uint64_t sp = 0x800008, selector = sp + 0x40;
    constexpr runtime::NestedSurface surface{selector - 16, 0x400010, 0x400020, 0x500000, 0x600000};
    constexpr runtime::NestedContext context{selector, 0x400030, 0x700000};
    std::map<uint64_t, uint64_t> saved{
        {surface.storage + 0xdf0, context.state}, {selector + 0xb8, selector + 0xe8},
        {selector + 0x90, dcb}, {selector + 0xa0, context.state}, {selector + 0xd4, 0x25},
        {selector + 0xd8, surface.storage}, {selector + 0xe8, selector + 0x118},
        {selector + 0xf0, context.resume}, {selector + 0x100, surface.target},
        {selector + 0x108, surface.storage}, {selector + 0x118, selector + 0x188},
        {selector + 0x120, surface.parent_resume}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    if (!context.matches(selector, surface, dcb, word)) throw std::runtime_error("pixel owner fixture");
    if (reserve(args) != packet) throw std::runtime_error("pixel reservation address");
    words[1] = 0xc0147600;
    words[2] = 12;
    state[2] += 88;
    verify(packet - 4, words);
    verify(dcb, state);
    const cpu::Registers lookup{.rdi = out, .rsi = packet, .rdx = 1};
    reject([&] { runtime::agc_payload(*engine, lookup, 12); }, "unsupported_agc_payload_packet");
    auto query = [&](auto input) { return runtime::agc_payload<20>(*engine, input, 12); };
    auto wrong = lookup;
    wrong.rdi = packet + 80;
    reject([&] { query(wrong); }, "invalid_agc_payload_output");
    wrong = lookup;
    wrong.rsi += 4;
    reject([&] { query(wrong); }, "invalid_agc_payload_packet");
    words[1] = 0xc00c7600;
    put(packet - 4, words);
    reject([&] { query(lookup); }, "unsupported_agc_payload_packet");
    words[1] = 0xc0147600;
    put(packet - 4, words);
    auto publish = [&] {
        return runtime::nested_pixel_payload(*engine, lookup, 12, sp, context, surface, dcb, word);
    };
    for (auto address : {sp + 0x140, sp + 0x158}) {
        ++saved[address];
        reject(publish, "invalid_pixel_owner");
        --saved[address];
    }
    if (publish()) throw std::runtime_error("pixel payload query");
    verify(out, packet + 8);
    verify(packet - 4, words);
    verify(dcb, state);
}
