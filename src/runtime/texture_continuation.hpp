#pragma once
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"
#include "services/heap.hpp"
#include <bit>
#include <stop_token>

namespace ps5::runtime {
// One synchronous upload at a time. Only a checked guest RET can advance
// the sequence. The direct mapping survives release of the source buffer.
class TextureUpload {
    enum class Step { allocate, label, map, owner, limit, clear, copy, release };
    Step step{Step::allocate};
    const TextureSites* pinned{};
    uint64_t source{}, bytes{}, physical{}, destination{}, size{};
    uint64_t row{}, width{}, pitch{};

    static uint64_t word(cpu::Engine& engine, uint64_t address) {
        std::array<uint8_t, 8> data{};
        if (engine.memory().read(address, data) != cpu::CopyResult::ok)
            throw std::runtime_error("texture_local_unreadable");
        return std::bit_cast<uint64_t>(data);
    }

    using Clock = std::chrono::steady_clock;
    bool uploaded(cpu::Engine& engine, std::stop_token cancel, Clock::time_point deadline) const {
        std::vector<uint8_t> expected(pitch), actual(pitch);
        for (uint64_t y = 0; y < row; ++y) {
            if (cancel.stop_requested() || Clock::now() >= deadline) return false;
            if (engine.memory().read(source + y * width, std::span(expected).first(width)) != cpu::CopyResult::ok ||
                engine.memory().read(destination + y * pitch, actual) != cpu::CopyResult::ok ||
                expected != actual) return false;
        }
        return true;
    }

    std::optional<PlatformCall> select(const TextureSites& sites, cpu::Engine& engine,
                                       const services::Heap& heap, const services::DirectMemory& direct,
                                       uint64_t pixels, uint64_t extent, const cpu::Exit& exit, uint64_t ret) const {
        const auto& r = exit.state;
        auto match = [&](const PlatformCall& call) {
            return exit.reason == cpu::Reason::service && exit.trap_pc == call.trap_pc &&
                   r.rip == call.trap_pc + 1 && ret == call.return_pc && r.rsp == call.rsp;
        };
        if (sites.mapping_only) {
            if (pixels || extent || (step == Step::allocate && r.rdi != sites.allocate.length)) return {};
        } else if (sites.registration) {
            const auto& reg = *sites.registration;
            if (pixels || extent || !reg.width || !reg.rows || reg.rows > services::Heap::capacity / reg.width ||
                !heap.contains(reg.pixels, reg.width * reg.rows)) return {};
            pixels = reg.pixels;
            extent = reg.width * reg.rows;
        } else if (!extent || !heap.owns(pixels, extent)) return {};
        if (active() && (pixels != source || extent != bytes)) return {};
        switch (step) {
        case Step::allocate: {
            auto call = sites.allocate;
            if (!match(call) || !r.rdi || r.rdi > services::DirectMemory::capacity ||
                !call.source || r.rdi % call.source || r.rsi != call.source || r.rdx != 12 || r.rcx != call.output ||
                extent > r.rdi) return {};
            call.length = r.rdi;
            return call;
        }
        case Step::label:
            if (!match(sites.label)) return {};
            return sites.label;
        case Step::map: {
            auto call = sites.map;
            if (!match(call) || r.r8 != physical || r.rsi != size) return {};
            call.length = size;
            return call;
        }
        case Step::owner:
        case Step::limit: {
            if (!sites.registration || !direct.mapped(destination, size) ||
                !engine.gpu_readable(destination, size)) return {};
            const auto& call = step == Step::owner ? sites.registration->owner : sites.registration->limit;
            if (!match(call) || r.rdi != call.output) return {};
            return call;
        }
        case Step::clear:
            if (!match(sites.clear)) return {};
            return sites.clear;
        case Step::copy: {
            auto call = sites.copy;
            if (!match(call) || !direct.mapped(destination, size)) return {};
            // Guest locals hold uint32_t row and RGBA8 pitch in pixels.
            const auto locals = word(engine, sites.row_pitch);
            const auto stride = (locals >> 32) * 4;
            if (sites.registration && (r.rdx != sites.registration->width ||
                word(engine, sites.row_pitch + 56) != ((r.rdx / 4) << 32 | sites.registration->rows))) return {};
            if (uint32_t(locals) != row || !r.rdx || r.rdx % 4 || r.rdx > stride ||
                stride > 1024 * 1024 || bytes % r.rdx || bytes / r.rdx > size / stride ||
                (row && (width != r.rdx || pitch != stride)) ||
                r.rsi != source + row * r.rdx || r.rdi != destination + row * stride ||
                !heap.contains(r.rsi, r.rdx) || !engine.gpu_readable(r.rdi, stride)) return {};
            call.output = r.rdi;
            call.source = r.rsi;
            call.length = r.rdx;
            call.options = stride;
            return call;
        }
        case Step::release: {
            auto call = sites.release;
            if (!match(call) || r.rdi != source || !direct.mapped(destination, size) ||
                !engine.gpu_readable(destination, size)) return {};
            call.output = source;
            return call;
        }
        }
        return {};
    }

public:
    // The profile lives for the session. Pin the caller at allocation,
    // including its output slots, until the sequence has returned.
    const TextureSites& layout(const MainCall& main, uint64_t rsp) {
        if (!active()) {
            pinned = &main.texture.value();
            for (const auto* alt : {&main.nested_texture, &main.direct_mapping, &main.standalone})
                if (*alt && (*alt)->allocate.rsp == rsp) pinned = &alt->value();
        }
        return *pinned;
    }

