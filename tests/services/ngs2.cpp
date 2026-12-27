#include "runtime/audio_provider.hpp"
#include "services/audio_sink.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("NGS2 check failed");
}

struct Memory : cpu::GuestMemory {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(80);
    uint64_t pcm_base{};
    std::array<int16_t, 528> pcm{};
    uint64_t protected_address{};
    bool writable{true};
    unsigned writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > UINT64_MAX - out.size()) return cpu::CopyResult::overflow;
        if (pcm_base && address >= pcm_base && address + out.size() - pcm_base <= sizeof(pcm)) {
            std::memcpy(out.data(), reinterpret_cast<const uint8_t*>(pcm.data()) + (address - pcm_base), out.size());
            return cpu::CopyResult::ok;
        }
        if (address + out.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> source) override {
        ++writes;
        if (!writable || address == protected_address) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - source.size()) return cpu::CopyResult::overflow;
        if (address + source.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(source.begin(), source.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

const runtime::AudioCall& audio_call(std::string_view nid) {
    constexpr uint64_t trap = 0x72000000;
    loader::Binding b{};
    b.symbol = std::string(nid) + "#B#A";
    b.type = 7;
    b.value = trap;
    b.decision = loader::BindingDecision::bound;
    b.required = {"libSceNgs2.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    const auto* call = runtime::AudioCall::resolve(b, trap);
    check(call != nullptr);
    return *call;
}

void binding_checks() {
    using namespace loader;
    constexpr uint64_t trap = 0x72000000;
    Binding b{};
    b.symbol = "pgFAiLR5qT4#B#A";
    b.type = 7;
    b.value = trap;
    b.decision = BindingDecision::bound;
    b.required = {"libSceNgs2.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
    b.selected = Provider{b.required, ProviderSource::runtime, trap};
    check(services::ngs2_query_binding(b, trap));
    Memory memory;
    services::Ngs2 audio;
    services::DirectMemory mappings;
    cpu::Registers regs{};
    regs.rsi = 8;
    const auto* query = runtime::AudioCall::resolve(b, trap);
    check(query && !runtime::AudioCall::resolve(b, trap + 1));
    try {
        query->invoke(audio, false, memory, regs, mappings);
        check(false);
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "ngs2_module_not_loaded");
    }
    check(!memory.writes && !query->invoke(audio, true, memory, regs, mappings));
    check(memory.writes == 1 && !audio.lookup(services::Ngs2::system_handle));
    check(!services::ngs2_query_binding(b, trap + 1));
    b.selected->identity.version = "257/2";
    check(!services::ngs2_query_binding(b, trap));
    b.selected->identity = b.required;
    check(!services::ngs2_create_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "koBbCMvOKWw#B#A";
    check(services::ngs2_create_binding(b, trap));
    check(!services::ngs2_query_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "0eFLVCfWVds#B#A";
    check(services::ngs2_rack_query_binding(b, trap));
    check(!services::ngs2_rack_create_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "cLV4aiT9JpA#B#A";
    check(services::ngs2_rack_create_binding(b, trap));
    check(!services::ngs2_rack_query_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "M4LYATRhRUE#B#A";
    check(services::ngs2_rack_info_binding(b, trap));
    check(!services::ngs2_rack_query_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "MwmHz8pAdAo#B#A";
    check(services::ngs2_voice_handle_binding(b, trap));
    check(!services::ngs2_rack_info_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "uu94irFOGpA#B#A";
    check(services::ngs2_voice_control_binding(b, trap));
    check(!services::ngs2_voice_handle_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "AbYvTOZ8Pts#B#A";
    check(services::ngs2_voice_run_binding(b, trap));
    check(!services::ngs2_voice_control_binding(b, trap));
    check(!services::ngs2_voice_get_port_info_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "WCayTgob7-o#G#H";
    check(services::ngs2_voice_get_port_info_binding(b, trap));
    check(!services::ngs2_voice_get_port_info_binding(b, trap + 1));
    b.required.module = "libSceAudioOut.prx";
    check(!services::ngs2_voice_get_port_info_binding(b, trap));
    b.symbol = b.required.identifier = b.selected->identity.identifier = "AbYvTOZ8Pts#B#A";
    check(!services::ngs2_voice_run_binding(b, trap));
    check(!services::ngs2_voice_control_binding(b, trap));
    check(!services::ngs2_voice_handle_binding(b, trap));
    check(!services::ngs2_rack_info_binding(b, trap));
    check(!services::ngs2_rack_create_binding(b, trap));
    check(!services::ngs2_create_binding(b, trap));
}

void create_checks() {
    using services::Ngs2;
    constexpr uint64_t context = 8, output = 80, work = 101, info = 104;
    Memory mem;
    mem.bytes.assign(work + Ngs2::system_buffer_size + 1, 0xa5);
    auto put = [&](size_t address, uint64_t value) {
        std::memcpy(mem.bytes.data() + address, &value, 8);
    };
    auto word = [&](size_t address) {
        uint64_t value;
        std::memcpy(&value, mem.bytes.data() + address, 8);
        return value;
    };
    check(Ngs2::query(mem, 0, context) == 0);
    put(context + 56, 0x12345678);
    put(context, work);
    const auto original = mem.bytes;
    Ngs2 system;
    auto reject = [&](uint64_t options, uint64_t input, uint64_t out, std::string_view reason) {
        const auto before = mem.bytes;
        try {
            system.create(mem, options, input, out);
        } catch (const std::runtime_error& e) {
            check(e.what() == reason && before == mem.bytes);
            return;
        }
        throw std::runtime_error("missing create diagnostic");
    };
    reject(8, context, output, "unsupported_ngs2_options");
    reject(0, UINT64_MAX, output, "ngs2_context_unreadable");
    reject(0, context, 0, "ngs2_output_unwritable");
    reject(0, context, context + 60, "ngs2_buffer_overlap");
    reject(0, context, work - 1, "ngs2_buffer_overlap");
    put(context + 16, 1);
    reject(0, context, output, "unsupported_ngs2_context");
    put(context + 16, 0);
    put(context + 8, Ngs2::system_buffer_size - 1);
    reject(0, context, output, "invalid_ngs2_workspace");
    put(context + 8, Ngs2::system_buffer_size);
    put(context, UINT64_MAX - 7);
    reject(0, context, output, "invalid_ngs2_workspace");
    put(context, work + 2);
    reject(0, context, output, "ngs2_workspace_unreadable");
    put(context, work);
    mem.protected_address = work;
    reject(0, context, output, "ngs2_workspace_unwritable");
    mem.protected_address = output;
    reject(0, context, output, "ngs2_output_unwritable");
    check(!system.lookup(1) && mem.bytes == original);

    mem.protected_address = 0;
    check(system.create(mem, 0, context, output) == 0);
    check(word(output) == 1 && mem.bytes[output - 1] == 0xa5 && mem.bytes[output + 8] == 0xa5);
    const auto* owned = system.lookup(1);
    check(owned && owned->workspace == work && owned->size == 65682 && owned->user_data == 0x12345678);
    check(!system.lookup(2) && word(info + 16) == 1 && word(info + 24) == work);
    check(word(info + 128) == (uint64_t{256} << 32 | 48000));
    check(mem.bytes[info - 1] == 0xa5 && mem.bytes[info + 136 + 65536] == 0xa5);
    check(std::all_of(mem.bytes.begin() + info + 136, mem.bytes.begin() + info + 136 + 65536,
                      [](auto byte) { return byte == 0; }));
    reject(0, context, output, "ngs2_already_created");
    constexpr uint64_t rack_work = 66001, rack_info = 66008, rack_output = 88;
    mem.bytes.resize(rack_work + Ngs2::sampler_buffer_size + 1, 0xa5);
    auto fails = [&](std::string_view reason, auto invoke) {
        const auto before = mem.bytes;
        try {
            invoke();
        } catch (const std::runtime_error& e) {
            check(e.what() == reason && mem.bytes == before);
            return;
        }
        throw std::runtime_error("missing sampler diagnostic");
    };
    fails("unsupported_ngs2_rack", [&] { Ngs2::rack_query(mem, 4097, 0, context); });
    fails("unsupported_ngs2_rack", [&] { Ngs2::rack_query(mem, 4096, 1, context); });
    check(Ngs2::rack_query(mem, 4096, 0, context) == 0);
    check(!word(context) && word(context + 8) == 4278 && word(context + 56) == 0x12345678);
    auto sampler = [&] { return system.rack_create(mem, 1, 4096, 0, context, rack_output); };
    put(context, work + 8);
    fails("ngs2_buffer_overlap", sampler);
    put(context, rack_work);
    put(context + 8, 4277);
    fails("invalid_ngs2_workspace", sampler);
    put(context + 8, 4278);
    fails("invalid_ngs2_system", [&] { system.rack_create(mem, 9, 4096, 0, context, rack_output); });
    fails("unsupported_ngs2_rack", [&] { system.rack_create(mem, 1, 4096, 1, context, rack_output); });
    mem.protected_address = info + 104;
    fails("ngs2_workspace_unwritable", sampler);
    mem.protected_address = rack_output;
    fails("ngs2_output_unwritable", sampler);
    mem.protected_address = 0;
    check(!system.lookup_rack(2) && !word(info + 104));
    check(sampler() == 0 && word(rack_output) == 2 && word(output) == 1);
    const auto* rack = system.lookup_rack(2);
    check(rack && rack->owner == 1 && rack->buffer.workspace == rack_work && rack->voices == 256);
    check(word(info + 104) == 1 && word(rack_info + 16) == 2 && word(rack_info + 88) == 1);
    check(word(rack_info + 96) == uint64_t{4096} << 32);
    check(mem.bytes[rack_info - 1] == 0xa5 && mem.bytes[rack_info + 4264] == 0xa5);
    for (unsigned i = 0; i < 256; ++i)
        check(word(rack_info + 168 + 16 * i) == rack->first_voice + i &&
              word(rack_info + 176 + 16 * i) == 0);
    fails("ngs2_rack_already_created", sampler);
    constexpr uint64_t options = 70400, mix_output = 70616, mix_work = 70633, mix_info = 70640;
    mem.bytes.resize(mix_work + 263, 0xa5);
    std::fill_n(mem.bytes.data() + options, 200, 0);
    put(options, 200);
    put(options + 76, uint64_t{5} << 32 | 512);
    put(options + 84, uint64_t{1} << 32 | 1);
    put(options + 92, uint64_t{10} << 32 | 8);
    put(options + 100, 2);
    put(options + 176, uint64_t{4} << 32 | 8);
    put(options + 184, uint64_t{1} << 32 | 8);
    put(options + 192, 8);
    auto query = [&] { return Ngs2::rack_query(mem, 8192, options, context); };
    auto create = [&] { return system.rack_create(mem, 1, 8192, options, context, mix_output); };
    fails("ngs2_options_unreadable", [&] { Ngs2::rack_query(mem, 8192, UINT64_MAX, context); });
    fails("ngs2_buffer_overlap", [&] { Ngs2::rack_query(mem, 8192, options, options + 199); });
    for (size_t i = 0; i < 200; ++i) {
        mem.bytes[options + i] ^= 1;
        fails("unsupported_ngs2_rack", query);
        mem.bytes[options + i] ^= 1;
    }
    check(query() == 0 && word(context + 8) == 262 && word(context + 56) == 0x12345678);
    put(context, rack_info);
    fails("ngs2_buffer_overlap", create);
    put(context, options);
    fails("ngs2_buffer_overlap", create);
    put(context, mix_work);
    mem.bytes[options + 80] = 6;
    fails("unsupported_ngs2_rack", create);
    mem.bytes[options + 80] = 5;
    mem.protected_address = mix_output;
    fails("ngs2_output_unwritable", create);
    check(word(info + 104) == 1 && !system.lookup_rack(3));
    mem.protected_address = 0;
    check(create() == 0 && word(mix_output) == 3 && word(info + 104) == 2);
    const auto* mixer = system.lookup_rack(3);
    check(mixer && mixer->id == 8192 && mixer->voices == 5 && mixer->owner == 1);
    check(system.lookup_rack(2) == rack && rack->voices == 256 && word(rack_output) == 2);
    check(word(mix_info + 96) == (uint64_t{8192} << 32 | 1));
    check(word(mix_info + 120) == (uint64_t{1} << 32 | 40));
    check(mem.bytes[mix_info - 1] == 0xa5 && mem.bytes[mix_info + 248] == 0xa5);
    for (unsigned i = 0; i < 5; ++i)
        check(word(mix_info + 168 + 16 * i) == mixer->first_voice + i &&
              word(mix_info + 176 + 16 * i) == 0);
    fails("ngs2_rack_already_created", create);

    constexpr uint64_t result = 71000;
    mem.bytes.resize(result + 233, 0xa5);
    auto get = [&] { return system.rack_info(mem, 3, result, 232); };
    fails("invalid_ngs2_rack", [&] { system.rack_info(mem, 1, result, 232); });
    fails("unsupported_ngs2_rack_info_size", [&] { system.rack_info(mem, 3, result, 231); });
    fails("ngs2_buffer_overlap", [&] { system.rack_info(mem, 3, rack_work, 232); });
    fails("ngs2_output_unwritable", [&] { system.rack_info(mem, 3, result + 2, 232); });
    mem.protected_address = result;
    fails("ngs2_output_unwritable", get);
    mem.protected_address = 0;
    mem.bytes[mix_info + 16] ^= 1;
    fails("invalid_ngs2_rack_backing", get);
    mem.bytes[mix_info + 16] ^= 1;
    check(get() == 0);
    const std::array<uint32_t, 58> expected{
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, // name
        3,0, 70633,0,262,0, 0,0,0,0,0,0,0,0,0,0, 0x12345678,0, 1,0,
        1,8192,3,64,512,5,40,1,1,8,10,2,0,0,1};
    check(std::memcmp(mem.bytes.data() + result, expected.data(), 232) == 0);
    check(mem.bytes[result - 1] == 0xa5 && mem.bytes[result + 232] == 0xa5);

    std::fill_n(mem.bytes.data() + result, 16, 0xa5);
    auto voice = [&] { return system.voice_handle(mem, 3, 4, result); };
    fails("invalid_ngs2_voice_index", [&] { system.voice_handle(mem, 3, 5, result); });
    fails("invalid_ngs2_voice_index", [&] { system.voice_handle(mem, 2, UINT64_MAX, result); });
    fails("invalid_ngs2_rack", [&] { system.voice_handle(mem, 4, 0, result); });
    fails("ngs2_buffer_overlap", [&] { system.voice_handle(mem, 3, 0, work); });
    mem.protected_address = result;
    fails("ngs2_output_unwritable", voice);
    mem.protected_address = 0;
    mem.bytes[mix_info + 168 + 16 * 4] ^= 1;
    fails("invalid_ngs2_voice_backing", voice);
    mem.bytes[mix_info + 168 + 16 * 4] ^= 1;
    check(voice() == 0 && word(result) == 0x2004);
    check(system.voice_handle(mem, 3, 0, result) == 0 && word(result) == 0x2000);
    check(system.voice_handle(mem, 2, 255, result) == 0 && word(result) == 0x10ff);
    check(voice() == 0 && word(result) == 0x2004);
    check(mem.bytes[result - 1] == 0xa5 && mem.bytes[result + 8] == 0xa5);
    constexpr auto command = result + 32;
    put(command, uint64_t{0x20000000} << 32 | 16);
    put(command + 8, 2);
    auto control = [&] { return system.voice_control(mem, 0x2000, command); };
    fails("invalid_ngs2_voice", [&] { system.voice_control(mem, 0x1000, command); });
    fails("invalid_ngs2_voice", [&] { system.voice_control(mem, 0x2005, command); });
    put(result + 218, word(command)); // readable header, one byte short in the payload
    fails("ngs2_command_unreadable", [&] { system.voice_control(mem, 0x2000, result + 218); });
    for (size_t i = 0; i < 16; ++i) {
        mem.bytes[command + i] ^= 1;
        fails("unsupported_ngs2_voice_command", control);
        mem.bytes[command + i] ^= 1;
    }
    mem.bytes[mix_info + 168] ^= 1;
    fails("invalid_ngs2_voice_backing", control);
    mem.bytes[mix_info + 168] ^= 1;
    // Separate generated sampler records with nonzero reserved and union tails.
    constexpr auto pcm = result + 48, matrix = result + 96, route = result + 120, unity = result + 160;
    put(pcm, uint64_t{0x10000000} << 32 | 40);
    put(pcm + 8, uint64_t{1} << 32 | 0x12);
    put(pcm + 16, 48000);
    put(pcm + 24, 0);
    put(pcm + 32, uint64_t{0xaaaa} << 32);
    put(matrix, uint64_t{0x300} << 32 | 7);
    put(matrix + 8, uint64_t{0xbbbb} << 32);
    put(route, uint64_t{5} << 32 | 24);
    put(route + 8, 0);
    put(route + 16, 0x2000);
    put(unity, uint64_t{0x100} << 32 | 6);
    put(unity + 8, uint64_t{0xcccc} << 32 | 0x3f800000);
    const auto sampler_writes = mem.writes;
    auto setup_sampler = [&] { return system.sampler_control(mem, 0x1000, pcm); };
    auto set_matrix = [&] { return system.sampler_run(mem, 0x1000, matrix, 1); };
    auto patch_sampler = [&] { return system.sampler_control(mem, 0x1000, route); };
    auto set_volume = [&] { return system.sampler_run(mem, 0x1000, unity, 1); };
    auto corrupt = [&](size_t address, size_t count, auto invoke) {
        for (size_t i = 0; i < count; ++i) {
            mem.bytes[address + i] ^= 1;
            fails("unsupported_ngs2_voice_command", invoke);
            mem.bytes[address + i] ^= 1;
        }
    };
    fails("invalid_ngs2_voice", [&] { system.sampler_control(mem, 0x1100, pcm); });
    fails("invalid_ngs2_voice", [&] { system.sampler_run(mem, 0x2000, matrix, 1); });
    fails("ngs2_command_unreadable", [&] { system.sampler_control(mem, 0x1000, mem.bytes.size() - 39); });
    fails("invalid_ngs2_sampler_sequence", set_matrix);
    mem.bytes[rack_info + 168] ^= 1;
    fails("invalid_ngs2_voice_backing", setup_sampler);
    mem.bytes[rack_info + 168] ^= 1;
    corrupt(pcm, 36, setup_sampler);
    {
        // Scoped voice control must reach the sampler state machine, not a mixer.
        const auto& control = audio_call(services::ngs2_voice_control_nid);
        check(!control.invoke(system, true, mem, {.rdi=0x1000, .rsi=pcm}, services::DirectMemory{}));
    }
    fails("invalid_ngs2_sampler_sequence", patch_sampler);
    fails("unsupported_ngs2_voice_count", [&] { system.sampler_run(mem, 0x1000, matrix, 2); });
    fails("ngs2_command_unreadable", [&] { system.sampler_run(mem, 0x1000, UINT64_MAX, 1); });
    corrupt(matrix, 12, set_matrix);
    check(!set_matrix());
    fails("invalid_ngs2_sampler_sequence", set_volume);
    fails("ngs2_voice_not_configured", patch_sampler);
    check(!system.voice_destination(0x1000));

    const auto before_control = mem.bytes;
    for (size_t i = 0; i < 5; ++i) {
        check(system.submixer_channels(i) == 0);
        check(system.voice_control(mem, 0x2000 + i, command) == 0);
        check(system.submixer_channels(i) == 2 && mem.bytes == before_control);
    }
    for (unsigned i = 0; i < 16; ++i) {
        mem.bytes[route + i] ^= 1;
        fails("unsupported_ngs2_patch", patch_sampler);
        mem.bytes[route + i] ^= 1;
    }
    put(route + 16, 0x2005);
    fails("unsupported_ngs2_patch", patch_sampler);
    put(route + 16, 0x2000);
    mem.bytes[mix_info + 168] ^= 1;
    fails("invalid_ngs2_voice_backing", patch_sampler);
    mem.bytes[mix_info + 168] ^= 1;
    check(!system.voice_destination(0x1000) && !patch_sampler());
    check(system.voice_destination(0x1000) == 0x2000);
    corrupt(unity, 12, set_volume);
    check(!system.sampler_ready(0x1000) && !set_volume() && system.sampler_ready(0x1000));
    fails("invalid_ngs2_sampler_sequence", set_volume);
    check(system.gain(0x1000) == 1);
    auto update = [&] { return system.sampler_gain(mem, 0x1000, unity, 1); };
    put(unity + 8, 0x3f000000);
    check(!update() && system.gain(0x1000) == 0.5f);
    auto mixer_gain = [&] { return system.mixer_gain(mem, 0x2000, unity, 1); };
    check(!mixer_gain() && system.gain(0x2000) == 0.5f);
    fails("unsupported_ngs2_patch", [&] { system.mixer_gain(mem, 0x1000, unity, 1); });
    fails("unsupported_ngs2_voice_count", [&] { system.mixer_gain(mem, 0x2000, unity, 2); });
    for (auto invalid : {0x7fc00000u, 0xbf800000u, 0x42040000u}) {
        put(unity + 8, invalid);
        fails("unsupported_ngs2_voice_command", update);
        fails("unsupported_ngs2_voice_command", mixer_gain);
        check(system.gain(0x2000) == 0.5f);
        check(system.gain(0x1000) == 0.5f);
    }
    put(unity + 8, std::bit_cast<uint32_t>(1.28f));
    check(!update() && system.gain(0x1000) == 1.28f);
    check(!mixer_gain() && system.gain(0x2000) == 1.28f);
    put(unity + 8, 0x40000000u); // Recorded sampler gain command {6, 0x100, 2.0f}.
    check(!update() && system.gain(0x1000) == 2.0f);
    put(unity + 8, std::bit_cast<uint32_t>(32.0f));
    check(!update() && system.gain(0x1000) == 32.0f);
    put(unity + 8, std::bit_cast<uint32_t>(33.0f));
    fails("unsupported_ngs2_voice_command", update);
    check(system.gain(0x1000) == 32.0f);
    fails("unsupported_ngs2_voice_command", mixer_gain);
    check(system.gain(0x2000) == 1.28f);
    // Restore the half-volume input used by the PCM checks below.
    put(unity + 8, 0x3f000000u);
    check(!update() && system.gain(0x1000) == 0.5f);
    auto pitch = [&] { return system.sampler_pitch(mem, 0x1000, unity); };
    put(unity, uint64_t{0x10000005} << 32 | 16);
    check(system.pitch(0x1000) == 1);
    for (float value : {0.0f, 4.0f, 1.5f}) {
        put(unity + 8, std::bit_cast<uint32_t>(value));
        check(!pitch() && system.pitch(0x1000) == value);
    }
    fails("invalid_ngs2_sampler_sequence", [&] { system.sampler_pitch(mem, 0x1001, unity); });
    fails("invalid_ngs2_voice", [&] { system.sampler_pitch(mem, 0x2000, unity); });
    fails("ngs2_command_unreadable", [&] { system.sampler_pitch(mem, 0x1000, mem.bytes.size() - 15); });
    corrupt(unity, 8, pitch);
    corrupt(unity + 12, 4, pitch);
    for (float value : {-0.01f, 4.01f, INFINITY, NAN}) {
        put(unity + 8, std::bit_cast<uint32_t>(value));
        fails("unsupported_ngs2_voice_command", pitch);
        check(system.pitch(0x1000) == 1.5f);
    }
    put(unity, uint64_t{0x100} << 32 | 6);
    put(unity + 8, uint64_t{0xcccc} << 32 | 0x3f800000);
    fails("invalid_ngs2_sampler_sequence", [&] { system.sampler_gain(mem, 0x1001, unity, 1); });
    check(!system.voice_playing(0x1000) && !system.sampler_ready(0x1001));
    put(pcm + 8, uint64_t{3} << 32 | 0x12);
    fails("unsupported_ngs2_voice_command", [&] { system.sampler_control(mem, 0x10ff, pcm); });
    put(pcm + 8, uint64_t{2} << 32 | 0x12);
    check(!system.sampler_control(mem, 0x10ff, pcm));
    put(pcm + 8, uint64_t{1} << 32 | 0x12);
    check(!system.sampler_run(mem, 0x10ff, matrix, 1));
    check(!system.sampler_control(mem, 0x10ff, route));
    check(!system.sampler_run(mem, 0x10ff, unity, 1));
    check(system.sampler_ready(0x10ff) && !Ngs2{}.sampler_ready(0x10ff));
    check(system.pitch(0x10ff) == 1 && system.pitch(0x1000) == 1.5f);
    check(mem.writes == sampler_writes && mem.bytes == before_control);

    auto port_info = [&] { return system.voice_get_port_info(mem, 0x1000, 0, result, 24); };
    fails("unsupported_ngs2_port_info", [&] { system.voice_get_port_info(mem, 0x1000, 1, result, 24); });
    fails("unsupported_ngs2_port_info", [&] { system.voice_get_port_info(mem, 0x1000, 0, result, 23); });
    fails("invalid_ngs2_sampler_sequence", [&] { system.voice_get_port_info(mem, 0x1001, 0, result, 24); });
    fails("invalid_ngs2_voice", [&] { system.voice_get_port_info(mem, 0x2000, 0, result, 24); });
    fails("ngs2_buffer_overlap", [&] { system.voice_get_port_info(mem, 0x1000, 0, rack_info, 24); });
    fails("ngs2_output_unwritable", [&] { system.voice_get_port_info(mem, 0x1000, 0, mem.bytes.size() - 23, 24); });
    for (auto backing : {rack_info, mix_info}) {
        mem.bytes[backing + 168] ^= 1;
        fails("invalid_ngs2_voice_backing", port_info);
        mem.bytes[backing + 168] ^= 1;
    }
    std::fill_n(mem.bytes.data() + result, 25, 0xa5);
    check(!port_info() && word(result) == 0x3f00000000000000ull &&
          !word(result + 8) && word(result + 16) == 0x2000);
    check(!system.voice_get_port_info(mem, 0x10ff, 0, result, 32) &&
          word(result) == 0x3f80000000000000ull && word(result + 16) == 0x2000);
    check(mem.bytes[result - 1] == 0xa5 && mem.bytes[result + 24] == 0xa5);

    constexpr uint64_t reverb_work = 71300, reverb_info = 71304, reverb_output = result + 80;
    mem.bytes.resize(reverb_work + 199, 0xa5);
    fails("unsupported_ngs2_rack", [&] { Ngs2::rack_query(mem, 8193, options, context); });
    check(Ngs2::rack_query(mem, 8193, 0, context) == 0 && word(context + 8) == 198);
    auto reverb = [&] { return system.rack_create(mem, 1, 8193, 0, context, reverb_output); };
    put(context, mix_work);
    fails("ngs2_buffer_overlap", reverb);
    put(context, reverb_work);
    mem.protected_address = reverb_output;
    fails("ngs2_output_unwritable", reverb);
    mem.protected_address = 0;
    check(!system.lookup_rack(4) && word(info + 104) == 2);
    check(reverb() == 0 && word(reverb_output) == 4 && word(info + 104) == 3);
    const auto* effect = system.lookup_rack(4);
    check(effect && effect->id == 8193 && effect->owner == 1 && effect->voices == 1);
    check(word(reverb_info + 96) == (uint64_t{8193} << 32 | 1));
    check(mem.bytes[reverb_info - 1] == 0xa5 && mem.bytes[reverb_info + 184] == 0xa5);
    check(system.voice_handle(mem, 4, 0, result) == 0 && word(result) == 0x3000);
    fails("invalid_ngs2_voice_index", [&] { system.voice_handle(mem, 4, 1, result); });
    fails("ngs2_rack_already_created", reverb);
    check(system.submixer_channels(4) == 2);
    constexpr uint64_t setup = result + 100, params = result + 128;
    put(setup, uint64_t{0x20010000} << 32 | 24);
    put(setup + 8, uint64_t{2} << 32 | 2);
    put(setup + 16, 0);
    put(params, uint64_t{0x20010001} << 32 | 96);
    for (unsigned i = 0; i != 88; ++i) mem.bytes[params + 8 + i] = i;
    constexpr auto event = result + 48;
    put(event, uint64_t{0x400} << 32 | 2);
    put(event + 8, uint64_t{0xabcdef01} << 32 | 1);
    auto play = [&] { return system.voice_run(mem, 0x3000, event, 1); };
    fails("ngs2_voice_not_configured", play);
    auto configure = [&] { return system.voice_control(mem, 0x3000, setup); };
    auto apply = [&] { return system.voice_control(mem, 0x3000, params); };
    fails("ngs2_reverb_not_configured", apply);
    for (size_t i = 0; i != 24; ++i) {
        mem.bytes[setup + i] ^= 1;
        fails("unsupported_ngs2_voice_command", configure);
        mem.bytes[setup + i] ^= 1;
    }
    check(system.reverb_input_channels() == 0 && !system.reverb_parameters());
    const auto before_reverb = mem.bytes;
    check(configure() == 0 && system.reverb_input_channels() == 2 && system.reverb_output_channels() == 2);
    check(apply() == 0 && system.reverb_parameters() && before_reverb == mem.bytes);
    const auto saved = *system.reverb_parameters();
    mem.bytes[params + 8] = 99;
    for (unsigned i = 0; i != 88; ++i) check(saved[i] == i);
    const auto truncated = mem.bytes.size() - 95;
    put(truncated, uint64_t{0x20010001} << 32 | 96);
    fails("ngs2_command_unreadable", [&] { system.voice_control(mem, 0x3000, truncated); });
    check(system.reverb_parameters() == saved);
    check(configure() == 0 && !system.reverb_parameters());
    fails("unsupported_ngs2_voice_count", [&] { system.voice_run(mem, 0x3000, event, 2); });
    fails("invalid_ngs2_voice", [&] { system.voice_run(mem, 0x3001, event, 1); });
    fails("ngs2_command_unreadable", [&] { system.voice_run(mem, 0x3000, UINT64_MAX, 1); });
    for (unsigned i = 0; i != 12; ++i) {
        mem.bytes[event + i] ^= 1;
        fails("unsupported_ngs2_voice_event", play);
        mem.bytes[event + i] ^= 1;
    }
    check(!system.voice_playing(0x3000));
    const auto before_play = mem.bytes;
    check(play() == 0 && system.voice_playing(0x3000) && mem.bytes == before_play);
    check(!system.voice_playing(0x2000));
    put(event + 8, 1);
    check(system.voice_run(mem, 0x2000, event, 1) == 0 && system.voice_playing(0x2000));
    check(!system.voice_playing(0x2001));

    constexpr uint64_t master_work = 71505, master_output = result + 88, master_base = 71512;
    mem.bytes.resize(master_work + 231, 0xa5);
    std::fill_n(mem.bytes.data() + options, 184, 0);
    put(options, 184);
    put(options + 76, uint64_t{3} << 32 | 512);
    put(options + 84, 1);
    put(options + 176, uint64_t{8} << 32 | 8);
    auto master_query = [&] { return Ngs2::rack_query(mem, 12288, options, context); };
    auto master = [&] { return system.rack_create(mem, 1, 12288, options, context, master_output); };
    fails("unsupported_ngs2_rack", [&] { Ngs2::rack_query(mem, 12288, 0, context); });
    for (unsigned i = 0; i < 184; ++i) {
        mem.bytes[options + i] ^= 1;
        fails("unsupported_ngs2_rack", master_query);
        mem.bytes[options + i] ^= 1;
    }
    check(master_query() == 0 && word(context + 8) == 230);
    put(context, reverb_work);
    fails("ngs2_buffer_overlap", master);
    put(context, master_work);
    mem.protected_address = master_output;
    fails("ngs2_output_unwritable", master);
    mem.protected_address = 0;
    check(!system.lookup_rack(5) && word(info + 104) == 3);
    check(master() == 0 && word(master_output) == 5 && word(info + 104) == 4);
    check(word(master_base + 96) == (uint64_t{12288} << 32 | 2));
    check(!word(master_base + 128)); // no matrices or ports
    check(mem.bytes[master_base - 1] == 0xa5 && mem.bytes[master_base + 216] == 0xa5);
    for (unsigned i = 0; i < 3; ++i)
        check(system.voice_handle(mem, 5, i, result) == 0 && word(result) == 0x4000 + i);
    fails("invalid_ngs2_voice_index", [&] { system.voice_handle(mem, 5, 3, result); });
    fails("ngs2_rack_already_created", master);
    constexpr auto patch = result + 160;
    put(patch, uint64_t{5} << 32 | 24);
    put(patch + 8, 0);
    auto connect = [&](uint64_t source) { return system.voice_control(mem, source, patch); };
    constexpr std::array<uint64_t, 6> producers{0x2000, 0x2001, 0x2002, 0x2003, 0x2004, 0x3000};
    constexpr std::array<uint64_t, 6> destinations{0x4000, 0x4000, 0x3000, 0x4002, 0x4001, 0x4000};
    for (size_t i = 0; i < producers.size(); ++i) {
        put(patch + 16, destinations[i]);
        const auto before_patch = mem.bytes;
        check(!system.voice_destination(producers[i]) && connect(producers[i]) == 0);
        check(mem.bytes == before_patch);
    }
    auto patch_first = [&] { return connect(0x2000); };
    for (auto invalid : {0, 1, 0x1000, 0x2000, 0x4003}) {
        put(patch + 16, invalid);
        fails("unsupported_ngs2_patch", patch_first);
    }
    put(patch + 16, 0x3000);
    fails("unsupported_ngs2_patch", [&] { connect(0x3000); });
    put(patch + 16, 0x4002);
    for (auto offset : {8, 12}) {
        mem.bytes[patch + offset] = 1;
        fails("unsupported_ngs2_patch", patch_first);
        mem.bytes[patch + offset] = 0;
    }
    mem.bytes[master_base + 168 + 32] ^= 1;
    fails("invalid_ngs2_voice_backing", patch_first);
    mem.bytes[master_base + 168 + 32] ^= 1;
    for (size_t i = 0; i < producers.size(); ++i)
        check(system.voice_destination(producers[i]) == destinations[i]);
    check(patch_first() == 0 && system.voice_destination(0x2000) == 0x4002);
    constexpr std::array<uint32_t, 3> master_channels{2, 1, 2};
    for (size_t i = 0; i < master_channels.size(); ++i) {
        const uint64_t handle = 0x4000 + i;
        auto send = [&] { return system.voice_control(mem, handle, command); };
        auto start = [&] { return system.voice_run(mem, handle, event, 1); };
        put(command, uint64_t{0x30000005} << 32 | 16);
        put(command + 8, i);
        fails("unsupported_ngs2_master_output", send);
        put(command, uint64_t{0x30000000} << 32 | 16);
        put(command + 8, 3);
        fails("unsupported_ngs2_master_setup", send);
        check(system.mastering_channels(i) == 0);
        put(command + 8, master_channels[i]);
        check(send() == 0 && system.mastering_channels(i) == master_channels[i]);
        fails("ngs2_voice_not_configured", start);
        constexpr auto gain_header = uint64_t{0x30000004} << 32 | 16;
        put(command, gain_header);
        put(command + 8, 0);
        fails("ngs2_voice_not_configured", send);
        check(!system.mastering_gain(i));
        put(command, uint64_t{0x30000005} << 32 | 16);
        put(command + 8, i + 1);
        fails("unsupported_ngs2_master_output", send);
        put(command + 8, uint64_t{1} << 32 | i);
        fails("unsupported_ngs2_voice_command", send);
        check(!system.mastering_output(i) && !system.voice_playing(handle));
        put(command + 8, i);
        const auto before_master = mem.bytes;
        check(send() == 0 && system.mastering_output(i) == i);
        check(start() == 0 && system.voice_playing(handle) && mem.bytes == before_master);
        const std::array gains{-32.0f, 32.0f};
        put(command, gain_header + 1);
        put(command + 8, std::bit_cast<uint64_t>(gains));
        fails("unsupported_ngs2_voice_command", send);
        put(command, gain_header);
        check(!send() && system.mastering_gain(i) == gains);
        for (float invalid : {-33.0f, 33.0f, INFINITY, NAN}) {
            for (auto pair : {std::array{invalid, 1.0f}, std::array{1.0f, invalid}}) {
                put(command + 8, std::bit_cast<uint64_t>(pair));
                fails("unsupported_ngs2_voice_command", send);
                check(system.mastering_gain(i) == gains);
            }
        }
        const std::array updated{float(i), 0.5f};
        put(command + 8, std::bit_cast<uint64_t>(updated));
        check(!send() && system.mastering_gain(i) == updated);
    }
    // The fixture has no audio bytes. Only checked direct-memory ownership
    // and the two guest metadata records participate in silent playback.
    services::DirectMemory direct;
    constexpr uint64_t page = 16384, add = result, block = result + 96;
    put(result + 16, 0);
    put(result + 24, 0);
    check(!direct.allocate(mem, page, 0, 12, result + 8));
    check(!direct.map_named(mem, result + 16, page, 2, 0, word(result + 8), 0,
                            result + 24, [](auto, auto) {}, true));
    const auto data = word(result + 16) + page - 32;
    put(add, uint64_t{0x10000001} << 32 | 32);
    put(add + 8, data);
    put(add + 16, uint64_t{1} << 32 | 4);
    put(add + 24, block);
    put(block, 0);
    put(block + 8, 32);
    put(block + 16, 0);
    put(block + 24, 16); // mono I16
    put(block + 32, 0);
    put(event, uint64_t{0x400} << 32 | 2);
    put(event + 8, uint64_t{0xa5} << 32 | 1);
    const auto writes = mem.writes;
    auto add_mono = [&] { return system.sampler_block(mem, 0x1000, add, block, direct); };
    auto add_stereo = [&] { return system.sampler_block(mem, 0x10ff, add, block, direct); };
    auto play_mono = [&] { return system.sampler_play(mem, 0x1000, event, 1); };
    fails("invalid_ngs2_sampler_sequence", play_mono);
    fails("invalid_ngs2_sampler_sequence", [&] { system.sampler_block(mem, 0x1001, add, block, direct); });
    fails("ngs2_command_unreadable", [&] { system.sampler_block(mem, 0x1000, UINT64_MAX, block, direct); });
    put(add + 24, UINT64_MAX);
    fails("ngs2_command_unreadable", [&] { system.sampler_block(mem, 0x1000, add, UINT64_MAX, direct); });
    put(add + 24, block);
    for (unsigned i : {0, 4, 8, 16, 20, 24}) {
        mem.bytes[add + i] ^= 1;
        fails(i == 8 ? "invalid_ngs2_sampler_block" : "unsupported_ngs2_voice_command", add_mono);
        mem.bytes[add + i] ^= 1;
    }
    for (unsigned i : {0, 8, 16, 20, 24, 28, 32}) {
        mem.bytes[block + i] ^= 1;
        fails("invalid_ngs2_sampler_block", add_mono);
        mem.bytes[block + i] ^= 1;
    }
    put(block + 8, 0);
    fails("invalid_ngs2_sampler_block", add_mono);
    put(block + 8, 32);
    fails("invalid_ngs2_sampler_block", add_stereo);
    fails("invalid_ngs2_sampler_sequence", play_mono);
    check(!add_mono());
    fails("invalid_ngs2_sampler_sequence", add_mono);
    fails("unsupported_ngs2_voice_count", [&] { system.sampler_play(mem, 0x1000, event, 0); });
    put(event + 8, 2);
    fails("unsupported_ngs2_voice_event", play_mono);
    check(!system.voice_playing(0x1000));
    put(event + 8, uint64_t{0xa5} << 32 | 1);
    check(!play_mono() && system.voice_playing(0x1000));
    fails("invalid_ngs2_sampler_sequence", play_mono);
    put(block + 16, UINT32_MAX);
    put(block + 24, 8); // stereo I16
    check(!add_stereo() && !system.sampler_play(mem, 0x10ff, event, 1));
    check(system.voice_playing(0x10ff) && mem.writes == writes);

    auto stop_mono = [&] { return system.sampler_stop(mem, 0x1000, event, 1); };
    fails("unsupported_ngs2_voice_event", stop_mono);
    check(system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    put(event + 8, uint64_t{0xa5} << 32 | 2);
    fails("unsupported_ngs2_voice_count", [&] { system.sampler_stop(mem, 0x1000, event, 2); });
    fails("invalid_ngs2_sampler_sequence", [&] { system.sampler_stop(mem, 0x1001, event, 1); });
    check(system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    check(!stop_mono() && !system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    check(!stop_mono() && mem.writes == writes);
    put(block + 24, 16);
    check(!add_mono());
    put(event + 8, 1);
    check(!play_mono() && system.voice_playing(0x1000) && system.voice_playing(0x10ff));

    auto headless_run = [&](uint64_t count = 1) { return system.headless_voice_run(mem, 0x1000, event, count); };
    check(!system.headless_voice_run(mem, 0x1000, 0, 0));
    fails("invalid_ngs2_voice", [&] { system.headless_voice_run(mem, 0x1100, 0, 0); });
    check(!system.headless_voice_control(mem, 0x1000, add, direct)); // queue while playing
    put(add + 8, 0);
    fails("invalid_ngs2_sampler_block", [&] { system.headless_voice_control(mem, 0x1000, add, direct); });
    put(add + 8, data);
    put(event + 8, 16);
    put(event + 16, uint64_t{0x400} << 32 | 2);
    put(event + 24, 99);
    fails("unsupported_ngs2_voice_event", [&] { headless_run(2); });
    check(system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    put(event + 24, 32);
    check(!headless_run(2) && system.voice_playing(0x1000));
    check(!headless_run() && !system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    put(event + 8, 2);
    check(!headless_run() && system.voice_playing(0x10ff));
    put(event + 8, 32);
    check(!headless_run() && !system.voice_playing(0x1000));
    put(event + 8, 1);
    check(!headless_run() && system.voice_playing(0x1000));
    put(event + 8, 8);
    check(!headless_run() && !system.voice_playing(0x1000) && system.voice_playing(0x10ff));
    put(event + 8, 1);
    fails("invalid_ngs2_sampler_sequence", [&] { headless_run(); });
    check(!system.headless_voice_control(mem, 0x1000, add, direct));
    check(!headless_run() && system.voice_playing(0x1000) && mem.writes == writes);

    constexpr auto flags = event + 32;
    put(flags, 0xaa55aa5500000000ull);
    check(!system.headless_voice_state_flags(mem, 0x1000, flags) && word(flags) == 0xaa55aa5500000003ull);
    put(event + 8, 16);
    check(!headless_run() && !system.headless_voice_state_flags(mem, 0x1000, flags) && uint32_t(word(flags)) == 5);
    put(event + 8, 2);
    check(!headless_run() && !system.headless_voice_state_flags(mem, 0x1000, flags) && uint32_t(word(flags)) == 9);
    fails("invalid_ngs2_voice", [&] { system.headless_voice_state_flags(mem, 0x1100, flags); });
    check(uint32_t(word(flags)) == 9);

    check(!system.headless_voice_query(mem, 0x1000, 0x4001, flags, 8) && word(flags) == 1);
    fails("unsupported_ngs2_voice_info", [&] { system.headless_voice_query(mem, 0x1000, 0x4001, flags, 4); });
    check(word(flags) == 1);
    const auto scratch = mem.bytes.size();
    mem.bytes.resize(scratch + 4096, 0xcc);
    check(!system.headless_pan_init(mem, scratch, 0, 360.0f, 2));
    check(word(scratch + 32) == (uint64_t{2} << 32 | std::bit_cast<uint32_t>(360.0f)));
    check(!system.headless_pan_matrix(mem, scratch, scratch + 64, 2, 2, scratch + 128));
    check(word(scratch + 128) == 0 && word(scratch + 136) == 0 && mem.bytes[scratch + 144] == 0xcc);
    put(scratch + 192, scratch + 256);
    put(scratch + 200, 1024);
    put(scratch + 208, uint64_t{2} << 32 | 0x12);
    check(!system.headless_system_render(mem, 1, scratch + 192, 1));
    check(std::ranges::all_of(std::span(mem.bytes).subspan(scratch + 256, 1024), [](auto byte) { return byte == 0; }));
    check(mem.bytes[scratch + 1280] == 0xcc);
    put(scratch + 200, 1023);
    fails("invalid_ngs2_silent_output", [&] { system.headless_system_render(mem, 1, scratch + 192, 1); });

    // A RESET block with no repeats expires on the second grain. Pausing
    // and rejecting an output buffer leave the remaining time intact.
    put(add + 8, data - 1024);
    put(block + 8, 514 * 2);
    put(block + 16, 0);
    put(block + 24, 514);
    check(!system.headless_voice_control(mem, 0x1000, add, direct));
    put(event + 8, 1);
    check(!headless_run());
    auto render_silence = [&] { return system.headless_system_render(mem, 1, scratch + 192, 1); };
    put(scratch + 200, 1024);
    // Three simultaneous outputs advance one grain, including mixed formats.
    const auto descriptors = scratch + 1280;
    const auto first = scratch + 1408;
    const auto second = scratch + 2496;
    const auto third = scratch + 3520;
    put(descriptors, first);
    put(descriptors + 8, 1088);
    put(descriptors + 16, uint64_t{2} << 32 | 0x12);
    put(descriptors + 24, second);
    put(descriptors + 32, 1024);
    put(descriptors + 40, uint64_t{1} << 32 | 0x19);
    put(descriptors + 48, third);
    put(descriptors + 56, 511);
    put(descriptors + 64, uint64_t{1} << 32 | 0x13);
    const auto& render = audio_call(services::ngs2_system_render_nid);
    auto render_three = [&] {
        return render.invoke(system, true, mem, {.rdi=1, .rsi=descriptors, .rdx=3}, direct);
    };
    fails("unsupported_ngs2_silent_render", [&] { system.headless_system_render(mem, 1, descriptors, 0); });
    fails("unsupported_ngs2_silent_render", [&] { system.headless_system_render(mem, 1, descriptors, 9); });
    fails("ngs2_command_unreadable", [&] { system.headless_system_render(mem, 1, UINT64_MAX - 24, 3); });
    fails("invalid_ngs2_silent_output", render_three);
    put(descriptors + 56, 512);
    put(descriptors + 48, descriptors + 63);
    fails("invalid_ngs2_silent_output", render_three);
    put(descriptors + 48, UINT64_MAX - 511);
    fails("invalid_ngs2_silent_output", render_three);
    put(descriptors + 48, second + 1023);
    fails("ngs2_buffer_overlap", render_three);
    put(descriptors + 48, third);
    mem.protected_address = third;
    fails("ngs2_output_unwritable", render_three);
    mem.protected_address = 0;
    check(std::ranges::all_of(std::span(mem.bytes).subspan(first), [](auto byte) { return byte == 0xcc; }));
    check(!render_three() && system.voice_playing(0x1000));
    check(std::ranges::all_of(std::span(mem.bytes).subspan(first, 1024), [](auto byte) { return byte == 0; }));
    check(std::ranges::all_of(std::span(mem.bytes).subspan(second, 1536), [](auto byte) { return byte == 0; }));
    check(mem.bytes[first + 1024] == 0xcc && mem.bytes[third + 512] == 0xcc);
    put(event + 8, 16);
    check(!headless_run() && !render_silence());
    check(!system.headless_voice_state_flags(mem, 0x1000, flags) && uint32_t(word(flags)) == 5);
    put(event + 8, 32);
    check(!headless_run() && system.voice_playing(0x1000));
    put(scratch + 200, 1023);
    fails("invalid_ngs2_silent_output", render_silence);
    check(system.voice_playing(0x1000));
    put(scratch + 200, 1024);
    check(!render_silence() && !system.voice_playing(0x1000));
    check(!system.headless_voice_state_flags(mem, 0x1000, flags) && uint32_t(word(flags)) == 0);
    check(system.voice_playing(0x10ff)); // Infinite-repeat stereo block.
    put(event + 8, 1);
    check(!headless_run() && !render_silence() && system.voice_playing(0x1000));

    put(event, uint64_t{0x41100} << 32 | 5);
    put(event + 8, scratch + 64);
    const auto before_matrix = mem.writes;
    check(!headless_run() && mem.writes == before_matrix);
    put(event + 8, UINT64_MAX);
    fails("ngs2_command_unreadable", [&] { headless_run(); });
    check(mem.writes == before_matrix);
    put(event, uint64_t{0x300} << 32 | 7);
    put(event + 8, UINT32_MAX);
    check(!headless_run());
    check(!system.voice_get_port_info(mem, 0x1000, 0, scratch + 160, 24));
    check(uint32_t(word(scratch + 160)) == UINT32_MAX);

    // The optional host mix reads the checked direct blocks, while guest
    // output stays silent. Mono runs at 1.5x and the stereo loop at 1x.
    mem.pcm_base = data - 1024;
    mem.pcm[0] = 1000;
    mem.pcm[1] = 2000;
    mem.pcm[2] = 4000;
    mem.pcm[512] = 100;
    mem.pcm[513] = -100;
    mem.pcm[514] = INT16_MAX;
    mem.pcm[515] = INT16_MIN;
    put(event, uint64_t{0x400} << 32 | 2);
    put(event + 8, 1);
    check(!headless_run());
    std::vector<int16_t> stereo;
    size_t room = Ngs2::grain - 1;
    unsigned queries = 0, submissions = 0;
    services::AudioSink sink{
        .room = [&] { ++queries; return room; },
        .submit = [&](std::span<const int16_t> pcm) {
            ++submissions;
            stereo.assign(pcm.begin(), pcm.end());
        },
    };
    sink.pump(system, mem, direct);
    check(queries == 1 && !submissions);
    room = Ngs2::grain;
    put(scratch + 200, 1023);
    fails("invalid_ngs2_silent_output", render_silence);
    check(stereo.empty());
    put(scratch + 200, 1024);
    check(!render_silence());
    check(std::ranges::all_of(std::span(mem.bytes).subspan(scratch + 256, 1024), [](auto v) { return !v; }));
    check(stereo.empty());
    check(!headless_run());
    sink.pump(system, mem, direct);
    check(system.voice_playing(0x1000));
    check(stereo.size() == 512 && stereo[0] == 768 && stereo[1] == 512);
    check(stereo[2] == INT16_MAX && stereo[3] == INT16_MIN);
    check(stereo[16] == 128 && stereo[17] == -128);
    mem.pcm[514] = mem.pcm[515] = 0;
    check(!headless_run());
    sink.pump(system, mem, direct);
    check(stereo[2] == 1920 && stereo[3] == 1920);
    put(event + 8, 16);
    check(!headless_run());
    sink.pump(system, mem, direct);
    check(stereo[0] == 128 && stereo[1] == -128 && stereo[2] == 0 && stereo[3] == 0);
    mem.pcm_base = 0;
    sink.pump(system, mem, direct);
    check(std::ranges::all_of(stereo, [](auto v) { return !v; }));
    check(queries == 5 && submissions == 4);

    // The device clock cannot advance the guest. Detaching the sink
    // between guest grains must leave the same two-grain expiry.
    put(event + 8, 1);
    check(!headless_run());
    room = 20 * Ngs2::grain;
    sink.pump(system, mem, direct);
    check(queries == 6 && submissions == 20 && system.voice_playing(0x1000));
    put(descriptors + 56, 511);
    fails("invalid_ngs2_silent_output", render_three);
    put(descriptors + 56, 512);
    check(!render_three() && system.voice_playing(0x1000));
    sink = {};
    sink.pump(system, mem, direct);
    check(!render_three() && !system.voice_playing(0x1000));
    check(queries == 6 && submissions == 20 && system.voice_playing(0x10ff));

    system = {}; // Final module unload invalidates the system and its voices.
    fails("unsupported_ngs2_silent_render", render_three);
    check(!system.any_voice_playing());
    Ngs2 fresh;
    check(!fresh.mastering_gain(0));
    check(!fresh.mastering_output(0) && fresh.mastering_channels(1) == 0 && !fresh.voice_playing(0x4000));
    check(!fresh.voice_destination(0x2000));
    check(!fresh.lookup_rack(5));
    check(!fresh.voice_playing(0x3000));
    check(!fresh.reverb_parameters() && fresh.reverb_output_channels() == 0);
    check(!fresh.lookup_rack(4));
    check(fresh.submixer_channels(0) == 0);
    fails("invalid_ngs2_rack", [&] { fresh.voice_control(mem, 0x2000, command); });
    fails("invalid_ngs2_rack", [&] { fresh.voice_handle(mem, 3, 0, result); });
    check(!fresh.lookup_rack(2));
    fails("invalid_ngs2_system", [&] { fresh.rack_create(mem, 1, 4096, 0, context, rack_output); });
    check(!fresh.lookup(1));
    mem.bytes = original;
    check(fresh.create(mem, 0, context, output) == 0 && fresh.lookup(1));
}
}

int main() {
    binding_checks();
    create_checks();
    Memory memory;
    std::ranges::fill(memory.bytes, 0xa5);
    auto expected = memory.bytes;
    std::fill_n(expected.begin() + 8, 56, 0);
    expected[16] = 0x92;
    expected[18] = 1;
    for (unsigned i = 1; i <= 2; ++i) {
        check(services::Ngs2::query(memory, 0, 8) == 0);
        check(memory.writes == i && memory.bytes == expected);
    }
    auto rejects = [&](uint64_t option, uint64_t output, std::string_view reason) {
        std::ranges::fill(memory.bytes, 0x5a);
        const auto before = memory.bytes;
        try {
            services::Ngs2::query(memory, option, output);
        } catch (const std::runtime_error& error) {
            check(error.what() == reason && memory.bytes == before);
            return;
        }
        throw std::runtime_error("missing NGS2 diagnostic");
    };
    rejects(1, 8, "unsupported_ngs2_options");
    rejects(0, 0, "ngs2_output_unwritable");
    check(memory.writes == 2);
    rejects(0, 25, "ngs2_output_unwritable");
    rejects(0, UINT64_MAX - 1, "ngs2_output_unwritable");
    memory.writable = false;
    rejects(0, 8, "ngs2_output_unwritable");
}
