#pragma once
#include "profile.hpp"
#include "runtime/bounded.hpp"
#include "runtime/native_startup.hpp"
#include <bit>

namespace ps5::runtime::live_profile {
// Later checkpoints reuse the same imports at multiple call sites. A new
// checkpoint adds a verified call sequence but does not allocate new traps.
struct Mastering {
    uint64_t bias, frame;
    struct Step {
        Through stage;
        PlatformCall site;
    };
    std::vector<Step> steps;

    Mastering(uint64_t bias, uint64_t frame, auto activate) : bias(bias), frame(frame) {
        const auto sp = frame - 760;
        const auto query = activate(Through::sampler_query, 0x22527c0, "0eFLVCfWVds#G#H");
        const auto create = activate(Through::sampler_create, 0x22527c8, "cLV4aiT9JpA#G#H");
        const auto lookup = activate(Through::voice, 0x22527d8, "MwmHz8pAdAo#G#H");
        const auto control = activate(Through::control, 0x2252800, "uu94irFOGpA#G#H");
        const auto run = activate(Through::voice_run, 0x2252808, "AbYvTOZ8Pts#G#H");
        steps.push_back({Through::master_copy, {Service::copy,
            activate(Through::copy, 0x2252680, "Q3VBxCXhUHs#D#E"), bias + 0x17478,
            sp - 32, frame - 688, bias + 0x21f4378, 184}});
        steps.push_back({Through::master_query, {Service::rack_query, query, bias + 0x16daf, sp,
            frame - 72, 12288, 0, frame - 688}});
        steps.push_back({Through::master_alloc, {Service::allocate, allocation_trap, bias + 0x16dd0,
            sp, 0, 0, 230}});
        steps.push_back({Through::master_create, {Service::rack_create, create, bias + 0x16e0e, sp,
            bias + 0x2272528, frame - 72, 12288, frame - 688}});
        for (unsigned i = 0; i < 3; ++i)
            steps.push_back({Through::master_voices, {Service::voice_handle, lookup, bias + 0x16e6b,
                sp, bias + 0x2272530 + 8 * i, i}});
        auto play = [&](Through stage, uint64_t handle) {
            steps.push_back({stage, {Service::voice_run, run, bias + 0x17410, sp - 64, frame - 792, handle, 1}});
        };
        for (unsigned i = 0; i < 5; ++i) {
            const auto stage = i ? Through::routes : Through::first_route;
            steps.push_back({stage, {Service::voice_control, control, bias + 0x174d7, sp - 80, frame - 800, 0x2000 + i}});
            if (i == 2)
                steps.push_back({stage, {Service::voice_control, control, bias + 0x174d7, sp - 80, frame - 800, 0x3000}});
            play(i ? Through::routes : Through::first_play, 0x2000 + i);
        }
        for (unsigned i = 0; i < 3; ++i)
            steps.push_back({Through::master_setup, {Service::voice_control, control, bias + 0x1754e,
                sp - 64, frame - 792, 0x4000 + i}});
        for (unsigned i = 0; i < 3; ++i) {
            steps.push_back({i ? Through::outputs : Through::output,
                {Service::voice_control, control, bias + 0x175b8, sp - 64, frame - 792, 0x4000 + i}});
            play(i ? Through::outputs : Through::output_play, 0x4000 + i);
        }
    }

    bool verify(cpu::GuestMemory& memory, const Result& result, Through through) const {
        const auto& r = result.exit.state;
        auto read = [&](uint64_t address, auto expected) {
            std::array<uint8_t, sizeof(expected)> bytes{};
            return memory.read(address, bytes) == cpu::CopyResult::ok &&
                   std::bit_cast<decltype(expected)>(bytes) == expected;
        };
        constexpr uint64_t workspace = services::Heap::base + 0x11340;
        const bool queried = through >= Through::master_query;
        const bool allocated = through >= Through::master_alloc;
        const bool created = through >= Through::master_create;
        constexpr auto options = [] {
            std::array<uint32_t, 46> data{};
            data[0] = 184;
            data[19] = 512;
            data[20] = 3;
            data[21] = 1;
            data[44] = data[45] = 8;
            return data;
        }();
        if ((through < Through::audio_zero && !read(frame - 688, options)) || result.mastering_queried != queried ||
            result.mastering_handle.has_value() != created ||
            (through < Through::resource_allocation &&
             result.allocation != (allocated ? workspace : services::Heap::base + 0x11270)) ||
            (created && (result.mastering_handle != 5 || !read(bias + 0x2272528, uint64_t{5}))) ||
            (queried && through < Through::audio_zero && !read(frame - 72, std::array<uint64_t, 7>{allocated ? workspace : 0, 230}))) return false;

        unsigned handles = 0, commands = 7, events = 1;
        const PlatformCall* next = nullptr;
        for (const auto& step : steps) {
            if (step.stage > through) { next = &step.site; break; }
            if (step.site.service == Service::voice_handle) {
                if (!read(step.site.output, uint64_t{0x4000} + handles)) return false;
                ++handles;
            }
            commands += step.site.service == Service::voice_control;
            events += step.site.service == Service::voice_run;
        }
        if (result.voice_returns != 6 + handles || result.voice_controls != commands ||
            result.play_events != events || !result.voice_playing) return false;
        if (through > Through::outputs) return true;
        if (!next)
            return result.target_identity && result.target_identity->module == "libkernel.prx" &&
                result.target == "nsYoNRywwNg#C#D" && result.slot == bias + 0x22527e0 &&
                result.return_pc == bias + 0x170fe && r.rsp == frame - 760 && r.rdi == frame - 696;
        if (result.exit.trap_pc != next->trap_pc || result.return_pc != next->return_pc ||
            r.rsp != next->rsp) return false;
        switch (next->service) {
        case Service::rack_query: return r.rdi == 12288 && r.rsi == frame - 688 && r.rdx == frame - 72;
        case Service::allocate: return r.rdi == 230;
        case Service::rack_create:
            return r.rdi == 1 && r.rsi == 12288 && r.rdx == frame - 688 && r.rcx == frame - 72 &&
                   r.r8 == bias + 0x2272528;
        case Service::voice_handle: return r.rdi == 5 && !r.rsi && r.rdx == bias + 0x2272530;
        case Service::voice_control:
            if (r.rdi != next->source || r.rsi != next->output) return false;
            if (next->return_pc == bias + 0x174d7)
                return read(r.rsi, std::array<uint32_t, 6>{24, 5, 0, 0, 0x4000, 0});
            if (next->return_pc == bias + 0x1754e)
                return read(r.rsi, std::array<uint32_t, 4>{16, 0x30000000, 2, 0});
            return read(r.rsi, std::array<uint32_t, 4>{16, 0x30000005, uint32_t(r.rdi - 0x4000), 0});
        case Service::voice_run:
            return r.rdi == next->source && r.rsi == next->output && r.rdx == 1 &&
                   read(r.rsi, std::array<uint32_t, 3>{2, 1024, 1});
        default: return false;
        }
    }
};
}
