#include "scoped_feedback_vertex.hpp"
#include "scoped_offscreen_quad.hpp"
#include "scoped_scissors.hpp"

#include <iostream>
#include <string_view>
#include <vector>

namespace {
using namespace ps5::runtime::live_profile;
using Bank = std::map<uint32_t,uint32_t>;
constexpr uint64_t target = 0x121234000000ull;
constexpr uint64_t indices = 0x110000, uniforms = 0x100120000ull;
constexpr uint64_t table = 0x200130000ull, metadata = 0x300140000ull, vertices = 0x400150000ull;

// Build a synthetic export block. Issue X before Y and vary MAD routing,
// with an all-counters wait before each pair of attribute reads.
void vertex_exports() {
    using W = uint32_t;
    std::vector<W> words;
    auto mad = [&](W dst, W x, W y, W z) {
        words.push_back(0xd5410000 | dst);
        words.push_back(x | (y << 9) | (z << 18));
    };
    auto affine = [&](W dst, W scale, W norm) {
        words.push_back(0xbf8c0000);
        for (W i : {0u,1u}) mad(dst+i, scale+i, 256+dst+i, scale+2+i);
        for (W i : {1u,0u})
            words.push_back(0x10000000 | ((dst+i) << 17) | ((dst+i) << 9) | (norm+i));
    };
    affine(2, 0, 16);
    for (W i : {2u,3u}) mad(i, 256+i, 0xf4, 0xf3);
    words.insert(words.end(), {0x7e0602f9, 0x00160603, 0xf80008cf, 0x07060302});
    affine(0, 4, 18);
    words.insert(words.end(), {0xf800020f, 0x04040100, 0xbf810000, 0xdeadbeef});
    auto run = [&] {
        const std::span bytes(reinterpret_cast<const uint8_t*>(words.data()), words.size()*sizeof(W));
        feedback_vertex_detail::Reader(bytes).outputs();
    };
    auto rejects = [](auto test) {
        try { test(); }
        catch (const std::runtime_error&) { return; }
        throw std::logic_error("accepted invalid vertex shader");
    };
    run();
    words.pop_back(); // No allocation tail required.
    run();
    for (auto& word : words) {
        word ^= 1;
        rejects(run);
        word ^= 1;
    }
    words.pop_back();
    rejects(run);
    rejects([] { validate_feedback_vertex({}); });
    rejects([] { validate_feedback_vertex(std::array<uint8_t,3>{}); });
    rejects([] { validate_feedback_vertex(std::array<uint8_t,16>{}); });
}

struct Fixture {
    Bank cx{
        {0xc,0},{0x8e,15},{0x8f,15},{0x94,0},
        {0x191,0},{0x1b3,32},{0x1b4,32},{0x1b6,1},{0x1b8,0x1000000},
        {0x1c2,1},{0x1c3,4},{0x1c4,0},{0x1c5,4},{0x1e0,0x20010001},
        {0x200,0},{0x201,0},{0x203,16},{0x204,0x1080000},{0x205,0x240},
        {0x207,0},{0x292,2},{0x2f8,0},{0x318,uint32_t(target >> 8)},
        {0x31b,0},{0x31c,0x40714},{0x31d,0},{0x31e,0x48},{0x31f,0},
        {0x321,0},{0x323,0},{0x324,0},{0x325,0},{0x390,uint32_t(target >> 40)},
        {0x398,0},{0x3a0,0},{0x3a8,0},{0x3b8,0x4dc00000}
    };
    Bank sh{
        {0xa,0x22c0141},{0xb,60},{0x8a,0x622c00c2},{0x8b,0x30010},
        {0x8c,uint32_t(uniforms)},{0x8d,0x100001},{0x8e,3},{0x8f,0x4dfac},
        {0x90,uint32_t(table)},{0x91,2},{0x92,uint32_t(metadata)},{0x93,3}
    };
    Bank uc{{0x242,4},{0x243,0x400},{0x24a,0},{0x262,0}};
    std::map<uint64_t,std::vector<uint8_t>> memory;
    ps5::gpu::DrawPacket index{.base=indices, .address=indices, .bytes=12, .capacity=6, .count=6, .width=2};
    uint32_t width = 128, height = 128;
    bool truncate = false;

    void put(uint64_t address, const auto& data) {
        auto& bytes = memory[address];
        bytes.resize(sizeof(data));
        std::memcpy(bytes.data(), &data, sizeof(data));
    }

