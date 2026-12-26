// Only synthetic commands and shader registrations. Timings require an explicit argument.
#include "runtime/smem_plan.hpp"
#include "../gpu/mixed_sequence.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
using namespace ps5::runtime::smem;
using mixed_sequence::modulation;
using mixed_sequence::resource;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

FrameCommands reduce(const SubmissionCapture& c) {
    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address, r.bytes});
    return CommandReducer{}.reduce_frame({c.commands.words, memory}, c.commands.address, FramePolicy::generic);
}

void append(SubmissionCapture& c, Address pc, Word parameter, Word high_flags = 0) {
    c.commands.words.insert(c.commands.words.end(), {
        0xc0027600, 8, Word(pc >> 8), Word(pc >> 40) | high_flags,
        0xc0027600, 0x1c, parameter, parameter == 0x90000 ? 0u : 0x100000u,
        0xc0012d00, 6, 2});
}

void reject(const SubmissionCapture& c, const FrameCommands& frame, std::string_view reason,
            std::size_t offset, ProgramCopies& counters) {
    auto failure = [&](bool cached) {
        try {
            if (cached) (void)plan_borrowed(c, frame, false, counters, true, true);
            else (void)plan(c, frame);
        } catch (const Error& e) {
            return e;
        }
        throw std::runtime_error("invalid registration accepted");
    };
    const auto a = failure(false), b = failure(true);
    check(reason == a.reason && offset == a.offset, "wrong fixture failure");
    check(reason == b.reason && offset == b.offset && a.address == b.address && a.bytes == b.bytes &&
          std::string_view(a.stage ? a.stage : "") == (b.stage ? b.stage : ""), "changed failure");
}

void boundaries() {
    auto c = mixed_sequence::fixture(false, 1, false, true);
    const auto first = c.commands.words.size() - 3;
    append(c, modulation, 0x17000);
    const auto last = c.commands.words.size() - 3;
    const auto frame = reduce(c);
    ProgramCopies counters;
    check(plan_borrowed(c, frame, true, counters, true, true).empty(), "unexpected direct read");
    const Plan expected{{0x16000, 8}, {0x15000, 1456}, {0x17000, 8}, {0x15000, 1456}};
    check(plan_borrowed(c, frame, false, counters, true, true) == expected &&
          counters.registration_hits == 2 && counters.avoided == 4, "stale binding or user data");

    // Alter the second packet after reduction. Even a hot pair must check its own boundary.
    auto changed = c;
    changed.commands.words[last+1] = 3;
    reject(changed, frame, "unsupported_draw", last, counters);
    changed = c;
    changed.commands.words.insert(changed.commands.words.end()-3, {0xc0017600, 0xb, 1u << 28});
    reject(changed, reduce(changed), "invalid_fragment_user_count", last+3, counters);

    // HI flags distinguish registrations even when the entry address agrees.
    for (bool high : {false, true}) {
        changed = c;
        append(changed, modulation + (high ? 0 : 256), 0x17000, high ? 256 : 0);
        // Header resolution must still precede user validation.
        changed.commands.words.insert(changed.commands.words.end()-3, {0xc0017600, 0xb, 1u << 28});
        reject(changed, reduce(changed), "missing_fragment_header", changed.commands.words.size()-3, counters);
    }

    // The direct pass succeeded. The second pass can have new resources
    // despite using the exact same reduced event stream and counters.
    changed = c;
    auto duplicate = resource(c, modulation+65536);
    duplicate.address += 1024;
    const Address user = duplicate.address + 96, sh = duplicate.address + 152;
    std::memcpy(duplicate.bytes.data()+8, &user, sizeof(user));
    std::memcpy(duplicate.bytes.data()+32, &sh, sizeof(sh));
    changed.resources.push_back(std::move(duplicate));
    reject(changed, frame, "ambiguous_fragment_header", first, counters);
    changed.queue_id = 0;
    reject(changed, frame, "invalid_submission_queue", 12, counters);
    changed = c;
    resource(changed, modulation+65536).bytes[0] ^= 1;
    reject(changed, frame, "missing_fragment_header", first, counters);
    changed = c;
    resource(changed, modulation).bytes.resize(16);
    reject(changed, frame, "invalid_fragment_code", first, counters);
    changed = c;
    const Word end = 0xbf810000;
    std::memcpy(resource(changed, modulation).bytes.data(), &end, sizeof(end));
    check(plan_borrowed(changed, frame, false, counters, true, true).empty(), "retained stale shader");
    changed = c;
    for (unsigned n = 2; n < 129; ++n) append(changed, modulation, 0x16000);
    reject(changed, reduce(changed), "draw_audit_limit", changed.commands.words.size()-3, counters);
}

