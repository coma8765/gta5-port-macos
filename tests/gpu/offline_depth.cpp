#include "offline_depth.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/shader/depth_export.hpp"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
struct Fixture {
    SubmissionCapture capture{Origin::generated, 1, 1, 0x5000};
    std::vector<Word> words{0xc0031068, 3, 0, 0, 0, 0xc0001000, 0, 0xc0004600, 0x2c};
    void table(Word op, std::vector<Word> pairs) {
        const auto a = Word(0x10000 + capture.resources.size() * 0x1000);
        Resource r{a, std::vector<uint8_t>(pairs.size()*4)};
        std::memcpy(r.bytes.data(), pairs.data(), r.bytes.size());
        capture.resources.push_back(std::move(r));
        words.insert(words.end(), {op, a, 0, 0x80000000, Word(pairs.size()/2)});
    }
    Fixture() {
        table(0xc0039f00, {0,0x60, 0x200,0, 0x202,0, 2,0, 0x10,0x183, 0x11,0x181,
                           0x12,0x4000, 0x14,0x4000, 0x13,0x6000, 0x15,0x6000,
                           0x1a,1, 0x1b,1, 0x1c,1, 0x1d,1});
        table(0xc0036300, {0xc8,0x300, 0xc9,0});
        table(0xc0036400, {0x242,17});
        words.insert(words.end(), {0xc0002f00, 1, 0xc0012d00, 3, 2, 0xc0011068, 2, 0,
                                   0xc0011000, 0, 0});
    }
};
void reject(auto change, bool clean = true) {
    Fixture f;
    change(f);
    try { offline_depth(f.capture, f.words, clean); }
    catch (const Error&) { return; }
    throw std::runtime_error("accepted unproven depth state");
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("inline depth guard mismatch");
}

struct Inline : Fixture {
    static constexpr Word base = 0x40000, predicate = 0x50000, child = 0x60000;
    std::array<Word,2> value{0,1}; // Only the high dword enables this call.
    std::vector<Word> root{
        0xc0039f00,0x30000,0,0x80000000,1,
        0xc0022000,0x31100,predicate,0, 0xc0023f01,child,0,0x0f200000 | Word(words.size()),
        0xc0022000,0x1100,0,0,
        0xc0002f00,1, 0xc0012600,0x70000,0, 0xc0001300,6,
        0xc0017a00,0x20000243,0x400, 0xc0033500,6,0,6,0};

    IndexedSegments plan() const {
        const std::array<Word,2> parent{0,0x77};
        auto bytes = [](std::span<const Word> w) {
            return std::span(reinterpret_cast<const uint8_t*>(w.data()),w.size_bytes());
        };
        std::vector<Snapshot> memory{{0x30000,bytes(parent)},{predicate,bytes(value)}};
        if (!words.empty()) memory.push_back({child,bytes(words)});
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        return plan_indexed_segments({root,memory},base);
    }
};