    void resize(uint32_t x, uint32_t y) {
        width = x;
        height = y;
        cx[0x3b0] = ((x-1) << 14) | (y-1);
        cx[0xd] = cx[0x95] = (y << 16) | x;
        uint32_t reg = 0x10f;
        const float w = float(x), h = float(y);
        for (float v : {w/2,w/2,-h/2,h/2,1.f,0.f}) cx[reg++] = std::bit_cast<uint32_t>(v);
        put(uniforms, std::array<float,12>{w,h,0,0,1,1,0,0,1.f/w,1.f/h,1,1});
    }

    Fixture() {
        cx.insert(initial_scissors.begin(), initial_scissors.end());
        resize(128, 128);
        put(indices, std::array<uint16_t,6>{0,1,2,2,1,3});
        put(table, std::array<uint32_t,4>{uint32_t(vertices),0x200004,4,0x5204});
        put(metadata, std::array<uint32_t,2>{0x26e0,0x42020});
        uint64_t base = vertices;
        for (float y : {1.f,0.f}) for (float x : {1.f,0.f}) {
            put(base, std::array{x,y});
            put(base+16, std::array{x,y});
            base += 32;
        }
    }

    uint64_t validate() const {
        return validate_offscreen_quad(cx, sh, uc, index, [&](uint64_t address, size_t bytes) {
            // No readable padding between attributes. Require that each
            // fetch requests exactly its independent logical input.
            if (!memory.contains(address)) throw std::runtime_error("unowned_feedback_input");
            auto data = memory.at(address);
            if (bytes != data.size()) throw std::logic_error("unexpected read width");
            if (truncate && address == vertices + 112) data.pop_back();
            return data;
        }, width, height);
    }
};

// Independent V# slots, selector padding, different strides and offsets.
// The original slot and interleaved stream are deliberately absent.
void split(Fixture& f) {
    f.memory.erase(table);
    f.put(metadata, std::array<uint32_t,2>{
        0xf8000000u | (4u<<14) | (74u<<7) | (2u<<5) | 31u,
        (8u<<14) | (3u<<5) | 5u}); // format zero keeps the raw RG32F
    f.put(table+31*16, std::array<uint32_t,4>{0x1000,20u<<16,4,0x5204});
    f.put(table+5*16, std::array<uint32_t,4>{0x2000,16u<<16,4,0x4022c});
    for (unsigned i = 0; i < 4; ++i) {
        f.memory[0x1004+i*20] = f.memory.at(vertices+i*32);
        f.memory[0x2008+i*16] = f.memory.at(vertices+i*32+16);
        f.memory.erase(vertices+i*32);
        f.memory.erase(vertices+i*32+16);
    }
}

void reject(auto change) {
    Fixture fixture;
    change(fixture);
    try { fixture.validate(); }
    catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) == "unsupported_offscreen_quad") return;
        throw;
    }
    throw std::runtime_error("accepted invalid offscreen draw");
}
}

