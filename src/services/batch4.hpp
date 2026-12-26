#pragma once
#include "ps5/cpu.hpp"
#include "services/scoped_ampr.hpp"
#include "services/scoped_audio.hpp"
#include "services/scoped_direct.hpp"
#include "services/scoped_equeue.hpp"
#include "services/scoped_vm.hpp"
#include "services/scoped_prt.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::services {
// ps5rs 6122a08 export catalog. MFSR2 names verified by encoding the
// AnyPS5 7251c7a8 libScePsml_debug/Export.cpp names with prospero-nid.
struct Batch4 {
    enum Service {
        PadMix,
        ContextAttributes,
        SetLatency,
        SpeakerSize,
        SpeakerCreate,
        SpeakerDestroy,
        SpeakerInfo,
        SetMaster,
        SetBlend,
        ChangeAttributes,
        AddFlip,
        WaitInput,
        StartPoint,
        SubmitFlip,
        ClearMaster,
        FlipRate,
        DeleteFlip,
        MfsrInit,
        MfsrSharedSize,
        MfsrSharedCreate,
        MfsrSharedRelease,
        MfsrContextSize,
        MfsrContextCreate,
        MfsrContextRelease,
        MfsrPacketSize,
        MfsrPackets,
        WaitCounter,
        WriteAddress,
        WriteCounter,
        Construct,
        Destruct,
        MapPrt,
        AllocatePrt,
        UnmapPrt,
        Ranges,
        GiveMemory,
        Submit,
        SetRing,
        SetHs,
        Fuse
    };
    struct Import {
        Service service;
        std::string_view module, library, nid;
    };
    static constexpr Import imports[] = {
        {PadMix, "libSceAudioOut.prx", "libSceAudioOut", "wVwPU50pS1c"}, // AudioOutSetMixLevelPadSpk
        {ContextAttributes, "libSceAudioOut.prx", "libSceAudioOut2",
         "4dq2rblWlg0"},                                                      // AudioOut2ContextSetAttributes
        {SetLatency, "libSceAudioOut.prx", "libSceAudioOut2", "TViD1EZXkNI"}, // AudioOut2Set3DLatency
        {SpeakerSize, "libSceAudioOut.prx", "libSceAudioOut2",
         "G1YOKDJYX2Y"}, // AudioOut2GetSpeakerArrayMemorySize
        {SpeakerCreate, "libSceAudioOut.prx", "libSceAudioOut2", "+k91hoTuoA8"},  // AudioOut2SpeakerArrayCreate
        {SpeakerDestroy, "libSceAudioOut.prx", "libSceAudioOut2", "erCWQR5eKiQ"}, // AudioOut2SpeakerArrayDestroy
        {SpeakerInfo, "libSceAudioOut.prx", "libSceAudioOut2", "DImz2Ft9E2g"},    // AudioOut2GetSpeakerInfo
        {SetMaster, "libSceVideoOut.prx", "libSceVideoOut", "WkYtyOg30do"},       // VideoOutSetFlipMaster
        {SetBlend, "libSceVideoOut.prx", "libSceVideoOut", "pA8xxaySl7A"},        // VideoOutSetGlobalBlendSpace
        {ChangeAttributes, "libSceVideoOut.prx", "libSceVideoOut",
         "HuViW4HnrOw"},                                                  // VideoOutSubmitChangeBufferAttribute2
        {AddFlip, "libSceVideoOut.prx", "libSceVideoOut", "HXzjK9yI30k"}, // VideoOutAddFlipEvent
        {WaitInput, "libSceVideoOut.prx", "libSceVideoOut",
         "eb-gvTYQcoY"}, // VideoOutLatencyControlWaitBeforeInput
        {StartPoint, "libSceVideoOut.prx", "libSceVideoOut", "MCJ8SkzsQxY"}, // VideoOutLatencyMeasureSetStartPoint
        {SubmitFlip, "libSceVideoOut.prx", "libSceVideoOut", "U46NwOiJpys"}, // VideoOutSubmitFlip
        {ClearMaster, "libSceVideoOut.prx", "libSceVideoOut", "T0ynQY3mH-0"},  // VideoOutClearFlipMaster
        {FlipRate, "libSceVideoOut.prx", "libSceVideoOut", "CBiu4mCE1DA"},     // VideoOutSetFlipRate
        {DeleteFlip, "libSceVideoOut.prx", "libSceVideoOut", "-Ozn0F1AFRg"},   // VideoOutDeleteFlipEvent
        {MfsrInit, "libScePsml_debug.prx", "libScePsml_mfsr2", "o+NM86gEwFE"}, // PsmlMfsr2Init
        {MfsrSharedSize, "libScePsml_debug.prx", "libScePsml_mfsr2",
         "1ic5q-kdOsc"}, // PsmlMfsr2GetSharedResourcesInitRequirement
        {MfsrSharedCreate, "libScePsml_debug.prx", "libScePsml_mfsr2",
         "gMduXCLYrNg"}, // PsmlMfsr2CreateSharedResources
        {MfsrSharedRelease, "libScePsml_debug.prx", "libScePsml_mfsr2",
         "0GAw7SmkwII"}, // PsmlMfsr2ReleaseSharedResources
        {MfsrContextSize, "libScePsml_debug.prx", "libScePsml_mfsr2",
         "5z2gBlqxJ+0"}, // PsmlMfsr2GetContextInitRequirement
        {MfsrContextCreate, "libScePsml_debug.prx", "libScePsml_mfsr2", "m9JLPc3wOQw"},  // PsmlMfsr2CreateContext
        {MfsrContextRelease, "libScePsml_debug.prx", "libScePsml_mfsr2", "Kyy1baXgaVU"}, // PsmlMfsr2ReleaseContext
        {MfsrPacketSize, "libScePsml_debug.prx", "libScePsml_mfsr2",
         "ZLL31lzzxr4"}, // PsmlMfsr2GetDispatchPacketsSizeInDwords
        {MfsrPackets, "libScePsml_debug.prx", "libScePsml_mfsr2", "lrJwpLjKXRc"}, // PsmlMfsr2GetDispatchPackets
        {WaitCounter, "libSceAmpr.prx", "libSceAmpr", "cQb8Zr8Q0Y0"},       // AmprCommandBufferWaitOnCounter_04_00
        {WriteAddress, "libSceAmpr.prx", "libSceAmpr", "j0+3uJMxYJY"},      // AmprCommandBufferWriteAddress_04_00
        {WriteCounter, "libSceAmpr.prx", "libSceAmpr", "jK+yuYCI7MA"},      // AmprCommandBufferWriteCounter_04_00
        {Construct, "libSceAmpr.prx", "libSceAmpr", "EDq5bqCqYpA"},         // AmprAmmCommandBufferConstructor
        {Destruct, "libSceAmpr.prx", "libSceAmpr", "pvUFDOHilnE"},          // AmprAmmCommandBufferDestructor
        {MapPrt, "libSceAmpr.prx", "libSceAmpr", "ZJCgt+aPHAU"},            // AmprAmmCommandBufferMapAsPrt
        {AllocatePrt, "libSceAmpr.prx", "libSceAmpr", "d3lKWPM6odc"},       // AmprAmmCommandBufferAllocatePaForPrt
        {UnmapPrt, "libSceAmpr.prx", "libSceAmpr", "3A2X6OCHtnA"},          // AmprAmmCommandBufferUnmapToPrt
        {Ranges, "libSceAmpr.prx", "libSceAmpr", "wkQR9+xTFKY"},            // AmprAmmGetVirtualAddressRanges
        {GiveMemory, "libSceAmpr.prx", "libSceAmpr", "Q07J7XpvhrU"},        // AmprAmmGiveDirectMemory
        {Submit, "libSceAmpr.prx", "libSceAmpr", "lwS-7y3jcBI"},            // AmprAmmSubmitCommandBuffer
        {SetRing, "libSceAgcDriver.prx", "libSceAgcDriver", "XlNp7jzGiPo"}, // AgcDriverSetTFRing
        {SetHs, "libSceAgcDriver.prx", "libSceAgcDriver", "MM4IZSEYytQ"},   // AgcDriverSetHsOffchipParam
        {Fuse, "libSceAgc.prx", "libSceAgc", "fd5Bp5tGTgo"},                // AgcFuseShaderHalves
    };
    static_assert([] {
        for (size_t i = 0; i < std::size(imports); ++i)
            if (imports[i].service != i) return false;
        return true;
    }());
    static bool accepts(std::string_view module, std::string_view library, std::string_view nid) noexcept {
        for (auto& i : imports)
            if (nid == i.nid) return module == i.module && library == i.library;
        return false;
    }
    uint64_t ring{}, latency_start{}, amm_base{};
    uint32_t ring_size{}, granularity{}, buffering{}, rate{}, blend_space{}, blend_option{}, point{};
    std::array<uint32_t, 2> latency{};
    std::array<uint32_t, 32> mix{};
    template <class A> void checkpoint(A& ar) {
        ar(ring, latency_start, amm_base, ring_size, granularity, buffering, rate, blend_space, blend_option,
           point, latency, mix, counters);
    }

    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    static constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010, perm = 0x80020001;
    static bool read(Memory& m, uint64_t a, auto& value) {
        return ampr_detail::valid(a, sizeof(value)) && m.read(a, ampr_detail::bytes(value)) == cpu::CopyResult::ok;
    }
    static bool write(Memory& m, uint64_t a, auto value) {
        return ampr_detail::valid(a, sizeof(value)) &&
               m.write(a, ampr_detail::bytes(value)) == cpu::CopyResult::ok;
    }
    static bool overlap(uint64_t a, size_t n, uint64_t b, size_t k) { return a < b ? b - a < n : a - b < k; }

