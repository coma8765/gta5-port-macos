#include "gpu/shader/fragment_resource.hpp"
#include "alpha_fixture.hpp"
#include "batch_shaders.hpp"
#include "procedural_fixture.hpp"
#include "color_fixture.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address allocation = 0x123400010000, entry = allocation + 256;
constexpr Address header = 0x222200010000, table = 0x333300010000;
constexpr Word flags = 0xa5000100;
// tests/gpu/interpolation.s assembled for GFX10.3.
const std::vector<Word> shader{
    0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
    0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
    0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
    0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
    0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
};

// tests/gpu/masked.s assembled for GFX10.3 wave64. The branch skips
// the first S_ENDPGM and reaches the empty export at the end of the slice.
const std::vector<Word> masked{
    0xbfa00002, 0xbefc030c, 0xbe90047e, 0xbefe0a7e, 0xc8200400, 0xc8240500,
    0xc8210401, 0xc8250501, 0xf0800f08, 0x00400408, 0xbf8c3f70, 0x7c0408f9,
    0x06869280, 0x7c040cf2, 0x7c040af9, 0x068694f2, 0x87ea126a, 0x87ea6a14,
    0x8a906a10, 0xbf840013, 0xbefe0a10, 0xc8280000, 0xc82c0100, 0xc8300200,
    0xc8340300, 0xc8290001, 0xc82d0101, 0xc8310201, 0xc8350301, 0x10081504,
    0x100a1705, 0x100c1906, 0x100e1b07, 0x5e100b04, 0x5e120f06, 0xbefe0410,
    0xf8001c0f, 0x00000908, 0xbf810000, 0xbefe0480, 0xf8001c00, 0x00000000,
    0xbf810000
};

void put(Resource& r, std::size_t offset, Address value, unsigned bytes = 4) {
    for (unsigned i = 0; i < bytes; ++i) r.bytes.at(offset + i) = uint8_t(value >> (8*i));
}

void pair(Resource& r, std::size_t pos, Address pc) {
    put(r, pos, 8);
    put(r, pos+4, pc >> 8);
    put(r, pos+8, 9);
    put(r, pos+12, flags | (pc >> 40));
}

Resource relocated(Address address, Address pc, Word size = 368) {
    Resource r{address, std::vector<uint8_t>(size)};
    put(r, 0, 0x34333231);
    put(r, 4, 0x18);
    put(r, 8, address + 96, 8);
    put(r, 16, allocation, 8);
    put(r, 32, address + 152, 8);
    put(r, 64, size);
    put(r, 68, 400);
    r.bytes[90] = 1;
    r.bytes[92] = 2;
    pair(r, 152, pc);
    return r;
}

SubmissionCapture fixture() {
    Resource code{allocation, std::vector<uint8_t>(400, 0xcd)};
    // Another valid entry and nonzero trailing allocation bytes must not
    // influence the extent or program selected by the bound LO/HI.
    for (unsigned i = 0; i < shader.size(); ++i) {
        put(code, 4*i, shader[i]);
        put(code, 256+4*i, shader[i]);
    }
    put(code, 4, 0xbefc030d);
    Resource sh{table, std::vector<uint8_t>(16)};
    pair(sh, 0, entry);
    return {Origin::generated, 1, 1, 0x4000,
            {0x10000, {0xc0036300, Word(table), Word(table >> 32), 0x80000000, 2,
                       0xc0012d00, 24, 2}}, {}, {}, {sh, relocated(header, entry), code}};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("wrong extracted fragment");
}

void reject(std::string_view reason, auto modify, std::size_t index = 0) {
    auto capture = fixture();
    modify(capture);
    try {
        resolve_interpolated_fragment(capture, index);
    } catch (const Error& e) {
        if (e.reason != reason) throw;
        return;
    }
    throw std::runtime_error("invalid fragment resource accepted");
}