void inline_depth() {
    auto fails = [](std::string_view reason, auto action) {
        try { action(); }
        catch (const Error& error) { check(reason == error.reason); return; }
        throw std::runtime_error("unsafe inline depth call");
    };
    for (bool taken : {false,true}) {
        Inline f;
        if (!taken) {
            f.value = {};
            f.words.clear(); // An untaken call must not resolve its IB or tables.
            f.capture.resources.clear();
        }
        const auto plan = f.plan();
        check(plan.depth_entries.size() == size_t(taken) && plan.guard_inputs.size() == (taken ? 5u : 1u) &&
              !plan.before_flip && plan.segments.size() == 1 && plan.draws == 1);
        const auto& draw = std::get<IndexedDrawStep>(plan.segments.front().queue.steps.at(0));
        check(draw.indices.draw_offset == 27);
        for (const auto& state : {draw.registers,plan.final_state}) {
            check(register_value(state,0xa000) == 0x77 && !register_value(state,0xa010));
            check(register_value(state,0x2cc8) == (taken ? std::optional<Word>(0x300) : std::nullopt));
            check(register_value(state,0xc242) == (taken ? std::optional<Word>(17) : std::nullopt));
        }
        auto protected_range = [&](Address address, size_t size) {
            const auto it = std::ranges::find(plan.guard_inputs,address,&BufferRange::address);
            check(it != plan.guard_inputs.end() && it->bytes == size);
            fails("indexed_guard_alias", [&] { plan.check_guard_write(address-1,2,7); });
            fails("indexed_guard_alias", [&] { plan.check_guard_write(address+size-1,1,7); });
            plan.check_guard_write(address+size,1,7);
        };
        protected_range(Inline::predicate,8);
        if (taken) {
            protected_range(Inline::child,f.words.size()*4);
            for (const auto& r : f.capture.resources) protected_range(r.address,r.bytes.size());
        }
    }
    auto bad = [&](std::string_view reason, auto mutate) {
        Inline f;
        mutate(f);
        fails(reason,[&] { (void)f.plan(); });
    };
    // A separate, already-satisfied 64-bit wait may precede work. The
    // final display predicate is false, independent of the earlier call.
    auto scanout = [] {
        Inline f;
        f.value = {};
        f.root.insert(f.root.begin(), {0xc0027904,0x342,0xc8020000,Inline::predicate,
            0xc0079300,0x113,Inline::predicate,0,0,0,UINT32_MAX,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000});
        f.root.insert(f.root.end(),{0xc0021018,1,0,0,
            0xc0022000,0x31100,Inline::predicate,0,0xc0023f01,Inline::child,0,0x0f200003,
            0xc0022000,0x1100,0,0,0xc004105c,1,0,1,17,0,
            0xc0064900,0x528,0x42000000,0x80000,0,9,0,0});
        return f;
    };
    auto request = scanout();
    auto display = request.plan();
    check(display.existing_display && display.flip && display.wait && display.before_flip &&
          display.guard_inputs.size() == 3 && display.flip->argument == 17);
    const auto& wait = std::get<SyncStep>(display.segments.front().queue.steps.front());
    check(wait.kind == SyncStep::wait && wait.length == 16 && wait.address == Inline::predicate);
    request.root[9] = 1;
    fails("unsatisfied_indexed_wait",[&] { request.plan(); });
    request.root[5] ^= 1;
    fails("unsupported_indexed_wait",[&] { request.plan(); });
    request = scanout();
    request.value[1] = request.root[9] = 1;
    fails("unsupported_indexed_predicate",[&] { request.plan(); });
    request = scanout();
    request.root[request.root.size()-5] = Inline::predicate;
    fails("indexed_guard_alias",[&] { request.plan(); });
    request = scanout();
    request.root.insert(request.root.end()-26,{0xc0031500,1,1,1,0x41});
    fails("invalid_indexed_flip",[&] { request.plan(); });
    bad("unproven_depth_shader_state", [](Inline& f) {
        f.root.insert(f.root.begin(),{0xc0017600,8,0x300});
    });
    bad("unsupported_depth_register", [](Inline& f) { f.capture.resources[1].bytes[0] = 8; });
    for (const auto extra : {std::vector<Word>{0x8e,1,0x8f,1}, std::vector<Word>{0x203,1},
                             std::vector<Word>{0x2dc,1}}) {
        bad("active_depth_pixel_stage", [&](Inline& f) {
            auto& bytes = f.capture.resources.front().bytes;
            auto size = bytes.size();
            bytes.resize(size+extra.size()*4);
            std::memcpy(bytes.data()+size,extra.data(),extra.size()*4);
            f.words[13] += extra.size()/2;
        });
    }
    bad("unsupported_depth_control", [](Inline& f) { f.capture.resources[0].bytes[4] |= 1; });
    bad("indexed_guard_alias", [](Inline& f) { f.root[7] = Inline::base; });
    bad("indexed_guard_alias", [](Inline& f) { f.root[10] = Inline::base-4; });
    bad("indexed_guard_alias", [](Inline& f) {
        f.root.insert(f.root.begin(),{0xc0064900,0x528,0x40000000,Inline::predicate,0,0,0,0});
    });
    bad("missing_range", [](Inline& f) { f.words.pop_back(); });
    bad("unsupported_indexed_predicate", [](Inline& f) { f.root[12] = 0x0f200000 | max_submission_words; });
    bad("unsupported_indexed_predicate", [](Inline& f) { f.root.resize(16); });
}
}
int main() try {
    inline_depth();
    // A literal is data, never an instruction. Reject every unsupported
    // operation before the end, including a store following both exports.
    std::vector<Word> code{0xbfa00001,0x8700ff00,0xe0000000,0xbf900009,
                           0xf8000941,0,0x7e000280,0xd5410000,0x04020100,
                           0xf80008cf,0x03020100,0xbf810000};
    auto exports = [&] {
        require_depth_exports({reinterpret_cast<const uint8_t*>(code.data()),code.size()*4},7);
    };
    exports();
    for (auto [i,word] : std::array<std::pair<size_t,Word>,8>{{
            {0,0xbf820001},{3,0xbf900001},{4,0xf800080f},{6,0xe0000000},
            {6,0x7e0002ff},{8,0xff},{9,0xf800080f},{11,0xe0000000}}}) {
        auto saved = code.at(i);
        code[i] = word;
        try { exports(); return 1; }
        catch (const Error& e) { check(e.offset == 7 && std::string_view(e.reason) == "unsupported_depth_program"); }
        code[i] = saved;
    }
    Fixture f;
    if (!offline_depth(f.capture, f.words, true).empty()) return 1;
    reject([](auto&) {}, false);
    reject([](auto& f) { f.words[1] = 1; });
    reject([](auto& f) { f.words[6] = 7; });
    reject([](auto& f) { f.words[8] = 0x2e; });
    reject([](auto& f) { f.capture.resources.pop_back(); });
    reject([](auto& f) { f.capture.resources[0].bytes[4] |= 1; }); // clear
    reject([](auto& f) { f.capture.resources[0].bytes[12] |= 2; }); // Z enabled
    reject([](auto& f) { f.capture.resources[0].bytes[20] |= 0x20; }); // CB metadata
    reject([](auto& f) { f.capture.resources[0].bytes[36] |= 4; }); // multisample
    reject([](auto& f) { f.capture.resources[0].bytes[61] ^= 1; }); // distinct Z write base
    reject([](auto& f) { f.capture.resources[1].bytes[0] = 8; }); // PS write
    reject([](auto& f) { f.words[25] = 2; });
    reject([](auto& f) { f.words[28] = 0x22; });
    reject([](auto& f) { f.words[30] = 3; });
    reject([](auto& f) { f.words[31] = 1; });
    reject([](auto& f) { f.words.resize(29); });
    reject([](auto& f) { f.words.insert(f.words.end(), {0xc0004600, 0x2c}); });
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