    // AnyPS5 libSceAmpr/Export.cpp and libkernel/Apr/include/AprCommandBuffer.hpp.
    // The packet format is shared with scoped_ampr. Target addresses are
    // operands, never dereferenced while recording.
    static uint64_t record(Service id, Memory& m, const Regs& r) {
        using namespace ampr_detail;
        if (id == Destruct) return 0; // caller-owned storage, no expansions to release
        if (!r.rdi) return invalid;
        Buffer b{};
        if (!read(m, r.rdi, b)) return fault;
        if (id == Construct) {
            b.recording &= ~4u;
            return write(m, r.rdi, b) ? 0 : fault;
        }
        uint32_t size = 24;
        std::array<uint64_t, 5> p{};
        const uint64_t counter = uint8_t(r.rsi), access = uint8_t(r.rdx), op = uint8_t(r.r8);
        if (id == WaitCounter) {
            std::array<uint64_t, 2> tail{};
            if (!r.rsp || r.rsp > UINT64_MAX - 23 || !read(m, r.rsp + 8, tail)) return fault;
            if (access >= 8 || op > 6 || uint8_t(r.r9) > 1 || uint8_t(tail[1]) > 1) return invalid;
            size = 40;
            p = {5, 0, r.rcx, uint8_t(r.r9) ? tail[0] : UINT64_MAX, counter | op << 32 | access << 40};
        } else if (id == WriteAddress) {
            if (r.rsi & 7) return invalid;
            size = 32;
            p = {2, r.rsi, r.rdx, uint32_t(r.rcx)};
        } else if (id == WriteCounter) {
            if (counter >= 128 || access >= 8 || op >= 5) return invalid;
            if (!uint8_t(r.r9) && (b.recording & 2)) return perm;
            p = {3, counter | access << 32 | op << 40, r.rcx};
        } else {
            const bool unmap = id == UnmapPrt;
            if (unmap && !b.base) return perm;
            if (!r.rsi || !r.rdx || ((r.rsi | r.rdx) & 0x3fff) || r.rsi > UINT64_MAX - r.rdx) return invalid;
            p = {unmap ? 28ull : 25ull, r.rsi, r.rdx};
            if (id == AllocatePrt) {
                if (r.r8 & 0xfffffc0cu) return invalid;
                size = 40;
                p[0] = 26;
                p[3] = uint32_t(r.rcx) | r.r8 << 32;
                p[4] = 1019;
            }
            if (!b.base && (b.size < size || b.offset > b.size - size)) return busy;
        }
        if (!b.base) return perm;
        if (b.size < size || b.offset > b.size - size) return busy;
        if (b.count >= INT32_MAX) return invalid;
        if (b.base > UINT64_MAX - b.offset) return fault;
        const auto dest = b.base + b.offset;
        b.offset += size;
        ++b.count;
        b.recording |= 4;
        p[0] |= uint64_t(size) << 32;
        return publish(m, {{dest, bytes(p).first(size)}, {r.rdi, bytes(b)}}) ? 0 : fault;
    }

