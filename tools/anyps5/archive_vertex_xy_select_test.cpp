// Standalone CPU control. Compile with archive_bindings_test's includes and frontend.
#include "archive_vertex.hpp"

namespace {
using namespace archive_graphics;
using Code = std::vector<uint32_t>;
constexpr unsigned lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
const Code body{
    0xf4000e12,0xfa000000,lgkm,  // s56 supplies index, control field and bias
    0x93b4ff38,0xc000e,0x876b9f38,0x8f6a846b,
    0xf4080611,0xd4000000,lgkm,  // s[24:27] from s[34:35] + 16 * index
    0x93b0ff38,0x70007,0xbeea03ff,0x4dfac,
    0xbe8e0380,0x7e080305,
    0xbf068030,0x1e36080e,0x851b6a1b,0x20380af2,
    0xe0042000,0x34060408,vm,0x7e100304};

MetalStage lower(const Code& ops) {
    Code code{0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
              0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1};
    code.insert(code.end(),ops.begin(),ops.end());
    code.insert(code.end(),{0xf80008cf,0x08050805,0xbf810000});
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),{});
}

void require(bool ok) {
    if (!ok) throw std::runtime_error("incorrect selected XY view");
}

void reject(const Code& ops, unsigned index) {
    try { (void)lower(ops); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(56+4*index) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted invalid XY sequence");
}

void rebind() {
    const auto stage = lower(body);
    require(stage.reads.size() == 2 && stage.buffers.size() == 1);
    const auto& xy = stage.buffers.front();
    require(xy.typed == TypedFormat::none && xy.formatted_words == 2 && xy.extent == 8 &&
            !xy.formatted_offset && xy.descriptor.computed.size() == 4 && xy.base_offset);
    require(stage.source.contains("inst < shape0.y ? data0[inst * shape0.x + 1u] : 0u"));
    std::array<uint32_t,30> users{};
    users[28] = 0x1000;
    users[26] = 0x2000;
    std::array<uint32_t,1> field{};
    std::array<uint32_t,8> table{0x3000,16u<<16,2,0x4dfac,0x4000,20u<<16,2,0};
    std::array<uint32_t,8> first{};
    std::array<uint32_t,10> second{};
    auto bytes = [](const auto& data) {
        return std::span{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)};
    };
    ps5::gpu::Snapshot memory[]{{0x1000,bytes(field)},{0x2000,bytes(table)},
                                 {0x3000,bytes(first)},{0x4000,bytes(second)}};
    auto resolve = [&] {
        auto bindings = archive_graphics::bind(stage.reads,users,memory);
        auto words = descriptor<4>(xy.descriptor,stage.reads,bindings,users);
        return indexed_view(xy,words,memory,stage.reads,bindings,users);
    };
    auto invalid = [&](std::string_view reason) {
        try { (void)resolve(); }
        catch (const ps5::gpu::Error& e) { require(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid XY rebind");
    };
    require(resolve().address == 0x3000);
    field[0] = 1 | (4u<<14);
    invalid("unsupported_buffer_control");
    field[0] |= 1u<<7;
    require(resolve().address == 0x4004 && resolve().stride == 20);
    field[0] += 4u<<14;
    invalid("buffer_bounds"); // XY fits but the full format crosses the record
    field[0] = 0;
    memory[2].data = bytes(first).first(28);
    invalid("missing_range");
}

void schedule() {
    for (auto [n,bits] : {std::pair{16,0xbf068130u}, {17,0x1e34080eu}, {19,0x20380af3u},
                          {20,0xe0042004u}, {21,0x34060405u}}) {
        auto bad = body;
        bad[n] = bits;
        reject(bad,20);
    }
    // Two older issues retire at VM_CNT(2) and (1). Neither releases XY.
    auto ops = body;
    ops.insert(ops.begin()+16,{0xe0042000,0x80020905,0xe0042000,0x80020b05});
    ops.resize(26);
    ops.insert(ops.end(),{vm+2,0x7e200309,vm+1,0x7e20030b,vm,0x7e100304});
    (void)lower(ops);
    for (unsigned n : {27,29}) for (unsigned reg : {4,5}) {
        auto bad = ops;
        bad[n] = 0x7e200300 | reg;
        reject(bad,n);
    }
}
}

int main() {
    rebind();
    schedule();
}
