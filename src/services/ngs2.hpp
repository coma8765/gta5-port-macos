#pragma once

#include "ps5/cpu.hpp"
#include "services/direct_memory.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>
#include <functional>
#include <span>
#include <array>
#include <bit>
#include <cstring>
#include <cmath>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
// sceNgs2SystemQueryBufferSize(const SystemOption*, ContextBufferInfo*) -> int32_t.
// https://github.com/shadps4-emu/shadPS4/blob/547a7f5494832680ed740ac4f77ca16f0c7d0ba7/src/core/libraries/ngs2/ngs2.cpp#L443
inline constexpr auto ngs2_query_nid = "pgFAiLR5qT4";

inline bool ngs2_query_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_query_nid);
}

// sceNgs2SystemCreate(const SystemOption*, const ContextBufferInfo*, uintptr_t*).
// Same revision, ngs2.cpp:435 and ngs2_impl.cpp:449-479,866-879.
inline constexpr auto ngs2_create_nid = "koBbCMvOKWw";

inline bool ngs2_create_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_create_nid);
}

// sceNgs2RackQueryBufferSize and sceNgs2RackCreate, ngs2.cpp:50-54,421-428.
inline constexpr auto ngs2_rack_query_nid = "0eFLVCfWVds";
inline constexpr auto ngs2_rack_create_nid = "cLV4aiT9JpA";

inline bool ngs2_rack_query_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_rack_query_nid);
}

inline bool ngs2_rack_create_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_rack_create_nid);
}

// sceNgs2RackGetInfo(uintptr_t, RackInfo*, size_t), ngs2.cpp:69-72,424.
inline constexpr auto ngs2_rack_info_nid = "M4LYATRhRUE";
inline bool ngs2_rack_info_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_rack_info_nid);
}

// sceNgs2RackGetVoiceHandle(uintptr_t, uint32_t, uintptr_t*).
// shadPS4 ngs2.cpp:78-81,426 and ngs2_impl.cpp:1042-1059.
inline constexpr auto ngs2_voice_handle_nid = "MwmHz8pAdAo";
inline bool ngs2_voice_handle_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_voice_handle_nid);
}

// sceNgs2VoiceControl(uintptr_t, const VoiceParamHeader*), ngs2.cpp:192-194,460.
inline constexpr auto ngs2_voice_control_nid = "uu94irFOGpA";
inline bool ngs2_voice_control_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_voice_control_nid);
}

// sceNgs2VoiceRunCommands(uintptr_t, const VoiceCommand*, size_t), ngs2.cpp:468.
inline constexpr auto ngs2_voice_run_nid = "AbYvTOZ8Pts";
inline bool ngs2_voice_run_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_voice_run_nid);
}

inline constexpr auto ngs2_voice_get_port_info_nid = "WCayTgob7-o";
// shadPS4 547a7f54 ngs2.cpp and AnyPS5 Voice.cpp sceNgs2VoiceGetStateFlags.
inline constexpr auto ngs2_voice_get_state_flags_nid = "rEh728kXk3w";
inline constexpr char ngs2_voice_query_nid[] = "9eic4AmjGVI";
inline constexpr char ngs2_pan_init_nid[] = "xa8oL9dmXkM";
inline constexpr char ngs2_pan_matrix_nid[] = "gbMKV+8Enuo";
inline constexpr char ngs2_system_render_nid[] = "i0VnXM-C9fc";

template<const char* Nid> inline bool headless_ngs2_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && runtime_function_binding(binding, trap, "libSceNgs2.prx", Nid);
}

inline bool ngs2_voice_get_state_flags_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_voice_get_state_flags_nid);
}
inline bool ngs2_voice_get_port_info_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_voice_get_port_info_nid);
}

class Ngs2 {
public:
    // Silent workspace model. Reserve system metadata and 32 float channels
    // at the default maximum grain, each with worst-case alignment padding.
    // This is an emulator sizing policy. Querying it opens no audio device.
    // shadPS4 revision above, ngs2.h:42-59 and ngs2_impl.cpp:138-140,180-203,392-394.
    static constexpr uint64_t system_bytes = 136 + 32 * 512 * 4;
    static constexpr uint64_t system_buffer_size = system_bytes + 7 + 3;

    struct System {
        uint64_t workspace, size, user_data;
    };
    static constexpr uint64_t system_handle = 1;

    const System* lookup(uint64_t handle) const {
        return handle == system_handle && system_ ? &*system_ : nullptr;
    }

    static uint32_t query(cpu::GuestMemory& memory, uint64_t options, uint64_t output) {
        if (options) throw std::runtime_error("unsupported_ngs2_options");

        return query_size(memory, output, system_buffer_size);
    }

    // Silent sampler defaults and sizing model from shadPS4 ngs2.h:61-86,
    // ngs2_impl.cpp:53-56,212-216,265-274,396-398,484-538. No DSP runs.
    static constexpr uint32_t sampler_id = 0x1000, sampler_voices = 256;
    static constexpr uint64_t sampler_handle = 2;
    static constexpr uint64_t sampler_bytes = 168 + 16 * sampler_voices;
    static constexpr uint64_t sampler_buffer_size = sampler_bytes + 7 + 7;

    static constexpr uint32_t submixer_id = 0x2000, submixer_voices = 5;
    static constexpr uint64_t submixer_handle = 3;
    static constexpr uint64_t submixer_buffer_size = 168 + 16 * submixer_voices + 7 + 7;

    // AnyPS5 Ngs2Types.hpp:72,290-294. Null-option defaults and channel
    // work sizing follow shadPS4 ngs2_impl.cpp:222-226,345-354.
    static constexpr uint32_t reverb_id = 0x2001, reverb_voices = 1;
    static constexpr uint64_t reverb_handle = 4;
    static constexpr uint64_t reverb_buffer_size = 168 + 16 * reverb_voices + 7 + 7;

    // AnyPS5 Ngs2Types.hpp:73,284-288 and src/Rack.cpp:198-202,216-223.
    static constexpr uint32_t mastering_id = 0x3000, mastering_voices = 3;
    static constexpr uint64_t mastering_handle = 5;
    static constexpr uint64_t mastering_buffer_size = 168 + 16 * mastering_voices + 7 + 7;

    struct Rack {
        System buffer;
        uint64_t owner, first_voice;
        uint32_t id, voices, type, channel_works, inputs;
    };

    const Rack* lookup_rack(uint64_t handle) const {
        if (handle < sampler_handle || handle >= sampler_handle + racks_.size()) return nullptr;
        const auto& rack = racks_[handle - sampler_handle];
        return rack ? &*rack : nullptr;
    }

    static uint32_t rack_query(cpu::GuestMemory& memory, uint64_t id, uint64_t options, uint64_t output) {
        const auto config = rack_config(memory, id, options);
        if (options && overlap(options, config.option_size, output, 56))
            throw std::runtime_error("ngs2_buffer_overlap");
        return query_size(memory, output, config.buffer_size);
    }

