#include "runtime/smem_overlap.hpp"
#include <semaphore>
#include <thread>

#include <array>
#include <bit>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5;
using namespace ps5::runtime;

constexpr uint64_t page = 16384, dcb = 0x180000, scratch = dcb + 256;
constexpr uint64_t base = services::DirectMemory::base, top = base + page;
constexpr uint64_t target = base + 4 * page;
constexpr uint64_t tail = top - 1024, input = top + 256;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Fixture {
    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    services::DirectMemory direct;
    DynamicAgcState state;
    DynamicVertexAuthority authority{};
    std::size_t prefix{};
    gpu::SubmissionCapture capture;
    gpu::FrameCommands frame{};
    std::array<uint8_t, 64> pattern{};

    void put(uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    }

    void allocate(uint64_t bytes) {
        put(scratch + 8, uint64_t{});
        direct.allocate(engine->memory(), bytes, page, 12, scratch);
        std::array<uint8_t, 8> physical{};
        engine->read(scratch, physical);
        direct.map_named(engine->memory(), scratch + 8, bytes, 0x32, 0,
                         std::bit_cast<uint64_t>(physical), page, scratch + 16,
                         [&](auto address, auto data) { engine->map(address, data.size(), 6); });
    }

    explicit Fixture(bool with_target = false) {
        engine->map(dcb, page, 6);
        put(scratch + 16, std::array<uint8_t, 8>{'s','m','e','m'});
        allocate(page);
        allocate(2 * page);
        engine->protect_data(base, page, 6);
        engine->protect_data(top, page, 6); // Last owned page remains CPU-only.
        for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = uint8_t(17 * i + 3);
        engine->write(input, pattern);
        engine->write(tail, pattern);

        // Exercise real AGC packet emission and generation tracking. The frame
        // is supplied separately since reduction belongs to the caller.
        put(base, std::array<uint32_t, 2>{0xc0001000, 0});
        put(dcb, std::array<uint64_t, 7>{base, top, base + 8, tail, 0, 0, 0});
        state.activate_capture(*engine, dcb);
        if (with_target) {
            allocate(5 * page);
            engine->protect_data(target, 4 * page, 6);
            const std::array<gpu::Word,16> cx{
                0x318, gpu::Word(target >> 8), 0x390, 0, 0x31b, 0, 0x31c, 0x8028,
                0x31d, 0, 0x31e, 0x48, 0x3b0, 0, 0x3b8, 0x4dc6c000};
            const std::array<gpu::Word,6> sh{0xb, 30u << 1, 0x28, gpu::Word(input), 0x29, 0};
            auto emit = [&](uint64_t table, auto header, const auto& words) {
                const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(words)>>(words);
                engine->write(table, bytes);
                capture.resources.push_back({table, {bytes.begin(), bytes.end()}});
                state.indirect(*engine, {.rdi=dcb, .rsi=table, .rdx=words.size()/2}, header);
            };
            emit(top-128, indirect::cx, cx);
            emit(top-256, indirect::sh, sh);
        } else {
            state.indirect(*engine, {.rdi=dcb, .rsi=top - 128, .rdx=1}, indirect::cx);
            capture.resources.push_back({top - 128, std::vector<uint8_t>(8)});
        }
        const auto draw = state.draw(*engine, {.rdi=dcb, .rsi=6, .rdx=0x40000000});
        state.commit_draw(*engine, dcb, draw, 6);
        authority = {dcb, state.generation(), base, top, draw + 12, tail};
        prefix = capture.resources.size();
        capture.origin = gpu::Origin::live;
        capture.queue_id = capture.sequence = 1;
        capture.submit_pc = 0x170000;
        capture.commands.address = base;
        capture.commands.words.resize((authority.up - base) / 4);
        engine->read(base, {reinterpret_cast<uint8_t*>(capture.commands.words.data()), authority.up - base});
        gpu::validate_submission(capture);
        if (with_target) {
            std::vector<gpu::Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            frame.events = gpu::CommandReducer{}.reduce_ordered(
                {std::span(capture.commands.words).subspan(2), memory}, base + 8);
            check(frame.events.size() == 1 &&
                  std::get<gpu::CommandEvent>(frame.events.front()).is_reduced_draw(), "draw setup");
        }
    }

    gpu::SubmissionCapture read(const smem::Plan& plan) {
        return smem::materialize(*engine, direct, capture, state, authority, prefix, frame, plan);
    }

    void reject(const smem::Plan& plan, std::string_view reason) {
        const auto before = capture;
        try {
            (void)read(plan);
        } catch (const gpu::Error& e) {
            if (reason != e.reason) {
                std::fprintf(stderr, "expected %s, got %s\n", reason.data(), e.reason);
                throw;
            }
            check(capture == before, "published partial capture");
            return;
        }
        throw std::runtime_error("invalid scalar plan accepted");
    }
};

