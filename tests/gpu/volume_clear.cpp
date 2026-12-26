#include "../../experiments/gpu/volume_clear.hpp"
#include "gpu/guest_surface_write.hpp"
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("volume clear assertion");
}
void reject(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid volume clear");
}

std::vector<Word> kernel() {
    std::vector<Word> out{0xbfa00001};
    for (Word i = 0; i < 3; ++i) {
        out.push_back(0xd7460004 + i); // v_lshl_add_u32
        out.push_back((10+i) + (130<<9) + ((256+i)<<18));
    }
    for (Word i = 0; i < 4; ++i) out.push_back(0x7e000280 + i*0x20000);
    for (Word i = 0; i < 3; ++i) {
        out.push_back(0xf40c0304 + i*0x200); // s_load_dwordx8
        out.push_back(0xfa000000 + i*32);
    }
    for (Word s : {0,12,20,28}) {
        if (s == 12) out.push_back(0xbf8cc07f);
        out.push_back(0xf0200f10); // image_store 3D, all components
        out.push_back((s<<14) + 4);
    }
    out.push_back(0xbf810000);
    return out;
}

constexpr Address color = 0x10000010000ull, keys = 0x20000001000ull, pointer = 0x30000000008ull;
using Image = std::array<Word,8>;
Image image(Address base, Address meta) {
    return {Word(base >> 8),0xc4700000u | Word(base >> 40),0xfc00f,0xa1b00fac,
            63,0x700000,0x6b0000u | (Word(meta >> 8) << 24),Word(meta >> 16)};
}

struct Fixture {
    std::vector<Word> code = kernel();
    std::array<Word,10> user{};
    std::array<Image,3> descriptors{};
    std::array<Word,5> dispatch{0xc0031500,16,16,16,0x41};
    std::array<Word,3> threads{4,4,4};
    Word r1 = 0x402c0101, r2 = 0x1394;
    Fixture() {
        std::ranges::copy(image(color,keys),user.begin());
        set_pointer(pointer);
        for (size_t i = 1; i <= 3; ++i)
            descriptors[i-1] = image(color+i*0x400000,keys+i*0x4000);
    }
    void set_pointer(Address a) { user[8] = Word(a); user[9] = Word(a>>32); }
    BufferRange table() const { return volume_clear_table(code,user,r1,r2,threads,dispatch); }
    std::span<const uint8_t> data() const {
        return {reinterpret_cast<const uint8_t*>(descriptors.data()),sizeof(descriptors)};
    }
    auto targets() const { return volume_clear_targets(user,data()); }
};

void recognition() {
    Fixture f;
    const auto table = f.table();
    check(table.address == pointer && table.bytes == 96 && volume_clear_kernel(f.code));
    for (size_t i = 0; i < f.code.size(); ++i) {
        check(!volume_clear_kernel(std::span(f.code).first(i)));
        f.code[i] ^= 1;
        reject("unsupported_volume_clear_kernel",[&]{ f.table(); });
        f.code[i] ^= 1;
    }
    f.code.push_back(0);
    check(volume_clear_kernel(f.code));
    for (Word* value : {&f.threads[0],&f.threads[1],&f.threads[2],&f.dispatch[0],
                        &f.dispatch[1],&f.dispatch[2],&f.dispatch[3],&f.dispatch[4],&f.r1,&f.r2}) {
        ++*value;
        reject("unsupported_volume_clear_grid",[&]{ f.table(); });
        --*value;
    }
    reject("missing_compute_user_data",[&] {
        volume_clear_table(f.code,std::span(f.user).first(9),f.r1,f.r2,f.threads,f.dispatch);
    });
    reject("invalid_volume_clear_table",[&]{ volume_clear_targets(f.user,f.data().first(95)); });
    f.set_pointer(0);
    reject("invalid_volume_clear_table",[&]{ f.table(); });
    f.set_pointer(pointer+1);
    reject("invalid_volume_clear_table",[&]{ f.table(); });
    f.set_pointer((Address{1}<<48)-92);
    reject("buffer_overflow",[&]{ f.table(); });
    f.set_pointer(color-92);
    reject("volume_clear_alias",[&]{ f.table(); });
    f.set_pointer(keys+0x4000);
    reject("volume_clear_alias",[&]{ f.targets(); });
}

void destinations() {
    Fixture f;
    const auto targets = f.targets();
    for (size_t i = 0; i < targets.size(); ++i) {
        check(targets[i].color.address == color + i*0x400000 && targets[i].color.bytes == 0x400000);
        check(targets[i].keys.address == keys + i*0x4000 && targets[i].keys.bytes == 0x4000);
    }
    f.user[4] = 31;
    reject("unsupported_volume_clear_target",[&]{ f.table(); });
    for (size_t i = 0; i < 3; ++i) {
        for (size_t j : {1,2,3,4,5,6}) {
            Fixture bad;
            bad.descriptors[i][j] ^= j == 1 ? 1u << 20 : 1u;
            reject("unsupported_volume_clear_target",[&]{ bad.targets(); });
        }
        Fixture bad;
        bad.descriptors[i][0]++;
        reject("invalid_volume_clear_range",[&]{ bad.targets(); });
        bad.descriptors[i] = image(color + 65536, keys + 0x10000);
        reject("volume_clear_alias",[&]{ bad.targets(); });
        bad.descriptors[i] = image(color + 0x2000000,keys);
        reject("volume_clear_alias",[&]{ bad.targets(); });
        bad.descriptors[i] = image(color + 0x2000000,color + 4096);
        reject("volume_clear_alias",[&]{ bad.targets(); });
    }
}

void materialization() {
    auto target = Fixture{}.targets()[0];
    size_t rows = 0;
    volume_clear_rows(target,[&](BufferRange row) {
        check(row.address == color + rows*65536 && row.bytes == 32768);
        ++rows;
    });
    check(rows == 64);
    auto invalid = target;
    invalid.keys.address = color;
    reject("volume_clear_alias",[&]{ volume_clear_rows(invalid,[&](BufferRange){ ++rows; }); });
    check(rows == 64);
    std::vector<uint8_t> prior(target.color.bytes,0xa5);
    const auto writes = volume_clear_materialize(target,{color,prior});
    check(writes[0].address == color && writes[0].bytes.size() == prior.size());
    check(writes[1].address == keys && writes[1].bytes.size() == target.keys.bytes &&
          std::ranges::all_of(writes[1].bytes,[](auto v){ return v == 0xff; }));
    // Compare with the independent coordinate equation, including layer XOR.
    auto expected = prior;
    const auto surface = color_tiles(color,64,64,TiledPixelFormat::rgba16_float);
    for (Word z = 0; z < 64; ++z) {
        const Word mask = ((z&1)<<11) | ((z&2)<<9) | ((z&4)<<7) | ((z&8)<<5);
        for (Word y = 0; y < 64; ++y)
            for (Word x = 0; x < 64; ++x) {
                const auto offset = z*surface.size + (guest_surface_offset(surface,x,y)^mask);
                std::fill_n(expected.data()+offset,8,0);
            }
    }
    check(expected == writes[0].bytes && std::ranges::count(expected,0) == 0x200000);
    check(std::ranges::all_of(prior,[](auto b){ return b == 0xa5; }));
    reject("invalid_volume_clear_snapshot",[&]{ volume_clear_materialize(target,{color+1,prior}); });
    prior.pop_back();
    reject("invalid_volume_clear_snapshot",[&]{ volume_clear_materialize(target,{color,prior}); });
}
}

int main() {
    recognition();
    destinations();
    materialization();
}
