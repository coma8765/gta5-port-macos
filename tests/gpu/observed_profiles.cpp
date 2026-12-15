#include "gpu/metal/observed_batch.hpp"
#include "alpha_submission.hpp"
#include "filter_submission.hpp"
#include "procedural_submission.hpp"

#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;
namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

auto& bytes(SubmissionCapture& c, Address address) {
    auto it = std::ranges::find(c.resources, address, &Resource::address);
    check(it != c.resources.end(), "missing fixture snapshot");
    return it->bytes;
}

void set(SubmissionCapture& c, Address table, Word reg, Word value, bool index_word = false) {
    auto& data = bytes(c,table);
    for (size_t offset = 0; offset+8 <= data.size(); offset += 8) {
        Word index;
        std::memcpy(&index,data.data()+offset,4);
        if (index != reg) continue;
        std::memcpy(data.data()+offset+(index_word ? 0 : 4),&value,4);
        return;
    }
    throw std::runtime_error("missing fixture register");
}

void scalar(SubmissionCapture& c, Address address, float value) {
    auto& data = bytes(c,address);
    check(data.size() >= 4, "short scalar");
    std::memcpy(data.data(),&value,4);
}

void drop(SubmissionCapture& c, Address address) {
    check(std::erase_if(c.resources,[&](const auto& r){ return r.address == address; }) == 1,
          "missing resource to remove");
}

void plain(SubmissionCapture& c) {
    // Generated from tests/gpu/interpolation.s. Both streamed draws
    // retain PARAM0/1 and sample the prior target without a color key.
    constexpr Word code[]{
        0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
        0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
        0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
        0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
        0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
    };
    std::memcpy(bytes(c,0x300060000).data(),code,sizeof(code));
}

// Reuse the first entry at draw 2. Its input now contains the sharp
// edge produced by draw 0's scissor and preserved by draw 1.
void repeat(SubmissionCapture& c, bool vertical = false) {
    set(c,0x31000,0x95,vertical ? 0x005a0140 : 0x00b400a0);
    set(c,0x36000,8,0x3000400);
    set(c,0x37000,0x191,1);
    set(c,0x37000,0x1b6,1);
}

void reject(const SubmissionCapture& c, std::string_view reason, std::optional<size_t> draw,
            std::optional<Address> shader_pc = {}, std::optional<size_t> prior_draws = {}) {
    try {
        ObservedBatch batch(decode_submission(encode_submission(c)));
    } catch (const Error& e) {
        if (e.reason != reason || e.draw_index != draw || e.prior_draws != prior_draws) throw;
        if (shader_pc) {
            check(e.stage && std::string_view(e.stage) == "fragment" && e.word_address == shader_pc,
                  "lost fragment PC");
        } else {
            check(e.word_address == c.commands.address + 4*e.offset, "lost packet address");
        }
        return;
    }
    throw std::runtime_error("accepted invalid profile");
}

struct Replay {
    BatchRenderer renderer;
    std::vector<uint8_t> rgba;
    int run(const SubmissionCapture& c) {
        const ObservedBatch batch(decode_submission(encode_submission(c)));
        check(batch.draw_count() == 3, "wrong draw count");
        return batch.run(renderer,rgba);
    }
    void pixel(int x, int y, Word expected) const {
        check(rgba.size() == 320*180*4, "wrong output extent");
        Word actual;
        std::memcpy(&actual,rgba.data()+4*(320*y+x),4);
        if (actual != expected) {
            std::cerr << x << ',' << y << " expected " << std::hex << expected << " got " << actual << '\n';
            throw std::runtime_error("wrong profile output");
        }
    }
};

int filters() {
    Replay replay;
    for (bool vertical : {false,true}) {
        auto c = observed_fixture();
        set_filter_submission(c,vertical ? FilterAxis::vertical : FilterAxis::horizontal);
        drop(c,0x15570);
        drop(c,0x16000);
        plain(c);
        repeat(c,vertical);
        for (int step : {1,2,1}) {
            scalar(c,0x15584,float(step));
            if (int rc = replay.run(c)) return rc;
            // At two texels before the edge, positive taps >=2 or >=1
            // respectively see zero. Remaining dyadic weights sum exactly.
            Word weight = vertical ? (step == 1 ? 56 : 45) : (step == 1 ? 55 : 43);
            Word channel = (255 * weight + 32)/64;
            replay.pixel(vertical ? 100 : 158,vertical ? 88 : 50,channel * 0x01000001);
            check(replay.renderer.translations() == (vertical ? 3 : 2), "filter cache miss");
        }
        auto bad = c;
        drop(bad,0x15584);
        reject(bad,"missing_range",0);
        bad = c;
        scalar(bad,0x15584,NAN);
        reject(bad,"invalid_filter_spacing",0,0x300040008);
        bad = c;
        bytes(bad,0x300040000)[12] ^= 4;
        reject(bad,"invalid_filter_load",0,0x30004000c);
    }
    return 0;
}

