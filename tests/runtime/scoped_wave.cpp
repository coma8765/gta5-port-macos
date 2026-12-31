#include "scoped_wave.hpp"

using ps5::runtime::live_profile::ScopedWave;
using U = uint32_t;
using Triple = std::array<U,3>;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("wave test failed");
}
static void reject(auto test, std::string_view expected = "unsupported_scoped_wave") {
    try { test(); }
    catch (const std::runtime_error& error) { check(error.what() == expected); return; }
    throw std::runtime_error("expected wave rejection");
}
static auto no_access = [](auto...) { throw std::runtime_error("unexpected access"); };
static U bits(float value) { return std::bit_cast<U>(value); }

int main() {
    // Indexed FORMAT_XYZW has one address VGPR, four data VGPRs,
    // a four-SGPR descriptor and inline scalar offset zero.
    const auto invalid_store=[](U header,U args) {
        reject([&] { ScopedWave store(std::array<U,3>{header,args,0xbf810000}); });
    };
    invalid_store(0xe01c2001,0x80000100); // immediate displacement
    invalid_store(0xe01c3000,0x80000100); // OFFEN
    invalid_store(0xe01c2000,0x8000fd00); // fourth data register out of range
    invalid_store(0xe01c2000,0x801f0100); // descriptor out of range
    invalid_store(0xe01c2000,0x81000100); // nonzero scalar displacement
    invalid_store(0xe01c2000,0x80800100); // reserved field
    reject([] { ScopedWave store(std::array<U,1>{0xe01c2000}); });

    // The low half of VCC is zero, the high half is full. A VCCZ branch
    // must inspect both. The second conditional uses an independent SGPR pair.
    std::array<U,19> mask{
        0xf40c0200,0xfa000024,0xbf8cc07f,     // s[8:15] <- [s[0:1]+36]
        0x7e040d00,0x7c0604ff,0x42000000,     // v2 = float(lane), compare 32 <= v2
        0xbf86000b,0x020604f2,                // if zero skip to end, else select 1 or v2
        0x100806f9,0x26164603,                // -v3 * abs(v3), times two
        0x7c0c04f9,0x06868208,                // s[2:3] = s8 >= v2
        0xd5010005,0x000a0702,                // select v2 or v3
        0x7e0c02ff,0xabcdefab,                // literal
        0xf0200f08,0x00020300,0xbf810000};    // store v[3:6]
    std::array<U,8> user{0x4400,2,0,1};
    unsigned stores = 0;
    auto read = [](uint64_t address, std::span<U> target) {
        check(address == 0x200004424 && target.size() == 8);
        std::ranges::fill(target,bits(12));
    };
    ScopedWave wave(mask);
    check(wave.size() == 12);
    wave.run(user,{64,1,1},2,read,[&](bool store,auto descriptor,auto coords,U channels,auto payload) {
        check(store && descriptor[7] == bits(12) && coords.size() == 2 && coords[0] == stores &&
              coords[1] == 0 && channels == 15 && payload.size() == 4);
        const float x = stores++, y = x >= 32 ? x : 1;
        check(payload[0] == bits(y) && payload[1] == bits(-2*y*y) &&
              payload[2] == bits(x <= 12 ? y : x) && payload[3] == 0xabcdefab);
    });
    check(stores == 64);
    mask[5] = bits(64);
    ScopedWave(mask).run(user,{64,1,1},2,read,no_access);

    // Image load overwrites the address registers. Test sparse channel
    // selection, literal placement, accumulator alias, abs/negate and median.
    const U math[]{
        0xf0000508,0,0x7e040280,0x7e060280,
        0x40080300,0x40a00000,0x420a0300,0x40a00000,
        0xd51f0004,0x22020300,0x560a02f3,
        0xd5410106,0x84020101,0xd5570007,0x041a0300,
        0xf0200f10,0x00000401,0xbf810000};
    unsigned loads = 0;
    stores = 0;
    ScopedWave(math).run(user,{4,16,1},2,no_access,[&](bool store,auto,auto coords,U channels,auto data) {
        if (!store) {
            check(coords[0] == loads%4 && coords[1] == loads/4 && channels == 5 && data.size() == 2);
            ++loads;
            data[0] = bits(2); data[1] = bits(3);
        } else {
            check(coords.size() == 3 && coords[0] == bits(3) && channels == 15);
            check(data[0] == bits(7) && data[1] == bits(8) && data[2] == bits(4) && data[3] == bits(3));
            ++stores;
        }
    });
    check(loads == 64 && stores == 64);

    // v4 = (s3 << 2) + local_x. Roundtrip through log2 and exp2.
    const U unary[]{0xd7460004,0x04010403,0x7e0a0d04,0x7e0c4ef9,0x00260605,
        0x7e0e4b06,0x7e0c5507,0x7e0a5d07,0xf0200f10,0x00000400,0xbf810000};
    stores = 0;
    ScopedWave(unary).run(user,{1,8,8},3,no_access,[&](bool store,auto,auto coords,U,auto data) {
        check(store && coords[1] == stores%8 && coords[2] == stores/8);
        check(data[0] == 4 && data[1] == bits(.5f) && data[2] == bits(.25f) && data[3] == bits(4));
        ++stores;
    });
    check(stores == 64);

    // In-place exp2 and log2. Reuse must be bitwise, including NaN
    // payloads, and independent of the thread group's actual geometry.
    const U special[]{0xf0000308,0x200,0x7e044b02,0x7e064f03,0xf0200308,0x200,0xbf810000};
    const ScopedWave transforms(special);
    constexpr U samples[]{0,0x80000000,0x7f800000,0xff800000,
                          0x7fc34567,0xffc45678,0x7f812345,0x3fa00000};
    for (unsigned pattern = 0; pattern < 4; ++pattern) {
        unsigned seen = 0;
        transforms.run(user,{16,4,1},2,no_access,[&](bool store,auto,auto coords,U,auto data) {
            const unsigned lane = coords[1]*16 + coords[0];
            U sample = samples[pattern == 1 ? lane/8 : lane%8];
            if (pattern == 2) sample = bits(0.25f*(lane+1));
            if (pattern == 3 && lane == 63) sample = bits(2);
            if (!store) {
                data[0] = data[1] = sample;
                return;
            }
            const auto value = std::bit_cast<float>(sample);
            check(data[0] == bits(std::exp2(value)) && data[1] == bits(std::log2(value)));
            ++seen;
        });
        check(seen == 64);
    }

    auto run = [&](std::initializer_list<U> code) {
        ScopedWave(code).run(user,{8,8,1},2,no_access,no_access);
    };
    run({0xbe820387,0xbf078702,0xbf840001,0x7e0003ff,0xbf810000});
    reject([&]{ run({0xbf820001,0x7e0002ff,0,0xbf810000}); }); // branch to literal
    reject([&]{ run({0xbf82ffff,0xbf810000}); });
    reject([&]{ run({0xbf820004,0xbf810000}); });
    reject([&]{ run({0x7e0002ff}); });
    reject([&]{ run({0xbf8c0000}); });
    reject([&]{ run({0xffffffff,0xbf810000}); });
    reject([&]{ run({0xf0200f10,0x0000fe00,0xbf810000}); });
    reject([&]{ run({0xbf840000,0xbf810000}); });
    reject([&]{ run({0x7e0003ff,0xbf810000}); }, "uninitialized_scoped_wave_register");
    reject([&]{ run({0xbf860000,0xbf810000}); }, "uninitialized_scoped_wave_register");
    reject([&]{ run({0xf4000000,0xfa000004,0xbf810000}); }, "unexpected access");
    reject([&]{ wave.run(user,{8,4,1},2,no_access,no_access); });
    const U negative[]{0xf4000000,0xfa1ffffc,0xbf810000};
    ScopedWave(negative).run(user,{8,8,1},2,[](uint64_t at, std::span<U> out) {
        check(at == 0x2000043fc && out.size() == 1);
        out[0] = 0;
    },no_access);
    user[0] = user[1] = 0;
    reject([&]{ ScopedWave(negative).run(user,{8,8,1},2,no_access,no_access); });
    user[0] = 0xfffffff0;
    user[1] = UINT32_MAX;
    reject([&]{ wave.run(user,{8,8,1},2,no_access,no_access); });
}
