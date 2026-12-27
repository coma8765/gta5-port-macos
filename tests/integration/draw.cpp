#include "guest.hpp"
#include "runtime/agc_submit.hpp"
#include "runtime/bounded.hpp"
#include "runtime/generated_startup.hpp"
#include "macos/presenter.hpp"

#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using runtime::DrawGuest;

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void check_deadline() {
    using namespace presentation;
    using namespace std::chrono_literals;
    const auto start = Clock::time_point{};
    const auto deadline = start + 5s;
    check(poll(start, deadline, false, true, true) == Action::wait, "pending command credited");
    check(poll(start, deadline, false, false, false) == Action::refresh, "missing presentation credited");
    check(poll(start, deadline, false, false, true) == Action::credit, "completed draw lost");
    check(poll(start, deadline, true, true, false) == Action::closed, "ignored close");
    check(poll(deadline, deadline, false, false, false) == Action::timeout, "missing callback");
    check(poll(start + 7s, deadline, false, false, true) == Action::timeout, "late callback credited");
    check(poll(start + 7s, deadline, false, true, true) == Action::timeout, "slow command");
}

static void check_fixtures(const std::filesystem::path& directory) {
    auto negative = directory / "negative";
    std::filesystem::create_directories(negative);
    auto reject = [&](char source, unsigned at) {
        auto file = negative / "drawA.bin";
        std::filesystem::copy_file(directory / (source == 'A' ? "drawA.bin" : "drawB.bin"), file,
                                   std::filesystem::copy_options::overwrite_existing);
        if (source == 'A') {
            std::fstream data(file, std::ios::in | std::ios::out | std::ios::binary);
            data.seekp(at);
            data.put(41);
            data.close();
            check(bool(data), "failed to patch negative fixture");
        }
        try {
            DrawGuest guest(negative, 'A');
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "invalid_draw_fixture", "wrong fixture diagnostic");
            return;
        }
        throw std::runtime_error("accepted substituted fixture");
    };
    reject('A', 1);     // Same length, changed arithmetic.
    reject('A', 4111);  // Last byte of the texture.
    reject('B', 0);     // Correct bytes for the wrong variant.
}

static void cancelled(DrawGuest& guest) {
    check(guest.session.dispatch().exit.reason == cpu::Reason::cancelled, "failed session resumed");
}

static void check_capture(const std::filesystem::path& directory) {
    using gpu::SyncKind;
    auto rejects = [](auto operation, std::string_view reason) {
        try {
            operation();
        } catch (const std::logic_error& e) {
            check(reason == e.what(), "wrong capture diagnostic");
            return;
        }
        throw std::runtime_error("invalid capture accepted");
    };

    DrawGuest guest(directory, 'M');
    auto& session = guest.session;
    rejects([&]{ session.capture(); }, "capture_not_started");
    rejects([&]{ session.start_capture(0); }, "invalid_queue_id");
    session.start_capture(42);
    rejects([&]{ session.start_capture(7); }, "capture_already_started");
    const auto& capture = session.capture();
    check(capture.queue_id == 42 && capture.draws.empty(), "wrong initial capture");

    auto submit = [](const auto&, const auto&) { return 0; };
    auto flip = [](unsigned) { return 0; };
    check(guest.run(submit, flip) == 0 && capture.draws.size() == 1, "missing headless draw");
    // Modify the guest after retirement. The second draw reuses the texture address.
    for (unsigned offset : {256u, 328u, 4096u})
        guest.engine->write(guest.base + offset, std::array<uint8_t, 4>{});
    check(guest.run(submit, flip, [&](unsigned) {
        check(capture.draws.size() == 1, "premature presentation record");
        return 0;
    }) == 0 && capture.draws.size() == 2, "missing simulated presentation");
    const auto& first = capture.draws[0];
    const auto& second = capture.draws[1];
    check(first.submit_pc == guest.base + 64 && first.flip_pc == guest.base + 96 &&
          first.commands_address == guest.base + 256 && first.shader_address == guest.base + 328 &&
          first.texture_address == guest.base + 4096, "wrong capture addresses");
    check(first.commands[0] == 0xc0057600 && first.shader[0] == 0x7e0002ff &&
          first.texture[0] == 220 && first.texture_version == 1 && second.texture[0] == 0 &&
          second.texture_version == 2, "capture lost snapshot");
    check(first.sync == std::array<gpu::SyncRecord, 4>{{{SyncKind::submit, 7},
          {SyncKind::complete, 7}, {SyncKind::flip, 7}, {SyncKind::discard, 7}}} &&
          second.sync == std::array<gpu::SyncRecord, 4>{{{SyncKind::submit, 8},
          {SyncKind::complete, 8}, {SyncKind::flip, 8}, {SyncKind::presented, 8}}},
          "wrong capture sync");

    // A readable mapping at guest address zero is valid for the recorder.
    DrawGuest mapped(directory, 'A');
    std::array<uint8_t, 72> commands{};
    mapped.engine->read(mapped.base + 256, commands);
    mapped.engine->map(0, 4096, 4);
    mapped.engine->write(0, commands);
    mapped.engine->write(mapped.base + 144, std::array<uint8_t, 8>{});
    mapped.session.start_capture(1);
    check(mapped.run(submit, flip) == 0, "mapped zero capture failed");
    const auto decoded = gpu::decode_capture(gpu::encode_capture(mapped.session.capture()));
    check(decoded.draws.size() == 1 && decoded.draws[0].commands_address == 0,
          "lost mapped zero address");
    unsigned rendered = 0;
    check(gpu::replay(decoded, [&](const gpu::Frame& frame) {
        ++rendered;
        check(frame.draw.fence == 7, "wrong mapped zero draw");
        return 0;
    }) == 0 && rendered == 1, "mapped zero replay failed");

    DrawGuest late(directory, 'A');
    check(late.run(submit, flip) == 0, "uncaptured draw failed");
    rejects([&]{ late.session.start_capture(1); }, "capture_started_late");
}