void draw_ranges() {
    Fixture f(true);
    auto staged = f.read({{input-4,4}, {input,16,input}, {input+16,16,input}});
    check(staged.resources.size() == 4 && staged.resources[3].address == input-4 &&
          staged.resources[3].bytes.size() == 4 && staged.resources[2].address == input &&
          staged.resources[2].bytes.size() == 32, "descriptor root lost");
    auto separate = f.read({{input,16,input}, {input+16,16}});
    check(separate.resources.size() == 4 && separate.resources[2].bytes.size() == 16,
          "unrelated buffer extended a descriptor root");
    f.reject({{input,16,input}, {input+8,16}}, "smem_protected_overlap");
    f.reject({{input-4,8}, {input,32}}, "smem_protected_overlap");
    f.reject({{input,132}}, "smem_protected_overlap");
    f.reject({{target,4}}, "smem_protected_overlap");
    f.reject({{target + 65532,4}}, "smem_protected_overlap");
    f.capture.resources.push_back({input, {f.pattern.begin(), f.pattern.begin()+32}});
    f.reject({}, "smem_protected_overlap");
    f.reject({{input+16,16,input}}, "smem_protected_overlap");
    f.reject({{input,16,input}}, "smem_protected_overlap");
    check(f.read({{input,16,input},{input+16,16,input}}) == f.capture,
          "complete rooted proof changed covered bytes");
}