void bindings() {
    auto c = decode_submission(encode_submission(fixture()));
    c.origin = Origin::live;
    auto& words = c.commands.words;
    // Opaque packet payloads cannot masquerade as program writes or draws.
    words.insert(words.end(), {0xc0021000, 0xc0012d00, 6, 2, 0xc0012d00, 12, 2});
    const WordBuffer expected{entry, shader};
    check(resolve_interpolated_fragment(c, 0) == expected);
    check(resolve_interpolated_fragment(c, 1) == expected);
    Resource replacement{table+16, std::vector<uint8_t>(32)};
    pair(replacement, 0, entry);
    pair(replacement, 16, allocation);
    c.resources.push_back(replacement);
    c.resources.push_back(relocated(header + 0x1000, allocation, 344));
    words.insert(words.end(), {0xc0036300, Word(table+16), Word(table >> 32), 0x80000000, 4,
                               0xc0012d00, 6, 2});
    auto other = shader;
    other[1] = 0xbefc030d;
    check(resolve_interpolated_fragment(c, 2) == WordBuffer{allocation, other});
    check(resolve_interpolated_fragment(c, 1) == expected);

    reject("missing_draw", [](auto&) {}, 1);
    reject("unsupported_draw", [](auto& f){ f.commands.words[6] = 0; });
    reject("unsupported_draw", [](auto& f){ f.commands.words[7] = 1; });
    reject("unsupported_draw", [](auto& f){ f.commands.words[5] |= 1; });
    reject("unexpected_shader_fields", [](auto& f){ f.fragment = {0x8000, shader}; });
    reject("unexpected_shader_fields", [](auto& f){ f.vertex = {0x8000, {1}}; });
    reject("missing_fragment_binding", [](auto& f){ f.commands.words = {0xc0012d00, 6, 2}; });
    reject("invalid_fragment_table", [](auto& f){ f.resources[0].bytes.push_back(0); });
    reject("invalid_fragment_binding", [](auto& f){ put(f.resources[0], 0, 7); });
    reject("invalid_fragment_binding", [](auto& f){ put(f.resources[0], 8, 10); });
    for (Word reg : {8, 9}) {
        reject("direct_fragment_binding", [=](auto& f){
            auto& w = f.commands.words;
            w.insert(w.begin()+5, {0xc0017600, reg, 0});
        });
    }
    reject("invalid_fragment_binding", [](auto& f){
        f.resources[0].bytes.resize(8);
        Resource hi{table+8, std::vector<uint8_t>(8)};
        put(hi, 0, 9);
        put(hi, 4, flags | (entry >> 40));
        f.resources.push_back(hi);
        auto& w = f.commands.words;
        w[4] = 1;
        w.insert(w.begin()+5, {0xc0036300, Word(table+8), Word(table >> 32), 0x80000000, 1});
    });
}

void resets() {
    auto insert = [](SubmissionCapture& c, std::initializer_list<Word> packet) {
        auto& w = c.commands.words;
        w.insert(w.begin()+5, packet);
    };
    reject("missing_fragment_binding", [&](auto& c){ insert(c, {0xc0001200, 9}); });
    reject("unsupported_frame_reset", [&](auto& c){ insert(c, {0xc0001200, 16}); });
    reject("unsupported_frame_reset", [&](auto& c){ insert(c, {0xc0001201, 9}); });
    reject("unsupported_frame_reset", [&](auto& c){ insert(c, {0xc0011200, 9, 0}); });
    auto c = fixture();
    insert(c, {0xc0001200, 9, 0xc0036300, Word(table), Word(table >> 32), 0x80000000, 2});
    check(resolve_interpolated_fragment(c, 0) == WordBuffer{entry, shader});
}

void user_sections() {
    for (Word size : {344, 368}) {
        auto move_user = [size](SubmissionCapture& c, Address target, unsigned count) {
            auto& r = c.resources[1];
            r = relocated(header, entry, size);
            put(r, 8, header + 192, 8);
            put(r, 192, target, 8);
            put(r, 236, count, 2);
        };
        // A backward pointer can lie in unused space without overlapping
        // other sections, but no positive field-relative offset produces it.
        for (unsigned count : {1, 0}) {
            for (unsigned offset : {96, 192})
                reject("missing_fragment_header", [&](auto& c){
                    move_user(c, header + offset, count);
                });
        }
        auto c = fixture();
        move_user(c, 0, 0);
        check(resolve_interpolated_fragment(c, 0) == WordBuffer{entry, shader});
        move_user(c, header + size, 0);
        check(resolve_interpolated_fragment(c, 0) == WordBuffer{entry, shader});
        move_user(c, header + 248, 1);
        check(resolve_interpolated_fragment(c, 0) == WordBuffer{entry, shader});
    }
}
SubmissionCapture masked_fixture() {
    auto c = fixture();
    auto& code = c.resources[2];
    // Offset zero is still a valid interpolation program. The selected
    // entry is 256 bytes later, with unrelated data after both exits.
    code.bytes.resize(464, 0xcd);
    put(c.resources[1], 68, code.bytes.size());
    for (std::size_t i = 0; i < masked.size(); ++i) put(code, 256 + 4*i, masked[i]);
    return c;
}