    static constexpr uint64_t window = 512ull << 30;
    bool overlaps_amm(uint64_t address, uint64_t size) const {
        return amm_base && size && overlap(address, size, amm_base, window);
    }
    static uint32_t reserve_amm(ScopedVm& staged, uint64_t& base) {
        if (base && !staged.contains(base, window)) throw std::runtime_error("amm_reservation_lost");
        if (!base) {
            // A private slot lets ScopedVm select a free guest address without
            // treating the caller's previous output as an allocation hint.
            struct Slot : Memory {
                uint64_t value{};
                cpu::CopyResult read(uint64_t, std::span<uint8_t> out) override {
                    if (out.size() != 8) return cpu::CopyResult::unmapped;
                    std::ranges::copy(ampr_detail::bytes(value), out.begin());
                    return cpu::CopyResult::ok;
                }
                cpu::CopyResult write(uint64_t, std::span<const uint8_t> in) override {
                    if (in.size() != 8) return cpu::CopyResult::unmapped;
                    std::ranges::copy(in, ampr_detail::bytes(value).begin());
                    return cpu::CopyResult::ok;
                }
            } slot;
            if (auto err = staged.reserve(slot, 8, window, 0, 0)) return err;
            base = slot.value;
        }
        return 0;
    }

    // Reserve the 480+32 GiB unbacked mapper window in the session VM.
    // Stage the reservation and all four copyouts before committing either.
    uint64_t ranges(Memory& m, const Regs& r, ScopedVm& vm) {
        std::array<uint64_t, 4> ptr{r.rdi, r.rsi, r.rdx, r.rcx}, old{};
        for (size_t i = 0; i < 4; ++i) {
            if (!read(m, ptr[i], old[i])) return fault;
            for (size_t j = 0; j < i; ++j)
                if (overlap(ptr[i], 8, ptr[j], 8)) return invalid;
        }
        auto staged = vm;
        uint64_t base = amm_base;
        if (auto err = reserve_amm(staged, base)) return err;
        const auto split = base + (480ull << 30);
        const std::array<uint64_t, 4> values{base, split, split, base + window};
        for (size_t i = 0; i < 4; ++i) {
            if (write(m, ptr[i], values[i])) continue;
            while (i) {
                --i;
                if (!write(m, ptr[i], old[i])) throw std::runtime_error("amm_range_rollback_failed");
            }
            return fault;
        }
        vm = staged;
        amm_base = base;
        return 0;
    }