static void check_matching_alias(const std::filesystem::path& directory) {
    // The texture spans the last two command words and first two shader words.
    const std::array<uint8_t, 16> expected{0, 0, 0, 0, 0, 0, 0, 0, 0xff, 2, 0, 0x7e, 0, 0, 0x80, 0x3f};
    for (bool record : {false, true}) {
        DrawGuest guest(directory, 'A');
        const auto address = guest.base + 320;
        for (unsigned offset : {160u, 272u})
            guest.engine->write(guest.base + offset, std::bit_cast<std::array<uint8_t, 8>>(address));
        if (record) guest.session.start_capture(42);
        unsigned submits = 0, flips = 0;
        check(guest.run([&](const gpu::Triangle& draw, const auto&) {
            ++submits;
            check(draw.texture_address == address && draw.texture == expected, "wrong aliased texture");
            return 0;
        }, [&](unsigned fence) {
            ++flips;
            check(fence == 7, "wrong aliased fence");
            return 0;
        }) == 0 && submits == 1 && flips == 1, "aliased draw failed");
        if (!record) continue;

        const auto captured = gpu::decode_capture(gpu::encode_capture(guest.session.capture()));
        unsigned frames = 0;
        check(gpu::replay(captured, [&](const gpu::Frame& frame) {
            ++frames;
            check(frame.draw.texture == expected, "aliased replay diverged");
            return 0;
        }) == 0 && frames == 1, "missing aliased replay");

        auto snapshot = guest.session.last_submission().value();
        try {
            gpu::encode_submission(snapshot);
            throw std::runtime_error("PS5S accepted overlapping ranges");
        } catch (const gpu::Error& error) {
            check(std::string_view(error.reason) == "overlapping_submission_buffers", "wrong PS5S error");
        }
        for (unsigned byte : {7u, 15u}) {
            auto bad = snapshot;
            bad.resources.front().bytes[byte] ^= 1;
            gpu::FrameQueue queue;
            try {
                gpu::submit_snapshot(queue, bad);
                throw std::runtime_error("bridge accepted conflicting bytes");
            } catch (const gpu::Error& error) {
                check(std::string_view(error.reason) == "snapshot_conflict" &&
                      error.address == address + byte, "wrong conflicting byte");
            }
        }
    }
}