void masked_bindings() {
    auto c = masked_fixture();
    const WordBuffer expected{entry, masked};
    check(resolve_masked_fragment(decode_submission(encode_submission(c)), 0) == expected);

    // First bind the interpolation program. The second draw writes both
    // entries and the third restarts the SH table without rewriting LO/HI.
    c.origin = Origin::live;
    pair(c.resources[0], 0, allocation);
    auto first = relocated(header + 0x1000, allocation, 344);
    put(first, 68, 464);
    c.resources.push_back(first);
    Resource replacement{table + 16, std::vector<uint8_t>(32)};
    pair(replacement, 0, allocation);
    pair(replacement, 16, entry);
    c.resources.push_back(replacement);
    Resource restart{table + 48, std::vector<uint8_t>(8)};
    put(restart, 0, 10);
    c.resources.push_back(restart);
    auto& words = c.commands.words;
    words[6] = 6;
    words.insert(words.end(), {
        0xc0036300, Word(table + 16), Word(table >> 32), 0x80000000, 4,
        0xc0012d00, 24, 2,
        0xc0036300, Word(table + 48), Word(table >> 32), 0x80000000, 1,
        0xc0012d00, 12, 2});
    auto roundtrip = decode_submission(encode_submission(c));
    auto other = shader;
    other[1] = 0xbefc030d;
    check(resolve_interpolated_fragment(roundtrip, 0) == WordBuffer{allocation, other});
    check(resolve_masked_fragment(roundtrip, 1) == expected);
    check(resolve_masked_fragment(roundtrip, 2) == expected);

    // A mismatched profile cannot fall back to an unrelated valid entry.
    auto mismatch = [&](auto resolve, std::size_t index, Address pc, std::size_t fault) {
        try {
            resolve(roundtrip, index);
        } catch (const Error& e) {
            check(e.offset == fault && e.word_address == pc + 4*fault && e.operation.has_value());
            return;
        }
        throw std::runtime_error("wrong decoder accepted fragment");
    };
    mismatch(resolve_masked_fragment, 0, allocation, 2); // VCC is not a scratch SGPR pair
    mismatch(resolve_interpolated_fragment, 1, entry, 0);
}