    // AnyPS5 libSceAudioOut/src/AudioOut2SpeakerArray.cpp and SceTypes.hpp.
    struct SpeakerArray {
        uint32_t magic, count;
        std::array<uint8_t, 32 * 12> positions;
    };
    static constexpr uint32_t magic = 0x53504b41;
    static_assert(sizeof(SpeakerArray) == 392);
    static uint64_t speakers(Memory& m, const Regs& r) {
        struct Params {
            uint64_t positions;
            uint32_t count;
            uint8_t spatial, pad[3];
            uint64_t data, size;
            uint32_t reserved, tail;
        } p{};
        static_assert(sizeof(p) == 40);
        SpeakerArray before{}, array{};
        if (r.rdx) throw std::runtime_error("unsupported_ambisonic_speaker_params");
        if (!read(m, r.rsi, p) || !p.count || p.count > 32 || p.data % 4 || p.size < sizeof(array) ||
            !read(m, p.data, before) || !ampr_detail::valid(r.rdi, 8) ||
            overlap(p.data, sizeof(array), r.rdi, 8) || !ampr_detail::valid(p.positions, p.count * 12) ||
            m.read(p.positions, std::span(array.positions).first(p.count * 12)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_speaker_array_params");
        array.magic = magic;
        array.count = p.count;
        if (!write(m, p.data, array)) throw std::runtime_error("speaker_array_unwritable");
        if (!write(m, r.rdi, p.data)) {
            if (!write(m, p.data, before)) throw std::runtime_error("speaker_array_rollback_failed");
            throw std::runtime_error("speaker_handle_unwritable");
        }
        return 0;
    }

    uint64_t sound(Service id, Memory& m, const Regs& r, ScopedAudio* audio) {
        constexpr uint32_t bad = 0x80268001;
        const auto a = uint32_t(r.rdi), b = uint32_t(r.rsi);
        if (id == SetLatency) {
            if (b > 2 || (a && (a != 255 || !b))) return bad;
            latency[a != 0] = b;
            return 0;
        }
        if (id == SpeakerSize) {
            if (!a || a > 32) throw std::runtime_error("invalid_speaker_count");
            return sizeof(SpeakerArray);
        }
        if (id == SpeakerCreate) return speakers(m, r);
        if (id == SpeakerDestroy) {
            SpeakerArray array{};
            if (r.rdi % 4 || !read(m, r.rdi, array) || array.magic != magic || !array.count || array.count > 32 ||
                !write(m, r.rdi, uint32_t{}))
                throw std::runtime_error("invalid_speaker_array");
            return 0;
        }
        if (!audio) throw std::runtime_error("batch4_audio_session_required");
        if (id == PadMix) {
            if (a - 1 >= audio->legacy.size() || !audio->legacy[a - 1].frames) return 0x80260003u;
            if (b > 32768) return 0x80260014u;
            if (audio->legacy[a - 1].type != 4) return 0x8026000au;
            mix[a - 1] = b;
            return 0;
        }
        if (id == ContextAttributes) {
            if (!audio->context(r.rdi)) return 0x80260503u;
            struct Attribute {
                uint32_t key, reserved;
                uint64_t value, length;
            };
            const auto count = uint32_t(r.rdx);
            if (!r.rsi || (count && !ampr_detail::valid(r.rsi, uint64_t(count) * sizeof(Attribute)))) return bad;
            if (count > 256) throw std::runtime_error("audio_context_attribute_limit");
            for (size_t i = 0; i < count; ++i) {
                Attribute x{};
                if (!read(m, r.rsi + i * sizeof(x), x) || !x.key || x.key == 3 || x.key == 4 || x.key == 256 ||
                    x.key == UINT32_MAX || (x.key == 2 && (!x.value || !x.length)))
                    return bad;
            }
            if (count) throw std::runtime_error("unsupported_audio_context_attributes");
            return 0;
        }
        if (!audio->initialized) return 0x80268006u;
        if (!r.rdi) return 0x8026800cu;
        if (b > 1) return bad;
        std::array<int16_t, 40> info{};
        info[2] = 3;
        std::fill(info.begin() + 8, info.end(), -360);
        info[8] = 30;
        info[10] = -30;
        info[9] = info[11] = 0;
        return write(m, r.rdi, info) ? 0 : 0x8026800cu;
    }

    // AnyPS5 libSceVideoOut/src/Event.cpp. EVFILT_VIDEO_OUT, FLIP=0.
    // Keep unconsumed notifications in the same queue as kernel events.
    static void prepare_flip(ScopedEqueue& queues) {
        for (auto& [handle, q] : queues.queues) {
            auto it = queues.find(q, 0, -13);
            if (it == q.end()) continue;
            auto& pending = it->pending;
            if (pending.size() >= 1024) throw std::runtime_error("video_flip_event_limit");
            if (pending.size() == pending.capacity()) pending.reserve(std::max<size_t>(4, pending.size() * 2));
        }
    }
    static void on_flip(ScopedEqueue& queues, uint64_t argument, uint64_t ticks = 0) {
        for (auto& [handle, q] : queues.queues) {
            auto it = queues.find(q, 0, -13);
            if (it == q.end()) continue;
            auto& pending = it->pending;
            if (pending.size() >= 1024) throw std::runtime_error("video_flip_event_limit");
            auto count = pending.empty() ? 1ull : std::min<uint64_t>(15, 1 + ((pending.back() >> 12) & 15));
            pending.push_back((argument << 16) | (count << 12) | (ticks & 4095));
        }
    }
    void close_video(ScopedEqueue& queues) {
        rate = blend_space = blend_option = point = 0;
        latency_start = 0;
        for (auto& [handle, q] : queues.queues)
            q.remove_if([](auto& e) { return e.filter == -13; });
    }
    static uint64_t event(ScopedEqueue& queues, const Regs& r, bool add) {
        auto it = queues.queues.find(r.rdi);
        if (it == queues.queues.end()) return 0x8029000cu;
        auto& q = it->second;
        auto entry = queues.find(q, 0, -13);
        if (!add) {
            if (entry == q.end()) return 0x8029000du;
            q.erase(entry);
        } else if (entry != q.end())
            entry->udata = r.rdx;
        else {
            if (q.size() >= 1024) throw std::runtime_error("video_event_queue_full");
            q.push_back({0, -13, r.rdx, {}});
        }
        return 0;
    }

    // Synchronous headless output. Retire only after ScopedVideo's surface
    // and mapping checks. No presentation claim or host frame pacing.
    template <class V, class E, class M, class C>
    uint64_t display(Service id, Memory& m, const Regs& r, V& video, E& engine, M& mappings, C& clock,
                     ScopedEqueue& queues) {
        constexpr uint32_t bad_handle = 0x8029000b, bad_index = 0x8029000a, bad_value = 0x80290001;
        const auto a = uint32_t(r.rdi), b = uint32_t(r.rsi), c = uint32_t(r.rdx);
        if (id == AddFlip || id == DeleteFlip) {
            if (video.validate_wait_vblank(b)) return bad_handle;
            return event(queues, r, id == AddFlip);
        }
        if (video.validate_wait_vblank(a)) return bad_handle;
        const auto* group = video.registration(a);
        switch (id) {
        case SetMaster:
            if (b == a || !b) return bad_handle;
            throw std::runtime_error("unsupported_video_flip_master");
        case SetBlend:
            blend_space = b;
            blend_option = c;
            return 0;
        case ChangeAttributes: {
            if (b >= 4) return bad_index;
            if (!r.rdx || r.rcx) return 0x8029001au;
            if (b || !group) return bad_index;
            std::array<uint8_t, 80> attr{};
            if (!read(m, r.rdx, attr)) return 0x80290002u;
            if (attr != group->attribute) throw std::runtime_error("unsupported_video_attribute_change");
            return 0;
        }
        case WaitInput:
            return 0; // no outstanding work in synchronous output
        case StartPoint:
            point = b;
            latency_start = clock.read();
            return 0;
        case SubmitFlip: {
            if (!c || c > 6) return bad_value;
            if (int32_t(b) < -2 || int32_t(b) >= 16) return bad_index;
            const auto ticks = clock.read();
            if (int32_t(b) < 0) {
                if (b != UINT32_MAX || r.rcx) throw std::runtime_error("unsupported_video_special_flip");
                prepare_flip(queues);
                video.retire_blank(ticks);
            } else {
                if (!group || b >= group->addresses.size()) return bad_index;
                video.validate_surface(engine, mappings, a, b);
                prepare_flip(queues);
                video.retire_validated_flip(b, r.rcx, ticks);
            }
            on_flip(queues, r.rcx, ticks);
            return 0;
        }
        case ClearMaster:
            return 0x8029001cu; // no master on a single port
        case FlipRate:
            if (b > 2) return bad_value;
            rate = b;
            return 0;
        default:
            throw std::runtime_error("unsupported_video_service");
        }
    }

    // libkernel/Apr/src/Apr.cpp. Synchronous AMM synchronization commands.
    // Stage all effects, including counters, until every packet validates.
    std::array<uint32_t, 256> counters{};
    uint64_t submit(Memory& m, const Regs& r, cpu::Engine* engine = nullptr, ScopedMap* mappings = nullptr,
                    const ScopedDirect* direct = nullptr, const ScopedVm* vm = nullptr) {
        if (uint32_t(r.rdx) > 2) return invalid;
        if (!r.rdi) return perm;
        const auto length = uint32_t(r.rsi);
        if (!length) return 0;
        if (!ampr_detail::valid(r.rdi, length)) return fault;
        if (length > 65536) throw std::runtime_error("amm_submission_limit");
        struct Store {
            uint64_t address, value, prior;
        };
        std::vector<Store> stores;
        std::optional<ScopedPrt> prt;
        auto next = counters;
        for (uint32_t pos = 0; pos < length;) {
            std::array<uint64_t, 5> p{};
            if (length - pos < 8) return invalid;
            if (!read(m, r.rdi + pos, p[0])) return fault;
            const auto code = uint32_t(p[0]), size = uint32_t(p[0] >> 32);
            const bool mapping = code == 25 || code == 26;
            if (mapping ? (!engine || !mappings || !direct || !vm) : (code != 2 && code != 3 && code != 5))
                throw std::runtime_error("unsupported_amm_mapping_or_opcode");
            if (size > length - pos || size != (code == 2 ? 32u : code == 3 || code == 25 ? 24u : 40u)) return invalid;
            if (m.read(r.rdi + pos, ampr_detail::bytes(p).first(size)) != cpu::CopyResult::ok) return fault;
            pos += size;
            if (mapping) {
                if (!amm_base || !vm->contains(amm_base, window)) return invalid;
                if (!prt) prt.emplace(*mappings, *direct);
                if (auto error = prt->stage(p, amm_base, window)) return error;
                continue;
            }
            if (code == 2) {
                if (p[3]) throw std::runtime_error("unsupported_amm_store_flags");
                if ((p[1] & 7) || overlap(p[1], 8, r.rdi, length)) return invalid;
                Store s{p[1], p[2], 0};
                if (!read(m, s.address, s.prior)) return fault;
                stores.push_back(s);
                continue;
            }
            const bool wait = code == 5;
            const auto fields = wait ? p[4] : p[1];
            const auto i = uint32_t(fields);
            const auto access = uint8_t(fields >> (wait ? 40 : 32)), op = uint8_t(fields >> (wait ? 32 : 40));
            if (i > 255 || fields >> 48 || access >= 8 || (wait ? op > 6 : (i >= 128 || op > 4))) return invalid;
            constexpr unsigned widths[]{64, 32, 16, 16, 8, 8, 8, 8}, shifts[]{0, 0, 0, 16, 0, 8, 16, 24};
            const auto shift = shifts[access], high = 64 - widths[access];
            const uint64_t mask = UINT64_MAX >> high;
            const auto pair = next[i] | (uint64_t(next[(i + 1) % 256]) << 32);
            const auto val = (pair >> shift) & mask;
            if (wait) {
                const auto a = (val & p[3]) << high, b = (p[2] & p[3]) << high;
                const bool ok[]{a == b, a > b, a<b, a != b, (a - b) < (1ull << 63), int64_t(a)> int64_t(b),
                                int64_t(a) < int64_t(b)};
                if (!ok[op]) throw std::runtime_error("amm_counter_would_block");
            } else {
                const uint64_t v = p[2], result[]{v, val | v, val & ~v, val ^ v, val + v};
                const auto updated = (pair & ~(mask << shift)) | ((result[op] & mask) << shift);
                next[i] = uint32_t(updated);
                if (!access) next[i + 1] = uint32_t(updated >> 32);
            }
        }
        auto rollback = [&](size_t i) {
            while (i) {
                const auto& s = stores[--i];
                if (!write(m, s.address, s.prior)) throw std::runtime_error("amm_store_rollback_failed");
            }
        };
        size_t done = 0;
        try {
            while (done < stores.size() && write(m, stores[done].address, stores[done].value)) ++done;
            if (done == stores.size() && prt) prt->commit(*engine, *mappings);
        } catch (...) {
            rollback(done);
            throw;
        }
        if (done != stores.size()) {
            rollback(done);
            return fault;
        }
        counters = next;
        return 0;
    }

    static Service index(std::string_view n) {
        for (size_t i = 0; i < std::size(imports); ++i)
            if (imports[i].nid == n) return imports[i].service;
        throw std::runtime_error("unknown_batch4_service");
    }
    uint64_t core(Service id, Memory& m, const Regs& r, ScopedAudio* audio, ScopedDirect* direct, ScopedVm* vm) {
        if (id < SetMaster) return sound(id, m, r, audio);
        if (id < MfsrInit) throw std::runtime_error("batch4_video_session_required");
        // Base console only. Trinity-only MFSR2 initialization fails, so
        // resource and dispatch queries never have initialized state.
        if (id < WaitCounter) return id == MfsrInit ? 0x8a8a0012u : 0x8a8a0001u;
        if (id < Ranges) return record(id, m, r);
        if (id == Ranges) {
            if (!vm) throw std::runtime_error("batch4_vm_required");
            return ranges(m, r, *vm);
        }
        if (id == GiveMemory) {
            if (r.rdi > INT64_MAX || r.rsi > INT64_MAX ||
                (r.rsi ? r.rsi <= r.rdi : (!r.rdi || r.rdi >= ScopedDirect::capacity)))
                return invalid;
            if (uint32_t(r.r8) > 1 || !r.r9 || !r.rdx || ((r.rdx | r.rcx) & 0x3fff)) return invalid;
            if (!direct) throw std::runtime_error("batch4_direct_required");
            if (!uint32_t(r.r8)) return direct->allocate_range(m, r);
            // AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp:980-1001. Usage 1
            // gives type-zero physical memory to the AMM pool. Publish both
            // owners only after the checked offset write succeeds.
            if (!vm) throw std::runtime_error("batch4_vm_required");
            auto staged = *vm;
            uint64_t base = amm_base;
            if (auto err = reserve_amm(staged, base)) return err;
            if (auto err = direct->allocate_range(m, r, true)) return err;
            *vm = staged;
            amm_base = base;
            return 0;
        }
        if (id == Submit) return submit(m, r);
        // libSceAgcDriver/State/src/Configuration.cpp, configuration only.
        if (id == SetRing) {
            if (!uint32_t(r.rsi) || !ampr_detail::valid(r.rdi, uint32_t(r.rsi)))
                throw std::runtime_error("invalid_tessellation_ring");
            ring = r.rdi;
            ring_size = uint32_t(r.rsi);
            return 0;
        }
        if (id == SetHs) {
            granularity = r.rdi & 3;
            buffering = r.rsi & 511;
            return 0;
        }
        // libSceAgc/Misc/src/ShaderFusion.cpp and ScopedShader header layout.
        std::array<uint8_t, 96> front{}, back{};
        if (!r.rdi || !read(m, r.rsi, front) || !read(m, r.rdx, back))
            throw std::runtime_error("invalid_shader_half_pointer");
        if ((front[90] != 4 && front[90] != 5) || back[90] != front[90] + 2) return 0x8a6c0008u;
        throw std::runtime_error("unsupported_agc_shader_fusion");
    }
    uint64_t dispatch(std::string_view n, Memory& m, Regs& r) {
        return core(index(n), m, r, nullptr, nullptr, nullptr);
    }
    template <class V, class E, class M, class C>
    uint64_t dispatch(std::string_view n, Memory& m, Regs& r, V& video, E& engine, M& mappings, C& clock,
                      ScopedAudio& audio, ScopedEqueue& queues, ScopedDirect& direct, ScopedVm& vm) {
        auto id = index(n);
        if constexpr (std::is_base_of_v<cpu::Engine, E> && std::is_same_v<M, ScopedMap>) {
            if (id == Submit) return submit(m, r, &engine, &mappings, &direct, &vm);
        }
        if (id >= SetMaster && id < MfsrInit) return display(id, m, r, video, engine, mappings, clock, queues);
        return core(id, m, r, &audio, &direct, &vm);
    }
};
} // namespace ps5::services