static void check_repeat(const std::filesystem::path& directory, bool advance) {
    DrawGuest guest(directory, 'A');
    // Replace the post-flip UD2 at +97 with a short jump back to +0.
    guest.engine->write(guest.base + 97, std::array<uint8_t, 2>{0xeb, 0x9d});
    unsigned expected = 7, submits = 0, flips = 0;
    auto run = [&] {
        return guest.run([&](const gpu::Triangle& draw, const gpu::ShaderPair&) {
            ++submits;
            check(draw.fence == expected, "wrong repeat submission");
            return 0;
        }, [&](unsigned fence) {
            ++flips;
            check(fence == expected, "wrong repeat flip");
            return 0;
        });
    };
    check(run() == 0 && submits == 1 && flips == 1, "first draw failed");
    if (advance) {
        expected = 8;
        // Update the guest's fence comparison, flip argument and release value.
        for (unsigned offset : {172u, 168u, 256u + 11*4})
            guest.engine->write(guest.base + offset, std::array<uint8_t, 1>{8});
        check(run() == 0 && submits == 2 && flips == 2, "next fence rejected");
        return;
    }
    try {
        run();
        throw std::runtime_error("accepted repeated fence");
    } catch (const gpu::Error& error) {
        check(std::string_view(error.reason) == "stale_fence" && error.offset == 11,
              "wrong repeated fence diagnostic");
    }
    check(submits == 1 && flips == 1, "stale draw reached renderer");
    cancelled(guest);
}

static void check_submit_dcb() {
    using namespace std::chrono_literals;
    constexpr uint64_t trap = 0x10000, ret = trap + 16, stack = 0x20000, packet = stack + 16;
    constexpr uint64_t buffer = 0x30000, end = buffer + 16384;
    auto engine = cpu::unicorn();
    engine->map(trap, 4096, 5);
    engine->map(stack, 4096, 6);
    engine->map(buffer, 16384, 6);
    engine->protect_data(buffer, 16384, 6);
    engine->write(trap, std::array<uint8_t, 1>{0xcc});
    engine->write(stack, std::bit_cast<std::array<uint8_t, 8>>(ret));
    loader::Binding binding{};
    binding.type = 7;
    binding.value = trap;
    binding.decision = loader::BindingDecision::bound;
    auto bind = [&](const char* name) {
        binding.symbol = name;
        binding.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, name};
        binding.selected = loader::Provider{binding.required, loader::ProviderSource::runtime, trap};
    };
    bind("6UzEidRZwkg#A#B"); // Multi-DCB has a different ABI.
    try {
        runtime::agc_submit_dcb(*engine, binding, trap, ret);
        throw std::runtime_error("accepted unrelated AGC submit");
    } catch (const std::invalid_argument&) {}
    bind("UglJIZjGssM#A#B");
    runtime::PreparedStartup startup{};
    startup.entry = {.rip = trap, .rsp = stack, .rdi = packet};
    startup.targets.emplace(trap, &binding);
    startup.graphics = runtime::agc_submit_dcb(*engine, binding, trap, ret);
    auto descriptor = [&](uint64_t address, uint32_t count, uint32_t flags = 0) {
        const std::array<uint64_t, 2> words{address, count | (uint64_t{flags} << 32)};
        engine->write(packet, std::bit_cast<std::array<uint8_t, 16>>(words));
    };
    auto reject = [&](uint64_t pointer, std::string_view reason) {
        try {
            startup.graphics->ranges({.rdi = pointer});
        } catch (const gpu::Error& e) {
            check(e.reason == reason && e.submit_pc == trap && e.queue_id == 1 && e.draw_index == 0,
                  "wrong DCB diagnostic");
            return;
        }
        throw std::runtime_error("accepted invalid DCB");
    };
    reject(0, "invalid_dcb_descriptor");
    reject(packet + 1, "invalid_dcb_descriptor");
    reject(stack + 4088, "invalid_dcb_descriptor");
    descriptor(buffer, 2, 1);
    reject(packet, "unsupported_dcb_flags");
    for (auto address : std::array<uint64_t, 5>{0, buffer + 1, end - 4, UINT64_MAX - 3, stack}) {
        descriptor(address, 2);
        reject(packet, "invalid_dcb_range");
    }
    for (uint32_t count : {0u, 65537u, UINT32_MAX}) {
        descriptor(buffer, count);
        reject(packet, "invalid_dcb_range");
    }
    // Exactly two words up to the mapping end. Retain the unknown command
    // for diagnostics without advancing the guest or submitting a draw.
    descriptor(end - 8, 2, 0xffffff00); // Tail padding is unspecified.
    engine->write(end - 8, std::array<uint8_t, 8>{0, 0xff, 0, 0xc0, 1, 0, 0, 0});
    runtime::Result result;
    runtime::run_prepared(*engine, startup, result, {}, std::chrono::steady_clock::now() + 5s);
    check(result.submission && result.submission->commands.address == end - 8 &&
          result.submission->commands.words == std::vector<gpu::Word>{0xc000ff00, 1} &&
          result.submission->vertex.words.empty() && result.submission->fragment.words.empty() &&
          result.submission->resources.empty() && result.submission->queue_id == 1 &&
          result.reason == "unsupported_operation" && result.exit.state.rip == trap + 1,
          "wrong command-only DCB capture");

    // Reuse the result with both DCBs still readable. Only the new packet
    // may be observed, before the decoder reports its unsupported operation.
    descriptor(buffer, 2);
    engine->write(buffer, std::array<uint8_t, 8>{0, 0xff, 0, 0xc0, 2, 0, 0, 0});
    runtime::Limits limits;
    unsigned observed{};
    bool selected{};
    limits.observe_submission = [&](const auto& capture, auto) {
        ++observed;
        selected = result.submission && &capture == &*result.submission && !result.graphics_error &&
                   capture.commands.address == buffer &&
                   capture.commands.words == std::vector<gpu::Word>{0xc000ff00, 2};
    };
    runtime::run_prepared(*engine, startup, result, limits, std::chrono::steady_clock::now() + 5s);
    check(observed == 1 && selected && result.reason == "unsupported_operation" &&
          result.graphics_error && result.graphics_error->word_address == buffer,
          "wrong DCB or stale error during observation");

    // Identical bytes at a live AGC boundary require session ownership and
    // initialized driver state. No prior generated capture may escape.
    startup.origin = gpu::Origin::live;
    limits.record_draw_inputs = true;
    runtime::run_prepared(*engine, startup, result, limits, std::chrono::steady_clock::now() + 5s);
    check(observed == 1 && !result.submission_for_file() && !result.draw_inputs &&
          !result.submission_registration && result.reason == "invalid_agc_setup" &&
          result.graphics_error && result.graphics_error->queue_id == 1,
          "unverified live DCB published a submission");
    startup.origin = gpu::Origin::generated;
    startup.entry.rdi = stack + 4088;
    runtime::run_prepared(*engine, startup, result, limits, std::chrono::steady_clock::now() + 5s);
    check(observed == 1 && !result.submission_for_file() && result.reason == "invalid_dcb_descriptor" &&
          result.graphics_error && result.graphics_error->address == stack + 4088 &&
          result.graphics_error->bytes == 16 && result.graphics_error->queue_id == 1 &&
          result.graphics_error->draw_index == 0 && result.graphics_error->submit_pc == trap,
          "rejected DCB retained a capture or lost descriptor diagnostics");

    // The previous caller cannot qualify a new trap with an unreadable stack.
    startup.entry.rdi = packet;
    startup.entry.rsp = stack + 4096;
    runtime::run_prepared(*engine, startup, result, limits, std::chrono::steady_clock::now() + 5s);
    check(observed == 1 && !result.return_pc && !result.caller_word && !result.submission &&
          !result.graphics_error && result.reason == "service_boundary",
          "unreadable caller reused a previous submit continuation");
}

