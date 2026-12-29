#pragma once

// Label the two source registers with bytes 1..32 and 33..64. Zero is
// reserved for clearing. Compute each expected byte without NEON helpers.
void check_permutations() {
    static constexpr auto align = []<size_t... I>(std::index_sequence<I...>) {
        return std::array<decltype(&fp::vpalignr<0>), sizeof...(I)>{&fp::vpalignr<I>...};
    }(std::make_index_sequence<256>{});

    auto exercise = [&]<bool Wide>(uint8_t control, unsigned dst) {
        constexpr unsigned width = Wide ? 32 : 16;
        auto check_bytes = [&](const char* name, auto run, auto expected) {
            Model m;
            auto byte = [&](unsigned reg, unsigned i) -> uint8_t& {
                return (i < 16 ? m.xmm : m.high)[16*reg + i%16];
            };
            for (unsigned i = 0; i < 32; ++i) {
                byte(1, i) = 1 + i;
                byte(2, i) = 33 + i;
            }
            run(m);
            if (m.modified != (1u << dst)) throw std::runtime_error(name);
            for (unsigned i = 0; i < 32; ++i)
                if (byte(dst, i) != (i < width ? expected(i) : 0)) throw std::runtime_error(name);
        };
        auto blend = [&]<unsigned Bits>() {
            check_bytes("blend selector", [&](Model& m) {
                fp::blend_imm<Wide, Bits>(m, dst, 1, 2, control);
            }, [&](unsigned i) {
                const auto bit = (i / (Bits/8)) % 8;
                return i + ((control >> bit) & 1 ? 33 : 1);
            });
        };
        blend.template operator()<16>();
        blend.template operator()<32>();
        blend.template operator()<64>();

        auto shuffle = [&]<bool High>() {
            check_bytes("word selector", [&](Model& m) {
                fp::shuffle_words<Wide, High>(m, dst, 2, control);
            }, [&](unsigned i) {
                if (bool(i & 8) != High) return 33 + i;
                const auto word = (control >> (i & 6)) & 3;
                return 33 + (i & ~7u) + 2*word + i%2;
            });
        };
        shuffle.template operator()<false>();
        shuffle.template operator()<true>();
        check_bytes("align selector", [&](Model& m) {
            fp::packed_binary<Wide>(m, dst, 1, 2, align[control]);
        }, [&](unsigned i) {
            const auto position = i%16 + control;
            if (position >= 32) return 0u;
            return (i & 16) + (position < 16 ? 33 + position : 1 + position - 16);
        });
        // VPERMILPS uses the second source as indices within each half.
        // VPERMD/PS use the first source and can address the opposite half.
        auto indices = [&](Model& m, unsigned reg) {
            for (unsigned i = 0; i < width; i += 4)
                (i < 16 ? m.xmm : m.high)[16*reg + i%16] = uint8_t(control + i/4);
        };
        check_bytes("lane-local index", [&](Model& m) {
            indices(m, 2);
            fp::packed_binary<Wide>(m, dst, 1, 2, fp::vpermilps);
        }, [&](unsigned i) {
            return 1 + (i & 16) + 4*((control + i/4) % 4) + i%4;
        });
        if constexpr (Wide) {
            // These two operations have no immediate. Check both destination
            // aliases once, with a different byte label in every dword.
            if (control == 0) {
                check_bytes("VMOVSLDUP", [&](Model& m) {
                    fp::shuffle<true, false, true, 0xa0>(m, dst, 0, 2);
                }, [](unsigned i) { return 33 + (i & ~4u); });
                check_bytes("VUNPCKHPS m256", [&](Model& m) {
                    for (unsigned i = 0; i < 32; ++i) m.bytes[1+i] = 65 + i;
                    fp::neon_binary<true, detail::VectorKind::unpack_high>(m, dst, 1, m.bytes.data()+1);
                }, [](unsigned i) {
                    const unsigned word = 2 + (i%16)/8;
                    return (i & 4 ? 65 : 1) + (i & 16) + 4*word + i%4;
                });
            }
            check_bytes("cross-lane index", [&](Model& m) {
                indices(m, 1);
                fp::vpermd(m, dst, 1, 2);
            }, [&](unsigned i) {
                return 33 + 4*((control + i/4) % 8) + i%4;
            });
            check_bytes("qword selector", [&](Model& m) {
                fp::vpermq(m, dst, 2, control);
            }, [&](unsigned i) {
                return 33 + 8*((control >> (2*(i/8))) & 3) + i%8;
            });
            check_bytes("half selector", [&](Model& m) {
                fp::vperm2i128(m, dst, 1, 2, control);
            }, [&](unsigned i) {
                const auto nibble = control >> (4*(i/16));
                return nibble & 8 ? 0u : 1 + 16*(nibble & 3) + i%16;
            });
        }
    };
    for (unsigned control = 0; control < 256; ++control)
        for (unsigned dst : {1u, 2u}) {
            exercise.template operator()<false>(control, dst);
            exercise.template operator()<true>(control, dst);
        }
}
