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

struct Fixture {
    Bank cx{
        {0xc,0},{0xd,0x800080},{0x8e,15},{0x8f,15},{0x94,0},{0x95,0x800080},
        {0x191,0},{0x1b3,32},{0x1b4,32},{0x1b6,1},{0x1b8,0x1000000},
        {0x1c2,1},{0x1c3,4},{0x1c4,0},{0x1c5,4},{0x1e0,0x20010001},
        {0x200,0},{0x201,0},{0x203,16},{0x204,0x1080000},{0x205,0x240},
        {0x207,0},{0x292,2},{0x2f8,0},{0x318,uint32_t(target >> 8)},
        {0x31b,0},{0x31c,0x40714},{0x31d,0},{0x31e,0x48},{0x31f,0},
        {0x321,0},{0x323,0},{0x324,0},{0x325,0},{0x390,uint32_t(target >> 40)},
        {0x398,0},{0x3a0,0},{0x3a8,0},{0x3b0,0x1fc07f},{0x3b8,0x4dc00000}
    };
    Bank sh{
        {0xa,0x22c0141},{0xb,60},{0x8a,0x622c00c2},{0x8b,0x30010},
        {0x8c,uint32_t(uniforms)},{0x8d,0x100001},{0x8e,3},{0x8f,0x4dfac},
        {0x90,uint32_t(table)},{0x91,2},{0x92,uint32_t(metadata)},{0x93,3}
    };
    Bank uc{{0x242,4},{0x243,0x400},{0x24a,0},{0x262,0}};
    std::map<uint64_t,std::vector<uint8_t>> memory;
    ps5::gpu::DrawPacket index{.base=indices, .address=indices, .bytes=12, .capacity=6, .count=6, .width=2};
    bool truncate = false;

    void put(uint64_t address, const auto& data) {
        auto& bytes = memory[address];
        bytes.resize(sizeof(data));
        std::memcpy(bytes.data(), &data, sizeof(data));
    }

    Fixture() {
        cx.insert(initial_scissors.begin(), initial_scissors.end());
        uint32_t reg = 0x10f;
        for (float v : {64.f,64.f,-64.f,64.f,1.f,0.f}) cx[reg++] = std::bit_cast<uint32_t>(v);
        put(indices, std::array<uint16_t,6>{0,1,2,2,1,3});
        put(uniforms, std::array<float,12>{128,128,0,0,1,1,0,0,1.f/128,1.f/128,1,1});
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
            auto data = memory.at(address);
            if (bytes != data.size()) throw std::logic_error("unexpected read width");
            if (truncate && address == vertices + 112) data.pop_back();
            return data;
        });
    }
};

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
    Fixture fixture;
    if (fixture.validate() != target) throw std::runtime_error("incorrect target address");
    fixture.cx[0x82] = fixture.cx[0x91] = 0x800080;
    if (fixture.validate() != target) throw std::runtime_error("exact scissor rejected");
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
    reject([](Fixture& f) { f.memory.at(metadata)[4] ^= 1; });
    reject([](Fixture& f) { f.memory.at(table)[8] = 3; });
    reject([](Fixture& f) { f.memory.at(vertices+32)[0] ^= 1; });
    reject([](Fixture& f) { f.memory.at(vertices+112)[0] ^= 1; });
    reject([](Fixture& f) { f.truncate = true; });
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
