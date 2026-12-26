#include "../../experiments/gpu/indexed_array_copy.hpp"

using namespace ps5::gpu;
namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("indexed array copy assertion");
}
void reject(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid indexed array copy");
}

void array_views() {
    namespace copy = indexed_array_copy_detail;
    constexpr Address src = 0x100000000ull, dst = 0x110000000ull;
    constexpr Address src_keys = 0x120000000ull, dst_keys = 0x121000000ull, cb = 0x130000000ull;
    std::array<Word,14> user{Word(src>>8),0xc2200000,0x3fc03f,0x91b003ac,0,0x700080,0x6b0000,
        Word(src_keys>>16),Word(cb),0x100001,3,0x4dfac,Word(cb+44),1};
    std::array<Word,19> args{0,0,0,0,0,0,0,0,256,256,1,Word(dst>>8),0xc2200000,
        0x3fc03f,0xd1b003ac,5,0x700080,0x6b0000,Word(dst_keys>>16)};
    auto prior = args;
    auto raw = [](const auto& a) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    std::vector<uint8_t> input(0x60000,0xa1), target(0x240000,0xb2);
    std::vector<uint8_t> in_keys(0x3000,0xab), out_keys(0x2400,0xff);
    // Only 0x600 source keys participate. Padding cannot decide the clear.
    std::fill_n(in_keys.begin(),0x600,0xff);
    const std::array original{Snapshot{cb,raw(prior)}};
    std::array current{Snapshot{cb,raw(args)},Snapshot{src,input},Snapshot{dst,target},
                       Snapshot{src_keys,in_keys},Snapshot{dst_keys,out_keys}};
    std::array<Word,3> grid{32,32,1};
    std::vector<BufferRange> reserved;
    auto resolve = [&]{ return copy::views(user,grid,original,current,reserved); };
    auto run = [&]{ return copy::materialize(resolve()); };

    // Unique markers in the first 4 KiB and the last block of mip zero.
    for (Word i = 0; i < 16; ++i) input[0x20000+i*256] = uint8_t(i+1);
    input.back() = 0xcc;
    constexpr std::array<Word,6> offsets{0,2048,1024,3072,512,2560};
    for (Word layer = 0; layer < 6; ++layer) {
        prior[2] = args[2] = layer;
        const auto writes = run();
        check(writes[0].address == dst && writes[1].address == dst_keys);
        check(writes[1].bytes == out_keys && writes[0].bytes.size() == target.size());
        const auto& color = writes[0].bytes;
        const size_t base = 0x60000*layer+0x20000;
        for (Word i = 0; i < 16; ++i)
            check(color[base+((i*256)^offsets[layer])] == i+1);
        check(color[base+(0x3ffff^offsets[layer])] == 0xcc);
        check(std::equal(color.begin(),color.begin()+base,target.begin()));
        check(std::equal(color.begin()+base+0x40000,color.end(),target.begin()+base+0x40000));
    }
    // ClearSingle expands each 256-byte block independently. Preserve all
    // untouched slices and mips even when their previous state is a clear.
    prior[2] = args[2] = 0;
    std::fill_n(in_keys.begin(),0x600,0x10);
    std::ranges::fill(out_keys,0);
    auto cleared = run();
    const auto& pixels = cleared[0].bytes;
    check(pixels[0x1ffff] == 0 && pixels[0x60000] == 0 && pixels.back() == 0);
    check(pixels[0x20000] == 1 && pixels[0x200fc] == 1 && pixels[0x201fc] == 2);
    check(std::ranges::all_of(cleared[1].bytes,[](uint8_t k){ return k == 0xff; }));
    std::fill_n(in_keys.begin(),0x600,0);
    std::ranges::fill(out_keys,0x10);
    target[0] = 0x55;
    auto preserved = run();
    check(preserved[0].bytes[252] == 0x55 && preserved[0].bytes[256] == 0xb2 &&
          preserved[0].bytes[0x20000] == 0 && preserved[0].bytes[0x5ffff] == 0);
    check(target[252] == 0xb2 && target[0x20000] == 0xb2 && out_keys[0] == 0x10);

    in_keys[1] = 0xff;
    // The initial extent proof can precede an ordered fill. Execution
    // must still reject a mixed code plane at the actual copy boundary.
    const auto layout = copy::layout(user,grid,original,current,reserved);
    check(layout.output.keys.address == dst_keys && layout.output.color.address == dst);
    reject("unsupported_indexed_array_keys",resolve);
    in_keys[1] = 0;
    std::ranges::fill(out_keys,0x20);
    reject("unsupported_indexed_array_keys",resolve);
    std::ranges::fill(out_keys,0xff);
    ++args[2];
    reject("changed_indexed_copy_input",resolve);
    prior[2] = args[2] = 6;
    reject("invalid_indexed_array_extent",resolve);
    prior[2] = args[2] = 0;
    ++grid[2];
    reject("invalid_indexed_array_extent",resolve);
    --grid[2];
    prior[5] = args[5] = 1;
    reject("invalid_indexed_array_extent",resolve);
    prior[5] = args[5] = 0;
    prior[15] = args[15] = 4;
    reject("unsupported_indexed_array_layout",resolve);
    prior[15] = args[15] = 5;
    for (Word low : {0u,1u,2u}) {
        user[1] = (low << 30) | (34u << 20);
        reject("unsupported_indexed_array_layout",resolve); // Width 253..255.
    }
    user[1] = 0xc2200000;
    prior[11] = args[11] = Word(dst>>8)+1;
    reject("unsupported_indexed_array_layout",resolve); // 256 B is not 64 KiB.
    prior[11] = args[11] = Word(dst>>8);
    user[7] = Word(dst_keys>>16);
    reject("indexed_copy_alias",resolve);
    user[7] = Word(src_keys>>16);
    reserved.push_back({dst_keys+0x23ff,4});
    reject("indexed_copy_alias",resolve);
    reserved.clear();
    for (size_t i = 1; i < current.size(); ++i) {
        const auto saved = current[i];
        current[i].data = saved.data.first((i == 3 ? 0x600 : saved.data.size())-1);
        reject("missing_range",resolve);
        current[i] = saved;
    }
}
}

int main() {
    array_views();
}
