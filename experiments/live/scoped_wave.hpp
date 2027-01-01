#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ps5::runtime::live_profile {

// Synchronous gfx10 wave64. All lanes stay enabled. Only forward branches
// to decoded instructions are admitted. Load callbacks complete in order.
class ScopedWave {
    using Word = uint32_t;
    enum Op {
        wait, end, jump, if_zero, if_vccz, scalar_move, scalar_ne, load, image_load, image_store, buffer_store,
        move, convert, exponential, logarithm, reciprocal, rsqrt, add, sub, reverse_sub,
        multiply, minimum, maximum, mad, fused, median, shift_add, select, le, ge, ne
    };
    static constexpr unsigned vcc = 106, vgpr = 256, literal = 255, lanes = 64, max_words = 16384;
    struct Instruction {
        Word pc{}, encoding{}, constant{}, target{};
        Op op{};
        unsigned dest{}, a{}, b{}, c{}, count{}, absolute{}, negate{}, scale{};
        bool clamp{};
    };
    std::vector<Instruction> program;

    static void trace(const Instruction& i, const char* phase) noexcept {
        const char* flag = std::getenv("PS5_TRACE_GPU_FAILURE");
        if (flag && std::string_view(flag) == "1")
            std::fprintf(stderr, "WAVE_FAILURE phase=%s dword=%u opcode=%08x\n", phase, i.pc, i.encoding);
    }
    static void require(bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_wave");
    }
    static bool sgprs(unsigned first, unsigned n) {
        return first + n <= 104 || (first >= vcc && first + n <= vcc + 2);
    }
    static bool valid_source(unsigned reg) {
        return reg >= vgpr || sgprs(reg,1) || (reg >= 128 && reg <= 208) ||
               (reg >= 240 && reg <= 248) || reg == literal;
    }
    static void decode(Instruction& i, auto&& next) {
        const Word w = i.encoding;
        const unsigned top = w >> 16;
        i.dest = (w >> 17) & 255;
        if (w == 0xbf810000) { i.op = end; return; }
        if (top == 0xbf8c || (w & 0xffffffc0) == 0xbfa00000) { i.op = wait; return; }
        if (top == 0xbf82 || top == 0xbf84 || top == 0xbf86) {
            require(!(w & 0x8000));
            i.op = top == 0xbf82 ? jump : top == 0xbf84 ? if_zero : if_vccz;
            i.target = i.pc + 1 + (w & 65535);
            return;
        }
        if ((w & 0xff80ff00) == 0xbe800300 || top == 0xbf07) {
            i.op = top == 0xbf07 ? scalar_ne : scalar_move;
            i.dest = (w >> 16) & 127;
            i.a = w & 255;
            if (i.op == scalar_ne) i.b = (w >> 8) & 255;
            else require(sgprs(i.dest,1));
        } else if ((w & 0xffe3e000) == 0xf4000000) {
            const unsigned code = (w >> 18) & 7;
            require(code <= 4);
            i.op = load;
            i.a = 2 * (w & 63);
            i.dest = (w >> 6) & 127;
            i.count = 1u << code;
            const Word offset = next();
            require((offset & 0xffe00003) == 0xfa000000 && sgprs(i.a,2) && sgprs(i.dest,i.count));
            i.constant = offset & 0x1fffff;
            return;
        } else if (w == 0xe01c2000) {
            // GFX1010 BUFFER_STORE_FORMAT_XYZW, IDXEN only. No offset,
            // modifiers, status return or extra address component.
            const auto args = next();
            i.op = buffer_store;
            i.a = args & 255;
            i.dest = (args >> 8) & 255;
            i.b = ((args >> 16) & 31) * 4;
            require((args & 0xffe00000u) == 0x80000000u && i.dest <= 252 && sgprs(i.b,4));
            return;
        } else if ((w & 0xffdff0e7) == 0xf0000000) {
            i.op = w & 0x200000 ? image_store : image_load;
            i.count = 1 + ((w >> 3) & 3);
            i.constant = (w >> 8) & 15;
            const Word args = next();
            i.a = args & 255;
            i.dest = (args >> 8) & 255;
            i.b = ((args >> 16) & 31) * 4;
            require(!(args >> 21) && (i.count == 2 || i.count == 3) && i.constant &&
                    i.a + i.count <= 256 && i.dest + std::popcount(i.constant) <= 256 && sgprs(i.b,8));
            return;
        } else if ((w >> 26) == 0x35) {
            i.dest = w & 255;
            const Word ext = next();
            i.a = ext & 511;
            i.b = (ext >> 9) & 511;
            i.c = (ext >> 18) & 511;
            require(!(w & 0x7800));
            i.absolute = (w >> 8) & 7;
            i.negate = ext >> 29;
            i.scale = (ext >> 27) & 3;
            i.clamp = w & 0x8000;
            switch (top) {
            case 0xd746: i.op = shift_add; break;
            case 0xd501:
                i.op = select;
                require(!(i.c & 1) && sgprs(i.c,2));
                break;
            case 0xd51f:
                i.op = mad;
                // Implicit accumulator, unused SRC2 encodes s0 or inline zero.
                require((!i.c || i.c == 128) && !((i.absolute | i.negate) & 4));
                i.c = vgpr + i.dest;
                break;
            case 0xd541: i.op = mad; break;
            case 0xd557: i.op = median; break;
            default: require(false);
            }
            if (i.op == shift_add || i.op == select)
                require(!(i.negate || i.absolute || i.scale || i.clamp));
        } else {
            require(!(w >> 31));
            const bool unary = w >> 25 == 63;
            const bool comparison = w >> 25 == 62;
            i.a = w & 511;
            i.b = vgpr + ((w >> 9) & 255);
            if (unary) {
                switch ((w >> 9) & 255) {
                case 1: i.op = move; break;
                case 6: i.op = convert; break;
                case 37: i.op = exponential; break;
                case 39: i.op = logarithm; break;
                case 42: i.op = reciprocal; break;
                case 46: i.op = rsqrt; break;
                default: require(false);
                }
                i.b = 128;
            } else if (comparison) {
                switch (i.dest) {
                case 3: i.op = le; break;
                case 6: i.op = ge; break;
                case 13: i.op = ne; break;
                default: require(false);
                }
                i.dest = vcc;
            } else {
                switch (w >> 25) {
                case 1: i.op = select; i.c = vcc; break;
                case 3: i.op = add; break;
                case 4: i.op = sub; break;
                case 5: i.op = reverse_sub; break;
                case 8: i.op = multiply; break;
                case 15: i.op = minimum; break;
                case 16: i.op = maximum; break;
                case 31: case 43:
                    i.op = (w >> 25) == 31 ? mad : fused;
                    i.c = vgpr + i.dest;
                    break;
                case 32: case 33:
                    require(i.a != literal && i.a != 249);
                    i.op = mad;
                    i.c = literal;
                    if ((w >> 25) == 32) std::swap(i.b,i.c);
                    break;
                default: require(false);
                }
            }
            if (i.a == 249) { // SDWA, full dword operands only.
                const Word e = next();
                require((e & 0x004f0000) == 0x00060000 && i.op != move &&
                        i.op != select && i.op != convert && i.op != mad && i.op != fused);
                i.a = (e & 255) + ((e & (1u << 23)) ? 0 : vgpr);
                if (unary) require(!(e >> 24));
                else {
                    require((e & 0x4f000000) == 0x06000000);
                    if (e >> 31) i.b -= vgpr;
                }
                require(i.a != literal && i.b != literal);
                i.absolute = ((e >> 21) & 1) | ((e >> 28) & 2);
                i.negate = ((e >> 20) & 1) | ((e >> 27) & 2);
                if (comparison) {
                    if (e & 0x8000) i.dest = (e >> 8) & 127;
                    else require(!(e & 0x7f00));
                    require(!(i.dest & 1) && sgprs(i.dest,2));
                } else {
                    require((e & 0x1f00) == 0x600);
                    i.scale = (e >> 14) & 3;
                    i.clamp = e & 0x2000;
                }
            }
        }
        require(valid_source(i.a) && valid_source(i.b) && valid_source(i.c));
        if (i.a == literal || i.b == literal || i.c == literal) i.constant = next();
    }

public:
    explicit ScopedWave(std::span<const Word> code) {
        require(!code.empty() && code.size() <= max_words);
        std::vector<unsigned> boundary(code.size(),max_words);
        unsigned pc = 0;
        auto next = [&] { require(pc < code.size()); return code[pc++]; };
        while (pc < code.size()) {
            boundary[pc] = program.size();
            auto& i = program.emplace_back();
            i.pc = pc;
            i.encoding = next();
            try { decode(i,next); }
            catch (...) { trace(i,"decode"); throw; }
            if (i.op == end) break;
        }
        require(program.back().op == end);
        for (auto& i : program) if (i.target) {
            if (i.target >= boundary.size() || boundary[i.target] == max_words) {
                trace(i,"branch");
                require(false);
            }
            i.target = boundary[i.target];
        }
    }
    size_t size() const { return program.size(); }

