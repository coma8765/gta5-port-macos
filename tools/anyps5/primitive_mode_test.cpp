// Exercise both production request builders without invoking Recompile.
#define FIRST_DRAW_REQUEST_TEST
#include "first_draw.cpp"

namespace {
constexpr Word primitive = 0x802a5000, pixel = 0x2083c000;
constexpr size_t table = 152;

void put(Resource& r, size_t offset, Word value) {
    for (unsigned i = 0; i < 4; ++i) r.bytes.at(offset+i) = value >> (8*i);
}

Resource header(Word address, Word code, bool vertex) {
    Resource h{address, std::vector<uint8_t>(376)};
    put(h, 0, 0x34333231);
    put(h, 4, 0x18);
    put(h, 8, address + 96);
    put(h, 16, code);
    put(h, 32, address + table);
    put(h, 64, 376);
    put(h, 68, vertex ? 800 : 16);
    h.bytes[90] = vertex ? 2 : 1;
    h.bytes[92] = 4;
    put(h, table, vertex ? 0xc8 : 8);
    put(h, table+4, code >> 8);
    put(h, table+8, vertex ? 0xc9 : 9);
    // Place the other stage's word first to expose a wrong-slot lookup.
    put(h, table+16, vertex ? 0xa : 0x8a);
    put(h, table+20, vertex ? pixel : primitive);
    put(h, table+24, vertex ? 0x8a : 0xa);
    put(h, table+28, vertex ? primitive : pixel);
    return h;
}

void check(Resource h, std::optional<Word> live, ShaderFloatMode expected) {
    using namespace ps5::gpu;
    SubmissionCapture capture{Origin::generated, 1, 1, 4};
    capture.resources = {h, header(0x20000, 0x40000, false),
                         {0x30000, std::vector<uint8_t>(800)}, {0x40000, std::vector<uint8_t>(16)}};
    capture.commands = {0x50000, {0xc004105c,1,0,1,0,0, 0xc0027600,0xc8,0x300,0,
        0xc0037600,8,0x400,0,pixel, 0xc0017600,0xb,0, 0xc0017600,0x8b,0}};
    auto& words = capture.commands.words;
    if (live) words.insert(words.end(), {0xc0017600,0x8a,*live});
    auto registers = [&](Word opcode, std::initializer_list<Word> pairs) {
        const Word address = 0x60000 + 0x100 * capture.resources.size();
        Resource r{address, std::vector<uint8_t>(pairs.size()*4)};
        size_t pos = 0;
        for (Word value : pairs) { put(r, pos, value); pos += 4; }
        capture.resources.push_back(r);
        words.insert(words.end(), {opcode,address,0,0x80000000,Word(pairs.size()/2)});
    };
    registers(0xc0039f00, {0x2d5,0x2000, 0x1b6,0, 0x1b3,0, 0x1b4,0, 0x203,0, 0x1c5,0, 0x8e,0, 0x8f,0});
    registers(0xc0036400, {0x242,4});
    words.insert(words.end(), {0xc0012d00,3,2});
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({words,memory}, capture.commands.address, FramePolicy::generic);
    const auto& draw = std::get<CommandEvent>(frame.events.back());
    const auto vs = observe_program(capture, draw, true);
    const auto ps = observe_program(capture, draw, false);
    const PairPrograms programs(vs, ps, draw);
    const auto vertex = vertex_request(programs, draw, {}, {});
    const auto fragment = fragment_request(programs, draw, {});
    if (fragment.shader.stage != ShaderStage::Fragment ||
        fragment.context.floatMode != ShaderFloatMode{0x3c,false,true,true})
        throw std::runtime_error("wrong_fragment_request");
    if (vertex.shader.stage != ShaderStage::Vertex || vertex.context.floatMode != expected)
        throw std::runtime_error("wrong_vertex_request");
}
}

int main() try {
    auto h = header(0x10000, 0x30000, true);
    check(h, primitive, {0xa5,true,false,true});
    auto reversed = h;
    put(reversed, table+20, 0);
    put(reversed, table+28, 0x008ff000);
    check(reversed, 0x008ff000, {0xff,false,true,false});
    auto only = h;
    // Non-indexed user counts come from draw RSRC2. No header RSRC2 is required.
    only.bytes[92] = 3;
    put(only, table+16, 0x8a);
    put(only, table+20, pixel);
    check(only, pixel, {0x3c,false,true,false}); // bit 29 alone is not GS overflow
    put(only, table+20, 0);
    check(only, 0, {0,false,false,false});

    auto reject = [&](std::string_view reason, Resource input, std::optional<Word> live = primitive) {
        try {
            check(input, live, {0xa5,true,false,true});
        } catch (const Error& e) {
            if (reason == e.reason) return;
            throw;
        } catch (const std::runtime_error& e) {
            if (reason == e.what()) return;
            throw;
        }
        throw std::runtime_error("expected rejection: " + std::string(reason));
    };
    reject("missing_draw_primitive_rsrc1", h, std::nullopt);
    reject("mismatched_primitive_rsrc1", h, primitive ^ 1);
    reject("mismatched_primitive_rsrc1", h, pixel);
    auto missing = h;
    missing.bytes[92] = 3; // only PS RSRC1 remains
    reject("missing_primitive_rsrc1", missing);
    auto duplicate = h;
    put(duplicate, table+16, 0x8a);
    reject("ambiguous_primitive_rsrc1", duplicate);
    put(duplicate, table+20, primitive);
    reject("ambiguous_primitive_rsrc1", duplicate);
    auto malformed = h;
    malformed.bytes[92] = 29; // only 28 pairs fit
    reject("missing_primitive_header", malformed);
    put(malformed, 32, 0);
    malformed.bytes[92] = 4;
    reject("missing_primitive_header", malformed);
    auto wrong = h;
    wrong.bytes[90] = 1;
    reject("missing_primitive_header", wrong);
    wrong = h;
    put(wrong, table+4, 0x301);
    reject("missing_primitive_header", wrong);
    return 0;
} catch (const Error& e) {
    std::fprintf(stderr, "%s\n", e.reason);
    return 1;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