void bound_fragments() {
    // tests/gpu/modulation.s, placed at zero in the same allocation as
    // the masked entry at +256. Each draw must retain its own active pair.
    const std::vector<Word> modulated{
    0xbfa00002, 0xbefc0314, 0xf4240608, 0xfa000000, 0xf4201a86,
    0xfa000570, 0xbe9a047e, 0xbefe0a7e, 0xc8200100, 0xbf8cc07f,
    0x101430f9, 0x868606f4, 0xc8240000, 0xd541000b, 0x03cc30f4,
    0xc8210101, 0x7e14550a, 0xc8250001, 0xd541000c, 0x01aa1019,
    0x101a1509, 0x06161709, 0x101818f8, 0x201a1a80, 0xd541800a,
    0x23ca170a, 0x7e166b0c, 0x1e1a1b0a, 0x10141618, 0x3e12150d,
    0xf0800f0a, 0x00400409, 0x00000008, 0xbf8c3f70, 0x5e100b04,
    0x5e120f06, 0xbefe041a, 0xf8001c0f, 0x00000908, 0xbf810000,
};
    auto c = masked_fixture();
    auto& code = c.resources[2];
    for (std::size_t i = 0; i < modulated.size(); ++i) put(code, i * 4, modulated[i]);
    auto registration = relocated(header + 0x1000, allocation);
    put(registration, 68, code.bytes.size());
    c.resources.push_back(registration);
    Resource change{table + 16, std::vector<uint8_t>(16)};
    pair(change, 0, allocation);
    c.resources.push_back(change);
    auto& words = c.commands.words;
    words.insert(words.end(), {0xc0036300, Word(table+16), Word(table >> 32), 0x80000000, 2,
                               0xc0012d00, 6, 2});
    std::vector<Snapshot> resources;
    for (const auto& r : c.resources) resources.push_back({r.address, r.bytes});
    const auto draws = CommandReducer{}.reduce_ordered({words, resources}, c.commands.address);
    const auto& first = std::get<CommandEvent>(draws.at(0));
    const auto& second = std::get<CommandEvent>(draws.at(1));
    check(resolve_bound_modulation(c, second) == WordBuffer{allocation, modulated});
    check(resolve_bound_masked(c, first) == WordBuffer{entry, masked});
    auto fail = [&](const CommandEvent& event, std::string_view reason,
                    decltype(&resolve_bound_masked) resolve = resolve_bound_modulation) {
        try {
            resolve(c, event);
        } catch (const Error& e) {
            if (e.reason != reason) throw;
            return;
        }
        throw std::runtime_error("invalid bound fragment accepted");
    };
    fail(first, "invalid_modulation_load");
    auto bad = second;
    // The draw packet alone is insufficient. The first draw's SH pair
    // references a valid masked entry even at the second draw's offset.
    bad.state = first.state;
    fail(bad, "unsupported_draw", resolve_bound_masked);
    fail(bad, "unsupported_draw");
    bad = second;
    bad.offset = first.offset;
    bad.count = first.count;
    fail(bad, "unsupported_draw");
    fail({second.kind, second.offset, second.count, second.state}, "unsupported_draw");
    bad = second;
    bad.count = 24;
    fail(bad, "unsupported_draw");
    bad = second;
    bad.kind = CommandKind::dispatch;
    fail(bad, "unsupported_draw");
    bad = second;
    bad.offset = SIZE_MAX;
    fail(bad, "unsupported_draw");
}

// Register two programs inside the same allocation. The second draw
// rebinds only PS LO/HI and the third inherits the second program.
SubmissionCapture routed_pair(Word inputs, std::span<const Word> first, std::span<const Word> second) {
    auto c = fixture();
    auto& code = c.resources[2];
    code.bytes.assign(448, 0xcd);
    for (size_t i = 0; i < first.size(); ++i) put(code, 4*i, first[i]);
    for (size_t i = 0; i < second.size(); ++i) put(code, 256+4*i, second[i]);
    put(c.resources[1], 68, 448);
    auto h = relocated(header + 4096, allocation);
    put(h, 68, 448);
    c.resources.push_back(h);
    Resource initial{table + 16, std::vector<uint8_t>(16)};
    pair(initial, 0, allocation);
    c.resources.push_back(initial);
    Resource cx{table + 32, std::vector<uint8_t>(24)};
    put(cx, 0, 0x1b6); put(cx, 4, inputs);
    put(cx, 8, 0x191); put(cx, 12, inputs == 1 ? 1 : 0);
    put(cx, 16, 0x192); put(cx, 20, 1);
    c.resources.push_back(cx);
    c.commands.words = {
        0xc0039f00, Word(table + 32), Word(table >> 32), 0x80000000, 3,
        0xc0036300, Word(table + 16), Word(table >> 32), 0x80000000, 2,
        0xc0012d00, 6, 2,
        0xc0036300, Word(table), Word(table >> 32), 0x80000000, 2,
        0xc0012d00, 6, 2, 0xc0012d00, 6, 2};
    return c;
}

DrawFragment selected(const SubmissionCapture& c, size_t index, Word inputs) {
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address, r.bytes});
    const auto events = CommandReducer{}.reduce_ordered({c.commands.words, memory}, c.commands.address);
    return resolve_draw_fragment(c, std::get<CommandEvent>(events.at(index)), inputs);
}