int main() try {
    vertex_exports();
    Fixture fixture;
    if (fixture.validate() != target) throw std::runtime_error("incorrect target address");
    fixture.cx[0x82] = fixture.cx[0x91] = 0x800080;
    if (fixture.validate() != target) throw std::runtime_error("exact scissor rejected");
    Fixture rect;
    rect.resize(256, 128);
    if (rect.validate() != target) throw std::runtime_error("wide target rejected");
    rect.resize(128, 512);
    if (rect.validate() != target) throw std::runtime_error("tall target rejected");
    reject([](Fixture& f) { f.resize(64, 128); });
    reject([](Fixture& f) { f.resize(384, 256); });
    reject([](Fixture& f) { f.resize(256, 128); f.width = 128; });
    reject([](Fixture& f) { f.resize(128, 256); f.height = 128; });
    reject([](Fixture& f) { f.resize(256, 128); f.cx[0x3b0] |= 1u << 28; });
    reject([](Fixture& f) { f.resize(256, 128); f.cx[0x82] = 0x800080; });
    reject([](Fixture& f) { f.resize(128, 256); f.cx[0x95] = 0x800080; });
    reject([](Fixture& f) { f.resize(256, 128); f.cx[0x10f] = std::bit_cast<uint32_t>(64.f); });
    reject([](Fixture& f) { f.resize(256, 128); f.index.address = target + 65536; });
    reject([](Fixture& f) { f.uc.erase(0x262); });
    reject([](Fixture& f) { f.sh.erase(0x8a); });
    reject([](Fixture& f) { f.uc[0x243] = 0x401; });
    reject([](Fixture& f) { f.cx[0x1e0] |= 1u << 30; });
    reject([](Fixture& f) { f.cx[0x81] |= 1; });
    reject([](Fixture& f) { f.cx[0x91] = 0x7f0080; });
    reject([](Fixture& f) { f.cx[0x111] ^= 1u << 31; });
    reject([](Fixture& f) { f.cx[0x3b8] |= 9u << 14; });
    reject([](Fixture& f) { f.cx[0x390] = 256; });
    reject([](Fixture& f) { f.cx[0x390] = 255; f.cx[0x318] = UINT32_MAX; });
    for (auto width : {1u, 2u, 4u}) {
        Fixture f;
        f.uc[0x243] = width == 1 ? 0x402 : width == 2 ? 0x400 : 0x401;
        f.index = {.base=indices, .address=indices+width, .bytes=6*width,
                   .capacity=7, .first=1, .count=6, .width=width};
        auto& selected = f.memory[f.index.address];
        for (uint32_t v : {0,1,2,2,1,3}) {
            const auto bytes = std::bit_cast<std::array<uint8_t,4>>(v);
            selected.insert(selected.end(),bytes.begin(),bytes.begin()+width);
        }
        if (f.validate() != target) throw std::runtime_error("selected quad rejected");
    }
    reject([](Fixture& f) { f.index.address = target - 2; });
    reject([](Fixture& f) { f.index.count = 3; f.index.bytes = 6; });
    reject([](Fixture& f) { f.index.instances = 2; });
    reject([](Fixture& f) { f.index.bytes = 11; });
    reject([](Fixture& f) { f.memory.at(indices)[10] = 2; });
    reject([](Fixture& f) { f.memory.at(uniforms)[32] ^= 1; });
    Fixture separate;
    split(separate);
    if (separate.validate() != target) throw std::runtime_error("split attributes rejected");
    Fixture interleaved;
    interleaved.put(metadata, std::array<uint32_t,2>{0x2027,0x42027});
    interleaved.memory[table+7*16] = interleaved.memory.at(table);
    interleaved.memory.erase(table);
    if (interleaved.validate() != target) throw std::runtime_error("alternate V# rejected");
    try {
        interleaved.memory.at(metadata)[4] ^= 1;
        interleaved.validate();
        throw std::logic_error("read missing descriptor");
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "unowned_feedback_input") throw;
    }
    for (unsigned i = 0; i < 4; ++i) {
        reject([i](Fixture& f) { split(f); f.memory.at(0x1004+i*20)[0] ^= 1; });
        reject([i](Fixture& f) { split(f); f.memory.at(0x2008+i*16)[4] ^= 1; });
    }
    for (unsigned i : {3u,7u})
        reject([i](Fixture& f) { f.memory.at(metadata)[i] |= 4; });
    reject([](Fixture& f) { f.memory.at(metadata)[0] ^= 32; }); // wrong selectors
    reject([](Fixture& f) { f.put(metadata, std::array<uint32_t,2>{(27u<<7)|32u,0x42020}); });
    reject([](Fixture& f) { split(f); f.memory.at(table+5*16)[8] = 3; });
    reject([](Fixture& f) { split(f); f.memory.at(table+31*16)[6] = 12; });
    reject([](Fixture& f) { split(f); f.memory.at(table+5*16)[15] = 1; });
    reject([](Fixture& f) { split(f); f.memory.at(metadata)[5] |= 0x40; });
    reject([](Fixture& f) { f.sh[0x90] = f.sh[0x91] = 0; });
    reject([](Fixture& f) { split(f); f.sh[0x90] = 0xfffffff0; f.sh[0x91] = 65535; });
    reject([](Fixture& f) { split(f); f.sh[0x90] = uint32_t(target)-31*16; f.sh[0x91] = target>>32; });
    reject([](Fixture& f) { f.put(table, std::array<uint32_t,4>{0xfffffff0,0x20ffff,4,0x5204}); });
    reject([](Fixture& f) { f.put(table, std::array<uint32_t,4>{uint32_t(target),0x200000 | uint32_t(target>>32),4,0x5204}); });
    reject([](Fixture& f) { f.memory.at(table)[8] = 3; });
    reject([](Fixture& f) { f.memory.at(vertices+32)[0] ^= 1; });
    reject([](Fixture& f) { f.memory.at(vertices+112)[0] ^= 1; });
    reject([](Fixture& f) { f.truncate = true; });
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