void speculative_ranges(bool measure) {
    using namespace std::chrono_literals;
    Fixture f(true);
    auto& engine = *f.engine;
    constexpr uint64_t header = 0x300000, code = 0x400000, table = top - 256;
    for (auto address : {header, code}) {
        engine.map(address, page, 6);
        engine.protect_data(address, page, 6);
    }
    f.put(header, std::array<uint32_t,2>{0x34333231, 0x18});
    f.put(header+8, uint64_t{88});
    f.put(header+32, uint64_t{120});
    f.put(header+64, std::array<uint32_t,2>{368,400});
    f.put(header+90, std::array<uint8_t,3>{1,0,2});
    f.put(header+152, services::Shader::ProgramPair{8,0,9,0});
    f.put(code, std::array<uint32_t,3>{0xf4080800, 0xfa000000, 0xbf810000});
    services::Shader shaders;
    shaders.create(engine.memory(), scratch+64, header, code,
                   [&](auto addr, auto bytes) { return engine.gpu_readable(addr, bytes); });
    auto begin = [&] {
        f.state.reset();
        f.put(base, std::array<uint32_t,6>{0xc004105c, 1, 0, 1, 0, 0});
        f.put(dcb+16, base+24);
        f.state.activate_capture(engine, dcb);
        f.put(table, std::array<uint32_t,10>{8, code>>8, 9, 0, 11, 4, 12, uint32_t(input), 13, uint32_t(input>>32)});
        f.state.indirect(engine, {.rdi=dcb, .rsi=top-128, .rdx=8}, indirect::cx);
        f.state.indirect(engine, {.rdi=dcb, .rsi=table, .rdx=5}, indirect::sh);
    };
    begin();
    auto draw = [&] {
        auto packet = f.state.draw(engine, {.rdi=dcb, .rsi=6, .rdx=0x40000000});
        f.state.commit_draw(engine, dcb, packet, 6);
        f.authority = {dcb, f.state.generation(), base, top, packet+12, tail};
    };
    draw();
    auto collect = [&](smem::DrawPlanner* planner) {
        auto c = f.capture;
        c.commands.words.resize((f.authority.up - base) / 4);
        engine.read(base, {reinterpret_cast<uint8_t*>(c.commands.words.data()), f.authority.up - base});
        check(capture_dynamic_submission(engine, f.direct, shaders, c, f.state, &f.authority), "provenance");
        return smem::collect(engine, f.direct, c, f.state, f.authority, c.resources.size(), planner);
    };
    smem::DrawPlanner planner;
    auto wait_ready = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!planner.ready() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        check(planner.ready(), "direct plan unavailable");
    };
    auto prepare = [&] {
        planner.reset();
        planner.commit(engine, shaders, f.state);
        wait_ready();
        planner.submit();
    };
    // The fixture waits for a ready result outside the timed owner calls.
    // Gameplay never waits for planning. Alternate capture order for each pair.
    const unsigned trials = measure ? 1000 : 1;
    for (bool change : {false, true}) {
        uint64_t snapshot{}, worker{}, ordinary{}, planned{};
        for (unsigned i = 0; i < trials; ++i) {
            f.put(table + 7*4, uint32_t(input));
            prepare();
            const auto current = input + (change ? 32 : 0);
            f.put(table + 7*4, uint32_t(current)); // Same PM4, different indirect SGPR.
            auto timed = [&](smem::DrawPlanner* source) {
                const auto start = DrawTimeline::now();
                auto result = collect(source);
                (source ? planned : ordinary) += DrawTimeline::now() - start;
                return result;
            };
            const auto first = timed(i % 2 ? &planner : nullptr);
            const auto second = timed(i % 2 ? nullptr : &planner);
            check(first.capture == second.capture && first.range_count == 1 && second.range_count == 1 &&
                  first.capture.resources.back().address == current &&
                  planner.stats().consumed == !change && planner.stats().rejected == change &&
                  planner.stats().mutations == change, "stale direct range");
            snapshot += planner.stats().snapshot_ns;
            worker += planner.stats().worker_ns;
        }
        if (measure) std::printf("%s n=%u snapshot_ns=%llu worker_ns=%llu sync_ns=%llu collect_ns=%llu\n",
            change ? "miss" : "hit", trials, snapshot/trials, worker/trials, ordinary/trials, planned/trials);
    }
    prepare();
    f.put(table + 7*4, uint32_t(target));
    for (auto* source : std::array<smem::DrawPlanner*,2>{nullptr, &planner}) {
        try { (void)collect(source); throw std::runtime_error("accepted overlapping output"); }
        catch (const gpu::Error& error) {
            check(std::string_view(error.reason) == "smem_protected_overlap" && error.address == target,
                  "changed output alias error");
        }
    }
    f.put(table + 7*4, uint32_t(input));
    // Reuse a wrapped ring with a partial batch on both reset and submit.
    for (bool cancel : {true, false, false}) {
        planner.reset();
        begin();
        for (unsigned i = 0; i < 5; ++i) {
            draw();
            planner.commit(engine, shaders, f.state);
        }
        wait_ready();
        draw();
        planner.commit(engine, shaders, f.state);
        if (cancel) {
            planner.reset();
            check(planner.stats().canceled == 6, "partial batch survived reset");
        } else {
            planner.submit();
            check(collect(&planner).capture == collect(nullptr).capture &&
                  planner.stats().consumed == 5 && planner.stats().dropped == 1 &&
                  !planner.stats().late, "partial batch changed ordered fallback");
        }
    }
    begin();
    draw();
    static std::binary_semaphore entered(0), release(0);
    smem::DrawPlanner blocked([](const smem::DirectInput& job) {
        entered.release();
        if (!release.try_acquire_for(2s)) throw std::runtime_error("worker timeout");
        return smem::plan_direct(job);
    });
    blocked.commit(engine, shaders, f.state);
    check(entered.try_acquire_for(2s), "worker never started");
    draw();
    blocked.commit(engine, shaders, f.state);
    blocked.submit();
    check(blocked.stats().late == 1 && blocked.stats().dropped == 1 &&
          collect(&blocked).capture == collect(nullptr).capture, "late job with staged suffix");
    blocked.reset();
    begin();
    draw();
    blocked.commit(engine, shaders, f.state);
    release.release();
    check(entered.try_acquire_for(2s), "rolled-back slot was not reusable");
    const size_t drops = measure ? 64 : 1;
    uint64_t start{};
    for (size_t i = 0; i < smem::DrawPlanner::capacity + drops; ++i) {
        if (i == smem::DrawPlanner::capacity) start = blocked.stats().snapshot_ns;
        draw();
        blocked.commit(engine, shaders, f.state);
    }
    blocked.reset();
    release.release();
    if (measure) std::printf("saturated n=%zu snapshot_ns=%llu\n", drops, (blocked.stats().snapshot_ns-start)/drops);
    check(blocked.stats().full == drops && blocked.stats().dropped == drops &&
          blocked.stats().canceled == 1 + smem::DrawPlanner::capacity && !blocked.ready(),
          "queue saturation or cancellation");
}