void active_profiles() {
    using fragment_resource::Profile;
    const auto single = routed_pair(1, batch_shaders::modulation, batch_shaders::alpha_composite);
    const auto dual = routed_pair(2, masked, shader);
    auto verify = [](const auto& c, size_t i, Word inputs, Profile expected, std::span<const Word> code) {
        const auto result = selected(c, i, inputs);
        check(result.profile == expected && result.code.address == (i ? entry : allocation));
        check(std::ranges::equal(result.code.words, code));
    };
    verify(single, 0, 1, Profile::modulated, batch_shaders::modulation);
    verify(dual, 0, 2, Profile::masked, masked);
    for (size_t i : {1, 2}) {
        verify(single, i, 1, Profile::alpha_composite, batch_shaders::alpha_composite);
        verify(dual, i, 2, Profile::interpolated, shader);
    }
    auto fail = [](auto c, Word inputs, std::string_view reason, auto modify,
                   std::optional<size_t> pc = {}) {
        modify(c);
        try {
            selected(c, 1, inputs);
        } catch (const Error& e) {
            if (e.reason != reason) throw;
            if (pc) check(e.offset == *pc && e.word_address == entry + 4 * *pc);
            return;
        }
        throw std::runtime_error("accepted invalid active fragment");
    };
    fail(single, 2, "unsupported_input_control", [](auto&){});
    fail(dual, 2, "unsupported_input_control", [](auto& c){ put(c.resources.back(), 20, 2); });
    fail(single, 1, "missing_fragment_header", [](auto& c){ c.resources[1].bytes[0] ^= 1; });
    fail(single, 1, "ambiguous_fragment_header", [](auto& c){
        c.resources.push_back(relocated(header + 8192, entry));
    });
    fail(single, 1, "invalid_fragment_code", [](auto& c){
        put(c.resources[1], 68, 256);
        c.resources[2].bytes.resize(256);
    });
    fail(single, 1, "invalid_fragment_code", [](auto& c){
        put(c.resources[1], 68, 336);
        c.resources[2].bytes.resize(336);
    });
    fail(single, 1, "unsupported_prefetch", [](auto& c){ put(c.resources[2], 256, 0); }, 0);
    fail(single, 1, "unsupported_fragment_profile", [](auto& c){ put(c.resources[2], 260, 0); }, 1);
    fail(single, 1, "invalid_alpha_binding", [](auto& c){
        put(c.resources[2], 256+11*4, batch_shaders::alpha_composite[11] ^ 0x20000);
    }, 11);
    fail(single, 1, "missing_alpha_end", [](auto& c){ put(c.resources[2], 256+21*4, 0); }, 21);
    fail(dual, 2, "missing_interpolation_end", [](auto& c){ put(c.resources[2], 256+28*4, 0); }, 28);
    fail(dual, 2, "unsupported_interpolation_binding", [](auto& c){
        put(c.resources[2], 256+11*4, shader[11] + (2u << 21));
    });
    fail(routed_pair(1, batch_shaders::modulation, shader), 1, "unsupported_input_control", [](auto&){});
    fail(routed_pair(2, masked, batch_shaders::alpha_composite), 2, "unsupported_input_control", [](auto&){});
}