static void check_boundary(const std::filesystem::path& directory) {
    using namespace std::chrono_literals;
    for (int scenario = 0; scenario < 7; ++scenario) {
        DrawGuest guest(directory, 'A');
        const auto base = guest.base;
        loader::Binding binding{}, other{};
        binding.deferred = true;
        runtime::PreparedStartup startup{};
        // Supply a saved continuation on the fixture's readable data page.
        startup.entry = {.rip = base, .rsp = base + 4200};
        guest.engine->write(startup.entry.rsp, std::bit_cast<std::array<uint8_t, 8>>(base + 112));
        startup.targets.emplace(base + 64, &binding);
        unsigned calls = 0;
        if (scenario) {
            startup.graphics = runtime::GraphicsSite{
                base + 64, base + (scenario == 1 ? 113 : 112), scenario == 2 ? &other : &binding,
                [&](const cpu::Registers& regs) {
                    ++calls;
                    const auto command_bytes = scenario == 6 ? 71u : 72u;
                    return runtime::SubmissionRanges{23, {regs.rdi, command_bytes}, {regs.rax + 12, 12},
                        {regs.rax, 12}, {{regs.r11, 16}, {base + (scenario == 3 ? 8192 : 4120), 4}}};
                }};
        }
        if (scenario == 4)
            guest.engine->write(base + 284, std::array<uint8_t, 4>{0, 0xff, 1, 0xc0});
        runtime::Result result;
        runtime::Limits limits;
        unsigned observed{};
        bool complete{};
        limits.observe_submission = [&](const auto& capture, auto addresses) {
            ++observed;
            complete = result.submission && &capture == &*result.submission &&
                       capture.resources.size() == 2 && !result.graphics_error &&
                       addresses == std::array<uint64_t, 2>{};
            if (scenario == 5) throw std::runtime_error("offline host");
        };
        runtime::run_prepared(*guest.engine, startup, result, limits, std::chrono::steady_clock::now() + 5s);
        const bool captured = scenario == 4 || scenario == 5;
        check(observed == unsigned(captured) && complete == captured, "wrong submission observation");
        check(result.exit.trap_pc == base + 64 && result.exit.state.rip == base + 65,
              "submission resumed");
        if (scenario < 3) {
            check(!calls && !result.submission && !result.graphics_error &&
                  result.reason == "unresolved_call", "captured unrelated service");
            continue;
        }
        check(calls == 1 && result.stage == "graphics_submission", "missed submission site");
        if (scenario == 3 || scenario == 6) {
            check(!result.submission && result.graphics_error && result.graphics_error->queue_id == 23 &&
                  result.graphics_error->draw_index == 0 && result.graphics_error->submit_pc == base + 64,
                  "missing failed submission identity or published partial submission");
            if (scenario == 3)
                check(result.reason == "resource_range" && result.graphics_error->address == base + 8192 &&
                      result.graphics_error->offset == 1, "lost unreadable resource");
            else
                check(result.reason == "unaligned_submission_buffer" &&
                      result.graphics_error->address == result.exit.state.rdi &&
                      result.graphics_error->bytes == 71, "lost invalid command extent");
            continue;
        }
        check(result.submission && result.submission->origin == gpu::Origin::generated &&
              result.submission->resources.size() == 2 && result.submission->queue_id == 23,
              "lost submission metadata");
        if (scenario == 4)
            check(result.reason == "unsupported_operation" && result.graphics_error &&
                  result.graphics_error->operation == 0xc001ff00 &&
                  result.graphics_error->word_address == base + 284, "lost unsupported packet");
        else
            check(result.reason == "submission_decoded" && !result.graphics_error, "decode failed");
    }
}

