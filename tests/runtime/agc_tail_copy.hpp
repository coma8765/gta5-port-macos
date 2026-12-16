#pragma once
#include "runtime/agc_vertex_copy.hpp"
#include "services/memory.hpp"

inline void test_post_clear_tail_copy() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x100020000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t bias = 0x800000, dcb = bias + 0x2d74368, owner = 0x120000;
    constexpr uint64_t writer = 0x100408, cursor = base + 0x6000;
    constexpr uint64_t page = top - 0x5800, source = top - 0x7200, destination = top - 0x7400;
    auto engine = cpu::unicorn();
    for (auto address : {writer & ~uint64_t{16383}, dcb & ~uint64_t{16383}, owner})
        engine->map(address, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    NestedSurface target{writer - 0x40, bias + 0x261d85, bias + 0x262ac2, bias + 0x2d76134, owner};
    DirectTail clear{writer, &target, 0x1d};
    DirectTail last{writer};
    last.outer = true;
    last.tile = 10;
    if (base + clear.register_page() != page || base + clear.register_table() != page + 268 * 8 ||
        base + clear.destination_slot() != destination || base + clear.source_slot() != source ||
        clear.source_slot() != last.destination_slot())
        throw std::runtime_error("wrong post-clear descriptor allocation");
    cpu::Registers args{};
    args.rsp = writer + 64;
    args.rbp = args.rsp + 0x28;
    args.rsi = source;
    args.rdi = destination;
    args.rdx = 512;
    put(dcb, std::array<uint64_t, 4>{base, top, cursor, destination});
    put(dcb + 0x41c, 4u);
    put(owner + 0x6d8, target.target);
    put(owner + 0xcf0, bias + 0x2d772f0);
    put(args.rbp, writer + 0x98);
    put(args.rbp + 8, bias + 0x24ee9);
    put(writer + 0x98, writer + 0xb8);
    put(writer + 0xa0, bias + 0x1c87c);
    put(writer + 0xa8, owner);
    put(writer + 0xb0, dcb);
    put(writer + 0xb8, writer + 0xe8);
    put(writer + 0xc0, bias + 0x261d9f);
    put(writer + 0xcc, 0x1du);
    put(writer + 0xd0, target.target);
    put(writer + 0xd8, owner);
    put(writer + 0xe8, writer + 0x158);
    put(writer + 0xf0, target.parent_resume);
    put(writer + 0x138, owner);
    put(writer + 0x140, owner);
    put(writer + 0x158, writer + 0x1d8);
    put(writer + 0x160, bias + 0x263b32);
    std::array<uint8_t, 512> block{}, actual{};
    for (size_t i = 0; i < block.size(); ++i) block[i] = uint8_t(i + 1);
    VertexDescriptors staged{};
    std::copy_n(block.begin(), staged.size(), staged.begin());
    engine->write(source, block);
    auto valid = [&] { return clear.matches(*engine, args, bias, dcb, base, cursor, owner, staged); };
    if (!valid()) throw std::runtime_error("post-clear clone rejected");
    for (auto address : {writer + 0xa0, writer + 0xa8, writer + 0xcc, writer + 0xd0, writer + 0xf0,
                         dcb + 16, dcb + 24, owner + 0x6d8, owner + 0xcf0, source, source + 31}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 4));
        if (valid()) throw std::runtime_error("stale post-clear descriptor owner");
        engine->write(address, byte);
    }
    clear.tile = 10;
    if (valid()) throw std::runtime_error("viewport iteration leaked into nested copy");
    clear.tile = 0;
    put(writer + 0xa0, bias + 0x1c887);
    if (valid()) throw std::runtime_error("configuration caller cloned a descriptor");
    put(writer + 0xa0, bias + 0x1c87c);
    // A previous slot can still hold identical bytes.
    engine->write(source + 512, block);
    args.rsi += 512;
    if (valid()) throw std::runtime_error("old streamed allocation reused");
    args.rsi = source;
    args.rdi -= 4096;
    put(dcb + 24, args.rdi);
    if (valid()) throw std::runtime_error("spurious CX page after clear");
    args.rdi = destination;
    put(dcb + 24, destination);
    put(destination - 1, uint8_t{0x79});
    if (!valid() || services::guest_memcpy(engine->memory(), destination, source, 512) != destination)
        throw std::runtime_error("post-clear clone failed");
    for (auto address : {source, destination}) {
        engine->read(address, actual);
        if (actual != block) throw std::runtime_error("post-clear clone changed descriptor bytes");
    }
    std::array<uint8_t, 1> canary{};
    engine->read(destination - 1, canary);
    if (canary.front() != 0x79) throw std::runtime_error("post-clear clone escaped its allocation");

    // The next target uses the same surface through a different parent.
    // Its newly allocated CX page separates the two static descriptors.
    auto next_target = target;
    next_target.parent_resume = bias + 0x262b4e;
    DirectTail next{writer, &next_target, 0x1f};
    constexpr auto new_page = top - 0x8400, new_slot = top - 0x8600;
    if (base + next.register_page() != new_page || next.register_table() != next.register_page() ||
        next.source_slot() != clear.destination_slot() || base + next.destination_slot() != new_slot ||
        next.adjacent() || next.post_clear())
        throw std::runtime_error("wrong static successor allocation");
    args.rsi = destination;
    args.rdi = new_slot;
    put(dcb + 24, new_slot);
    put(owner + 0xd30, bias + 0x2d77320);
    constexpr uint64_t vertices = base + 0x8000;
    const PlatformCall first{Service::copy, 1, 2, 3, base + 0x3fce00, dcb - 36, 32, vertices};
    staged = std::bit_cast<VertexDescriptors>(std::array<uint64_t, 4>{
        vertices | (32ull << 48), 6, (vertices + 16) | (32ull << 48), 6});
    std::copy(staged.begin(), staged.end(), block.begin());
    engine->write(destination, block);
    engine->write(first.source, staged);
    std::array<uint8_t, 4096> registers{}, checked{};
    registers.fill(0x62);
    engine->write(new_page, registers);
    auto clone = [&] { return next.matches(*engine, args, bias, dcb, base, cursor, owner, staged); };
    if (clone()) throw std::runtime_error("previous static target cloned another descriptor");
    put(writer + 0xcc, 0x1fu);
    if (clone()) throw std::runtime_error("stale static parent authorized copy");
    put(writer + 0xf0, next_target.parent_resume);
    if (!clone() || valid()) throw std::runtime_error("wrong selector on static successor");
    for (auto address : {writer + 0xa0, writer + 0xd0, writer + 0x138, writer + 0x160,
                         dcb + 16, dcb + 24, owner + 0x6d8, owner + 0xd30, destination, destination + 31}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (clone()) throw std::runtime_error("static successor lost source or owner");
        engine->write(address, byte);
    }
    // Reusing the adjacent address would overwrite the last CX entries,
    // even when both the helper argument and DCB cursor name that slot.
    for (auto rejected : {destination - 512, new_page, new_slot - 512}) {
        args.rdi = rejected;
        put(dcb + 24, rejected);
        if (clone()) throw std::runtime_error("incorrect static clone slot");
    }
    args.rdi = new_slot;
    put(dcb + 24, new_slot);
    engine->write(source, block);
    args.rsi = source;
    if (clone()) throw std::runtime_error("stale streamed source with identical bytes");
    args.rsi = destination;
    put(dcb + 16, new_slot + 4);
    if (next.matches(*engine, args, bias, dcb, base, new_slot + 4, owner, staged))
        throw std::runtime_error("static clone overlaps command cursor");
    put(dcb + 16, cursor);
    put(new_slot - 1, uint8_t{0x81});
    if (!clone() || services::guest_memcpy(engine->memory(), new_slot, destination, 512) != new_slot)
        throw std::runtime_error("static descriptor clone rejected");
    engine->read(new_page, checked);
    engine->read(new_slot, actual);
    engine->read(new_slot - 1, canary);
    if (actual != block || checked != registers || canary.front() != 0x81)
        throw std::runtime_error("static descriptor clone escaped its slot");

    // Configuration and drawing must use the newly installed views.
    if (!next.views(*engine, writer + 0x70, dcb, base, cursor, bias, owner,
                    first, staged, DirectReturn::views))
        throw std::runtime_error("static view upload rejected");
    put(dcb + 24, destination);
    if (next.views(*engine, writer + 0x70, dcb, base, cursor, bias, owner,
                   first, staged, DirectReturn::views))
        throw std::runtime_error("stale descriptor tail reused for view upload");
    put(dcb + 24, new_slot);
    constexpr auto config_sp = writer + 0x30, id = dcb + 0x80, dst = top - 0x3000;
    put(id, 0x24au);
    put(config_sp + 0x50, uint64_t{0x24a});
    put(dst, uint64_t{0x24a});
    auto configured = [&](const DirectTail& tail, bool draw) {
        return tail.config(*engine, config_sp, dcb, base, cursor, bias, owner,
                           first, staged, id, dst, true, draw);
    };
    if (configured(next, false) || configured(next, true)) throw std::runtime_error("clone frame reused for config");
    put(writer + 0xa0, bias + 0x1c887);
    if (!configured(next, false) || configured(next, true)) throw std::runtime_error("static config return crossed");
    put(writer + 0xa0, bias + 0x1c895);
    if (configured(next, false) || !configured(next, true)) throw std::runtime_error("static draw return crossed");
    for (auto address : {new_slot, new_slot + 31, first.source, dst, id, writer + 0xcc, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (configured(next, true)) throw std::runtime_error("changed static successor accepted for draw");
        engine->write(address, byte);
    }

    // The input pass keeps the published CX prefix and skips the intervening allocation.
    const NestedSurface input_target{writer - 0x40, bias + 0x261d85, bias + 0x262c3a, bias + 0x2d7635c, owner};
    const DirectTail inputs{writer, &input_target, 0x16};
    constexpr auto input_slot = new_slot - 128 - 512;
    if (base + inputs.register_page() != new_page || base + inputs.register_table() != new_page + 35 * 8 ||
        base + inputs.source_slot() != new_slot || base + inputs.destination_slot() != input_slot)
        throw std::runtime_error("wrong input descriptor allocation");
    put(writer + 0xa0, bias + 0x1c87c);
    put(writer + 0xcc, 0x16u);
    put(writer + 0xd0, input_target.target);
    put(writer + 0xf0, input_target.parent_resume);
    put(owner + 0x6f0, input_target.target);
    put(owner + 0xc10, bias + 0x2d77248);
    args.rsi = new_slot;
    args.rdi = new_slot - 512;
    put(dcb + 24, args.rdi);
    auto input_clone = [&] { return inputs.matches(*engine, args, bias, dcb, base, cursor, owner, staged); };
    if (input_clone()) throw std::runtime_error("input clone overlaps intervening allocation");
    args.rdi = input_slot;
    put(dcb + 24, input_slot);
    args.rsi = destination;
    if (input_clone()) throw std::runtime_error("input clone reused identical older source");
    args.rsi = new_slot;
    for (auto address : {writer + 0xcc, writer + 0xd0, writer + 0xf0, owner + 0x6f0, owner + 0xc10,
                         dcb + 16, dcb + 24, new_slot, new_slot + 31}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (input_clone()) throw std::runtime_error("changed input clone accepted");
        engine->write(address, byte);
    }
    std::array<uint8_t, 128> gap{}, after{};
    gap.fill(0xa7);
    engine->write(input_slot + 512, gap);
    put(input_slot + 511, uint8_t{0xff});
    put(input_slot - 1, uint8_t{0x83});
    if (!input_clone() || services::guest_memcpy(engine->memory(), args.rdi, args.rsi, args.rdx) != input_slot)
        throw std::runtime_error("input descriptor clone rejected");
    engine->read(input_slot - 1, canary);
    engine->read(input_slot + 512, after);
    engine->read(new_page, checked);
    if (canary.front() != 0x83 || after != gap || checked != registers)
        throw std::runtime_error("input clone escaped its allocation");
    for (auto address : {new_slot, input_slot}) {
        engine->read(address, actual);
        if (actual != block) throw std::runtime_error("wrong input clone bytes");
    }
    put(writer + 0xa0, bias + 0x1c887);
    if (!configured(inputs, false) || configured(inputs, true)) throw std::runtime_error("input config return crossed");
    put(writer + 0xa0, bias + 0x1c895);
    if (configured(inputs, false) || !configured(inputs, true)) throw std::runtime_error("input draw return crossed");
    put(input_slot + 31, uint8_t(block[31] ^ 1));
    if (configured(inputs, true)) throw std::runtime_error("input draw ignored modified clone");
}

