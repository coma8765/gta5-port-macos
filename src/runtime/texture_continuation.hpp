#pragma once
#include "runtime/bounded.hpp"
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"
#include "services/heap.hpp"
#include <bit>
#include <stop_token>

namespace ps5::runtime {
class MappedBuffers {
    std::map<uint64_t, uint64_t> buffers;
public:
    void record(uint64_t base, uint64_t size) { buffers.emplace(base, size); }

    std::optional<PlatformCall> copy(PlatformCall site, const cpu::Exit& exit,
                                     const services::Heap& heap, const services::DirectMemory& direct,
                                     cpu::Engine& engine, bool update = false) const {
        const auto& r = exit.state;
        if (site.image_descriptor && (!update || !site.options)) return {};
        const auto it = buffers.find(r.rdi);
        if (it == buffers.end() || !direct.mapped(r.rdi, it->second) ||
            site.service != Service::copy || exit.reason != cpu::Reason::service ||
            exit.trap_pc != site.trap_pc || r.rip != site.trap_pc + 1 || r.rsp != site.rsp ||
            r.rsp > UINT64_MAX - 40 || r.rbp != r.rsp + 40 || !r.rdx || r.rdx > site.length ||
            r.rdx > it->second || !engine.gpu_readable(r.rdi, r.rdx)) return {};
        if (update) {
            // The heap-backed caller also pins its descriptor slot. The
            // other caller passes a 16-byte record from its own stack.
            const uint64_t parent = site.options ? 0x58 : 0x3a8;
            if (r.rdx != site.length || r.rsi != site.source || !site.parent_return ||
                r.rsp > UINT64_MAX - parent) return {};
            auto word = [&](uint64_t address) -> std::optional<uint64_t> {
                std::array<uint8_t, 8> data{};
                if (engine.memory().read(address, data) != cpu::CopyResult::ok) return {};
                return std::bit_cast<uint64_t>(data);
            };
            const auto descriptor = word(r.rsp + 8);
            // A descriptor may be stack-backed. If its word touches the session
            // heap, the entire word must belong to a single live allocation.
            if (descriptor && heap.overlaps_arena(*descriptor, 8) &&
                !heap.contains(*descriptor, 8)) return {};
            if (!descriptor || !*descriptor || descriptor != word(r.rsp + 32) ||
                word(r.rsp + 40) != r.rsp + parent || word(r.rsp + 48) != site.parent_return) return {};
            if (site.options) {
                if (!heap.contains(r.rsi, r.rdx) || !heap.contains(site.options, 8) ||
                    word(site.options) != descriptor) return {};
                if (!site.image_descriptor && !heap.contains(*descriptor, 8)) return {};
            } else if (site.length != 16 || r.rsi < r.rsp + 56 || r.rsi > r.rsp + parent - 16) return {};
            if (site.image_descriptor) {
                // This caller uploads the entire view. Both saved pointers
                // and the live slot must identify the profiled image record.
                if (*descriptor != site.image_descriptor || *descriptor > UINT64_MAX - 15 ||
                    heap.overlaps_arena(*descriptor, 16)) return {};
                const auto metadata = word(*descriptor + 8);
                if (!metadata || uint64_t(uint32_t(*metadata)) * 16 != r.rdx) return {};
            }
            const auto address = word(*descriptor);
            if (!address || (*address & 0xffffffffffffull) != r.rdi) return {};
            if (site.image_descriptor && ((*address >> 48) & 0x3fff) != 16) return {};
        } else if (!heap.contains(r.rsi, r.rdx)) return {};
        std::array<uint8_t, 4> length{};
        std::array<uint8_t, 8> source{};
        if (engine.memory().read(r.rbp - 20, length) != cpu::CopyResult::ok ||
            engine.memory().read(r.rbp - 16, source) != cpu::CopyResult::ok ||
            std::bit_cast<uint32_t>(length) != r.rdx || std::bit_cast<uint64_t>(source) != r.rsi) return {};
        site.output = r.rdi;
        site.source = r.rsi;
        site.length = r.rdx;
        return site;
    }
};

// One synchronous upload at a time. Only a checked guest RET advances it.
class TextureUpload {
    enum class Step { allocate, label, map, owner, limit, view_owner, view_limit, clear, copy, release };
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
            if (cancel.stop_requested() || (deadline != Clock::time_point::max() && Clock::now() >= deadline))
                return false;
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
        if (sites.registration) {
            const auto& reg = *sites.registration;
            if (pixels || extent) return {};
            if (reg.pixels) {
                if (!reg.width || !reg.rows || reg.rows > services::Heap::capacity / reg.width ||
                    !heap.contains(reg.pixels, reg.width * reg.rows)) return {};
            } else if (reg.width || reg.rows) return {};
            pixels = reg.pixels;
            extent = reg.width * reg.rows;
        } else if (!extent || !heap.owns(pixels, extent)) return {};
        if (active() && (pixels != source || extent != bytes)) return {};
        switch (step) {
        case Step::allocate: {
            auto call = sites.allocate;
            if (!match(call) || !r.rdi || r.rdi > services::DirectMemory::capacity ||
                !call.source || r.rdi % call.source || r.rsi != call.source || r.rdx != 12 || r.rcx != call.output ||
                extent > r.rdi || (sites.buffer_only() && r.rdi != call.length)) return {};
            call.length = r.rdi;
            return call;
        }
        case Step::label:
            if (!match(sites.label)) return {};
            return sites.label;
        case Step::map: {
            auto call = sites.map;
            if (!match(call) || r.r8 != physical || r.rsi != size ||
                (sites.buffer_only() && size != call.length)) return {};
            call.length = size;
            return call;
        }
        case Step::owner:
        case Step::limit:
        case Step::view_owner:
        case Step::view_limit: {
            if (!sites.registration || !direct.mapped(destination, size) ||
                !engine.gpu_readable(destination, size)) return {};
            const auto& reg = *sites.registration;
            const auto& call = step == Step::owner ? reg.owner : step == Step::limit ? reg.limit :
                               step == Step::view_owner ? reg.view_owner : reg.view_limit;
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
            for (const auto& alt : main.alternate_textures)
                if (alt.allocate.rsp == rsp) pinned = &alt;
        }
        return *pinned;
    }

    // Only the fixed buffer mapping is eligible for updates. Driver queries
    // neither register a descriptor nor authorize a new destination.
    uint64_t extent() const { return size; }
    uint64_t mapped_buffer() const {
        return step == Step::view_owner && pinned->buffer_only() ? destination : 0;
    }

    // Publish only after the regular row comparison and real free return.
    std::optional<LinearTextureUpload> completed_linear_upload() const {
        if (!pinned->capture_linear_upload) return {};
        if (step != Step::release || !width || width != pitch || row != size / pitch ||
            size % pitch || bytes != size)
            throw std::runtime_error("invalid_linear_texture_upload");
        return LinearTextureUpload{{destination, size}, pitch};
    }

    bool awaiting_view() const { return step == Step::view_owner; }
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
        if (cancel.stop_requested() || (deadline != Clock::time_point::max() && Clock::now() >= deadline)) {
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
            if (!pinned->registration) step = Step::clear;
            else step = pinned->buffer_only() ? Step::view_owner : Step::owner;
            break;
        case Step::owner: step = Step::limit; break;
        case Step::limit: step = bytes ? Step::clear : Step::view_owner; break;
        case Step::view_owner: step = Step::view_limit; break;
        case Step::view_limit: *this = {}; break;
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