void graph_entries() {
    using fragment_resource::Profile;
    // The selected shader starts 256 bytes into a shared allocation. Leave
    // more than 512 words after it and another valid program before it.
    auto c = routed_pair(1, batch_shaders::modulation, {});
    auto& code = c.resources[2];
    auto resize = [&](size_t bytes) {
        code.bytes.resize(bytes, 0xcd);
        for (auto i : {1,3}) put(c.resources[i], 68, bytes);
    };
    resize(4096);
    std::vector<Word> generated(procedural_fixture.begin(), procedural_fixture.end());
    auto install = [&] {
        for (size_t i = 0; i < generated.size(); ++i) put(code, 256+4*i, generated[i]);
    };
    auto verify = [&](Profile expected = Profile::procedural) {
        check(selected(c, 0, 1).profile == Profile::modulated);
        for (size_t index : {1,2}) {
            const auto result = selected(c, index, 1);
            check(result.profile == expected && result.code.address == entry);
            check(result.code.words == generated);
        }
    };
    auto fail = [&](const char* reason, size_t at) {
        try {
            selected(c, 1, 1);
        } catch (const Error& e) {
            if (std::string_view(e.reason) != reason || e.offset != at) throw;
            check(e.stage && std::string_view(e.stage) == "fragment");
            if (e.operation) check(e.word_address == entry + 4*at);
            return;
        }
        throw std::runtime_error("accepted invalid graph shader");
    };
    install();
    verify();
    generated[8] = 0xbf810000; // A finite scalar immediate, not an instruction.
    install();
    verify();
    put(code, 256+4*generated.size(), 0xbf810000);
    put(code, 256+4*(generated.size()-1), 0);
    fail("missing_procedural_end", generated.size()-1);
    put(code, 256+4, 0);
    fail("unsupported_fragment_profile", 1);
    install();
    put(code, 256+4*5, 0xfa000574);
    fail("invalid_procedural_phase", 5);
    install();
    resize(256+56*4);
    fail("truncated_shader", 56);

    // Extend only this independent fixture using repeated MAX(0, U)
    // definitions before the sample. Test the observed length as well as
    // both sides of the decoder budget without relying on a fixed size.
    resize(4096);
    for (size_t words : {procedural_words, max_procedural_words}) {
        generated.insert(generated.end()-10, words-generated.size(), 0x20282880);
        install();
        verify();
    }
    generated.insert(generated.end()-10, 0x20282880);
    install();
    fail("truncated_shader", max_procedural_words);

    // The same prefetch and M0 now select a VCC pair destination. Stop
    // exactly at END even with another valid program in the allocation.
    generated.assign(color_fixture.begin(), color_fixture.end());
    install();
    verify(Profile::color);
    put(code, 256+2*4, 0xf4241ac8); // odd pair
    fail("unsupported_fragment_profile", 2);
    install();
    put(code, 256+10*4, 0xfa0004e4);
    fail("invalid_color_load", 10);
    install();
    resize(256+72*4);
    fail("truncated_shader", 72);

    // Directly exercise the bounds guard. Actual registered allocations
    // are multiples of 16, so this short prefix is not registrable.
    resize(256+8);
    try {
        fragment_resource::identify({{Word(entry >> 8), Word(entry >> 40), 17}, code, false});
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "invalid_fragment_code" || e.offset != 17) throw;
        return;
    }
    throw std::runtime_error("read beyond the selected entry");
}

void masked_resources() {
    auto fail = [](std::string_view reason, auto modify) {
        auto c = masked_fixture();
        modify(c);
        try {
            resolve_masked_fragment(c, 0);
        } catch (const Error& e) {
            if (e.reason != reason) throw;
            return;
        }
        throw std::runtime_error("invalid masked fragment resource accepted");
    };
    fail("missing_fragment_binding", [](auto& c){
        auto& w = c.commands.words;
        w.insert(w.begin()+5, {0xc0001200, 9});
    });
    fail("missing_fragment_header", [](auto& c){
        auto& r = c.resources[1];
        put(r, 8, header + 192, 8);
        put(r, 192, header + 96, 8);
        put(r, 236, 1, 2);
    });
    fail("invalid_fragment_code", [](auto& c){ c.resources[2].bytes.pop_back(); });
    // 160 bytes include the first S_ENDPGM but truncate the branch target.
    fail("invalid_fragment_code", [](auto& c){
        put(c.resources[1], 68, 256 + 160);
        c.resources[2].bytes.resize(256 + 160);
    });
    fail("missing_fragment_header", [](auto& c){ c.resources[1].bytes[167] ^= 1; });
    fail("ambiguous_fragment_header", [](auto& c){
        c.resources.push_back(relocated(header + 0x1000, entry));
    });
    fail("invalid_fragment_binding", [](auto& c){ put(c.resources[0], 8, 10); });
    fail("unexpected_shader_fields", [](auto& c){ c.fragment = {0x8000, masked}; });
    auto corrupt = [&](std::size_t i, std::string_view reason) {
        fail(reason, [&](auto& c){ put(c.resources[2], 256 + 4*i, masked[i] ^ 1); });
    };
    corrupt(19, "invalid_mask_branch");
    corrupt(38, "missing_interpolation_end");
    corrupt(40, "invalid_empty_export");
    corrupt(42, "missing_mask_end");
}