static void check_failed_frame(const std::filesystem::path& directory, unsigned word,
                               uint32_t value, std::string_view reason, unsigned offset) {
    DrawGuest guest(directory, 'M');
    guest.session.start_capture(42);
    unsigned submits = 0, flips = 0, presentations = 0;
    auto run = [&] {
        return guest.run([&](const auto&, const auto&) { ++submits; return 0; },
                         [&](unsigned) { ++flips; return 0; },
                         [&](unsigned) { ++presentations; return 0; });
    };
    check(run() == 0, "first frame failed");
    // Only mutate the next record after the first simulated presentation.
    constexpr unsigned second = 256 + 24 * 4;
    guest.engine->write(guest.base + second + word * 4,
                        std::bit_cast<std::array<uint8_t, 4>>(value));
    try {
        run();
        throw std::runtime_error("invalid second frame accepted");
    } catch (const gpu::Error& error) {
        check(error.reason == reason && error.offset == offset, "wrong second frame diagnostic");
    }
    const auto& raw = guest.session.last_submission();
    check(guest.session.capture().draws.size() == 1, "rejected frame credited");
    if (reason == "texture_range") {
        check(!raw, "retained previous submission after bad range");
    } else {
        check(raw && raw->sequence == 2 && raw->origin == gpu::Origin::generated,
              "missing rejected submission");
        guest.engine->write(guest.base + second + word * 4, std::array<uint8_t, 4>{});
        gpu::FrameQueue queue;
        try {
            gpu::submit_snapshot(queue, gpu::decode_submission(gpu::encode_submission(*raw)));
            throw std::runtime_error("replayed unsupported shader");
        } catch (const gpu::Error& error) {
            check(error.reason == reason && error.offset == offset && error.operation == value &&
                  error.queue_id == 42 && error.draw_index == 1 && error.submit_pc == guest.base + 64 &&
                  error.word_address == guest.base + second + word * 4 &&
                  std::string_view(error.stage) == "fragment", "offline error diverged");
        }
    }
    check(submits == 1 && flips == 1 && presentations == 1, "invalid frame reached renderer");
    cancelled(guest);
}