inline void test_direct_tail_copy() {
    test_post_clear_tail_copy();
    using namespace ps5;
    constexpr uint64_t base = 0x100020000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t bias = 0x800000, dcb = bias + 0x2d74368, owner = 0x123000;
    constexpr uint64_t writer = 0x100408, cursor = base + 1024;
    auto engine = cpu::unicorn();
    engine->map(0x100000, 16384, 6);
    engine->map(dcb & ~uint64_t{16383}, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    cpu::Registers copy{};
    copy.rsp = writer + 64;
    copy.rbp = copy.rsp + 0x28;
    copy.rsi = top - 3 * 4096 - 3 * 512;
    copy.rdi = copy.rsi - 4096 - 512;
    copy.rdx = 512;
    put(dcb, std::array<uint64_t, 4>{base, top, cursor, copy.rdi});
    put(dcb + 0x41c, 4u);
    put(copy.rbp, writer + 0x98);
    put(copy.rbp + 8, bias + 0x24ee9);
    put(writer + 0x98, writer + 0xb8);
    put(writer + 0xa0, bias + 0x1c87c);
    put(writer + 0xa8, uint64_t(owner | (5ull << 32)));
    put(writer + 0xb0, dcb);
    put(writer + 0xb8, writer + 0x128);
    put(writer + 0xc0, bias + 0x26273c);
    put(writer + 0x108, owner);
    put(writer + 0x110, owner);
    put(writer + 0x128, writer + 0x1a8);
    put(writer + 0x130, bias + 0x263b32);
    runtime::VertexDescriptors views{};
    std::array<uint8_t, 512> source{}, result{};
    std::array<uint8_t, 4096> page{}, saved{};
    page.fill(0xa3);
    for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i);
    std::copy_n(source.begin(), views.size(), views.begin());
    engine->write(copy.rsi, source);
    engine->write(copy.rdi + 512, page);
    runtime::DirectTail tail{writer};
    auto valid = [&] { return tail.matches(*engine, copy, bias, dcb, base, cursor, owner, views); };
    if (!valid()) throw std::runtime_error("direct tail copy rejected");
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rsp, &cpu::Registers::rbp}) {
        ++(copy.*field);
        if (valid()) throw std::runtime_error("changed direct tail argument");
        --(copy.*field);
    }
    for (auto address : {copy.rsi, copy.rsi + 31, copy.rbp, copy.rbp + 8, writer + 0x110, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (valid()) throw std::runtime_error("changed direct tail state");
        engine->write(address, byte);
    }
    copy.rdi += 4096;
    put(dcb + 24, copy.rdi);
    if (valid()) throw std::runtime_error("adjacent copy overlaps register page");
    copy.rdi -= 4096;
    put(dcb + 24, copy.rdi);
    if (!valid() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("direct tail copy failed");
    engine->read(copy.rdi, result);
    engine->read(copy.rdi + 512, saved);
    if (result != source || saved != page) throw std::runtime_error("direct tail extent changed");
    const runtime::PlatformCall first{runtime::Service::copy, 1, 2, 3, base + 0x3fce00,
                                      dcb - 36, 32, base + 0x4000};
    views = std::bit_cast<runtime::VertexDescriptors>(std::array<uint64_t, 4>{
        first.options | (32ull << 48), 6, (first.options + 16) | (32ull << 48), 6});
    engine->write(first.source, views);
    if (!tail.views(*engine, writer + 0x70, dcb, base, cursor, bias, owner, first, views,
                    runtime::DirectReturn::views)) throw std::runtime_error("direct views rejected");
    constexpr uint64_t id = dcb + 0x80, dst = base + 0x3fd000, sp = writer + 0x30;
    put(writer + 0xa0, bias + 0x1c887);
    put(id, 0x24au);
    put(sp + 0x50, uint64_t{0x24a});
    auto config = [&](bool copied, bool draw = false) {
        return tail.config(*engine, sp, dcb, base, cursor, bias, owner, first, views, id, dst, copied, draw);
    };
    if (config(false)) throw std::runtime_error("uninstalled views accepted");
    engine->write(copy.rdi, views);
    if (!config(false) || config(true)) throw std::runtime_error("wrong direct UC copy phase");
    put(dst, uint64_t{0x24a});
    if (!config(true) || config(true, true)) throw std::runtime_error("wrong direct UC add phase");
    put(writer + 0xa0, bias + 0x1c895);
    if (!config(true, true)) throw std::runtime_error("direct draw rejected");
    for (auto address : {copy.rdi + 31, first.source, writer + 0x110, id, dst + 4, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (config(true, true)) throw std::runtime_error("changed direct draw state");
        engine->write(address, byte);
    }

    // The next nested update clones this block across another CX page.
    runtime::NestedSurface nested{writer - 0x40, bias + 0x261d85, bias + 0x262786,
                                  bias + 0x2d75d9c, owner};
    runtime::DirectTail next{writer, &nested};
    put(writer + 0xa0, bias + 0x1c87c);
    put(writer + 0xa8, owner);
    put(writer + 0xb8, writer + 0xe8);
    put(writer + 0xc0, bias + 0x261d9f);
    put(writer + 0xcc, 0x17u);
    put(writer + 0xd0, nested.target);
    put(writer + 0xd8, owner);
    put(writer + 0xe8, writer + 0x158);
    put(writer + 0xf0, nested.parent_resume);
    copy.rsi = copy.rdi;
    copy.rdi -= 4096 + 512;
    put(dcb + 24, copy.rdi);
    engine->write(copy.rdi + 512, page);
    auto owned = [&] { return next.matches(*engine, copy, bias, dcb, base, cursor, owner, views); };
    if (!owned() || valid()) throw std::runtime_error("wrong nested descriptor slot");
    for (auto address : {copy.rsi, copy.rsi + 31, writer + 0xcc, writer + 0xd0, writer + 0xf0,
                         dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 4));
        if (owned()) throw std::runtime_error("changed nested descriptor owner");
        engine->write(address, byte);
    }
    if (services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("nested descriptor clone failed");
    engine->read(copy.rdi, result);
    engine->read(copy.rdi + 512, saved);
    std::copy(views.begin(), views.end(), source.begin());
    if (saved != page || result != source) throw std::runtime_error("nested clone changed CX page");
    // Both static draws reuse the same source. Only the newly installed
    // slot can supply this draw, even if the previous one still matches.
    put(writer + 0xa0, bias + 0x1c887);
    if (!next.config(*engine, sp, dcb, base, cursor, bias, owner, first, views, id, dst, true))
        throw std::runtime_error("nested static configuration rejected");
    put(writer + 0xa0, bias + 0x1c895);
    auto fifth = [&] {
        return next.config(*engine, sp, dcb, base, cursor, bias, owner, first, views, id, dst, true, true);
    };
    if (!fifth() || config(true, true)) throw std::runtime_error("wrong static draw frame");
    put(copy.rdi + 31, uint8_t(views.back() ^ 1));
    if (fifth()) throw std::runtime_error("stale nested descriptor accepted");
    engine->write(copy.rdi, views);
    put(writer + 0xf0, bias + 0x262322);
    if (fifth()) throw std::runtime_error("prior nested return accepted");

    auto sampled = nested;
    sampled.target = bias + 0x2d7663c;
    sampled.parent_resume = bias + 0x2627bb;
    runtime::DirectTail adjacent{writer, &sampled, 0x18};
    put(writer + 0xa0, bias + 0x1c87c);
    put(writer + 0xd0, sampled.target);
    put(writer + 0xf0, sampled.parent_resume);
    copy.rsi = copy.rdi;
    copy.rdi -= 512;
    put(dcb + 24, copy.rdi);
    auto adjacent_copy = [&] {
        return adjacent.matches(*engine, copy, bias, dcb, base, cursor, owner, views);
    };
    if (adjacent_copy()) throw std::runtime_error("wrong selector accepted on sampled copy");
    put(writer + 0xcc, 0x18u);
    if (!adjacent_copy() || owned() || adjacent.register_page() != next.register_page() ||
        adjacent.register_table() != next.register_page() + 35 * 8)
        throw std::runtime_error("incorrect sampled allocation");
    copy.rdi -= 4096;
    put(dcb + 24, copy.rdi);
    if (adjacent_copy()) throw std::runtime_error("spurious register page");
    copy.rdi += 4096;
    put(dcb + 24, copy.rdi);
    if (!adjacent_copy() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, 512) != copy.rdi)
        throw std::runtime_error("sampled descriptor clone rejected");
    engine->read(copy.rdi, result);
    engine->read(copy.rsi + 512, saved);
    if (result != source || saved != page) throw std::runtime_error("sampled clone changed CX registers");

    runtime::DirectTail outer{writer};
    outer.outer = true;
    copy.rsi = copy.rdi;
    copy.rdi -= 512;
    put(dcb + 24, copy.rdi);
    auto outer_copy = [&] { return outer.matches(*engine, copy, bias, dcb, base, cursor, owner, views); };
    if (outer_copy()) throw std::runtime_error("nested caller accepted on outer copy");
    put(writer + 0x98, writer + 0xd8);
    put(writer + 0xa0, bias + 0x1a242);
    put(writer + 0xb8, dcb);
    put(writer + 0xd8, writer + 0x148);
    put(writer + 0xe0, bias + 0x262935);
    put(writer + 0x128, owner);
    put(writer + 0x130, owner);
    put(writer + 0x148, writer + 0x1c8);
    put(writer + 0x150, bias + 0x263b32);
    if (!outer_copy() || adjacent_copy() || outer.register_table() != 0x3fab08 ||
        outer.source_slot() != 0x3fa400 || outer.destination_slot() != 0x3fa200)
        throw std::runtime_error("outer descriptor allocation");
    for (auto address : {writer + 0x68, writer + 0x70, writer + 0x98, writer + 0xa0,
                         writer + 0xb8, writer + 0xd8, writer + 0xe0, writer + 0x128,
                         writer + 0x130, writer + 0x148, writer + 0x150,
                         copy.rsi, copy.rsi + 31, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (outer_copy()) throw std::runtime_error("changed outer descriptor owner");
        engine->write(address, byte);
    }
    if (!outer_copy() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, 512) != copy.rdi)
        throw std::runtime_error("outer clone rejected");
    engine->read(copy.rdi, result);
    engine->read(base + outer.register_page(), saved);
    if (result != source || saved != page) throw std::runtime_error("outer clone changed CX page");

    auto second = outer;
    second.tile = 1;
    if (second.register_table() != outer.register_table() + 71 * 8 ||
        second.register_page() != outer.register_page() ||
        second.source_slot() != outer.destination_slot() ||
        second.destination_slot() != 0x3fa000)
        throw std::runtime_error("second viewport allocation");
    auto second_copy = [&] { return second.matches(*engine, copy, bias, dcb, base, cursor, owner, views); };
    if (second_copy()) throw std::runtime_error("first viewport accepted on second allocation");
    copy.rsi = copy.rdi;
    copy.rdi -= 512;
    put(dcb + 24, copy.rdi);
    put(writer + 0xc0, 144ull << 32);
    put(writer + 0xc8, 0x3f800000000004e0ull);
    put(writer + 0x100, 144ull << 32);
    put(writer + 0x108, (1ull << 32) | 1248);
    if (!second_copy() || outer_copy()) throw std::runtime_error("second viewport clone");
    for (auto address : {writer + 0xc0, writer + 0xc4, writer + 0xc8, writer + 0x100,
                         writer + 0x104, writer + 0x108, writer + 0x10c, copy.rsi,
                         copy.rsi + 31, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte[0] ^ 1));
        if (second_copy()) throw std::runtime_error("stale second viewport copy");
        engine->write(address, byte);
    }
    put(writer + 0x108, uint64_t{1104});
    put(writer + 0xc8, uint64_t{1104});
    if (second_copy()) throw std::runtime_error("earlier stream base accepted");
    put(writer + 0x108, (1ull << 32) | 1248);
    put(writer + 0xc8, uint64_t{1248});
    if (!second_copy() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, 512) != copy.rdi)
        throw std::runtime_error("second clone rejected");
    engine->read(copy.rdi, result);
    engine->read(base + second.register_page(), saved);
    if (result != source || saved != page) throw std::runtime_error("second clone changed CX page");
}