    // Each live SGPR can point to its original input word: row zero is
    // user data, rows 1..256 are checked SMEM reads. A zero tag denotes
    // a fixed value or a result whose inputs already had to match.
    struct Provenance {
        struct Address {
            unsigned low{}, high{}, displacement{};
            bool operator==(const Address&) const = default;
        };
        using Masks = std::array<uint16_t,257>;
        Masks consumed{};
        std::array<unsigned,108> tags{};
        Address address{};
        unsigned row{};
        bool ambiguous{};

        void begin(unsigned users) {
            tags.fill(0);
            for (unsigned n = 0; n < users; ++n) tags[n] = n+1;
        }
        void use(unsigned reg, unsigned count = 1) {
            for (unsigned n = reg; n < reg+count; ++n)
                if (const unsigned tag = tags[n]) consumed[(tag-1)/16] |= 1u << ((tag-1)%16);
        }
        void base(unsigned reg, unsigned displacement) {
            if (tags[reg] && tags[reg+1]) address = {tags[reg],tags[reg+1],displacement};
            else {
                // A mixed pair cannot be relocated as a single pointer.
                use(reg,2);
                address = {};
            }
        }
        void loaded(unsigned dest, unsigned count) {
            require(row && row < consumed.size());
            for (unsigned j = 0; j < count; ++j) tags[dest+j] = row*16+j+1;
        }
    };

