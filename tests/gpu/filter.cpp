#include "gpu/shader/filter.hpp"
#include "filter_fixture.hpp"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
constexpr auto horizontal = std::to_array(batch_shaders::horizontal_filter);
constexpr auto vertical = std::to_array(batch_shaders::vertical_filter);
static_assert(horizontal.size() == horizontal_filter_words && vertical.size() == vertical_filter_words);

void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected filter result");
}

void reject(std::span<const Word> code, std::size_t pc) {
    try {
        decode_filter(code);
    } catch (const Error& e) {
        if (!e.stage || std::string_view(e.stage) != "fragment" || e.offset != pc) throw;
        if (pc < code.size()) check(e.operation == code[pc]);
        else check(!e.operation);
        return;
    }
    throw std::runtime_error("invalid filter accepted");
}

void valid() {
    for (const auto& p : {decode_filter(horizontal), decode_filter(vertical)}) {
        const auto step = p.step();
        check(step.words == 1 && step.byte_offset == 0x584 && step.resource_sgpr == 12 && step.offset == 2);
        check(p.resource_sgpr() == 0 && p.sampler_sgpr() == 8 && p.m0_sgpr() == 16);
        check(p.vgpr_count() == 32 && p.uv()[0].channel == 0 && p.uv()[1].channel == 1);
        const bool h = p.axis() == FilterAxis::horizontal;
        const std::array order{h ? -2 : -1, h ? -1 : -2, 0, 1, 2, 3, -3};
        const auto samples = p.samples();
        for (size_t i = 0; i < samples.size(); ++i) check(samples[i].tap == order[i]);
        check(samples.front().offset == 28 && samples.back().offset == 47);
    }
    check(decode_filter(horizontal).axis() == FilterAxis::horizontal);
    check(decode_filter(vertical).axis() == FilterAxis::vertical);
    check(decode_filter(horizontal).weights() == std::array<Word,4>{0x3eb00000,0x3e400000,0x3dc00000,0x3d400000});
    check(decode_filter(vertical).weights() == std::array<Word,4>{0x3ed00000,0x3e300000,0x3dc00000,0x3d000000});

    // Permute independent operations and delay the outer-pair green,
    // blue and alpha additions until immediately before their use.
    auto scheduled = horizontal;
    std::swap(scheduled[7], scheduled[8]);
    std::swap(scheduled[9], scheduled[10]);
    std::rotate(scheduled.begin()+69, scheduled.begin()+72, scheduled.begin()+96);
    std::swap_ranges(scheduled.begin()+50, scheduled.begin()+52, scheduled.begin()+56);
    check(decode_filter(scheduled).weights() == decode_filter(horizontal).weights());
}

void spacing() {
    for (float value : {0.f, 0x1p-96f, 1.375f, 0x1p96f}) {
        validate_filter_spacing(value);
        validate_filter_spacing(-value);
    }
    using F = std::numeric_limits<float>;
    for (float value : {F::quiet_NaN(), F::infinity(), -F::infinity(), F::denorm_min(),
                        std::nextafter(0x1p-96f, 0.f), std::nextafter(-0x1p96f, -F::infinity())}) {
        try {
            validate_filter_spacing(value, 23);
            throw std::runtime_error("accepted unsafe filter spacing");
        } catch (const Error& e) {
            check(std::string_view(e.reason) == "invalid_filter_spacing" && e.offset == 23);
        }
    }
}

void invalid() {
    auto bad = [](auto code, size_t i, Word word, size_t pc) {
        code.at(i) = word;
        reject(code, pc);
    };
    for (size_t n = 0; n < horizontal.size(); ++n) reject(std::span(horizontal).first(n), n);
    for (size_t n = 0; n < vertical.size(); ++n) reject(std::span(vertical).first(n), n);
    std::vector<Word> extra(vertical.begin(), vertical.end());
    extra.push_back(0);
    reject(extra, vertical.size());
    for (size_t pc : {0,1,2,3,4,5,6,7,8,9,10,11,13,14,15,16,17,18,20,22,24,26,
                      28,30,33,36,39,41,44,47,49,50,58,59,67,68,72,96,104,105,106,107,108,109})
        bad(horizontal, pc, horizontal[pc] ^ 0x80000000, pc);
    bad(horizontal, 3, 0xfa000580, 3);
    bad(horizontal, 7, 0xc8000000, 8);   // overwrite I before Y
    bad(horizontal, 8, 0xc8080100, 8);   // clobber partial X
    bad(vertical, 10, 0x00000103, 11);   // pending height overwrites J
    bad(vertical, 9, 0xf0380108, 9);     // width in vertical schedule
    bad(horizontal, 12, 0x00010003, 12); // wrong image for resolution
    bad(horizontal, 19, horizontal[19] ^ (1u << 29), 19); // lost negation
    bad(horizontal, 25, 0x40000000, 25);
    for (size_t pc : {29,31,34,37,42,45,48}) {
        bad(horizontal, pc, horizontal[pc] ^ (1u << 16), pc);
        bad(horizontal, pc, horizontal[pc] ^ (1u << 21), pc);
        bad(horizontal, pc, horizontal[pc] | 0xff00, pc);
    }
    bad(horizontal, 29, 0x004004ff, 29); // UV pair overflow
    bad(horizontal, 32, 256, 32);        // invalid NSA extension
    bad(horizontal, 32, 2, 32);          // wrong Y
    bad(horizontal, 31, 0x00400414, 31); // pending color overwritten
    bad(horizontal, 39, 0x40080500, 39); // pending sample destination
    bad(horizontal, 49, 0xbf8c3f75, 49);
    bad(vertical, 49, 0xbf8c3f76, 49);
    bad(horizontal, 50, 0x100810ff, 50); // sample not yet ready
    bad(horizontal, 50, 0x101008ff, 50); // overwrite pending -1
    bad(horizontal, 58, 0xbf8c3f76, 58);
    bad(horizontal, 67, 0xbf8c3f71, 67);
    bad(horizontal, 68, horizontal[68] ^ 1, 68); // mixed lanes
    bad(horizontal, 72, horizontal[72] ^ 1, 72);
    bad(horizontal, 51, 0x7fc00000, 51);
    bad(horizontal, 51, 0xbdc00000, 51);
    bad(horizontal, 51, 1, 51); // subnormal coefficient
    bad(horizontal, 53, 0x3dc00001, 53); // per-channel disagreement
    bad(horizontal, 89, 0x3dc00001, 89); // asymmetric taps
    auto gain = horizontal;
    for (size_t pc : {73,75,77,79}) gain[pc] = std::bit_cast<Word>(0.5f);
    reject(gain, 104);
    bad(horizontal, 104, horizontal[104] ^ 1, 104);
    bad(horizontal, 108, 0x0406, 108);
}
}

int main() try {
    valid();
    spacing();
    invalid();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