    // One silent system per session. Guest storage stays caller-owned. No
    // worker, audio backend, renderer or host pointer is exposed to the guest.
    uint32_t create(cpu::GuestMemory& memory, uint64_t options, uint64_t context, uint64_t output) {
        if (options) throw std::runtime_error("unsupported_ngs2_options");
        if (system_) throw std::runtime_error("ngs2_already_created");
        system_ = allocate(memory, context, output, system_buffer_size, system_handle, 0, 0, 0,
                           [](auto put) {
            put(88, uint32_t{1});  // session UID
            put(92, uint32_t{64});
            put(96, uint32_t{512});
            put(100, uint32_t{1}); // in use
            put(128, uint32_t{48000});
            put(132, uint32_t{256});
        });
        return 0;
    }

    uint32_t rack_create(cpu::GuestMemory& memory, uint64_t owner, uint64_t id, uint64_t options,
                         uint64_t context, uint64_t output) {
        const auto config = rack_config(memory, id, options);
        if (!lookup(owner)) throw std::runtime_error("invalid_ngs2_system");
        auto& slot = racks_.at(config.handle - sampler_handle);
        if (slot) throw std::runtime_error("ngs2_rack_already_created");
        const auto buffer = allocate(memory, context, output, config.buffer_size, config.handle,
                                     rack_count_ + 1, options, config.option_size, [&](auto put) {
            // Private silent workspace metadata, independent of any public GetInfo layout.
            put(88, owner);
            put(96, config.type);
            put(100, static_cast<uint32_t>(id));
            put(104, static_cast<uint32_t>(config.handle));
            put(108, uint32_t{64});
            put(112, uint32_t{512});
            put(116, config.voices);
            put(120, config.channel_works);
            put(124, config.inputs);
            if (id != mastering_id) {
                put(128, uint32_t{1}); // matrix count
                put(132, uint32_t{8}); // port count
            }
            put(136, uint32_t{1}); // in use
            for (uint32_t i = 0; i < config.voices; ++i)
                put(168 + i * 16, config.first_voice + i);
        });
        slot = Rack{buffer, owner, config.first_voice, static_cast<uint32_t>(id), config.voices,
                    config.type, config.channel_works, config.inputs};
        ++rack_count_;
        return 0;
    }

    // PS5 RackInfo uses a 64-byte name and additional channel counts.
    // https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/core/libs/prx/libSceNgs2.native/include/Ngs2Types.hpp#L442-L468
    // shadPS4 ngs2_impl.cpp:1119-1163 copies the fixed prefix for a base query.
    static constexpr size_t rack_info_size = 232;
    uint32_t rack_info(cpu::GuestMemory& memory, uint64_t handle, uint64_t output, uint64_t size) const {
        if (size != rack_info_size) throw std::runtime_error("unsupported_ngs2_rack_info_size");
        const auto& rack = checked_rack(memory, handle);
        if (rack.id != submixer_id) throw std::runtime_error("unsupported_ngs2_rack_info");
        std::array<uint8_t, rack_info_size> info{};
        auto put = [&](size_t offset, auto value) {
            std::memcpy(info.data() + offset, &value, sizeof(value));
        };
        put(64, handle);
        put(72, rack.buffer.workspace);
        put(80, rack.buffer.size);
        put(128, rack.buffer.user_data);
        put(136, rack.owner);
        put(144, rack.type);
        put(148, rack.id);
        put(152, static_cast<uint32_t>(handle)); // UID
        put(156, uint32_t{64});
        put(160, uint32_t{512});
        put(164, rack.voices);
        put(168, rack.channel_works);
        put(172, rack.inputs);
        put(176, uint32_t{1});
        put(180, uint32_t{8});
        put(184, uint32_t{10}); // supported submixer voice/output channels
        put(188, uint32_t{2});
        // No processing modules, rendered buffers, active voices or timings.
        put(200, uint32_t{1}); // in use
        write_result(memory, output, info);
        return 0;
    }

    // An existing voice is indexed within its owning rack. Reject invalid
    // indices before touching output until a caller error path is verified.
    uint32_t voice_handle(cpu::GuestMemory& memory, uint64_t handle, uint64_t index,
                          uint64_t output) const {
        const auto& rack = checked_rack(memory, handle);
        if (index >= rack.voices) throw std::runtime_error("invalid_ngs2_voice_index");
        const auto voice = checked_voice(memory, rack, index);
        write_result(memory, output, voice);
        return 0;
    }

    uint32_t submixer_channels(size_t index) const {
        return channels_.at(index);
    }

    using ReverbParameters = std::array<uint8_t, 88>;
    uint32_t reverb_input_channels() const { return reverb_inputs_; }
    uint32_t reverb_output_channels() const { return reverb_outputs_; }
    const std::optional<ReverbParameters>& reverb_parameters() const { return reverb_parameters_; }

    uint64_t voice_destination(uint64_t producer) const {
        const auto it = routes_.find(producer);
        return it == routes_.end() ? 0 : it->second;
    }

    uint32_t mastering_channels(size_t index) const { return masters_.at(index).channels; }
    std::optional<uint32_t> mastering_output(size_t index) const { return masters_.at(index).output; }
    std::optional<std::array<float, 2>> mastering_gain(size_t index) const { return masters_.at(index).gain; }

