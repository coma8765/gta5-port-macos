#pragma once

namespace {
// Exercise the paused Automatic queue with the generated three-draw submission.
void automatic_cancellation(gpu::SubmissionCapture source, const gpu::TiledSurface& target) {
    auto engine = cpu::unicorn();
    services::ScopedMap mappings;
    services::ScopedShader shaders;
    constexpr uint64_t output = 0x80000, descriptor = output+16, stack = output+64,
                       attr = output+96, entries = output+192;
    engine->map(output, 16384, 6);
    auto write = [&](uint64_t address, auto data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    uint64_t physical{};
    auto map = [&](uint64_t address, size_t bytes) {
        auto all = [](auto...) { return true; };
        write(output, address);
        check(!mappings.map(*engine, {.rdi=output, .rsi=bytes, .rdx=0x32, .rcx=0x10, .r8=physical}, all, all));
        physical += bytes;
    };
    map(source.commands.address, 65536);
    map(target.address, target.size);
    auto owned = [&](uint64_t at, size_t n, bool) { return mappings.owns_virtual(at, n); };
    for (const auto& r : source.resources) {
        if (!owned(r.address, r.bytes.size(), false)) map(r.address & ~65535ull, 65536);
        engine->write(r.address, r.bytes);
    }
    // The fixture has relocated SH metadata. Restore the original offsets
    // before asking the session registry to relocate each header itself.
    for (const auto& r : source.resources) {
        if (r.address < 0x300000000 || !(r.address & 65536)) continue;
        write(r.address+8, uint64_t{96-8});
        write(r.address+16, uint64_t{});
        write(r.address+32, uint64_t{152-32});
        write(r.address+156, uint32_t{});
        check(!shaders.create(engine->memory(), output, r.address, r.address-65536, owned));
    }
    source.resources.clear();
    source.origin = gpu::Origin::live;
    const auto& words = source.commands.words;
    write(descriptor, std::array<uint64_t,2>{source.commands.address, words.size()});
    engine->write(source.commands.address, {reinterpret_cast<const uint8_t*>(words.data()), words.size()*4});
    ScopedVideo video;
    check(video.dispatch(*engine, mappings, services::video_out_open_nid, {.rdi=255}) == 1);
    check(!video.dispatch(*engine, mappings, services::video_attribute_nid,
        {.rsp=stack, .rdi=attr, .rsi=0x8000000000000000ull, .rcx=target.width, .r8=target.height}));
    write(entries, target.address);
    check(!video.dispatch(*engine, mappings, services::video_buffers_nid,
        {.rsp=stack, .rdi=1, .rcx=entries, .r8=1, .r9=attr}));

    QueueCompletion queue(gpu::video_slot_count);
    enum class Stop { before, render, publish, writing, reject };
    for (auto point : {Stop::before, Stop::render, Stop::publish, Stop::writing, Stop::reject}) {
        auto capture = source;
        std::stop_source cancel;
        bool rendered{}, staged{};
        if (point == Stop::before) cancel.request_stop();
        SessionRender render = [&](const RealtimeSubmission& input, const cpu::Engine&, std::stop_token stop,
                                   const SessionCommit& commit) {
            check(stop == cancel.get_token() && !stop.stop_requested() && input.attachment.surface == target);
            rendered = true;
            if (point == Stop::reject) throw std::runtime_error("invalid_artifact");
            if (point == Stop::render) cancel.request_stop();
            commit(RealtimeCompletion{});
            return RealtimeCompletion{};
        };
        auto ticks = [&] {
            staged = true;
            if (point == Stop::publish) cancel.request_stop();
            return uint64_t{5};
        };
        InterruptedCommit interrupted(*engine, cancel, 2);
        try {
            execute_scoped_automatic(interrupted, mappings, shaders, video, capture, descriptor, owned, ticks,
                                     queue, 0, render, nullptr, false, cancel.get_token());
            check(false);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != (point == Stop::reject ? "invalid_artifact" : "cancelled")) throw;
        }
        check(rendered == (point != Stop::before) && staged == (point == Stop::publish || point == Stop::writing));
        check((interrupted.calls() != 0) == (point == Stop::writing));
        check(video.fresh_graphics() && queue.reserve(0).slot_ticket == 1);
        runtime::validate_agc_submission(*engine, source, descriptor); // Includes embedded scratch labels.
    }
}
}