inline void test_tail_copy() {
    test_direct_tail_copy();
    using namespace ps5;
    constexpr uint64_t base = 0x100020000, top = base + 4 * 1024 * 1024, source = top - 12288 - 512;
    constexpr uint64_t frame = 0x100008, dcb = 0x101000, bias = 0x800000;
    auto engine = cpu::unicorn();
    engine->map(frame - 8, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t address, uint64_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    cpu::Registers copy{};
    copy.rsp = frame;
    copy.rbp = frame + 0x28;
    copy.rsi = source;
    copy.rdi = source - 512;
    copy.rdx = 512;
    put(dcb, base);
    put(dcb + 8, top);
    put(dcb + 16, base + 1024);
    put(dcb + 24, copy.rdi);
    put(frame + 0x28, frame + 0x58);
    put(frame + 0x30, bias + 0x24ee9);
    put(frame + 0x58, frame + 0x98);
    put(frame + 0x60, bias + 0x1a242);
    put(frame + 0x98, frame + 0xc8);
    put(frame + 0xa0, bias + 0x261d56);
    put(frame + 0xc8, frame + 0x138);
    put(frame + 0xd0, bias + 0x26236f);
    put(frame + 0x138, frame + 0x1b8);
    put(frame + 0x140, bias + 0x263b32);
    runtime::VertexDescriptors staged{};
    staged.fill(0x98);
    engine->write(source, staged);
    auto valid = [&] { return runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, staged); };
    if (!valid()) throw std::runtime_error("tail copy rejected");
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rsp, &cpu::Registers::rbp}) {
        ++(copy.*field);
        if (valid()) throw std::runtime_error("changed tail copy accepted");
        --(copy.*field);
    }
    for (auto address : {dcb, dcb + 8, dcb + 16, dcb + 24, source, source + 31, frame + 0x28,
                         frame + 0x30, frame + 0x58, frame + 0x60, frame + 0x98, frame + 0xa0,
                         frame + 0xc8, frame + 0xd0, frame + 0x138, frame + 0x140}) {
        std::array<uint8_t, 1> original{};
        engine->read(address, original);
        engine->write(address, std::array{uint8_t(original[0] ^ 1)});
        if (valid()) throw std::runtime_error("mutated tail copy accepted");
        engine->write(address, original);
    }

    std::array<uint8_t, 512> block{}, after{};
    block.fill(0x93);
    std::copy(staged.begin(), staged.end(), block.begin());
    engine->write(source, block);
    if (!valid() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("wrong descriptor block return");
    for (auto address : {copy.rdi, copy.rsi}) {
        engine->read(address, after);
        if (after != block) throw std::runtime_error("wrong descriptor block contents");
    }
    put(dcb + 16, copy.rdi + 4);
    if (runtime::valid_tail_copy(*engine, copy, bias, dcb, base, copy.rdi + 4, staged))
        throw std::runtime_error("tail copy overlaps commands");

    // The next primitive update starts from the streamed views. A
    // still-valid original allocation must not be accepted in their place.
    put(dcb + 16, base + 1024);
    put(frame + 0xd0, bias + 0x2623d6);
    copy.rsi = source - 512;
    copy.rdi = source - 1024;
    put(dcb + 24, copy.rdi);
    auto streamed = staged;
    streamed.front() ^= 1;
    engine->write(copy.rsi, streamed);
    auto following = [&] {
        return runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, streamed, true);
    };
    if (!following() || valid()) throw std::runtime_error("streamed tail copy rejected");
    for (auto address : {copy.rsi, copy.rsi + 31, frame + 0xd0, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (following()) throw std::runtime_error("changed streamed block accepted");
        engine->write(address, before);
    }
    if (services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("wrong streamed tail return");
    engine->read(source, after);
    if (after != block) throw std::runtime_error("original block modified by streamed copy");
    std::copy(streamed.begin(), streamed.end(), block.begin());
    for (auto address : {copy.rdi, copy.rsi}) {
        engine->read(address, after);
        if (after != block) throw std::runtime_error("wrong streamed tail contents");
    }

    // Identical bytes in an earlier descriptor cannot authorize the restored caller.
    constexpr auto input_tail = top - 0x8880;
    auto restored = [&] {
        return runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, streamed, true, input_tail);
    };
    put(frame + 0xd0, bias + 0x262c72);
    if (restored() || following() ||
        runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, streamed, true, copy.rsi))
        throw std::runtime_error("stale streamed allocation accepted for restored clone");
    copy.rsi = input_tail;
    copy.rdi = input_tail - 512;
    put(dcb + 24, copy.rdi);
    engine->write(input_tail, block);
    if (!restored() || following() ||
        runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, streamed, false, input_tail))
        throw std::runtime_error("wrong restored tail route");
    for (auto address : {input_tail, input_tail + 31, frame + 0xd0, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (restored()) throw std::runtime_error("changed restored tail accepted");
        engine->write(address, before);
    }
    for (auto address : {copy.rdi - 8, input_tail + 512}) put(address, 0xa537);
    if (!restored() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("restored descriptor clone failed");
    for (auto address : {copy.rdi, copy.rsi}) {
        engine->read(address, after);
        if (after != block) throw std::runtime_error("wrong restored tail contents");
    }
    for (auto address : {copy.rdi - 8, input_tail + 512}) {
        std::array<uint8_t, 8> guard{};
        engine->read(address, guard);
        if (std::bit_cast<uint64_t>(guard) != 0xa537) throw std::runtime_error("restored clone escaped allocation");
    }
}