    uint32_t voice_control(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        const auto& rack = checked_mixer(memory, handle);
        const auto index = handle - rack.first_voice;

        std::array<uint8_t, 8> header{};
        if (!command || command > UINT64_MAX - 8 ||
            memory.read(command, header) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_command_unreadable");
        // The first word packs uint16_t size and int16_t next (zero).
        const auto words = std::bit_cast<std::array<uint32_t, 2>>(header);
        if (rack.id == mastering_id)
            return configure_master(memory, command + 8, words, index);
        if (words == std::array<uint32_t, 2>{24, 5})
            return patch_voice(memory, handle, rack, command + 8);
        if (rack.id == reverb_id) return configure_reverb(memory, command, words);

        // AnyPS5 Ngs2Types.hpp at the revision above, lines 115,470-474,636-641.
        // One terminal setup command. Record the I/O configuration without
        // starting a voice, rendering samples or submitting audio.
        if (words != std::array<uint32_t, 2>{16, 0x20000000})
            throw std::runtime_error("unsupported_ngs2_voice_command");
        std::array<uint8_t, 8> bytes{};
        if (memory.read(command + 8, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_command_unreadable");
        const auto setup = std::bit_cast<std::array<uint32_t, 2>>(bytes);
        if (setup != std::array<uint32_t, 2>{2, 0})
            throw std::runtime_error("unsupported_ngs2_voice_command");
        channels_[index] = setup[0];
        return 0;
    }

    bool voice_playing(uint64_t handle) const {
        return playing_.contains(handle);
    }

    // AnyPS5 src/Voice.cpp:20,48-51,839-845,1353-1376 and
    // include/Ngs2Types.hpp:89,828-840. Only one observed PLAY record.
    // Retain logical state without claiming any rendered samples or output.
    uint32_t voice_run(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1) throw std::runtime_error("unsupported_ngs2_voice_count");
        const auto& rack = checked_mixer(memory, handle);
        const auto index = handle - rack.first_voice;
        if ((rack.id == mastering_id && !masters_[index].output) ||
            (rack.id == reverb_id && !reverb_outputs_) ||
            (rack.id == submixer_id && !channels_[index]))
            throw std::runtime_error("ngs2_voice_not_configured");
        return play_command(memory, handle, command);
    }

    // Silent, per-voice startup sequence. AnyPS5 at the pinned revision
    // above, Ngs2Types.hpp:79,109,514-519,550-577 and Voice.cpp:1141.
    uint32_t sampler_control(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        auto& stage = checked_sampler(memory, handle);
        if (stage == SamplerStage::empty) {
            // One terminal setup for mono or stereo PCM I16LE at 48 kHz. The last
            // reserved word is outside the waveform and channel mask.
            struct Setup {
                uint32_t size_next, id, waveform, channels, rate;
                uint32_t config, offset, margin, mask, reserved;
            };
            static_assert(sizeof(Setup) == 40);
            const auto p = sampler_command<Setup>(memory, command);
            if (p.size_next != 40 || p.id != 0x10000000 || p.waveform != 0x12 ||
                (p.channels != 1 && p.channels != 2) || p.rate != 48000 || p.config || p.offset || p.margin || p.mask)
                throw std::runtime_error("unsupported_ngs2_voice_command");
            samples_[handle - lookup_rack(sampler_handle)->first_voice].channels = p.channels;
            stage = SamplerStage::configured;
        } else if (stage == SamplerStage::matrix) {
            struct Patch {
                uint32_t size_next, id, port, input;
                uint64_t destination;
            };
            static_assert(sizeof(Patch) == 24);
            const auto p = sampler_command<Patch>(memory, command);
            if (p.size_next != 24 || p.id != 5 || p.port || p.input)
                throw std::runtime_error("unsupported_ngs2_patch");
            checked_submixer(memory, p.destination);
            routes_.insert_or_assign(handle, p.destination);
            stage = SamplerStage::patched;
        } else {
            throw std::runtime_error("invalid_ngs2_sampler_sequence");
        }
        return 0;
    }

    // Ngs2Types.hpp:828-840 and Voice.cpp:20-30,1396-1409. Port zero
    // selects matrix zero, then unity volume after the patch. Both
    // command variants consume only the low word of the value union.
    uint32_t sampler_run(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1) throw std::runtime_error("unsupported_ngs2_voice_count");
        auto& stage = checked_sampler(memory, handle);
        const auto record = sampler_command<std::array<uint32_t, 4>>(memory, command);
        if (stage == SamplerStage::configured) {
            if (record[0] != 7 || record[1] != 0x300 || record[2])
                throw std::runtime_error("unsupported_ngs2_voice_command");
            stage = SamplerStage::matrix;
        } else if (stage == SamplerStage::patched) {
            if (record[0] != 6 || record[1] != 0x100 || record[2] != std::bit_cast<uint32_t>(1.0f))
                throw std::runtime_error("unsupported_ngs2_voice_command");
            checked_submixer(memory, voice_destination(handle));
            stage = SamplerStage::ready;
        } else {
            throw std::runtime_error("invalid_ngs2_sampler_sequence");
        }
        return 0;
    }

    // AnyPS5 Voice.cpp, SCE_NGS2_SAMPLER_VOICE_PARAM_PITCH.
    uint32_t sampler_pitch(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        auto& sample = checked_sample(memory, handle);
        checked_submixer(memory, voice_destination(handle));
        struct Pitch {
            uint32_t size_next, id;
            float ratio;
            uint32_t reserved;
        };
        static_assert(sizeof(Pitch) == 16);
        const auto p = sampler_command<Pitch>(memory, command);
        if (p.size_next != 16 || p.id != 0x10000005 || p.reserved ||
            !std::isfinite(p.ratio) || p.ratio < 0 || p.ratio > 4)
            throw std::runtime_error("unsupported_ngs2_voice_command");
        sample.pitch = p.ratio;
        return 0;
    }

    float pitch(uint64_t handle) const {
        if (!sampler_ready(handle)) throw std::runtime_error("invalid_ngs2_sampler_sequence");
        return samples_[handle - lookup_rack(sampler_handle)->first_voice].pitch;
    }

    uint32_t sampler_gain(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1 || checked_sampler(memory, handle) != SamplerStage::ready)
            throw std::runtime_error("invalid_ngs2_sampler_sequence");
        checked_submixer(memory, voice_destination(handle));
        return set_gain(memory, handle, command);
    }