void trial(unsigned draws, unsigned keys, bool scratch, bool benchmark, bool reverse) {
    auto c = mixed_sequence::fixture(false, 1, false, true);
    c.resources.push_back(mixed_sequence::bytes(0x90000, {0x5000, 0x100000, 1, 0x4dfac}));
    // Alternate ordinary modulation and a dependent descriptor load. Use
    // separate registrations and allocations, even for identical programs.
    auto pc = [](unsigned i) -> Address { return i ? 0x500000000ULL + i*0x20000 : modulation; };
    for (unsigned i = 1; i < keys; ++i) {
        mixed_sequence::Words code{0xf4080808, 0xfa000000, 0xbf8cc07f, 0xf4240010, 0xfa000000, 0xbf810000};
        if (!(i % 2)) code.assign(std::begin(batch_shaders::modulation), std::end(batch_shaders::modulation));
        code.resize(192);
        mixed_sequence::program(c, pc(i), code);
    }
    unsigned hits = 0;
    for (unsigned i = 1; i < draws; ++i) {
        const auto key = i % keys;
        append(c, pc(key), key % 2 ? 0x90000 : (i & 2 ? 0x17000 : 0x16000));
        if (key < 16 && i >= keys) ++hits;
    }
    const auto frame = reduce(c);
    const auto direct = roots(c, frame), full = plan(c, frame);
    check(full.size() == draws*2 && (keys == 1 || (!direct.empty() &&
          direct.front() == ps5::runtime::smem::Range{0x90000, 16, 0x90000} &&
          full[3] == ps5::runtime::smem::Range{0x5000, 8})), "unexpected synthetic workload");
    ProgramCopies reference;
    for (bool cache : {false, true}) {
        ProgramCopies copies;
        check(plan_borrowed(c, frame, true, copies, scratch, cache) == direct &&
              plan_borrowed(c, frame, false, copies, scratch, cache) == full, "ordered plan mismatch");
        check(copies.avoided == draws*2 && copies.registration_hits == (cache ? hits*2 : 0),
              "wrong hit count, saturation or pass lifetime");
        if (cache) check(copies.bytes == reference.bytes, "wrong shader byte charge");
        reference = copies;
    }
    if (keys > 16) {
        // The first key beyond capacity must still invoke the real lookup.
        auto changed = c;
        resource(changed, pc(16)+65536).bytes[0] = 0;
        const auto offset = c.commands.words.size() - 3 - (draws-17)*11;
        ProgramCopies overflow;
        reject(changed, frame, "missing_fragment_header", offset, overflow);
    }
    if (!benchmark) return;

    constexpr unsigned repetitions = 8;
    auto measure = [&](bool cache) {
        using Clock = std::chrono::steady_clock;
        ProgramCopies copies;
        std::size_t ranges = 0;
        const auto start = Clock::now();
        for (unsigned i = 0; i < repetitions; ++i) {
            ranges += plan_borrowed(c, frame, true, copies, scratch, cache).size();
            ranges += plan_borrowed(c, frame, false, copies, scratch, cache).size();
        }
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
        check(ns > 0 && ranges == repetitions*(direct.size()+full.size()) &&
              copies.avoided == repetitions*reference.avoided && copies.bytes == repetitions*reference.bytes &&
              copies.registration_hits == (cache ? repetitions*reference.registration_hits : 0), "unequal work");
        return ns;
    };
    for (unsigned pair = 0; pair < 26; ++pair) {
        const bool first = reverse != bool(pair % 2);
        const auto a = measure(first);
        const auto b = measure(!first);
        if (pair < 2) continue;
        std::cout << draws << ',' << keys << ',' << scratch << ',' << pair-2 << ',' << first << ','
                  << repetitions << ',' << reference.bytes << ',' << reference.registration_hits << ','
                  << (first ? b : a) << ',' << (first ? a : b) << '\n';
    }
}
}

int main(int argc, char** argv) try {
    const std::string_view mode = argc == 2 ? argv[1] : "";
    if (argc != 1 && (argc != 2 || (mode != "--bench-ab" && mode != "--bench-ba"))) return 2;
    boundaries();
    if (argc == 2)
        std::cout << "draws,keys,scratch,pair,cache_first,repetitions,shader_bytes,hits,control_ns,cache_ns\n";
    for (bool scratch : {false, true}) {
        for (unsigned keys : {1u, 8u, 20u, 16u})
            trial(keys == 16 ? 16 : 104, keys, scratch, argc == 2, mode == "--bench-ba");
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