    bool active() const { return step != Step::allocate; }

    std::optional<PlatformCall> dispatch(const TextureSites& sites, cpu::Engine& engine,
                                         const services::Heap& heap, const services::DirectMemory& direct,
                                         uint64_t pixels, uint64_t extent, cpu::Exit& exit, uint64_t ret,
                                         std::stop_token cancel, Clock::time_point deadline) const {
        auto call = select(sites, engine, heap, direct, pixels, extent, exit, ret);
        const bool verify = call && step == Step::release;
        if (!check(engine, exit, verify, cancel, deadline)) return {};
        return call;
    }

    bool check(cpu::Engine& engine, cpu::Exit& exit, bool verify,
               std::stop_token cancel, Clock::time_point deadline) const {
        const bool mismatch = verify && !uploaded(engine, cancel, deadline);
        // Verification polls both limits. An interrupted comparison is not a mismatch.
        if (cancel.stop_requested() || Clock::now() >= deadline) {
            exit.reason = cpu::Reason::cancelled;
            exit.detail = cancel.stop_requested() ? "cancelled" : "deadline";
        } else if (mismatch) {
            exit.reason = cpu::Reason::fault;
            exit.detail = "texture_upload_mismatch";
        } else {
            return true;
        }
        engine.cancel();
        return false;
    }

    // Borrowed pixels have no free call. Compare them at the last checked
    // row return, before any other guest instruction can modify the source.
    bool finish_borrowed(cpu::Engine& engine, cpu::Exit& exit, std::stop_token cancel, Clock::time_point deadline) {
        if (step != Step::release || !pinned->registration) return false;
        if (!check(engine, exit, true, cancel, deadline)) return false;
        *this = {};
        return true;
    }

    void returned(cpu::Engine& engine, const PlatformCall& call, uint64_t pixels, uint64_t extent) {
        switch (step) {
        case Step::allocate:
            source = pinned->registration ? pinned->registration->pixels : pixels;
            bytes = pinned->registration ? pinned->registration->width * pinned->registration->rows : extent;
            size = call.length;
            physical = word(engine, call.output);
            step = Step::label;
            break;
        case Step::label: step = Step::map; break;
        case Step::map:
            destination = word(engine, call.output);
            if (pinned->mapping_only) *this = {};
            else step = pinned->registration ? Step::owner : Step::clear;
            break;
        case Step::owner: step = Step::limit; break;
        case Step::limit: step = Step::clear; break;
        case Step::clear: step = Step::copy; break;
        case Step::copy:
            width = call.length;
            pitch = call.options;
            if (++row == bytes / width) step = Step::release;
            break;
        case Step::release: *this = {}; break;
        }
    }
};
}