    uint32_t mixer_gain(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1) throw std::runtime_error("unsupported_ngs2_voice_count");
        checked_submixer(memory, handle);
        return set_gain(memory, handle, command);
    }

    float gain(uint64_t handle) const {
        const auto* mixer = lookup_rack(submixer_handle);
        const bool configured = mixer && handle >= mixer->first_voice &&
            handle - mixer->first_voice < channels_.size() && channels_[handle - mixer->first_voice];
        if (!configured && !sampler_ready(handle)) throw std::runtime_error("invalid_ngs2_sampler_sequence");
        auto it = gains_.find(handle);
        return it == gains_.end() ? 1.0f : it->second;
    }

    // AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceNgs2.native/
    // include/Ngs2Types.hpp:857-864 and src/Voice.cpp:1543-1580. Ready samplers
    // have selected matrix 0 and patched port 0 to input 0 with no delay.
    uint32_t voice_get_port_info(cpu::GuestMemory& memory, uint64_t handle, uint64_t port,
                                 uint64_t output, uint64_t size) {
        std::array<uint8_t, 24> info{};
        if (port || size < info.size()) throw std::runtime_error("unsupported_ngs2_port_info");
        const auto& sample = checked_sample(memory, handle);
        const auto destination = voice_destination(handle);
        checked_submixer(memory, destination);
        const auto volume = gain(handle);
        std::memcpy(info.data(), &sample.matrix, sizeof(sample.matrix));
        std::memcpy(info.data() + 4, &volume, sizeof(volume));
        std::memcpy(info.data() + 16, &destination, sizeof(destination));
        write_result(memory, output, info);
        return 0;
    }

    bool sampler_ready(uint64_t handle) const {
        const auto* rack = lookup_rack(sampler_handle);
        return rack && handle >= rack->first_voice && handle - rack->first_voice < rack->voices &&
               samplers_[handle - rack->first_voice] == SamplerStage::ready;
    }

    // AnyPS5 Ngs2Types.hpp:560-569,579-585. Only a single checked I16
    // block is accepted. Keep only its validated guest address for optional playback.
    uint32_t sampler_block(cpu::GuestMemory& memory, uint64_t handle, uint64_t command,
                           uint64_t expected_block, const DirectMemory& direct, bool headless = false) {
        auto& sample = checked_sample(memory, handle);
        if (!headless && (sample.queued || voice_playing(handle)))
            throw std::runtime_error("invalid_ngs2_sampler_sequence");
        struct AddBlock {
            uint32_t size_next, id;
            uint64_t data;
            uint32_t flags, count;
            uint64_t blocks;
        };
        struct Block {
            uint64_t offset, size;
            uint32_t repeats, skip, frames, reserved;
            uint64_t user_data;
        };
        static_assert(sizeof(AddBlock) == 32 && sizeof(Block) == 40);
        const auto p = sampler_command<AddBlock>(memory, command);
        if (p.size_next != 32 || p.id != 0x10000001 || p.flags != 4 || p.count != 1 ||
            !p.blocks || p.blocks != expected_block)
            throw std::runtime_error("unsupported_ngs2_voice_command");
        const auto block = sampler_command<Block>(memory, p.blocks);
        const auto stride = 2u * sample.channels;
        if (block.offset || !block.size || (block.repeats && block.repeats != UINT32_MAX) ||
            block.skip || block.reserved || block.user_data || !stride || block.size % stride ||
            block.frames != block.size / stride || !direct.cpu_contains(p.data, block.size))
            throw std::runtime_error("invalid_ngs2_sampler_block");
        sample.data = p.data;
        sample.queued = true;
        sample.block_frames = block.frames;
        sample.looping = block.repeats == UINT32_MAX;
        sample.host_q14 = sample.playhead_q14 = 0;
        return 0;
    }

    uint32_t sampler_play(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1) throw std::runtime_error("unsupported_ngs2_voice_count");
        auto& sample = checked_sample(memory, handle);
        if (!sample.queued) throw std::runtime_error("invalid_ngs2_sampler_sequence");
        checked_submixer(memory, voice_destination(handle));
        const auto result = play_command(memory, handle, command);
        sample.queued = false;
        return result;
    }

    // AnyPS5 Voice.cpp SetEvent(STOP) changes only the selected voice's
    // playback state. The silent service has no rendered transition to drain.
    uint32_t sampler_stop(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (count != 1) throw std::runtime_error("unsupported_ngs2_voice_count");
        (void)checked_sample(memory, handle);
        checked_submixer(memory, voice_destination(handle));
        check_voice_event(memory, command, 2);
        playing_.erase(handle);
        return 0;
    }

    // Headless continuation uses the same owned handles, typed records and
    // metadata as startup. The guest render buffer stays silent.
    uint32_t headless_voice_control(cpu::GuestMemory& memory, uint64_t handle, uint64_t command,
                                    const DirectMemory& direct) {
        const auto header = sampler_command<std::array<uint32_t, 2>>(memory, command);
        if (handle < sampler_id || handle - sampler_id >= sampler_voices)
            return voice_control(memory, handle, command);
        switch (header[1]) {
        case 5:
        case 0x10000000:
            return sampler_control(memory, handle, command);
        case 0x10000001: {
            const auto block = sampler_command<std::array<uint64_t, 4>>(memory, command)[3];
            return sampler_block(memory, handle, command, block, direct, true);
        }
        case 0x10000005:
            return sampler_pitch(memory, handle, command);
        default:
            throw std::runtime_error("unsupported_headless_ngs2_control");
        }
    }

    uint32_t headless_voice_run(cpu::GuestMemory& memory, uint64_t handle, uint64_t command, uint64_t count) {
        if (!count) {
            if (handle >= sampler_id && handle - sampler_id < sampler_voices)
                (void)checked_sampler(memory, handle);
            else
                (void)checked_mixer(memory, handle);
            return 0;
        }
        if (count == 1) return headless_command(memory, handle, command);
        constexpr uint64_t record_bytes = 16, max_commands = 32;
        if (!command || count > max_commands || command > UINT64_MAX - count * record_bytes)
            throw std::runtime_error("unsupported_ngs2_voice_count");
        // Validate the complete bounded batch before publishing logical state.
        auto staged = *this;
        for (uint64_t i = 0; i < count; ++i)
            staged.headless_command(memory, handle, command + i * record_bytes);
        *this = std::move(staged);
        return 0;
    }

    bool any_voice_playing() const { return !playing_.empty(); }

    uint32_t headless_voice_state_flags(cpu::GuestMemory& memory, uint64_t handle, uint64_t output) {
        constexpr uint32_t in_use = 1, playing = 2, paused = 4, stopped = 8;
        uint32_t flags{};
        if (handle >= sampler_id && handle - sampler_id < sampler_voices) {
            (void)checked_sampler(memory, handle);
            const auto& sample = samples_[handle - sampler_id];
            if (sample.paused) flags = in_use | paused;
            if (sample.stopped) flags = in_use | stopped;
        } else (void)checked_mixer(memory, handle);
        if (voice_playing(handle)) flags = in_use | playing;
        write_result(memory, output, std::bit_cast<std::array<uint8_t, 4>>(flags));
        return 0;
    }

    uint32_t headless_voice_query(cpu::GuestMemory& memory, uint64_t handle, uint64_t id,
                                  uint64_t output, uint64_t size) {
        if (id != 0x4001 || size != 8) throw std::runtime_error("unsupported_ngs2_voice_info");
        (void)checked_sampler(memory, handle);
        const auto channels = samples_[handle - sampler_id].channels;
        write_result(memory, output, std::bit_cast<std::array<uint8_t, 8>>(std::array{channels, 0u}));
        return 0;
    }

    // The silent path preserves PanWork's typed geometry and publishes zero
    // gains. No DSP or device is involved.
    uint32_t headless_pan_init(cpu::GuestMemory& memory, uint64_t output, uint64_t angles,
                               float unit, uint64_t count) {
        constexpr float degrees = 360.0f, radians = 2 * std::numbers::pi_v<float>;
        constexpr std::array defaults{
            std::array{90.f,270.f,0.f,0.f,0.f,0.f,0.f}, std::array{40.f,110.f,250.f,320.f,0.f,0.f,0.f},
            std::array{0.f,40.f,110.f,250.f,320.f,0.f,0.f}, std::array{0.f,40.f,110.f,150.f,210.f,250.f,320.f},
        };
        constexpr std::array orders{
            std::array{1,0,0,0,0,0,0}, std::array{1,3,2,0,0,0,0},
            std::array{2,1,4,3,0,0,0}, std::array{2,1,4,6,5,3,0},
        };
        if (!angles && !count) count = 7;
        const auto layout = pan_layout(count);
        if (angles && unit != degrees && unit != radians) throw std::runtime_error("invalid_ngs2_pan_angle");
        PanWork work{};
        work.unit = unit == radians ? radians : degrees;
        work.speakers = uint32_t(count);
        if (angles) {
            std::array<float, 7> input{};
            auto bytes = std::span(reinterpret_cast<uint8_t*>(input.data()), count * sizeof(float));
            if (memory.read(angles, bytes) != cpu::CopyResult::ok) throw std::runtime_error("ngs2_pan_unreadable");
            for (size_t i = 0; i < count; ++i) {
                const auto angle = input[orders[layout][i]];
                if (!std::isfinite(angle)) throw std::runtime_error("invalid_ngs2_pan_angle");
                const auto wrapped = std::fmod(angle, work.unit);
                work.angles[i] = wrapped < 0 ? wrapped + work.unit : wrapped;
            }
        } else {
            for (size_t i = 0; i < count; ++i) work.angles[i] = defaults[layout][i] * (work.unit / degrees);
        }
        work.angles[count] = work.angles[0] + work.unit;
        write_result(memory, output, std::bit_cast<std::array<uint8_t, 40>>(work));
        return 0;
    }

    uint32_t headless_pan_matrix(cpu::GuestMemory& memory, uint64_t work, uint64_t params,
                                 uint64_t count, uint64_t format, uint64_t output) {
        if (count > 8 || (format != 1 && format != 2 && format != 6 && format != 8) || !params || !output)
            throw std::runtime_error("unsupported_ngs2_pan_matrix");
        const auto layout = sampler_command<PanWork>(memory, work);
        (void)pan_layout(layout.speakers);
        if (layout.unit != 360.0f && layout.unit != 2 * std::numbers::pi_v<float>)
            throw std::runtime_error("invalid_ngs2_pan_angle");
        std::array<uint8_t, 128> input{};
        if (memory.read(params, std::span(input).first(count * 16)) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_pan_unreadable");
        const std::array<uint8_t, 256> gains{};
        if (count) write_result(memory, output, std::span(gains).first(count * format * sizeof(float)));
        return 0;
    }

    uint32_t headless_system_render(cpu::GuestMemory& memory, uint64_t handle, uint64_t buffers, uint64_t count) {
        // Bound descriptor work independently of the requested channel count.
        constexpr size_t max_outputs = 8;
        if (!lookup(handle) || !count || count > max_outputs)
            throw std::runtime_error("unsupported_ngs2_silent_render");
        struct Output { uint64_t address, bytes; uint32_t format, channels; };
        static_assert(sizeof(Output) == 24);
        const auto extent = count * sizeof(Output);
        if (!buffers || buffers > UINT64_MAX - extent)
            throw std::runtime_error("ngs2_command_unreadable");
        std::array<Output, max_outputs> outputs;
        for (size_t i = 0; i < count; ++i) {
            auto& output = outputs[i];
            output = sampler_command<Output>(memory, buffers + i * sizeof(Output));
            const auto width = output.format == 0x12 || output.format == 0x13 ? 2u :
                               output.format == 0x18 || output.format == 0x19 ? 4u : 0u;
            const uint64_t size = uint64_t(output.channels) * width * grain;
            if (!size || output.channels > 8 || size > output.bytes ||
                output.address > UINT64_MAX - output.bytes || overlap(buffers, extent, output.address, size))
                throw std::runtime_error("invalid_ngs2_silent_output");
            check_result(output.address, size);
            for (size_t j = 0; j < i; ++j)
                if (overlap(outputs[j].address, outputs[j].bytes, output.address, size))
                    throw std::runtime_error("ngs2_buffer_overlap");
            output.bytes = size; // Only the active grain is written.
        }
        // GuestMemory validates a single range per write. With execution
        // paused, probe each destination using its own bytes before clearing
        // any grain. A protected later output must leave earlier data intact.
        std::array<uint8_t, 8 * 4 * grain> scratch{};
        if (count > 1) {
            for (const auto& output : std::span(outputs).first(count)) {
                auto data = std::span(scratch).first(output.bytes);
                if (memory.read(output.address, data) != cpu::CopyResult::ok ||
                    memory.write(output.address, data) != cpu::CopyResult::ok)
                    throw std::runtime_error("ngs2_output_unwritable");
            }
            scratch.fill(0);
        }
        for (const auto& output : std::span(outputs).first(count))
            if (memory.write(output.address, std::span(scratch).first(output.bytes)) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_output_unwritable");

        // Supported sampler and system rates are both 48 kHz. Match the
        // reference's Q14 pitch step and four-frame lookahead without PCM.
        // AnyPS5 at 7251c7a, src/Sampler.cpp:72-116 and src/Render.cpp:139-157.
        const auto* rack = lookup_rack(sampler_handle);
        for (size_t i = 0; rack && i < rack->voices; ++i) {
            auto& sample = samples_[i];
            sample.stopped = false;
            const auto voice = rack->first_voice + i;
            if (!sample.block_frames || sample.looping || !voice_playing(voice)) continue;
            const auto step = std::min(uint32_t(sample.pitch * 16384.0f), 65535u);
            sample.playhead_q14 += uint64_t(step) * grain;
            if ((sample.playhead_q14 >> 14) + 4 > sample.block_frames) playing_.erase(voice);
        }
        return 0;
    }

    static constexpr uint32_t grain = 256;
    using AudioSink = std::function<void(std::span<const int16_t>)>;
    void set_audio_sink(AudioSink sink) { audio_sink_ = std::move(sink); }

    // Render on the guest thread. The host sink must consume or copy this
    // 48 kHz interleaved stereo grain before returning.
    void render_audio(cpu::GuestMemory& memory, const DirectMemory& direct) {
        std::array<float, grain * 2> mix{};
        const auto* rack = lookup_rack(sampler_handle);
        for (size_t i = 0; rack && i < rack->voices; ++i) {
            auto& sample = samples_[i];
            const auto voice = rack->first_voice + i;
            if (!sample.block_frames || (sample.host_q14 >> 14) >= sample.block_frames ||
                !voice_playing(voice)) continue;
            const auto step = std::min(uint32_t(sample.pitch * 16384.0f), 65535u);
            const float level = gain(voice) * gain(voice_destination(voice));
            if (level && direct.cpu_contains(sample.data, uint64_t(sample.block_frames) * sample.channels * 2))
                mix_voice(memory, sample, step, level, mix);
            // The host device clock must never expire or restart a guest voice.
            sample.host_q14 += uint64_t(step) * grain;
            if (sample.looping) sample.host_q14 %= uint64_t(sample.block_frames) << 14;
        }
        if (audio_sink_) {
            std::array<int16_t, grain * 2> output;
            for (size_t i = 0; i < output.size(); ++i)
                output[i] = static_cast<int16_t>(std::lround(std::clamp(mix[i], -32768.f, 32767.f)));
            audio_sink_(output);
        }
    }

private:
    AudioSink audio_sink_;
    struct PanWork { std::array<float, 8> angles; float unit; uint32_t speakers; };
    static_assert(sizeof(PanWork) == 40);
    static size_t pan_layout(uint64_t speakers) {
        switch (speakers) {
        case 2: return 0;
        case 4: return 1;
        case 5: return 2;
        case 7: return 3;
        default: throw std::runtime_error("unsupported_ngs2_pan_speakers");
        }
    }
    // AnyPS5 Voice.cpp:24,41,1409. Both sampler and mixer gain updates
    // can amplify. Clamp only the final mixed PCM samples to device range.
    uint32_t set_gain(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        const auto record = sampler_command<std::array<uint32_t, 4>>(memory, command);
        const float gain = std::bit_cast<float>(record[2]);
        if (record[0] != 6 || record[1] != 0x100 || !std::isfinite(gain) || gain < 0 || gain > 32.0f)
            throw std::runtime_error("unsupported_ngs2_voice_command");
        gains_.insert_or_assign(handle, gain);
        return 0;
    }

    struct Sample {
        uint32_t channels{};
        float pitch{1.0f};
        int32_t matrix{};
        uint64_t data{};
        uint32_t block_frames{};
        uint64_t playhead_q14{}, host_q14{};
        bool queued{};
        bool looping{};
        bool paused{};
        bool stopped{};
    };
    std::array<Sample, sampler_voices> samples_{};

    static void mix_voice(cpu::GuestMemory& memory, const Sample& sample, uint32_t step,
                          float level, std::array<float, grain * 2>& mix) {
        // A 4x pitch bound limits each voice to 1024 source frames including
        // interpolation. Read a short loop only once and wrap within the copy.
        std::array<int16_t, grain * 4 * 2> pcm;
        const size_t channels = sample.channels;
        const size_t start = sample.host_q14 >> 14;
        const uint32_t fraction = sample.host_q14 & 0x3fff;
        const size_t needed = ((fraction + step * (grain - 1)) >> 14) + 2;
        const size_t frames = std::min<size_t>(needed, sample.block_frames);
        const size_t first = std::min<size_t>(frames, sample.block_frames - start);
        auto read = [&](size_t src, size_t dst, size_t count) {
            return memory.read(sample.data + src * channels * sizeof(int16_t),
                {reinterpret_cast<uint8_t*>(pcm.data() + dst * channels), count * channels * sizeof(int16_t)})
                == cpu::CopyResult::ok;
        };
        if (!read(start, 0, first)) return;
        if (sample.looping && first < frames && !read(0, first, frames - first)) return;
        for (size_t i = 0; i < grain; ++i) {
            const auto phase = fraction + i * step;
            size_t src = phase >> 14;
            if (sample.looping) src %= frames;
            else if (src >= first) break;
            const auto next = sample.looping ? (src + 1) % frames : std::min(src + 1, first - 1);
            const float t = float(phase & 0x3fff) / 16384.f;
            for (size_t c = 0; c < 2; ++c) {
                const size_t channel = channels == 1 ? 0 : c;
                const float a = pcm[src * channels + channel], b = pcm[next * channels + channel];
                mix[2 * i + c] += level * (a + (b - a) * t);
            }
        }
    }

    Sample& checked_sample(cpu::GuestMemory& memory, uint64_t handle) {
        if (checked_sampler(memory, handle) != SamplerStage::ready)
            throw std::runtime_error("invalid_ngs2_sampler_sequence");
        return samples_[handle - lookup_rack(sampler_handle)->first_voice];
    }

    static void check_voice_event(cpu::GuestMemory& memory, uint64_t command, uint32_t event) {
        const auto words = sampler_command<std::array<uint32_t, 4>>(memory, command);
        // flags 0, type 4, count 0. The event union consumes its low u32 only.
        if (words[0] != 2 || words[1] != 0x400 || words[2] != event)
            throw std::runtime_error("unsupported_ngs2_voice_event");
    }

    uint32_t play_command(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        check_voice_event(memory, command, 1);
        playing_.insert(handle);
        return 0;
    }

    uint32_t headless_command(cpu::GuestMemory& memory, uint64_t handle, uint64_t command) {
        const auto words = sampler_command<std::array<uint32_t, 4>>(memory, command);
        if (words[0] == 5) { // Matrix zero. Rack defaults reserve one matrix.
            if (handle >= sampler_id && handle - sampler_id < sampler_voices)
                (void)checked_sampler(memory, handle);
            else (void)checked_mixer(memory, handle);
            constexpr size_t max_levels = 37 * 37;
            const auto count = words[1] >> 16;
            const auto address = uint64_t(words[2]) | (uint64_t(words[3]) << 32);
            if ((words[1] & 0xffff) != 0x1100 || !count || count > max_levels || !address)
                throw std::runtime_error("invalid_silent_ngs2_matrix");
            std::array<uint8_t, max_levels * sizeof(float)> levels{};
            if (memory.read(address, std::span(levels).first(count * sizeof(float))) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_command_unreadable");
            return 0; // Validation only. Silent playback does not use matrix levels.
        }
        if (handle < sampler_id || handle - sampler_id >= sampler_voices) {
            if (words[0] == 6) return mixer_gain(memory, handle, command, 1);
            return voice_run(memory, handle, command, 1);
        }
        if (!sampler_ready(handle)) return sampler_run(memory, handle, command, 1);
        if (words[0] == 6) return sampler_gain(memory, handle, command, 1);
        if (words[0] == 7 && words[1] == 0x300 && (words[2] == 0 || words[2] == UINT32_MAX)) {
            auto& sample = checked_sample(memory, handle);
            checked_submixer(memory, voice_destination(handle));
            sample.matrix = std::bit_cast<int32_t>(words[2]);
            return 0;
        }
        auto& sample = checked_sample(memory, handle);
        checked_submixer(memory, voice_destination(handle));
        if (words[0] != 2 || words[1] != 0x400)
            throw std::runtime_error("unsupported_ngs2_voice_event");
        switch (words[2]) {
        case 1: // PLAY
            if (!sample.block_frames) throw std::runtime_error("invalid_ngs2_sampler_sequence");
            sample.host_q14 = sample.playhead_q14 = 0;
            sample.queued = sample.paused = false;
            sample.stopped = false;
            playing_.insert(handle);
            break;
        case 2: // STOP
        case 4: // STOP_IMM
        case 8: // KILL
            if (words[2] != 2) {
                sample.block_frames = 0;
                sample.queued = sample.stopped = false;
            } else if (voice_playing(handle) || sample.paused) sample.stopped = true;
            sample.paused = false;
            playing_.erase(handle);
            break;
        case 16: // PAUSE
            if (playing_.erase(handle)) sample.paused = true;
            break;
        case 32: // RESUME
            if (sample.paused) {
                sample.paused = false;
                playing_.insert(handle);
            }
            break;
        default:
            throw std::runtime_error("unsupported_ngs2_voice_event");
        }
        return 0;
    }

    enum class SamplerStage : uint8_t { empty, configured, matrix, patched, ready };
    std::array<SamplerStage, sampler_voices> samplers_{};
    std::map<uint64_t, float> gains_;

    template<class T> static T sampler_command(cpu::GuestMemory& memory, uint64_t command) {
        std::array<uint8_t, sizeof(T)> bytes{};
        if (!command || memory.read(command, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_command_unreadable");
        return std::bit_cast<T>(bytes);
    }

    SamplerStage& checked_sampler(cpu::GuestMemory& memory, uint64_t handle) {
        const auto& rack = checked_rack(memory, sampler_handle);
        if (handle < rack.first_voice || handle - rack.first_voice >= rack.voices)
            throw std::runtime_error("invalid_ngs2_voice");
        const auto index = handle - rack.first_voice;
        checked_voice(memory, rack, index);
        return samplers_[index];
    }

    void checked_submixer(cpu::GuestMemory& memory, uint64_t handle) const {
        const auto& rack = checked_rack(memory, submixer_handle);
        if (!rack.inputs || handle < rack.first_voice || handle - rack.first_voice >= rack.voices)
            throw std::runtime_error("unsupported_ngs2_patch");
        const auto index = handle - rack.first_voice;
        checked_voice(memory, rack, index);
        if (!channels_[index]) throw std::runtime_error("ngs2_voice_not_configured");
    }

    struct Master {
        uint32_t channels{};
        std::optional<uint32_t> output;
        std::optional<std::array<float, 2>> gain; // FBW, LFE
    };
    std::array<Master, mastering_voices> masters_{};
    std::map<uint64_t, uint64_t> routes_;
    std::set<uint64_t> playing_;
    std::array<uint32_t, submixer_voices> channels_{};
    uint32_t reverb_inputs_{}, reverb_outputs_{};
    std::optional<ReverbParameters> reverb_parameters_;

    const Rack& checked_mixer(cpu::GuestMemory& memory, uint64_t handle) const {
        for (auto owner : {submixer_handle, reverb_handle, mastering_handle}) {
            const auto* rack = lookup_rack(owner);
            if (!rack || handle < rack->first_voice || handle - rack->first_voice >= rack->voices)
                continue;
            checked_voice(memory, checked_rack(memory, owner), handle - rack->first_voice);
            return *rack;
        }
        throw std::runtime_error(system_ ? "invalid_ngs2_voice" : "invalid_ngs2_rack");
    }

    // AnyPS5 Ngs2Types.hpp:122-126,802-806,822-826 and src/Voice.cpp:1248-1266.
    // Output IDs are logical mixer destinations only. This narrow profile
    // checks the supported channel layout and order before changing state.
    uint32_t configure_master(cpu::GuestMemory& memory, uint64_t payload,
                              const std::array<uint32_t, 2>& header, size_t index) {
        if (header[0] != 16 ||
            (header[1] != 0x30000000 && header[1] != 0x30000004 && header[1] != 0x30000005))
            throw std::runtime_error("unsupported_ngs2_voice_command");
        std::array<uint8_t, 8> bytes{};
        if (memory.read(payload, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_command_unreadable");
        auto& master = masters_[index];
        if (header[1] == 0x30000004) {
            if (!master.output) throw std::runtime_error("ngs2_voice_not_configured");
            const auto gains = std::bit_cast<std::array<float, 2>>(bytes);
            for (float gain : gains)
                if (!std::isfinite(gain) || gain < -32 || gain > 32)
                    throw std::runtime_error("unsupported_ngs2_voice_command");
            master.gain = gains;
            return 0;
        }
        const auto [value, flags] = std::bit_cast<std::array<uint32_t, 2>>(bytes);
        if (flags) throw std::runtime_error("unsupported_ngs2_voice_command");
        if (header[1] == 0x30000000) {
            constexpr std::array<uint32_t, mastering_voices> supported{2, 1, 2};
            if (value != supported[index] || master.output)
                throw std::runtime_error("unsupported_ngs2_master_setup");
            master.channels = value;
        } else {
            if (!master.channels || value != index)
                throw std::runtime_error("unsupported_ngs2_master_output");
            master.output = value;
        }
        return 0;
    }

    // AnyPS5 Ngs2Types.hpp:106,514-519 and src/Voice.cpp:949-974.
    // Only port 0 to input 0. The allowed directions form an acyclic graph
    // even when the caller replaces a route. Each port owns one destination.
    uint32_t patch_voice(cpu::GuestMemory& memory, uint64_t handle, const Rack& source, uint64_t payload) {
        std::array<uint8_t, 16> bytes{};
        if (memory.read(payload, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_command_unreadable");
        const auto [ports, target] = std::bit_cast<std::array<uint64_t, 2>>(bytes);
        if (ports || !target) throw std::runtime_error("unsupported_ngs2_patch");
        const auto* effect = lookup_rack(reverb_handle);
        const bool to_reverb = effect && target == effect->first_voice;
        const auto& dest = checked_rack(memory, to_reverb ? reverb_handle : mastering_handle);
        if ((to_reverb && source.id != submixer_id) || dest.owner != source.owner || !dest.inputs ||
            target < dest.first_voice || target - dest.first_voice >= dest.voices)
            throw std::runtime_error("unsupported_ngs2_patch");
        checked_voice(memory, dest, target - dest.first_voice);
        routes_.insert_or_assign(handle, target);
        return 0;
    }

    // AnyPS5 Ngs2Types.hpp:643-675, src/Voice.cpp:1229-1245. Store the
    // terminal I3DL2 parameter block verbatim. No processing or rendering.
    uint32_t configure_reverb(cpu::GuestMemory& memory, uint64_t command,
                              const std::array<uint32_t, 2>& words) {
        if (words == std::array<uint32_t, 2>{24, 0x20010000}) {
            std::array<uint8_t, 16> payload{};
            if (memory.read(command + 8, payload) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_command_unreadable");
            const auto setup = std::bit_cast<std::array<uint32_t, 4>>(payload);
            if (setup != std::array<uint32_t, 4>{2, 2, 0, 0})
                throw std::runtime_error("unsupported_ngs2_voice_command");
            reverb_inputs_ = setup[0];
            reverb_outputs_ = setup[1];
            reverb_parameters_.reset();
        } else if (words == std::array<uint32_t, 2>{96, 0x20010001}) {
            if (!reverb_inputs_) throw std::runtime_error("ngs2_reverb_not_configured");
            ReverbParameters params{};
            if (memory.read(command + 8, params) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_command_unreadable");
            reverb_parameters_ = params;
        } else {
            throw std::runtime_error("unsupported_ngs2_voice_command");
        }
        return 0;
    }

    static std::array<uint8_t, 8> checked_voice(cpu::GuestMemory& memory, const Rack& rack, uint64_t index) {
        const auto base = (rack.buffer.workspace + 7) & ~uint64_t{7};
        std::array<uint8_t, 8> voice{};
        if (memory.read(base + 168 + 16 * index, voice) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(voice) != rack.first_voice + index)
            throw std::runtime_error("invalid_ngs2_voice_backing");
        return voice;
    }

    const Rack& checked_rack(cpu::GuestMemory& memory, uint64_t handle) const {
        const auto* rack = lookup_rack(handle);
        if (!rack || !lookup(rack->owner)) throw std::runtime_error("invalid_ngs2_rack");
        const auto base = (rack->buffer.workspace + 7) & ~uint64_t{7};
        std::array<uint8_t, 80> header{};
        const std::array<uint64_t, 10> expected{handle, rack->buffer.workspace, rack->buffer.size,
                                              0, 0, 0, 0, 0, rack->buffer.user_data, rack->owner};
        if (memory.read(base + 16, header) != cpu::CopyResult::ok ||
            header != std::bit_cast<decltype(header)>(expected))
            throw std::runtime_error("invalid_ngs2_rack_backing");
        return *rack;
    }

    void check_result(uint64_t output, uint64_t size) const {
        if (overlap(system_->workspace, system_->size, output, size))
            throw std::runtime_error("ngs2_buffer_overlap");
        for (const auto& rack : racks_)
            if (rack && overlap(rack->buffer.workspace, rack->buffer.size, output, size))
                throw std::runtime_error("ngs2_buffer_overlap");
        if (!output) throw std::runtime_error("ngs2_output_unwritable");
    }

    void write_result(cpu::GuestMemory& memory, uint64_t output, std::span<const uint8_t> data) const {
        check_result(output, data.size());
        if (memory.write(output, data) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_output_unwritable");
    }

    std::optional<System> system_;
    std::array<std::optional<Rack>, 4> racks_{};
    uint32_t rack_count_{};

    struct RackConfig {
        uint64_t handle, first_voice, buffer_size, option_size;
        uint32_t type, voices, channel_works, inputs;
    };

    static RackConfig rack_config(cpu::GuestMemory& memory, uint64_t id, uint64_t options) {
        if (id == sampler_id && !options)
            return {sampler_handle, 0x1000, sampler_buffer_size, 0, 0, sampler_voices, sampler_voices, 0};
        if (id == reverb_id && !options)
            return {reverb_handle, 0x3000, reverb_buffer_size, 0, 1, reverb_voices, 8, 1};
        if (id == mastering_id && options) {
            std::array<uint8_t, 184> bytes{};
            if (memory.read(options, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_options_unreadable");
            std::array<uint32_t, 46> expected{};
            expected[0] = bytes.size();
            expected[76 / 4] = 512; // grain
            expected[80 / 4] = mastering_voices;
            expected[84 / 4] = 1; // input delay blocks
            expected[176 / 4] = 8; // channels
            expected[180 / 4] = 8; // peak meter blocks
            if (std::bit_cast<decltype(expected)>(bytes) != expected)
                throw std::runtime_error("unsupported_ngs2_rack");
            return {mastering_handle, 0x4000, mastering_buffer_size, bytes.size(), 2,
                    mastering_voices, 8 * mastering_voices, 1};
        }
        if (id != submixer_id || !options) throw std::runtime_error("unsupported_ngs2_rack");

        // PS5: size_t, 64-byte name, flags, limits, reserved, five extension
        // words and trailing padding. Only this complete silent profile is supported.
        // https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/core/libs/prx/libSceNgs2.native/include/Ngs2Types.hpp#L247-L282
        std::array<uint8_t, 200> bytes{};
        if (memory.read(options, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_options_unreadable");
        std::array<uint32_t, 50> expected{};
        expected[0] = bytes.size();
        expected[76 / 4] = 512; // grain
        expected[80 / 4] = submixer_voices;
        expected[84 / 4] = 1;  // input delay blocks
        expected[88 / 4] = 1;  // matrices
        expected[92 / 4] = 8;  // ports
        expected[96 / 4] = 10; // voice channels
        expected[100 / 4] = 2; // output channels
        expected[176 / 4] = 8; // channels
        expected[180 / 4] = 4; // envelope points
        expected[184 / 4] = 8; // filters
        expected[188 / 4] = 1; // inputs
        expected[192 / 4] = 8; // peak meter blocks
        if (std::bit_cast<decltype(expected)>(bytes) != expected)
            throw std::runtime_error("unsupported_ngs2_rack");
        return {submixer_handle, 0x2000, submixer_buffer_size, bytes.size(), 1,
                submixer_voices, 8 * submixer_voices, 1};
    }

    static uint32_t query_size(cpu::GuestMemory& memory, uint64_t output, uint64_t size) {
        // ContextBufferInfo is 64 bytes. Clear the buffer pointer and five
        // reserved words, leaving the final caller-owned userData untouched.
        // shadPS4 ngs2_impl.cpp:408-412,851-864. Layout corroborated by
        // https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/core/libs/prx/libSceNgs2.native/include/Ngs2Types.hpp#L182-L188
        static_assert(std::endian::native == std::endian::little);
        const std::array<uint64_t, 7> fields{0, size};
        const auto bytes = std::bit_cast<std::array<uint8_t, 56>>(fields);
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_output_unwritable");
        return 0;
    }

    // The same caller-owned layout and validation apply to both system and rack.
    System allocate(cpu::GuestMemory& memory, uint64_t context, uint64_t output, size_t required,
                    uint64_t handle, uint32_t rack_count, uint64_t options, uint64_t option_size,
                    auto initialize) const {
        std::array<uint8_t, 64> bytes{};
        if (!context || memory.read(context, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_context_unreadable");
        const auto fields = std::bit_cast<std::array<uint64_t, 8>>(bytes);
        const System next{fields[0], fields[1], fields[7]};
        for (size_t i = 2; i < 7; ++i)
            if (fields[i]) throw std::runtime_error("unsupported_ngs2_context");
        if (!next.workspace || next.size < required ||
            next.workspace > UINT64_MAX - next.size)
            throw std::runtime_error("invalid_ngs2_workspace");
        if (!output || output > UINT64_MAX - 8)
            throw std::runtime_error("ngs2_output_unwritable");
        if (overlap(context, 64, output, 8) ||
            overlap(next.workspace, next.size, context, 64) ||
            overlap(next.workspace, next.size, output, 8))
            throw std::runtime_error("ngs2_buffer_overlap");

        auto conflicts = [&](uint64_t address, uint64_t size) {
            return overlap(address, size, next.workspace, next.size) ||
                   overlap(address, size, context, 64) || overlap(address, size, output, 8);
        };
        if ((system_ && conflicts(system_->workspace, system_->size)) ||
            (options && conflicts(options, option_size)))
            throw std::runtime_error("ngs2_buffer_overlap");
        for (const auto& rack : racks_)
            if (rack && conflicts(rack->buffer.workspace, rack->buffer.size))
                throw std::runtime_error("ngs2_buffer_overlap");

        // Only the aligned metadata and work area change. Preserve slack.
        std::vector<uint8_t> original(required);
        if (memory.read(next.workspace, original) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_workspace_unreadable");
        auto initialized = original;
        auto info = initialized.data() + ((-next.workspace) & 7);
        std::memset(info, 0, rack_count ? required - 14 : system_bytes);
        auto put = [info](size_t offset, auto value) {
            std::memcpy(info + offset, &value, sizeof(value));
        };
        put(16, handle);
        put(24, bytes);
        initialize(put);

        // Mappings are stable while the guest is paused. Restore both guest
        // workspaces on rejection, then publish state only after the handle.
        uint64_t count_address{};
        std::array<uint8_t, 4> old_count{};
        if (rack_count) {
            const auto base = (system_->workspace + 7) & ~uint64_t{7};
            count_address = base + 104;
            std::array<uint8_t, 8> owner{};
            if (memory.read(base + 16, owner) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(owner) != system_handle ||
                memory.read(count_address, old_count) != cpu::CopyResult::ok ||
                std::bit_cast<uint32_t>(old_count) != rack_count - 1)
                throw std::runtime_error("invalid_ngs2_system");
        }
        if (memory.write(next.workspace, initialized) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_workspace_unwritable");
        auto restore = [&] {
            if (memory.write(next.workspace, original) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_rollback_failed");
        };
        const auto count = std::bit_cast<std::array<uint8_t, 4>>(rack_count);
        if (rack_count && memory.write(count_address, count) != cpu::CopyResult::ok) {
            restore();
            throw std::runtime_error("ngs2_workspace_unwritable");
        }
        const auto result = std::bit_cast<std::array<uint8_t, 8>>(handle);
        if (memory.write(output, result) != cpu::CopyResult::ok) {
            restore();
            if (rack_count && memory.write(count_address, old_count) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_rollback_failed");
            throw std::runtime_error("ngs2_output_unwritable");
        }
        return next;
    }

    static bool overlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size) {
        return a <= b ? b - a < a_size : a - b < b_size;
    }
};
}