void exercise() {
    Fixture f;
    const auto original = f.capture;
    check(f.read({}) == original, "empty plan changed capture");
    const smem::Plan reads{{input+8,8}, {input,8}, {input+4,8}, {input,8}, {input+20,4}, {tail,8}};
    auto expected = original;
    auto slice = [&](uint64_t address, size_t start, size_t count) {
        expected.resources.push_back({address, {f.pattern.begin()+start, f.pattern.begin()+start+count}});
    };
    slice(tail, 0, 8);
    slice(input, 0, 16);
    slice(input+20, 20, 4);
    const auto result = f.read(reads);
    check(result == expected && f.capture == original, "incorrect scalar union or metadata");
    check(gpu::decode_submission(gpu::encode_submission(result)) == result, "scalar roundtrip");
    f.capture = result;
    check(f.read(reads) == result, "repeated capture duplicated ranges");
    f.capture = original;
    // A partially staged scalar must agree with live memory, including
    // bytes already present. Unrelated resources keep their original extent.
    f.capture.resources.push_back({input+4, {f.pattern.begin()+4, f.pattern.begin()+12}});
    auto expanded = original;
    expanded.resources.push_back({input, {f.pattern.begin(), f.pattern.begin()+16}});
    check(f.read({{input,8}, {input+8,8}}) == expanded, "partial overlap not coalesced");
    f.capture.resources.back().bytes[1] ^= 1;
    f.reject({{input,8}}, "smem_stale_resource");
    f.capture = original;

    for (smem::Range bad : smem::Plan{{input,0}, {input+1,4}, {input,6},
                                      {UINT64_MAX-3,8}, {(1ULL<<48)-4,8}})
        f.reject({{input,4}, bad}, "smem_invalid_range");
    for (auto address : {base, f.authority.up, tail-4, top-128, dcb+48})
        f.reject({{address,4}}, "smem_protected_overlap");
    f.reject({{tail-4,8}}, "smem_protected_overlap");
    f.reject({{input,4}, {top+page,4}}, "smem_range_not_visible");
    f.reject({{input,4}, {top+2*page,4}}, "smem_range_not_visible");
    f.reject({{top-4,8}}, "smem_range_not_visible");
    const auto split = f.read({{top-4,4}, {top,4}});
    check(split.resources.size() == 3 && split.resources[1].address == top-4 &&
          split.resources[2].address == top, "merged across allocation boundary");
    const auto capped = f.read({{input,64}, {input+64,64}, {input+128,4}});
    check(capped.resources.size() == 3 && capped.resources[1].bytes.size() == 128 &&
          capped.resources[2].bytes.size() == 4, "adjacent descriptor extent");
    f.frame.events.emplace_back(gpu::SyncEvent{gpu::SyncOp::write_data, 1, input+4, 4});
    f.reject({{input,8}}, "replay_memory_write_alias");
    check(f.read({{input,4}}).resources.size() == 2, "adjacent sync write rejected");
    f.frame.events.clear();
    f.frame.events.emplace_back(gpu::SyncEvent{gpu::SyncOp::release_mem, 1, input+128, 0});
    f.reject({{input,4}}, "unsupported_replay_memory_write");
    f.frame.events.clear();

    smem::Plan many(4096, {input,4});
    check(f.read(many).resources.size() == 2, "repeated reads exhausted resource budget");
    many.push_back({input,4});
    f.reject(many, "smem_budget");
    many.clear();
    for (size_t i = 0; i < gpu::max_submission_resources - 1; ++i)
        many.push_back({input + 8*i, 4});
    check(f.read(many).resources.size() == gpu::max_submission_resources, "resource limit");
    many.push_back({input + 8*many.size(),4});
    f.reject(many, "smem_budget");

    // Determine the remaining bytes from a real serialized capture so the
    // limit includes every descriptor and the final CRC.
    f.capture.resources.push_back({0x70000000, {1}});
    const auto room = gpu::max_submission_bytes - gpu::encode_submission(f.capture).size();
    f.capture.resources.back().bytes.resize(1 + room);
    check(gpu::encode_submission(f.capture).size() == gpu::max_submission_bytes, "byte budget setup");
    f.reject({{input,4}}, "smem_budget");
    f.capture = original;
    f.prefix = 0;
    f.reject({{input,4}}, "smem_invalid_authority");
    f.prefix = original.resources.size() + 1;
    f.reject({{input,4}}, "smem_invalid_authority");
    f.prefix = original.resources.size();
    ++f.authority.generation;
    f.reject({{input,4}}, "unverified_dcb");
    --f.authority.generation;
    f.capture.commands.words.back() ^= 1;
    f.reject({{input,4}}, "stale_command_capture");
    f.capture = original;
    f.put(dcb + 24, tail + 4);
    f.reject({{input,4}}, "unverified_dcb");
    f.put(dcb + 24, tail);
    std::array<uint8_t,64> actual{};
    f.engine->read(input, actual);
    check(actual == f.pattern, "guest scalar data changed");
    f.engine->read(tail, actual);
    check(actual == f.pattern, "guest tail data changed");
}
}

int main(int argc, char** argv) try {
    exercise();
    draw_ranges();
    speculative_ranges(argc == 2 && std::string_view(argv[1]) == "--benchmark");
} catch (const ps5::gpu::Error& e) {
    std::fprintf(stderr, "%s at %zu\n", e.reason, e.offset);
    return 1;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