void program_prefilter() {
    auto c = fixture();
    const auto program = fragment_resource::binding(c, 0);
    // A different entry in the same allocation must never count as a match.
    c.resources.push_back(relocated(header + 0x1000, allocation));
    auto& r = c.resources[1];
    // Put the matching pair at the very end of the SH section and header.
    put(r, 32, header + 344, 8);
    r.bytes[92] = 3;
    pair(r, 352, entry);
    for (bool filter : {false, true}) {
        const auto result = fragment_resource::lookup(c, program, false, filter);
        check(&result.resource == &c.resources[2] && result.binding.entry() == entry &&
              result.word(0) == shader[0]);
    }
    const auto fails = [&](std::string_view reason) {
        for (bool filter : {false, true}) {
            try {
                fragment_resource::lookup(c, program, false, filter);
                throw std::runtime_error("invalid program header accepted");
            } catch (const Error& e) {
                check(e.reason == reason && e.offset == program.offset && e.address == entry);
            }
        }
    };
    // The filter sees both values, but the exact HI register must still match.
    put(r, 360, 10);
    fails("missing_fragment_header");
    put(r, 360, 9);
    r.bytes[92] = 4;
    fails("missing_fragment_header");
    r.bytes[92] = 3;
    put(r, 32, header - 8, 8);
    fails("missing_fragment_header");
    put(r, 32, header + 344, 8);
    pair(c.resources.back(), 152, entry);
    fails("ambiguous_fragment_header");
}

void resources() {
    for (auto byte : {0, 4, 8, 32, 64, 68, 90, 152, 156, 160, 167})
        reject("missing_fragment_header", [=](auto& f){ f.resources[1].bytes[byte] ^= 1; });
    reject("missing_fragment_header", [](auto& f){ f.resources[1].bytes[92] = 1; });
    reject("missing_fragment_header", [](auto& f){ put(f.resources[1], 32, header + 360, 8); });
    reject("missing_fragment_header", [](auto& f){ put(f.resources[1], 80, UINT32_MAX); });
    reject("missing_fragment_header", [](auto& f){
        // The first user array cannot overlap the last bytes of the SH list.
        put(f.resources[1], 96, header + 166, 8);
        put(f.resources[1], 96 + 44, 1, 2);
    });
    reject("missing_fragment_header", [](auto& f){ put(f.resources[1], 32, header + 144, 8); });
    reject("missing_fragment_header", [](auto& f){ put(f.resources[1], 32, UINT64_MAX, 8); });
    reject("missing_fragment_header", [](auto& f){
        auto& r = f.resources[1];
        r.bytes[92] = 4;
        pair(r, 168, entry);
    });
    reject("ambiguous_fragment_header", [](auto& f){
        f.resources.push_back(relocated(header + 0x1000, entry));
    });
    reject("overlapping_submission_buffers", [](auto& f){ f.resources[0].address = header; });
    reject("invalid_fragment_code", [](auto& f){ f.resources.pop_back(); });
    reject("invalid_fragment_code", [](auto& f){ put(f.resources[1], 16, entry + 256, 8); });
    reject("invalid_fragment_code", [](auto& f){ f.resources[2].bytes.pop_back(); });
    reject("invalid_fragment_code", [](auto& f){ f.resources[2].bytes.push_back(0); });
    reject("invalid_fragment_code", [](auto& f){ f.resources[2].address -= 256; });
    reject("invalid_fragment_code", [](auto& f){
        put(f.resources[1], 68, 368);
        f.resources[2].bytes.resize(368);
    });
    reject("unsupported_prefetch", [](auto& f){ put(f.resources[2], 256, 0); });
    reject("missing_interpolation_end", [](auto& f){
        put(f.resources[2], 256 + 28*4, 0);
        put(f.resources[2], 256 + 29*4, 0xbf810000);
    });
}
}

int main() try {
    {
        using namespace fragment_resource;
        auto r = relocated(header, entry, 320);
        r.bytes[90] = 0;
        put(r, 152, 0x20c);
        put(r, 160, 0x20d);
        const Binding compute{Word(entry >> 8), flags | Word(entry >> 40), 0};
        check(!match(r, compute, Stage::compute));
        check(match(r, compute, Stage::compute, true, true).has_value());
        put(r, 160, 0x20e);
        check(!match(r, compute, Stage::compute, true, true));
    }
    bindings();
    program_prefilter();
    resources();
    resets();
    user_sections();
    masked_bindings();
    bound_fragments();
    active_profiles();
    graph_entries();
    masked_resources();
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