int main(int argc, char** argv) try {
    check(argc == 2, "expected draw fixture directory");
    const std::filesystem::path directory = argv[1];
    check_deadline();
    check_fixtures(directory);
    check_capture(directory);
    check_matching_alias(directory);
    check_boundary(directory);
    check_submit_dcb();
    check_repeat(directory, false);
    check_repeat(directory, true);
    check_failed_frame(directory, 20, 0x050f0100, "unsupported_fragment_opcode", 2);
    check_failed_frame(directory, 4, 0x2ffc, "texture_range", 4);
    unsigned submits = 0, flips = 0;
    auto run = [&](DrawGuest& guest, char variant, int submit_result = 0, int flip_result = 0) {
        const bool b = variant == 'B';
        submits = flips = 0;
        return guest.run([&](const gpu::Triangle& draw, const gpu::ShaderPair& pair) {
            ++submits;
            check(draw.fence == (b ? 8 : 7) && pair.gain == (b ? 0.5f : 1.f), "wrong draw");
            check(draw.texture[0] == (b ? 100 : 220) && draw.texture[1] == (b ? 200 : 40),
                  "wrong texture");
            return submit_result;
        }, [&](unsigned fence) {
            ++flips;
            check(fence == (b ? 8 : 7), "wrong flip");
            return flip_result;
        });
    };
    for (char variant : {'A', 'B'}) {
        DrawGuest guest(directory, variant);
        check(run(guest, variant) == 0 && submits == 1 && flips == 1, "draw failed");
    }
    {
        DrawGuest guest(directory, 'A');
        guest.session.start_capture(1);
        check(run(guest, 'A', 9) == 9 && submits == 1 && !flips, "flipped after failed submit");
        check(guest.session.capture().draws.empty(), "captured failed callback");
        cancelled(guest);
    }
    {
        DrawGuest guest(directory, 'B');
        guest.session.start_capture(1);
        check(run(guest, 'B', 0, 10) == 10 && flips == 1, "lost flip failure");
        check(guest.session.capture().draws.empty(), "captured failed callback");
        cancelled(guest);
    }
    // Simulate a presentation error after a successful completion and flip.
    {
        DrawGuest guest(directory, 'A');
        guest.session.start_capture(1);
        unsigned stage = 0;
        int rc = guest.run([&](const gpu::Triangle&, const gpu::ShaderPair&) {
            check(stage++ == 0, "submit order");
            return 0;
        }, [&](unsigned fence) {
            check(stage++ == 1 && fence == 7, "flip order");
            return 0;
        }, [&](unsigned fence) {
            check(stage++ == 2 && fence == 7, "presentation order");
            return 11;
        });
        check(rc == 11 && stage == 3, "lost presentation failure");
        check(guest.session.capture().draws.empty(), "captured failed callback");
        cancelled(guest);
    }
    auto reject = [&](unsigned at, uint32_t value, std::string_view reason, unsigned offset,
                      unsigned expected_submits = 0) {
        DrawGuest guest(directory, 'A');
        // Only the test harness changes a verified snapshot, after loading.
        guest.engine->write(guest.base + at, std::bit_cast<std::array<uint8_t, 4>>(value));
        try {
            run(guest, 'A');
            throw std::runtime_error("accepted invalid draw");
        } catch (const gpu::Error& e) {
            check(e.reason == reason && e.offset == offset, "wrong draw diagnostic");
        }
        check(submits == expected_submits && !flips, "unexpected callback for rejected draw");
        cancelled(guest);
    };
    reject(144, 0x2ffc, "command_range", 0);
    reject(152, 0x2ffc, "shader_range", 0);
    reject(160, 0x2ffc, "texture_range", 4);
    reject(168, 8, "flip_fence_mismatch", 11, 1);
    constexpr unsigned commands = 256;
    reject(commands + 4*4, 0x3000, "missing_range", 0);
    reject(commands + 7*4, 0xc001ff00, "unsupported_operation", 7);
    reject(commands + 19*4, 0x7fc00000, "invalid_gain", 1);
    reject(commands + 20*4, 0x020f0101, "unsupported_texture_slot", 2);
    reject(commands + 22*4, 0x01010100, "unsupported_vertex_mask", 1);
    DrawGuest restarted(directory, 'A');
    check(run(restarted, 'A') == 0 && flips == 1, "restart failed");
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