    static uint64_t scalar_address(uint64_t base, unsigned displacement, unsigned count) {
        // SMEM uses a signed 21-bit byte displacement.
        const bool negative = displacement & 0x100000;
        const Word delta = negative ? 0x200000 - displacement : displacement;
        require(!(base % 4) && (negative ? base >= delta : base <= UINT64_MAX - delta));
        const uint64_t at = negative ? base - delta : base + delta;
        require(at && at <= UINT64_MAX - count*4);
        return at;
    }

    // Memory callbacks enforce ownership, extent, alias and rollback rules.
    // Initial scalar registers include the ABI's enabled workgroup IDs.
    template<class Buffer = std::nullptr_t>
    void run(std::span<const Word> initial, std::array<Word,3> threads, unsigned components,
             auto&& scalar, auto&& image, Provenance* inputs = nullptr, unsigned group_ids = 3,
             Buffer buffer = nullptr) const {
        if (inputs) {
            require((group_ids == 1 || group_ids == 3) && initial.size() >= group_ids &&
                    initial.size() - group_ids <= 16);
            inputs->begin(initial.size() - group_ids);
        }
        require(initial.size() <= 104 && components && components <= 3 &&
                std::ranges::all_of(threads, [](Word n) { return n && n <= lanes; }) &&
                threads[0]*threads[1]*threads[2] == lanes);
        using Row = std::array<Word,lanes>;
        std::array<Row,256> v;
        std::array<Word,108> s{};
        std::array<bool,256> v_set{};
        std::array<bool,108> s_set{};
        std::ranges::copy(initial,s.begin());
        std::fill_n(s_set.begin(),initial.size(),true);
        for (unsigned j = 0, stride = 1; j < components; stride *= threads[j++]) {
            v_set[j] = true;
            for (unsigned k = 0; k < lanes; ++k) v[j][k] = (k / stride) % threads[j];
        }
        auto ready = [](const auto& set, unsigned reg, unsigned count) {
            for (unsigned n = 0; n < count; ++n)
                if (!set[reg+n]) throw std::runtime_error("uninitialized_scoped_wave_register");
        };
        auto pair = [&](unsigned reg, bool address = false) {
            if (inputs && !address) inputs->use(reg,2);
            ready(s_set,reg,2);
            return s[reg] | (uint64_t(s[reg+1]) << 32);
        };
        auto immediate = [&](unsigned reg, Word constant) -> Word {
            if (reg == literal) return constant;
            if (reg >= 240) {
                constexpr float values[]{.5f,-.5f,1.f,-1.f,2.f,-2.f,4.f,-4.f,0.15915494309189535f};
                return std::bit_cast<Word>(values[reg-240]);
            }
            if (reg >= 128) return reg <= 192 ? reg-128 : 192-reg;
            ready(s_set,reg,1);
            if (inputs) inputs->use(reg);
            return s[reg];
        };
        bool scc = false, scc_set = false;
        unsigned pc = 0;
        try {
            while (pc < program.size()) {
                const auto& i = program[pc++];
                const unsigned d = i.dest;
                switch (i.op) {
                case end: return;
                case wait: continue;
                case jump: pc = i.target; continue;
                case if_zero:
                    require(scc_set);
                    if (!scc) pc = i.target;
                    continue;
                case if_vccz:
                    if (!pair(vcc)) pc = i.target;
                    continue;
                case scalar_ne:
                    scc = immediate(i.a,i.constant) != immediate(i.b,i.constant);
                    scc_set = true;
                    continue;
                case scalar_move:
                    s[d] = immediate(i.a,i.constant);
                    if (inputs) inputs->tags[d] = 0;
                    s_set[d] = true;
                    continue;
                case load: {
                    const auto at = scalar_address(pair(i.a,true),i.constant,i.count);
                    if (inputs) inputs->base(i.a,i.constant);
                    scalar(at,std::span(s).subspan(d,i.count));
                    if (inputs) inputs->loaded(d,i.count);
                    std::fill_n(s_set.begin()+d,i.count,true);
                    continue;
                }
                case buffer_store: {
                    if constexpr (std::is_same_v<Buffer,std::nullptr_t>) require(false);
                    else {
                        ready(s_set,i.b,4);
                        ready(v_set,i.a,1);
                        ready(v_set,d,4);
                        if (inputs) inputs->use(i.b,4);
                        const std::span<const Word,4> descriptor(s.data()+i.b,4);
                        for (unsigned k = 0; k < lanes; ++k)
                            buffer(descriptor,v[i.a][k],std::array<Word,4>{v[d][k],v[d+1][k],v[d+2][k],v[d+3][k]});
                    }
                    continue;
                }
                case image_load: case image_store: {
                    const bool store = i.op == image_store;
                    const unsigned count = std::popcount(i.constant);
                    ready(s_set,i.b,8);
                    if (inputs) inputs->use(i.b,8);
                    ready(v_set,i.a,i.count);
                    if (store) ready(v_set,d,count);
                    const std::span<const Word,8> descriptor(s.data()+i.b,8);
                    for (unsigned k = 0; k < lanes; ++k) {
                        Word coords[3], data[4]{};
                        for (unsigned j = 0; j < i.count; ++j) coords[j] = v[i.a+j][k];
                        if (store) for (unsigned j = 0; j < count; ++j) data[j] = v[d+j][k];
                        image(store,descriptor,std::span<const Word>(coords,i.count),i.constant,
                              std::span<Word>(data,count));
                        if (!store) for (unsigned j = 0; j < count; ++j) v[d+j][k] = data[j];
                    }
                    if (!store) std::fill_n(v_set.begin()+d,count,true);
                    continue;
                }
                default: break;
                }
                Row temp[3];
                auto operand = [&](unsigned n, unsigned reg) -> const Row& {
                    const Row* source = &temp[n];
                    if (reg >= vgpr) {
                        ready(v_set,reg-vgpr,1);
                        source = &v[reg-vgpr];
                    } else temp[n].fill(immediate(reg,i.constant));
                    const Word bit = 1u << n;
                    if (!((i.absolute | i.negate) & bit)) return *source;
                    const Word mask = i.absolute & bit ? 0x7fffffff : UINT32_MAX;
                    const Word sign = i.negate & bit ? 0x80000000 : 0;
                    for (unsigned k = 0; k < lanes; ++k) temp[n][k] = ((*source)[k] & mask) ^ sign;
                    return temp[n];
                };
                const auto& a = operand(0,i.a);
                const auto& b = operand(1,i.b);
                auto& out = v[d];
                auto flush = [](Word bits) { return bits & 0x7f800000 ? bits : bits & 0x80000000; };
                auto fp = [&](Word bits) { return std::bit_cast<float>(flush(bits)); };
                if (i.op == le || i.op == ge || i.op == ne) {
                    uint64_t mask = 0;
                    for (unsigned k = 0; k < lanes; ++k) {
                        const float x = fp(a[k]), y = fp(b[k]);
                        const bool yes = i.op == le ? x <= y : i.op == ge ? x >= y : x != y;
                        mask |= uint64_t(yes) << k;
                    }
                    if (inputs) inputs->tags[d] = inputs->tags[d+1] = 0;
                    s[d] = Word(mask);
                    s[d+1] = Word(mask >> 32);
                    s_set[d] = s_set[d+1] = true;
                    continue;
                }
                // Select the operation once per wave. Source and destination
                // may alias, including the implicit accumulator of MAC.
                auto arithmetic = [&](auto fn) {
                    for (unsigned k = 0; k < lanes; ++k) {
                        const float value = fn(fp(a[k]),fp(b[k]),k);
                        out[k] = flush(std::bit_cast<Word>(value));
                    }
                };
                auto transcendental = [&](auto fn) {
                    // Test the source before modifying a possibly aliased register.
                    constexpr unsigned block = 8;
                    const bool repeats = a[0] == a[block] &&
                        !std::memcmp(a.data(),a.data()+block,(lanes-block)*sizeof(Word));
                    auto evaluate = [&](Word bits) { return flush(std::bit_cast<Word>(fn(fp(bits)))); };
                    if (repeats) {
                        for (unsigned k = 0; k < block; ++k) out[k] = evaluate(a[k]);
                        for (unsigned k = block; k < lanes; k += block)
                            std::copy_n(out.begin(),block,out.begin()+k);
                    } else if (a[0] == a[1]) {
                        for (unsigned k = 0; k < lanes; k += block) {
                            if (!std::memcmp(a.data()+k,a.data()+k+1,(block-1)*sizeof(Word)))
                                std::fill_n(out.begin()+k,block,evaluate(a[k]));
                            else for (unsigned n = k; n < k+block; ++n) out[n] = evaluate(a[n]);
                        }
                    } else {
                        for (unsigned k = 0; k < lanes; ++k) out[k] = evaluate(a[k]);
                    }
                };
                switch (i.op) {
                case move: out = a; break;
                case convert:
                    for (unsigned k = 0; k < lanes; ++k) out[k] = std::bit_cast<Word>(float(a[k]));
                    break;
                case shift_add: {
                    const auto& c = operand(2,i.c);
                    for (unsigned k = 0; k < lanes; ++k) out[k] = (a[k] << (b[k]&31)) + c[k];
                    break;
                }
                case select: {
                    const uint64_t mask = pair(i.c);
                    for (unsigned k = 0; k < lanes; ++k) out[k] = (mask >> k) & 1 ? b[k] : a[k];
                    break;
                }
                case add: arithmetic([](float x,float y,unsigned) { return x+y; }); break;
                case sub: arithmetic([](float x,float y,unsigned) { return x-y; }); break;
                case reverse_sub: arithmetic([](float x,float y,unsigned) { return y-x; }); break;
                case multiply: arithmetic([](float x,float y,unsigned) { return x*y; }); break;
                case minimum: arithmetic([](float x,float y,unsigned) { return std::fmin(x,y); }); break;
                case maximum: arithmetic([](float x,float y,unsigned) { return std::fmax(x,y); }); break;
                case logarithm: transcendental([](float x) { return std::log2(x); }); break;
                case exponential: transcendental([](float x) { return std::exp2(x); }); break;
                case reciprocal: arithmetic([](float x,float,unsigned) { return 1.f/x; }); break;
                case rsqrt: arithmetic([](float x,float,unsigned) { return 1.f/std::sqrt(x); }); break;
                case mad: case fused: case median: {
                    const auto& c = operand(2,i.c);
                    if (i.op == median) arithmetic([&](float x,float y,unsigned k) {
                        return std::fmax(std::fmin(x,y),std::fmin(std::fmax(x,y),fp(c[k])));
                    });
                    else if (i.op == fused) arithmetic([&](float x,float y,unsigned k) {
                        return std::fma(x,y,fp(c[k]));
                    });
                    else arithmetic([&](float x,float y,unsigned k) {
                        return fp(std::bit_cast<Word>(x*y))+fp(c[k]);
                    });
                    break;
                }
                default: require(false);
                }
                if (i.scale || i.clamp) {
                    constexpr float factors[]{1.f,2.f,4.f,.5f};
                    for (auto& bits : out) {
                        float value = fp(bits)*factors[i.scale];
                        if (i.clamp) value = std::fmin(1.f,std::fmax(0.f,value));
                        bits = flush(std::bit_cast<Word>(value));
                    }
                }
                v_set[d] = true;
            }
        } catch (...) { trace(program[pc-1],"execute"); throw; }
        require(false);
    }
};
}
