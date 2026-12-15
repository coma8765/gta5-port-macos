#include "gpu/metal/observed_batch.hpp"
#include "color_submission.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto& bytes(SubmissionCapture& c, Address address) {
    auto it = std::ranges::find(c.resources, address, &Resource::address);
    check(it != c.resources.end(), "missing fixture data");
    return it->bytes;
}

void set(SubmissionCapture& c, Address table, Word index, Word value) {
    auto& data = bytes(c,table);
    for (size_t i = 0; i+8 <= data.size(); i += 8) {
        Word reg;
        std::memcpy(&reg, data.data()+i, 4);
        if (reg == index) {
            std::memcpy(data.data()+i+4, &value, 4);
            return;
        }
    }
    throw std::runtime_error("missing fixture register");
}

void store(SubmissionCapture& c, Address address, const auto& value) {
    auto& data = bytes(c,address);
    check(data.size() == sizeof(value), "wrong fixture load size");
    std::memcpy(data.data(), &value, sizeof(value));
}

constexpr Address pair = 0x18000, phase = 0x17570, rgba = 0x174e0;

SubmissionCapture fixture() {
    auto c = observed_fixture();
    set_color_submission(c);
    // Render both halves into one attachment with the same registered
    // entry and opaque input. The second draw rebinds both scalar V#s.
    auto& sh = bytes(c,0x33000);
    sh = bytes(c,0x30000);
    auto& words = c.commands.words;
    auto packet = std::ranges::find(words,0x33000);
    check(words.end()-packet >= 4 && packet != words.begin() && packet[-1] == 0xc0036300,
          "missing second SH packet");
    packet[3] = sh.size()/8;
    auto draw = std::find(packet, words.end(), 0xc0012d00);
    check(words.end()-draw >= 3 && draw[1] == 24, "missing second draw");
    words.erase(draw+3, words.end());
    set(c,0x33000,0x94,0x11000);
    set(c,0x33000,0x18,0x17000);
    set(c,0x33000,0x1c,pair);
    set(c,0x31000,0x95,0x00b400a0);
    set(c,0x34000,0x94,160);
    set(c,0x34000,0x318,0x2001000);
    set(c,0x34000,0x191,1);
    set(c,0x34000,0x1b6,1);
    // Constant normalized UV (1/4,1/4) makes the graph arithmetic
    // exactly representable through half conversion on every pixel.
    constexpr std::array uv{80.f,45.f};
    for (Address address : {0x1000000,0x2000000}) {
        auto& vertices = bytes(c,address);
        for (size_t i = 8; i+sizeof(uv) <= vertices.size(); i += 32)
            std::memcpy(vertices.data()+i, uv.data(), sizeof(uv));
    }
    c.resources.push_back({pair,std::vector<uint8_t>(8)});
    c.resources.push_back({phase,std::vector<uint8_t>(4)});
    c.resources.push_back({rgba,std::vector<uint8_t>(16)});
    store(c,pair,std::array{4.f,1.f});
    store(c,phase,0.5f);
    store(c,rgba,std::array{0.125f,0.25f,0.5f,1.f});
    return c;
}

void missing(SubmissionCapture c, Address address, size_t size) {
    std::erase_if(c.resources,[&](const auto& r){return r.address == address;});
    try {
        ObservedBatch batch(c);
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "missing_range" || !e.stage ||
            std::string_view(e.stage) != "resource" || e.address != address || e.bytes != size ||
            e.draw_index != 1 || e.offset != c.commands.words.size()-3 ||
            e.word_address != c.commands.address + 4*e.offset) throw;
        return;
    }
    throw std::runtime_error("accepted missing scalar snapshot");
}
}

int main() try {
    auto c = fixture();
    missing(c,pair,8);
    missing(c,phase,4);
    missing(c,rgba,16);
    BatchRenderer renderer;
    std::vector<uint8_t> out;
    unsigned passes = 0;
    auto run = [&](const SubmissionCapture& capture) {
        const ObservedBatch batch(decode_submission(encode_submission(capture)));
        check(batch.draw_count() == 2 && batch.dependencies(1).before == batch.dependencies(0).after,
              "lost first half of attachment");
        return batch.run(renderer,out);
    };
    auto stats = [&] {
        const auto s = renderer.stats();
        check(s.translations == 1 && s.render_pipelines == 1 && s.textures == 2 &&
              s.shader_hits == passes-1 && s.render_hits == 2*passes-1,
              "unexpected shader or pipeline reuse");
    };
    auto verify = [&](Pixel right) {
        if (int rc = run(c)) return rc;
        ++passes;
        stats();
        check(out.size() == 320*180*4, "wrong output extent");
        for (size_t i = 0; i < out.size(); i += 4) {
            const auto expected = (i/4)%320 < 160 ? Pixel{59,118,118,255} : right;
            check(std::memcmp(out.data()+i,expected.data(),4) == 0, "wrong draw constants");
        }
        return 0;
    };
    // color.s produces min(channel,1/2) times the stripe gain. At this
    // UV and alpha=1 the gains are 945/1024 (left) and 27/32 (right).
    if (int rc = verify({27,54,108,255})) return rc;
    const auto initial = out;
    store(c,rgba,std::array{0.5f,0.125f,0.25f,1.f});
    if (int rc = verify({108,27,54,255})) return rc;
    store(c,phase,1.f); // gain 189/256
    if (int rc = verify({94,24,47,255})) return rc;
    store(c,pair,std::array{8.f,1.f}); // gain 243/256
    if (int rc = verify({121,30,61,255})) return rc;
    store(c,pair,std::array{8.f,12.f}); // inverted ramp, gain 135/128
    if (int rc = verify({134,34,67,255})) return rc;

    auto reject = [&](Address address, const auto& value, std::string_view reason, size_t offset) {
        auto bad = c;
        store(bad,address,value);
        const auto before = out;
        try {
            run(bad);
        } catch (const Error& e) {
            if (e.reason != reason || e.draw_index != 1 || !e.stage ||
                std::string_view(e.stage) != "fragment" || e.offset != offset) throw;
            check(out == before, "published rejected draw");
            stats();
            return;
        }
        throw std::runtime_error("accepted invalid color constants");
    };
    reject(pair,std::array{8.f,0.f},"invalid_color_scale",2);
    reject(phase,INFINITY,"invalid_color_phase",34);
    reject(rgba,std::array{0.f,0.f,0.f,NAN},"invalid_color_vector",9);
    c = fixture();
    if (int rc = verify({27,54,108,255})) return rc;
    check(out == initial,"stale warm replay");
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