int procedural() {
    auto c = observed_fixture();
    set_procedural_submission(c);
    repeat(c);
    scalar(c,0x16000,1);
    Replay replay;
    for (float phase : {0.f,.5f,0.f}) {
        scalar(c,0x15570,phase);
        if (int rc = replay.run(c)) return rc;
        // At x=63 and y=112 the U>V term is zero. The sample crosses
        // the half-width edge as 2*u+phase/2 moves from .397 to .647.
        replay.pixel(63,112,phase ? 0xff000000 : 0xff0000ff);
        check(replay.renderer.translations() == 2,"procedural cache miss");
    }
    auto invalid = c;
    scalar(invalid,0x16000,0);
    const auto before = replay.rgba;
    try {
        replay.run(invalid);
        throw std::runtime_error("accepted zero procedural divisor");
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "invalid_procedural_divisor" || e.draw_index != 0 ||
            !e.stage || std::string_view(e.stage) != "fragment" || e.offset != 2) throw;
        check(replay.rgba == before, "failed procedural draw published pixels");
    }
    for (auto address : {0x15570,0x16000}) {
        auto bad = c;
        drop(bad,address);
        reject(bad,"missing_range",0);
    }
    return 0;
}

int alpha() {
    auto c = observed_fixture();
    set_alpha_submission(c);
    drop(c,0x15570);
    drop(c,0x16000);
    plain(c);
    Replay replay;
    if (int rc = replay.run(c)) return rc;
    replay.pixel(250,160,0xffff00ff);
    // Bind prior targets to the two additional texture slots. Only slot
    // two still references the first draw's output at the final boundary.
    auto& sh = bytes(c,0x36000);
    sh = bytes(c,0x30000);
    auto& words = c.commands.words;
    auto packet = std::ranges::find(words,0x36000);
    check(words.end()-packet >= 4,"missing final SH table");
    packet[3] = sh.size()/8;
    set(c,0x36000,0x94,0x11000);
    set(c,0x36000,0x1c,0x2001000);
    set(c,0x37000,0x191,1);
    set(c,0x37000,0x1b6,1);
    const ObservedBatch batch(c);
    const auto& reads = batch.dependencies(2).sampled;
    check(reads[0] == batch.dependencies(0).sampled[0] &&
          reads[1] == batch.dependencies(1).after && reads[2] == batch.dependencies(0).after,
          "wrong sampled versions");
    if (int rc = replay.run(c)) return rc;
    replay.pixel(150,50,0xffffffff);
    auto zero = c;
    for (Word reg = 0x14; reg < 0x1c; ++reg) set(zero,0x36000,reg,0);
    check(!ObservedBatch(zero).dependencies(2).sampled[1],"unbound image retained version");
    if (int rc = replay.run(zero)) return rc;
    replay.pixel(150,50,0xffff00ff);
    if (int rc = replay.run(c)) return rc;
    replay.pixel(150,50,0xffffffff);
    check(replay.renderer.translations() == 2,"alpha cache miss");

    for (Word reg : {0x14u,0x1cu}) {
        auto bad = c;
        set(bad,0x36000,reg,0x2003000);
        reject(bad,"surface_feedback",2);
        set(bad,0x36000,reg,0x2004000);
        reject(bad,"missing_tiled_clear",2);
    }
    auto bad = c;
    set(bad,0x36000,0x24,0);
    reject(bad,"unsupported_sampler",2);
    bad = c;
    set(bad,0x37000,0x191,0);
    reject(bad,"unsupported_interpolators",2);
    bad = c;
    set(bad,0x37000,0x8e,0);
    reject(bad,"unsupported_color_mask",2);
    // Remove the first window offset write by repeating an existing CX pair.
    bad = c;
    set(bad,0x31000,0x80,0x94,true);
    reject(bad,"unknown_window_offset",0);
    const std::vector<Word> overwrite(words.begin()+36,words.begin()+64);
    words.insert(words.end(),overwrite.begin(),overwrite.end());
    reject(c,"missing_batch_release",std::nullopt,{},3);
    return 0;
}
}

int main() try {
    if (int rc = filters()) return rc;
    if (int rc = procedural()) return rc;
    return alpha();
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
