#pragma once
#include "runtime/agc_vertex_copy.hpp"

inline void test_stream_views() {
    using namespace ps5;
    constexpr uint64_t sp = 0x100108, dcb = 0x101000, owner = 0x102000, bias = 0x800000;
    constexpr uint64_t base = 0x100000000, dst = base + 0x3fcc00, stream = base + 0x400000;
    constexpr uint64_t capacity = 300 * 8192, mapping = 38 * 65536;
    auto engine = cpu::unicorn();
    engine->map(sp - 0x108, 16384, 6);
    engine->map(base, 0x400000 + mapping, 6);
    engine->protect_data(base, 0x400000 + mapping, 6);
    auto put = [&](uint64_t address, uint64_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    put(dcb, base);
    put(dcb + 8, stream);
    put(dcb + 16, base + 128);
    put(dcb + 24, dst);
    cpu::Registers r{};
    r.rsp = sp;
    r.rbp = sp + 0x28;
    r.rdi = dst;
    r.rsi = dcb - 68;
    r.rdx = 32;
    put(sp + 0x28, sp + 0x68);
    put(sp + 0x30, bias + 0x1a242);
    put(sp + 0x40, dcb);
    put(sp + 0x48, dcb);
    put(sp + 0x68, sp + 0x98);
    put(sp + 0x70, bias + 0x261d56);
    put(sp + 0x98, sp + 0x108);
    put(sp + 0xa0, bias + 0x26236f);
    put(sp + 0xe8, owner);
    put(sp + 0xf0, owner);
    put(sp + 0x108, sp + 0x188);
    put(sp + 0x110, bias + 0x263b32);
    put(owner, stream);
    runtime::VertexDescriptors original{};
    original.fill(0x38);
    engine->write(dst, original);
    for (uint64_t offset : {0, 16}) {
        put(r.rsi + offset, (32ull << 48) | (stream + offset));
        put(r.rsi + offset + 8, (0x1234ull << 32) | (capacity / 32));
    }
    runtime::PlatformCall site{runtime::Service::copy, 1, bias + 0x24f1f, sp, dst, r.rsi, 32, stream};
    runtime::PlatformCall upload{runtime::Service::copy, 1, bias + 0x167f, 0, stream, 0, mapping, owner};
    auto valid = [&] { return runtime::valid_stream_views(*engine, r, site, upload, dcb, base,
                                                        base + 128, bias, owner, original); };
    if (!valid()) throw std::runtime_error("streamed vertex views rejected");
    for (auto address : {sp + 0x28, sp + 0x30, sp + 0x40, sp + 0x48, sp + 0x68, sp + 0x70,
                         sp + 0x98, sp + 0xa0, sp + 0xe8, sp + 0xf0, sp + 0x108, sp + 0x110,
                         dcb + 16, dcb + 24, owner, dst, dst + 31, r.rsi, r.rsi + 6, r.rsi + 8,
                         r.rsi + 16, r.rsi + 22, r.rsi + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (valid()) throw std::runtime_error("mutated stream view accepted");
        engine->write(address, before);
    }
    put(r.rsi + 8, mapping / 32);
    if (valid()) throw std::runtime_error("stream mapping padding included");

    put(r.rsi + 8, capacity / 32);
    runtime::VertexDescriptors installed{};
    engine->read(r.rsi, installed);
    engine->write(dst, installed);
    constexpr uint64_t anchor = sp - 64, id = owner + 8, entry = base + 0x3fd068;
    put(anchor + 0x68, anchor + 0xa8);
    put(anchor + 0x70, bias + 0x1a25b);
    put(anchor + 0x80, 0);
    put(id, 0x18a);
    put(anchor + 0x50, 0x18a);
    auto config = [&](bool copied) {
        return runtime::valid_stream_config(*engine, anchor, id, entry, copied, site, dcb, base,
                                             base + 128, bias, owner, installed);
    };
    if (!config(false) || config(true)) throw std::runtime_error("stream configuration rejected");
    put(entry, 0x18a);
    if (!config(true)) throw std::runtime_error("copied stream configuration rejected");
    for (auto address : {anchor + 0x68, anchor + 0x70, anchor + 0x88, anchor + 0xa8,
                         anchor + 0xb0, anchor + 0xd8, anchor + 0xe0, anchor + 0x128,
                         anchor + 0x130, anchor + 0x148, anchor + 0x150, anchor + 0x50,
                         entry, dst, dst + 31, id, r.rsi, r.rsi + 31, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (config(true)) throw std::runtime_error("changed stream configuration accepted");
        engine->write(address, before);
    }

    for (auto bad : {base + 0x3fcff8, base + 0x3fe000, entry + 4}) {
        if (runtime::valid_stream_config(*engine, anchor, id, bad, false, site, dcb, base,
                                         base + 128, bias, owner, installed))
            throw std::runtime_error("wrong stream configuration table accepted");
    }
    // Equality between the two live descriptor copies does not prove
    // that either still contains the views accepted at upload time.
    auto changed = installed;
    changed.back() ^= 1;
    engine->write(r.rsi, changed);
    engine->write(dst, changed);
    if (config(true)) throw std::runtime_error("replaced descriptor pair accepted");
    engine->write(r.rsi, installed);
    engine->write(dst, installed);
    auto drawing = [&] {
        return runtime::valid_stream_config(*engine, anchor, id, entry, true, site, dcb, base,
                                            base + 128, bias, owner, installed, true);
    };
    if (drawing()) throw std::runtime_error("copy frame accepted for draw");
    put(anchor + 0x70, bias + 0x1a27a);
    put(anchor + 0x50, 0);
    put(anchor + 0xc8, (2ull << 32) | 24);
    if (!drawing() || config(true)) throw std::runtime_error("streamed draw frame rejected");
    for (auto address : {anchor + 0x70, anchor + 0x88, anchor + 0xb0, anchor + 0xc8, anchor + 0xe0,
                         anchor + 0x128, entry, id, dst, r.rsi, dcb + 16}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (drawing()) throw std::runtime_error("changed streamed draw accepted");
        engine->write(address, before);
    }
    put(anchor + 0x70, bias + 0x1a25b);
    put(entry, 0);
    put(id, 0);
    put(anchor + 0x50, 0);
    if (config(true)) throw std::runtime_error("empty stream configuration accepted");

    // A later primitive update installs the same stream in the next
    // block. The first copy site and its saved frame must not match.
    auto next = site;
    next.output -= 512;
    r.rdi = next.output;
    engine->write(r.rdi, installed);
    put(dcb + 24, r.rdi);
    put(sp + 0x30, bias + 0x1a242);
    put(sp + 0x40, bias + 0x1c839);
    put(sp + 0xa0, bias + 0x2623d6);
    auto following = [&] {
        return runtime::valid_stream_views(*engine, r, next, upload, dcb, base,
                                           base + 128, bias, owner, installed, true);
    };
    if (!following() || valid()) throw std::runtime_error("following stream view rejected");
    for (auto address : {sp + 0x40, sp + 0x48, sp + 0xa0, r.rdi, r.rdi + 31, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (following()) throw std::runtime_error("changed following view accepted");
        engine->write(address, before);
    }
    auto restored_site = next;
    constexpr auto input_tail = base + 0x3f7780;
    restored_site.output = input_tail - 512;
    r.rdi = restored_site.output;
    engine->write(r.rdi, installed);
    put(dcb + 24, r.rdi);
    auto restored = [&] {
        return runtime::valid_stream_views(*engine, r, restored_site, upload, dcb, base,
                                           base + 128, bias, owner, installed, true, nullptr, input_tail);
    };
    if (restored()) throw std::runtime_error("stale restored view caller accepted");
    put(sp + 0xa0, bias + 0x262c72);
    if (!restored() || following()) throw std::runtime_error("restored stream view rejected");
    for (auto address : {sp + 0xa0, r.rdi, r.rdi + 31, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (restored()) throw std::runtime_error("changed restored view accepted");
        engine->write(address, before);
    }
    r.rdi = next.output;
    put(dcb + 24, r.rdi);
    put(sp + 0xa0, bias + 0x26236f);
    if (following()) throw std::runtime_error("first caller reused for following view");

    put(anchor + 0xe0, bias + 0x2623d6);
    put(anchor + 0x70, bias + 0x1a25b);
    put(anchor + 0x80, 24ull << 32);
    put(anchor + 0x98, 24);
    put(anchor + 0xc8, (4ull << 32) | 12);
    put(id, 0x18a);
    constexpr auto pair = (24ull << 32) | 0x18a;
    put(anchor + 0x50, pair);
    auto check_next = [&](bool copied, bool draw) {
        return runtime::valid_stream_config(*engine, anchor, id, entry, copied, next, dcb, base,
                                            base + 128, bias, owner, installed, draw, true);
    };
    if (!check_next(false, false) || check_next(true, false))
        throw std::runtime_error("nonzero stream base rejected");
    put(entry, pair);
    if (!check_next(true, false)) throw std::runtime_error("stream base publication rejected");
    put(anchor + 0x70, bias + 0x1a27a);
    put(anchor + 0x50, 0);
    if (!check_next(true, true)) throw std::runtime_error("stream base draw rejected");
    for (auto address : {anchor + 0x98, anchor + 0xc8, anchor + 0xe0, entry + 4, next.output}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (check_next(true, true)) throw std::runtime_error("changed stream range accepted");
        engine->write(address, before);
    }

    put(dcb + 24, restored_site.output);
    put(anchor + 0xe0, bias + 0x262c72);
    put(anchor + 0x70, bias + 0x1a25b);
    put(anchor + 0x80, 36ull << 32);
    put(anchor + 0x98, 36);
    put(anchor + 0xc8, (7ull << 32) | 948);
    put(id, 0x24a);
    constexpr auto restored_pair = (36ull << 32) | 0x24a;
    put(anchor + 0x50, restored_pair);
    auto restored_config = [&](bool copied, bool drawing) {
        return runtime::valid_stream_config(*engine, anchor, id, entry, copied, restored_site, dcb,
            base, base + 128, bias, owner, installed, drawing, true, input_tail);
    };
    if (!restored_config(false, false) || restored_config(true, false))
        throw std::runtime_error("wrong restored stream publication");
    put(entry, restored_pair);
    if (!restored_config(true, false)) throw std::runtime_error("missing restored stream pair");
    put(anchor + 0x70, bias + 0x1a27a);
    if (!restored_config(true, true)) throw std::runtime_error("wrong restored stream draw");
    for (auto at : {anchor + 0x98, anchor + 0xc8, anchor + 0xe0, entry + 4, restored_site.output, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(at, before);
        engine->write(at, std::array{uint8_t(before[0] ^ 1)});
        if (restored_config(true, true)) throw std::runtime_error("changed restored stream draw accepted");
        engine->write(at, before);
    }
    put(id, 0x18a);

    // The outer writer replaces a cloned static descriptor with the
    // same stream views, but has no intervening target wrapper.
    runtime::DirectTail outer{sp - 0x70};
    outer.outer = true;
    auto outer_site = site;
    outer_site.output = r.rdi = base + 0x3fa200;
    put(dcb + 24, r.rdi);
    engine->write(r.rdi, original);
    put(sp + 0x30, bias + 0x1a242);
    put(sp + 0x48, dcb);
    auto outer_views = [&] {
        return runtime::valid_stream_views(*engine, r, outer_site, upload, dcb, base,
                                           base + 128, bias, owner, original, true, &outer);
    };
    if (outer_views()) throw std::runtime_error("nested frame accepted by outer view");
    put(sp + 0x68, sp + 0xd8);
    put(sp + 0x70, bias + 0x262935);
    put(sp + 0xb8, owner);
    put(sp + 0xc0, owner);
    put(sp + 0xd8, sp + 0x158);
    put(sp + 0xe0, bias + 0x263b32);
    if (!outer_views() || valid() || following()) throw std::runtime_error("outer view profile");
    for (auto address : {sp + 0x68, sp + 0x70, sp + 0xb8, sp + 0xc0, sp + 0xd8,
                         sp + 0xe0, dcb + 24, r.rsi, r.rsi + 16, r.rdi + 31}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (outer_views()) throw std::runtime_error("changed outer stream views accepted");
        engine->write(address, before);
    }
    outer.writer += 8;
    if (outer_views()) throw std::runtime_error("unrelated writer installed outer views");

    outer.writer -= 8;
    engine->write(outer_site.output, installed);
    put(anchor + 0x70, bias + 0x1a25b);
    put(anchor + 0x80, 0x450ull << 32);
    put(anchor + 0x98, 0x3f80000000000450ull);
    put(anchor + 0xd8, 0x450);
    put(anchor + 0xd0, 144ull << 32);
    put(id, 0x24a);
    constexpr auto outer_pair = (0x450ull << 32) | 0x24a;
    put(anchor + 0x50, outer_pair);
    auto selected = [&](bool copied) {
        return runtime::valid_outer_config(*engine, anchor, id, entry, copied, outer_site, dcb, base,
                                           base + 128, bias, owner, installed, outer);
    };
    if (!selected(false) || selected(true)) throw std::runtime_error("outer base copy order");
    put(entry, outer_pair);
    if (!selected(true)) throw std::runtime_error("outer base register rejected");
    for (auto address : {anchor + 0x50, anchor + 0x54, anchor + 0x68, anchor + 0x70,
                         anchor + 0x80, anchor + 0x84, anchor + 0x88, anchor + 0x98,
                         anchor + 0xa8, anchor + 0xb0, anchor + 0xd8, anchor + 0xf8,
                         anchor + 0x100, anchor + 0x118, anchor + 0x120, outer_site.output,
                         outer_site.output + 31, outer_site.source, id, entry, entry + 4,
                         dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (selected(true)) throw std::runtime_error("changed outer config accepted");
        engine->write(address, before);
    }
    for (auto bad : {base + 0x3fcff8, entry + 4, base + 0x3fe000})
        if (runtime::valid_outer_config(*engine, anchor, id, bad, false, outer_site, dcb, base,
                                        base + 128, bias, owner, installed, outer))
            throw std::runtime_error("outer base outside UC page");
    outer.outer = false;
    if (selected(true)) throw std::runtime_error("wrong config owner");
    outer.outer = true;
    outer_site.rsp += 8;
    if (selected(true)) throw std::runtime_error("moved outer config frame");
    outer_site.rsp -= 8;
    outer_site.source += 8;
    if (selected(true)) throw std::runtime_error("shifted outer descriptor source");
    outer_site.source -= 8;
    put(anchor + 0x80, 24ull << 32);
    put(anchor + 0x98, 24);
    put(anchor + 0xd8, 24);
    put(anchor + 0x50, (24ull << 32) | 0x24a);
    put(entry, (24ull << 32) | 0x24a);
    if (selected(true)) throw std::runtime_error("earlier vertex base reused");

    outer.tile = 1;
    if (selected(false)) throw std::runtime_error("second viewport used earlier descriptors");
    outer_site.output -= 512;
    put(dcb + 24, outer_site.output);
    engine->write(outer_site.output, installed);
    put(anchor + 0x80, 1248ull << 32);
    put(anchor + 0x98, 1248);
    put(anchor + 0xd8, (1ull << 32) | 1248);
    constexpr auto second_pair = (1248ull << 32) | 0x24a;
    put(anchor + 0x50, second_pair);
    put(entry - 8, outer_pair ^ (1ull << 32));
    if (selected(false)) throw std::runtime_error("changed preceding base before copy");
    put(entry - 8, outer_pair);
    if (!selected(false) || selected(true)) throw std::runtime_error("second base before publication");
    put(entry, second_pair);
    put(entry - 8, outer_pair ^ (1ull << 32));
    if (selected(true)) throw std::runtime_error("changed preceding base before add");
    put(entry - 8, outer_pair);
    if (!selected(true)) throw std::runtime_error("second base publication");
    put(anchor + 0xd8, 1248);
    if (selected(true)) throw std::runtime_error("missing viewport iteration");
    put(anchor + 0xd8, (1ull << 32) | 1248);
    put(anchor + 0x98, 1104);
    if (selected(true)) throw std::runtime_error("earlier saved vertex base");
    put(anchor + 0x98, 1248);
    put(entry, outer_pair);
    if (selected(true)) throw std::runtime_error("earlier base register reused");
}
