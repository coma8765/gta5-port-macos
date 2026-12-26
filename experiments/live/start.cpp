#include "runtime/module_read.hpp"
#include "live.hpp"
#include "live_reuse.hpp"
#include "post_pixel.hpp"
#include "rebind.hpp"
#include "prim_update.hpp"
#include "mastering.hpp"
#include "records.hpp"
#include "dcb.hpp"
#include "sync.hpp"
#include "embedded.hpp"
#include "services/atexit.hpp"
#include "services/vorbis.hpp"
#include "backing.hpp"
#include "init.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/startup.hpp"
#include "ps5/content.hpp"
#include "ps5/cpu.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <stdexcept>

namespace ps5::runtime {
namespace {
using namespace std::chrono;
using namespace ps5::loader;
using Clock = steady_clock;
using namespace live_profile;

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Preparation {
    Limits limits;
    Clock::time_point deadline;

    void check() const {
        require(!limits.cancel.stop_requested(), "cancelled");
        require(Clock::now() < deadline, "deadline");
    }
};

std::string hash(const auto& bytes) {
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest;
    require(bytes.size() <= UINT32_MAX, "image_limit");
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (auto b : digest) {
        result += digits[b >> 4];
        result += digits[b & 15];
    }
    return result;
}

// Use only a file-backed constant from the pinned image. Its defining
// library is evidence, never an executable mapping or a source of code.
void provider_data(cpu::Engine& engine, const content::Tree& tree, const Preparation& prep, bool registration) {
    constexpr auto path = "sce_module/libc.prx";
    auto bytes = tree.read(path, 0, tree.stat(path).value().size);
    prep.check();
    auto lib = inspect(bytes, false);
    verify_init_env(lib, bytes);
    if (registration) verify_atexit_definition(lib, bytes);
    auto symbol = std::ranges::find(lib.symbols, "P330P3dFF68#D#A", &Symbol::name);
    require(lib.abi == 0x209 && lib.soname == "libc.prx" && symbol != lib.symbols.end() &&
            symbol->section && symbol->info == 0x11 && symbol->size == 4, "invalid_object");
    auto address = symbol->value;
    auto segment = std::ranges::find_if(lib.segments, [&](auto s) {
        return s.flags == 4 && address >= s.vaddr && address + 4 <= s.vaddr + s.filesz;
    });
    require(segment != lib.segments.end() && std::ranges::none_of(lib.relocations, [&](auto r) {
        return r.vaddr < address + 4 && r.vaddr + 8 > address;
    }), "invalid_constant");
    engine.map(object, page, 4);
    engine.write(object, std::span(bytes).subspan(segment->offset + address - segment->vaddr, 4));
    std::array<uint8_t, 8> canary;
    arc4random_buf(canary.data(), canary.size());
    engine.map(guard, page, 4);
    engine.write(guard, canary);
}

void map_main(cpu::Engine& engine, const Mapping& main, std::span<const uint8_t> file,
              const Preparation& prep) {
    // Deny the entire mixed BSS/PROT_NONE page. No instruction in the
    // verified prefix requires the BSS tail. Never widen permissions.
    const auto& segments = main.module.segments;
    require(segments.size() == 5 && segments.back().flags == 0, "unexpected_layout");
    auto inaccessible = segments.back().vaddr & ~(page - 1);
    for (const auto& s : segments) {
        prep.check();
        if (!s.flags) continue;
        auto end = std::min(inaccessible, (s.vaddr + s.memsz + page - 1) & ~(page - 1));
        require(!(s.vaddr % page) && end > s.vaddr && end >= s.vaddr + s.filesz,
                "unsafe_page_overlap");
        engine.map(main.bias + s.vaddr, end - s.vaddr, s.flags);
        engine.write(main.bias + s.vaddr, file.subspan(s.offset, s.filesz));
    }
}

bool reverb_boundary(cpu::Engine& engine, const Result& result, const loader::Binding& binding,
                     Through through, uint64_t bias, uint64_t frame) {
    const auto& regs = result.exit.state;
    const auto pc = result.exit.trap_pc;
    switch (through) {
    case Through::reverb_query:
        return regs.rdi == services::Ngs2::reverb_buffer_size && result.slot == bias + 0x2252690 &&
               services::malloc_binding(binding, allocation_trap) && result.return_pc == bias + 0x16c9d;
    case Through::reverb_allocate:
        return regs.rdi == 1 && regs.rsi == 8193 && !regs.rdx && regs.rcx == frame - 72 &&
               regs.r8 == bias + 0x2272518 && result.slot == bias + 0x22527c8 &&
               services::ngs2_rack_create_binding(binding, pc) && result.return_pc == bias + 0x16cd8;
    case Through::reverb_create:
        return result.reverb_handle == 4 && regs.rdi == 4 && !regs.rsi && regs.rdx == bias + 0x2272520 &&
               result.slot == bias + 0x22527d8 && services::ngs2_voice_handle_binding(binding, pc) &&
               result.return_pc == bias + 0x16d2c;
    case Through::reverb_setup:
        return regs.rdi == frame - 864 && regs.rsi == bias + 0x226e438 && regs.rdx == 88 &&
               result.slot == bias + 0x2252680 && services::memcpy_binding(binding, pc) &&
               result.return_pc == bias + 0x18057;
    case Through::parameter_copy: {
        std::array<uint8_t, 88> parameters{}, original{};
        std::array<uint8_t, 8> header{};
        return regs.rdi == 0x3000 && regs.rsi == frame - 872 &&
               engine.memory().read(regs.rsi, header) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(header) == 0x2001000100000060ull &&
               engine.memory().read(regs.rsi + 8, parameters) == cpu::CopyResult::ok &&
               engine.memory().read(bias + 0x226e438, original) == cpu::CopyResult::ok && original == parameters &&
               result.slot == bias + 0x2252800 && services::ngs2_voice_control_binding(binding, pc) &&
               result.return_pc == bias + 0x1739d;
    }
    case Through::parameters: {
        std::array<uint8_t, 12> event{};
        constexpr std::array<uint32_t, 3> words{2, 1024, 1};
        return regs.rdi == 0x3000 && regs.rsi == frame - 792 && regs.rdx == 1 &&
               engine.memory().read(regs.rsi, event) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 3>>(event) == words &&
               result.slot == bias + 0x2252808 && binding.required.module == "libSceNgs2.prx" &&
               result.target == "AbYvTOZ8Pts#G#H" && result.return_pc == bias + 0x17410;
    }
    case Through::voice_run:
        return result.voice_playing && regs.rdi == frame - 688 && regs.rsi == bias + 0x21f4378 &&
               regs.rdx == 184 && result.slot == bias + 0x2252680 &&
               services::memcpy_binding(binding, pc) && result.return_pc == bias + 0x17478;
    case Through::reverb_voice: {
        std::array<uint8_t, 24> setup{};
        constexpr std::array<uint32_t, 6> words{24, 0x20010000, 2, 2, 0, 0};
        return result.reverb_handle == 4 && regs.rdi == 0x3000 && regs.rsi == frame - 800 &&
               engine.memory().read(regs.rsi, setup) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 6>>(setup) == words &&
               result.slot == bias + 0x2252800 && services::ngs2_voice_control_binding(binding, pc) &&
               result.return_pc == bias + 0x17335;
    }
    default: return false;
    }
}

void attempt(LiveReport& report, const content::Tree& tree, LiveMode mode,
             const Preparation& prep) {
    auto& result = report.result;
    prep.check();
    result.module = content::describe(tree).entry;
    require(result.module == "eboot.bin", "unexpected_entry");
    prep.check();
    uint64_t remaining_bytes = module_read_budget;
    auto main_file = read_planned_module(tree, result.module, remaining_bytes);
    require(main_file.has_value(), "missing_entry");
    const auto& file = *main_file;
    auto reader = [&](std::string_view name) -> std::optional<content::Bytes> {
        prep.check();
        if (name == result.module) return file;
        return read_planned_module(tree, name, remaining_bytes);
    };
    prep.check();
    const auto through = live_option(mode).through;
    const bool pad = through >= Through::pad_init;
    const bool initial = through >= Through::initial_user;
    const bool opened = through >= Through::pad_open;
    const bool info = through >= Through::pad_info;
    const bool copy = through >= Through::copy;
    const bool module = through >= Through::sysmodule;
    const bool query = through >= Through::ngs2_query;
    const bool allocate = through >= Through::allocate;
    const bool create = through >= Through::ngs2_create;
    const bool sampler = through >= Through::sampler_query;
    const bool sampler_alloc = through >= Through::sampler_allocate;
    const bool sampler_create = through >= Through::sampler_create;
    const bool mix = through >= Through::mix_copy;
    const bool mix_query = through >= Through::mix_query;
    const bool mix_alloc = through >= Through::mix_allocate;
    const bool mix_create = through >= Through::mix_create;
    std::optional<Mastering> mastering;
    const bool master = through >= Through::master_copy;
    const bool run = through >= Through::voice_run;
    const bool parameters = through >= Through::parameters;
    const bool param_copy = through >= Through::parameter_copy;
    const bool setup_reverb = through >= Through::reverb_setup;
    const bool reverb = through >= Through::reverb_query;
    const bool reverb_alloc = through >= Through::reverb_allocate;
    const bool reverb_create = through >= Through::reverb_create;
    const bool reverb_voice = through >= Through::reverb_voice;
    const bool rack_info = through >= Through::rack_info;
    const bool voice = through >= Through::voice;
    const bool control = through >= Through::control;
    const bool voices = through >= Through::voices;
    const bool progression = through == Through::launch && bool(prep.limits.continue_submission);
    const unsigned extra = progression + pad + initial + opened + info + copy + module + query + create +
                           sampler + sampler_create + rack_info + voice + control + run +
                           std::ranges::count_if(adapters, [&](const Adapter& a) {
                               return a.since > Through::voice_run && a.since <= through && a.since != Through::reader_free &&
                                      (prep.limits.dynamic_agc ||
                                       (a.nid != wait_safe_nid && a.nid != services::srand_nid));
                           });
    const bool user = through >= Through::user_service;
    const bool video = through >= Through::video_out;
    const bool intent = through >= Through::game_intent;
    const bool enter_main = intent || mode == LiveMode::prepare_main || mode == LiveMode::guest_main;
    const bool initialize = through >= Through::constructors;
    const bool registration = through >= Through::callbacks;
    auto plan = plan_typed(result.module, reader, profile(through, prep.limits.dynamic_agc, progression,
                                                         prep.limits.headless_audio || bool(prep.limits.audio_sink)));
    constexpr std::array optional_progression_imports{
        std::pair{swprintf_trap, services::swprintf_binding},
        std::pair{wcscpy_trap, services::wcscpy_binding},
        std::pair{pad_reset_light_bar_trap, services::pad_reset_light_bar_binding},
        std::pair{ngs2_voice_state_flags_trap, services::ngs2_voice_get_state_flags_binding},
        std::pair{headless_audio_imports[0].second, services::headless_ngs2_binding<services::ngs2_voice_query_nid>},
        std::pair{headless_audio_imports[1].second, services::headless_ngs2_binding<services::ngs2_pan_init_nid>},
        std::pair{headless_audio_imports[2].second, services::headless_ngs2_binding<services::ngs2_pan_matrix_nid>},
        std::pair{headless_audio_imports[3].second, services::headless_ngs2_binding<services::ngs2_system_render_nid>},
    };
    unsigned optional_progression_bindings{};
    result.stage = "static_check";
    prep.check();
    auto blockers = startup_blockers(plan);
    if (!blockers.empty()) {
        result.reason = blockers.front();
        return;
    }
    require(plan.stateless_dependencies.size() == 17, "incomplete_dependency_set");
    auto prefix = verify_native_prefix(plan, file);
    require(plan.modules.size() == 1 && plan.initialization == std::vector{result.module},
            "unexpected_initializer");
    prep.check();
    auto engine = prep.limits.experimental_fexcore
        ? cpu::fexcore(prep.limits.experimental_fexcore_aot) : cpu::unicorn();
    if (prep.limits.experimental_rosetta) cpu::enable_rosetta(*engine);
    if (prep.limits.experimental_arm64_batches) cpu::enable_arm64_batches(*engine);
    if (prep.limits.experimental_native_blocks) cpu::enable_native_blocks(*engine);
    result.stage = "mapping";
    map_main(*engine, plan.modules.front(), file, prep);
    prep.check();
    if (initialize) {
        const auto& image = plan.modules.front();
        const auto& bss = image.module.segments.at(3);
        const auto end = image.module.segments.back().vaddr;
        const auto base = end & ~(page - 1);
        require(bss.flags == 6 && bss.vaddr + bss.memsz <= end &&
                bss.vaddr + bss.memsz > base, "invalid_bss_tail");
        engine->map_tail(image.bias + base, bss.vaddr + bss.memsz - base);
    }
    provider_data(*engine, tree, prep, registration);
    PreparedStartup startup;
    startup.origin = gpu::Origin::live;
    if (progression && prep.limits.dynamic_agc) {
        startup.reuse_call = [providers = std::make_shared<LiveReuse>(tree)](
            size_t i, cpu::Engine& engine, const cpu::Registers& r, uint64_t bottom, uint64_t top, bool port) {
            return providers->call(services::progression_imports.at(i), engine, r, {bottom, top}, port);
        };
    }
    prep.check();
    relocate(*engine, plan, startup, std::array<uint64_t, 2>{object, guard});
    prep.check();
    verify_eager_backing(plan, startup, allocate, through >= Through::reader_free);
    if (through >= Through::agc_defaults) services::Defaults::map(*engine);
    if (allocate) engine->map(services::Heap::base, services::Heap::capacity, 6);
    if (through == Through::launch && prep.limits.dynamic_agc) {
        static_assert(services::Heap::secondary_base >=
                      services::DirectMemory::base + services::DirectMemory::capacity);
        static_assert(services::Heap::secondary_base + services::Heap::secondary_capacity <= 0x60000000);
        engine->map(services::Heap::secondary_base, services::Heap::secondary_capacity, 6);
        startup.secondary_heap_mapped = true;
    }
    for (const auto& [pc, binding] : startup.targets) {
        uint8_t opcode{};
        engine->read(pc, {&opcode, 1});
        require(opcode == 0xcc && binding->type == 7, "invalid_stop_trap");
    }
    if (prep.limits.dynamic_agc) {
        const auto seed = startup.targets.find(srand_trap);
        require(seed != startup.targets.end() && !startup.targets.contains(srand_trap + 1) &&
                    services::srand_binding(*seed->second, srand_trap), "unexpected_srand_import");
        engine->write(srand_trap + 1, std::array<uint8_t, 1>{0xc3});
        const auto it = startup.targets.find(user_trap + 224);
        require(it != startup.targets.end() && it->second->symbol == std::string(wait_safe_nid) + "#B#C" &&
                    wait_safe_binding(*it->second, user_trap + 224),
                "unexpected_wait_safe_import");
        engine->write(user_trap + 225, std::array<uint8_t, 1>{0xc3});
    }
    if (progression) {
        const auto pc = user_trap + 226;
        const auto it = startup.targets.find(pc);
        const auto bias = plan.modules.front().bias;
        require(it != startup.targets.end() && !startup.targets.contains(pc + 1) &&
                    it->second->target == bias + 0x2252c08 && agc_suspend_point_binding(*it->second, pc),
                "unexpected_agc_suspend_import");
        engine->write(pc + 1, std::array<uint8_t, 1>{0xc3});
        startup.agc_suspend_point = {pc, bias + 0x1d285, bias + 0x228e0};
        for (size_t i = 0; i < services::progression_imports.size(); ++i) {
            const auto trap = progression_base + 2 * i;
            const auto entry = startup.targets.find(trap);
            if (entry == startup.targets.end()) continue;
            require(!startup.targets.contains(trap + 1) &&
                    services::progression_binding(*entry->second, trap, i), "unexpected_progression_import");
            engine->write(trap + 1, std::array<uint8_t, 1>{0xc3});
            optional_progression_bindings += std::ranges::count_if(plan.bindings, [&](const auto& b) {
                return services::progression_binding(b, trap, i);
            });
        }
        for (const auto& [trap, matches] : optional_progression_imports) {
            const auto entry = startup.targets.find(trap);
            if (entry == startup.targets.end()) continue;
            require(!startup.targets.contains(trap + 1) && matches(*entry->second, trap),
                    "unexpected_optional_progression_import");
            engine->write(trap + 1, std::array<uint8_t, 1>{0xc3});
            optional_progression_bindings += std::ranges::count_if(plan.bindings, [&](const auto& binding) {
                return matches(binding, trap);
            });
        }
    }
    for (const auto& b : plan.bindings) {
        prep.check();
        std::array<uint8_t, 8> bytes;
        require(engine->memory().read(b.target, bytes) == cpu::CopyResult::ok, "slot_read_denied");
        auto value = std::bit_cast<uint64_t>(bytes);
        if (!b.deferred) require(value == b.value, "incorrect_relocation");
        if (b.type == 7) {
            ++report.lazy;
            report.deferred += b.deferred;
            require(startup.targets.contains(value) && startup.targets.at(value) == &b,
                    "invalid_plt_trap");
        } else if (b.type == 8) ++report.relative;
        else {
            require((b.type == 1 || b.type == 6) && b.selected && !b.deferred &&
                    b.decision == BindingDecision::bound && b.value == b.selected->address, "invalid_eager_binding");
            ++report.eager;
        }
    }
    const unsigned expected_deferred = 403 - registration - 4 * initialize - intent - video - user - extra -
                                       optional_progression_bindings;
    require(report.relative == 2812 && report.eager == 5 && report.lazy == 406 &&
            report.deferred == expected_deferred &&
            startup.targets.at(first)->target == prefix.slot,
            "unexpected_binding_set");
    prep.check();
    engine->map(callbacks, page, 5);
    engine->write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    // Continuing gameplay enters nested guest functions with large by-value
    // stack frames. Keep entry addresses fixed and reserve more room below them.
    constexpr size_t continuing_stack_size = 1024 * 1024;
    const auto stack_size = progression ? continuing_stack_size : (initialize ? 64 : 2) * page;
    engine->map(top - stack_size, stack_size, 6);
    auto fs = native_tls(*engine, plan, 0x60000000);
    startup.entry = native_entry(*engine, plan, file, std::array{result.module}, top,
                                 fs, callbacks, callbacks + 1, &startup.argument_record);
    NativePrefix next{};
    if (registration) {
        const auto verified = verify_atexit_prefix(plan, file);
        next = {verified.slot, verified.first_return};
        require(startup.targets.at(exit_trap)->target == next.slot, "unexpected_atexit_slot");
        engine->write(exit_trap, services::atexit_stub);
        startup.atexit = AtexitSite{exit_trap, {{next.resume_pc, callbacks + 1},
                                               {verified.init_pc, verified.callback}},
                                    verified.init_pc};
        startup.atexit->guard = callbacks + 1;
    } else {
        next = verify_callback_prefix(plan, file);
    }
    auto call = std::ranges::find_if(startup.targets, [&](const auto& item) {
        return item.second->target == next.slot;
    });
    require(call != startup.targets.end() && call->second->deferred == !registration &&
            call->second->symbol == "8G2LB+A3rzg#D#E", "unexpected_callback_import");
    if (registration || mode == LiveMode::init_env) {
        require(!startup.targets.contains(first + 1), "init_env_trap_collision");
        engine->write(first + 1, std::array<uint8_t, 1>{0xc3});
        startup.init_env = InitEnv{first, prefix.resume_pc};
    }
    if (initialize) {
        const auto& image = plan.modules.front();
        const auto& text = image.module.segments.front();
        require(text.flags == 1 && text.vaddr == 0, "unexpected_init_text");
        DtInit init{image.bias + *image.module.init, startup.atexit->stop_pc + 5,
                    image.bias + 0x62, image.bias, image.bias + text.filesz,
                    verify_init_tables(image, engine->memory())};
        for (size_t i = 0; i < constructor_nids.size(); ++i) {
            const auto pc = service_base + 2 * i;
            require(!startup.targets.contains(pc + 1) && startup.targets.contains(pc) &&
                    startup.targets.at(pc)->symbol == std::string(constructor_nids[i]) + "#D#E",
                    "unexpected_init_service");
            engine->write(pc + 1, std::array<uint8_t, 1>{0xc3});
            init.services.push_back(pc);
        }
        startup.dt_init = std::move(init);
        if (enter_main) {
            startup.main_call = verify_main_call(plan, file);
            require(startup.main_call->address == image.bias + 0x18e00, "unexpected_main");
            const auto frame = startup.entry.rsp - 56;
            startup.main_call->zero_fills = {
                {image.bias + 0x18e36, frame - 25092, 4},
                {image.bias + 0x1907c, frame - 48, 40},
            };
            if (intent) {
                const auto it = startup.targets.find(intent_trap);
                require(it != startup.targets.end() && !startup.targets.contains(intent_trap + 1) &&
                        it->second->target == image.bias + 0x2252870 &&
                        it->second->symbol == "m87BHxt-H60#L#M" &&
                        services::game_intent_binding(*it->second, intent_trap), "unexpected_intent_import");
                engine->write(intent_trap + 1, std::array<uint8_t, 1>{0xc3});
                startup.main_call->intent = GameIntentCall{intent_trap, image.bias + 0x18e54,
                                                           frame - 25120 - 8, frame - 48};
            }
            if (video) {
                const auto it = startup.targets.find(video_trap);
                require(it != startup.targets.end() && !startup.targets.contains(video_trap + 1) &&
                        it->second->target == image.bias + 0x2252878 &&
                        it->second->symbol == "Up36PTk687E#K#L" &&
                        services::video_out_binding(*it->second, video_trap), "unexpected_video_import");
                engine->write(video_trap + 1, std::array<uint8_t, 1>{0xc3});
                const auto main_sp = frame - 25120;
                // Two nested frames below main. The inner helper clears a
                // four-byte priority before invoking the user service.
                const auto inner_frame = main_sp - 16 - 672 - 16;
                startup.main_call->video = VideoOutCall{video_trap, image.bias + 0x18e7e,
                    main_sp - 8, {image.bias + 0x19b92, inner_frame - 12, 4}};
                if (user) {
                    const auto sp = inner_frame - 48 - 8;
                    auto activate = [&](Through step, uint64_t offset, std::string_view symbol) {
                        auto entry = std::ranges::find_if(adapters, [&](const Adapter& a) {
                            return a.since == step && a.nid == symbol.substr(0, 11);
                        });
                        require(entry != adapters.end(), "missing_platform_adapter");
                        const auto& adapter = *entry;
                        const auto pc = adapter.trap;
                        const auto slot = startup.targets.find(pc);
                        require(adapter.since == step && slot != startup.targets.end() &&
                                !startup.targets.contains(pc + 1) && slot->second->target == image.bias + offset &&
                                slot->second->symbol == symbol && adapter.matches(*slot->second, pc),
                                "unexpected_platform_import");
                        engine->write(pc + 1, std::array<uint8_t, 1>{0xc3});
                        return pc;
                    };
                    startup.main_call->user_service = UserServiceCall{
                        activate(Through::user_service, 0x22528d0, "j3YMu1MVNNo#E#F"), image.bias + 0x19ba2, sp};
                    auto& calls = startup.main_call->calls;
                    if (pad) calls.push_back({Service::pad_init,
                        activate(Through::pad_init, 0x22528d8, "hv1luiJrqQM#M#N"), image.bias + 0x19bb5, sp, 0});
                    if (initial) calls.push_back({Service::initial_user,
                        activate(Through::initial_user, 0x2252708, "CdWp0oHWGr0#E#F"), image.bias + 0x19bbe, sp,
                        inner_frame - 16});
                    if (opened) calls.push_back({Service::pad_open,
                        activate(Through::pad_open, 0x22528e0, "xk0AcarP3V4#M#N"), image.bias + 0x19be0, sp, 0});
                    if (info) calls.push_back({Service::pad_info,
                        activate(Through::pad_info, 0x22528e8, "gjP9-KQzoUk#M#N"), image.bias + 0x19c0e, sp,
                        image.bias + 0x2d7420c});
                    if (copy) calls.push_back({Service::copy,
                        activate(Through::copy, 0x2252680, "Q3VBxCXhUHs#D#E"), image.bias + 0x119c,
                        inner_frame + 8, image.bias + 0x2272600, inner_frame + 512, 152});
                    const auto audio_sp = inner_frame - 752 - 8;
                    if (module) calls.push_back({Service::sysmodule,
                        activate(Through::sysmodule, 0x22526f8, "g8cM39EUZ6o#I#J"), image.bias + 0x169df, audio_sp, 0});
                    if (query) calls.push_back({Service::ngs2_query,
                        activate(Through::ngs2_query, 0x22527b0, "pgFAiLR5qT4#G#H"), image.bias + 0x169fa, audio_sp,
                        inner_frame - 72});
                    if (allocate) calls.push_back({Service::allocate,
                        activate(Through::allocate, 0x2252690, "gQX+4GDQjpM#D#E"), image.bias + 0x16a1b,
                        audio_sp, 0, 0, services::Ngs2::system_buffer_size});
                    if (create) calls.push_back({Service::ngs2_create,
                        activate(Through::ngs2_create, 0x22527b8, "koBbCMvOKWw#G#H"), image.bias + 0x16a4a,
                        audio_sp, image.bias + 0x2272500, inner_frame - 72});
                    if (sampler) calls.push_back({Service::rack_query,
                        activate(Through::sampler_query, 0x22527c0, "0eFLVCfWVds#G#H"), image.bias + 0x16a74,
                        audio_sp, inner_frame - 72, services::Ngs2::sampler_id});
                    if (sampler_alloc) calls.push_back({Service::allocate, allocation_trap, image.bias + 0x16a95,
                        audio_sp, 0, 0, services::Ngs2::sampler_buffer_size});
                    if (sampler_create) calls.push_back({Service::rack_create,
                        activate(Through::sampler_create, 0x22527c8, "cLV4aiT9JpA#G#H"), image.bias + 0x16ad0,
                        audio_sp, image.bias + 0x2272508, inner_frame - 72, services::Ngs2::sampler_id});
                    if (mix) calls.push_back({Service::copy,
                        activate(Through::copy, 0x2252680, "Q3VBxCXhUHs#D#E"), image.bias + 0x17268,
                        audio_sp - 32, inner_frame - 272, image.bias + 0x21f42b0, 200});
                    if (mix_query) calls.push_back({Service::rack_query,
                        activate(Through::sampler_query, 0x22527c0, "0eFLVCfWVds#G#H"), image.bias + 0x16b2b,
                        audio_sp, inner_frame - 72, services::Ngs2::submixer_id, 0, inner_frame - 272});
                    if (mix_alloc) calls.push_back({Service::allocate, allocation_trap, image.bias + 0x16b4c,
                        audio_sp, 0, 0, services::Ngs2::submixer_buffer_size});
                    if (mix_create) calls.push_back({Service::rack_create,
                        activate(Through::sampler_create, 0x22527c8, "cLV4aiT9JpA#G#H"), image.bias + 0x16b8a,
                        audio_sp, image.bias + 0x2272510, inner_frame - 72, services::Ngs2::submixer_id,
                        inner_frame - 272});
                    if (rack_info) calls.push_back({Service::rack_info,
                        activate(Through::rack_info, 0x22527d0, "M4LYATRhRUE#G#H"), image.bias + 0x16bba,
                        audio_sp, inner_frame - 504, 0, 232});
                    if (voice) {
                        const auto lookup = activate(Through::voice, 0x22527d8, "MwmHz8pAdAo#G#H");
                        const auto setup = control ? activate(Through::control, 0x2252800, "uu94irFOGpA#G#H") : 0;
                        for (uint64_t i = 0; i < (voices ? 5 : 1); ++i) {
                            calls.push_back({Service::voice_handle, lookup, image.bias + 0x16bff,
                                             audio_sp, image.bias + 0x2272548 + 8 * i, i});
                            if (control) calls.push_back({Service::voice_control, setup, image.bias + 0x172be,
                                audio_sp - 64, inner_frame - 792, 0x2000 + i});
                        }
                        if (reverb) calls.push_back({Service::rack_query,
                            activate(Through::sampler_query, 0x22527c0, "0eFLVCfWVds#G#H"), image.bias + 0x16c7c,
                            audio_sp, inner_frame - 72, services::Ngs2::reverb_id});
                        if (reverb_alloc) calls.push_back({Service::allocate, allocation_trap, image.bias + 0x16c9d,
                            audio_sp, 0, 0, services::Ngs2::reverb_buffer_size});
                        if (reverb_create) calls.push_back({Service::rack_create,
                            activate(Through::sampler_create, 0x22527c8, "cLV4aiT9JpA#G#H"), image.bias + 0x16cd8,
                            audio_sp, image.bias + 0x2272518, inner_frame - 72, services::Ngs2::reverb_id});
                        if (reverb_voice) calls.push_back({Service::voice_handle, lookup, image.bias + 0x16d2c,
                            audio_sp, image.bias + 0x2272520, 0});
                        if (setup_reverb) calls.push_back({Service::voice_control, setup, image.bias + 0x17335,
                            audio_sp - 80, inner_frame - 800, 0x3000});
                        if (param_copy) calls.push_back({Service::copy,
                            activate(Through::copy, 0x2252680, "Q3VBxCXhUHs#D#E"), image.bias + 0x18057,
                            audio_sp - 208, inner_frame - 864, image.bias + 0x226e438, 88});
                        if (parameters) calls.push_back({Service::voice_control, setup, image.bias + 0x1739d,
                            audio_sp - 144, inner_frame - 872, 0x3000});
                        if (run) calls.push_back({Service::voice_run,
                            activate(Through::voice_run, 0x2252808, "AbYvTOZ8Pts#G#H"), image.bias + 0x17410,
                            audio_sp - 64, inner_frame - 792, 0x3000, 1});
                        if (master) {
                            mastering.emplace(image.bias, inner_frame, activate);
                            for (const auto& step : mastering->steps)
                                if (step.stage <= through) calls.push_back(step.site);
                            if (through > Through::outputs)
                                records(calls, through, image.bias, inner_frame, activate);
                            if (through == Through::launch) {
                                // Stop at the first verified single-buffer submission.
                                // Decoding never acknowledges or resumes the guest.
                                require(verify_dcb_chain(*engine, image.bias), "invalid_dcb_call_chain");
                                const auto submit = activate(Through::launch, dcb_slot_offset, "UglJIZjGssM#A#B");
                                startup.graphics = dcb_site(*engine, *startup.targets.at(submit), submit,
                                                            image.bias, top - stack_size, startup.entry.rsp);
                                constexpr uint64_t nested_depth = 96;
                                startup.main_call->texture = texture_sites(image.bias, inner_frame);
                                startup.main_call->alternate_textures = {
                                    texture_sites(image.bias, inner_frame - nested_depth),
                                    mapping_sites(image.bias, inner_frame),
                                    standalone_sites(image.bias, inner_frame),
                                    standalone_sites(image.bias, inner_frame - 16),
                                    direct_sites(image.bias, inner_frame)};
                                if (startup.secondary_heap_mapped) {
                                    // The main atlas loader invokes the same RGBA upload
                                    // one 48-byte guest frame below the first texture.
                                    auto atlas = texture_sites(image.bias, inner_frame - 48);
                                    atlas.capture_linear_upload = true;
                                    startup.main_call->alternate_textures.push_back(atlas);
                                }
                                auto& launch = startup.main_call->launch_calls;
                                append_save_lookup(launch, image.bias, inner_frame + 96);
                                if (progression) {
                                    const auto save = image.bias + 0x2d77670;
                                    startup.main_call->continuing_save_mount = PlatformCall{
                                        Service::save_mount, user_trap + 48, image.bias + 0x1dedd,
                                        inner_frame - 0x9138, save + 120, save + 40};
                                    const auto path = inner_frame - 0x8f40;
                                    startup.main_call->continuing_save_lookup = std::array{
                                        PlatformCall{Service::format, user_trap + 50, image.bias + 0x1dc88,
                                            inner_frame - 0x8ff8, path, image.bias + 0x21f12d7, 64, save + 120},
                                        PlatformCall{Service::save_stat, user_trap + 52, image.bias + 0x1e2a0,
                                            inner_frame - 0x8fd8, inner_frame - 0x8fb8, path}};
                                }
                                launch.push_back({Service::language, activate(Through::launch, 0x22529b0, "fZo48un7LK4#J#K"),
                                                  image.bias + 0x1e5f4, inner_frame + 24, inner_frame + 52});
                                launch.push_back({Service::copy, user_trap + 10, image.bias + 0x16121c, inner_frame + 104,
                                                  application_storage + 0x75448, inner_frame + 300, 36});
                                launch.push_back({Service::bulk_zero, service_base + 2, image.bias + 0x1186b3,
                                                  inner_frame - 440, application_storage + 691648, 0, 1700688});
                                launch.back().state_phase = StatePhase::first_clear;
                                auto records = state_copy_sites(image.bias, inner_frame);
                                records.front().state_phase = StatePhase::first_copy;
                                records.back().state_phase = StatePhase::second_copy;
                                launch.insert(launch.end(), records.begin(), records.end());
                                append_save_lookup(launch, image.bias, inner_frame - 195152);
                                launch.push_back({Service::bulk_zero, service_base + 2, image.bias + 0x11d70c,
                                                  records.back().rsp - 32, records.back().output, 0, records.back().length});
                                launch.back().state_phase = StatePhase::second_clear;
                                launch.push_back({Service::copy, user_trap + 10, image.bias + 0x11d7de,
                                                  records.back().rsp - 32, records.back().output + 159407,
                                                  image.bias + 0x220b870, 200});
                                launch.push_back({Service::pad_light_bar,
                                                  activate(Through::launch, 0x22528f0, "RR4novUEENY#M#N"),
                                                  image.bias + 0x19d08, inner_frame - 35400, inner_frame - 35388});
                                launch.push_back({Service::hide_splash,
                                                  activate(Through::launch, 0x22528a8, "Vo5V8KAwCmk#J#K"),
                                                  image.bias + 0x18fb8, main_sp - 8, 0});
                                const auto clock_trap = activate(Through::launch, 0x22528b0, "fgxnMeTNUtY#C#D");
                                launch.push_back({Service::counter_read, clock_trap, image.bias + 0x18fbd, main_sp - 8, 0});
                                if (progression)
                                    startup.main_call->pad_history_copy = PlatformCall{
                                        Service::copy, user_trap + 10, image.bias + 0x19d79, main_sp - 56,
                                        image.bias + 0x2d742a0, image.bias + 0x2d74228, 120};
                                startup.main_call->frame_calls = {
                                    {Service::counter_read, clock_trap, image.bias + 0x18fde, main_sp - 8, 0},
                                    {Service::pad_read, activate(Through::launch, 0x22528f8, "q1cHNfGycLI#M#N"),
                                     image.bias + 0x19d91, main_sp - 56, image.bias + 0x2d74228, 0, 1},
                                    {Service::pad_info, user_trap + 8, image.bias + 0x19da4,
                                     main_sp - 56, image.bias + 0x2d7420c},
                                    {Service::dialog_update, activate(Through::launch, 0x22528b8, "KK3Bdg1RWK0#P#Q"),
                                     image.bias + 0x18fef, main_sp - 8, 0},
                                    {Service::reset_queue, activate(Through::launch, 0x22530b0, "TRO721eVt4g#B#C"),
                                     image.bias + 0x1a45f, main_sp - 72, image.bias + 0x2d74368,
                                     image.bias + 0x2d77734, image.bias + 0x234f0, image.bias + 0x2669e0},
                                    {Service::set_flip, activate(Through::launch, 0x2252ed0, "YUeqkyT7mEQ#B#C"),
                                     image.bias + 0x1a485, main_sp - 72, image.bias + 0x2d74368,
                                     0, 0, image.bias + 0x236a0}};
                                // First shader bind. Both register lists are allocated from the DCB tail.
                                auto registers = [&](Service op, uint64_t pc, uint64_t ret, uint64_t thunk,
                                                     uint64_t caller, uint64_t pairs = 0) {
                                    const auto sp = main_sp - 504;
                                    const bool copy = op == Service::cx_copy || op == Service::uc_copy || op == Service::sh_copy;
                                    startup.main_call->frame_calls.push_back({
                                        op, pc, image.bias + ret, sp, copy ? pairs : image.bias + 0x2d74368,
                                        pairs ? sp + (pairs == 2 ? 0x148 : 0x48) : image.bias + 0x2d76fc0,
                                        image.bias + caller, thunk ? image.bias + thunk : 0});
                                };
                                const auto context_indirect = activate(Through::launch, 0x2253180, "ZvwO9euwYzc#B#C");
                                registers(Service::cx_indirect, context_indirect,
                                          0x3229f, 0x23270, 0x26890c);
                                const auto context_address = activate(Through::launch, 0x2252bf0, "vcmNN+AAXnY#B#C");
                                registers(Service::cx_address, context_address,
                                          0x3234d, 0x27ce0, 0x26890c);
                                registers(Service::cx_copy, user_trap + 10, 0x32372, 0, 0x26890c);
                                registers(Service::cx_add, activate(Through::launch, 0x2252dd8, "d-6uF9sZDIU#B#C"),
                                          0x32382, 0x27d00, 0x26890c);
                                const auto shader_indirect = activate(Through::launch, 0x2252ca0, "-HOOCn0JY48#B#C");
                                registers(Service::sh_indirect, shader_indirect,
                                          0x323ef, 0x23260, 0x26891c);
                                registers(Service::sh_address, activate(Through::launch, 0x2253068, "Qrj4c+61z4A#B#C"),
                                          0x3249d, 0x27cb0, 0x26891c);
                                registers(Service::sh_copy, user_trap + 10, 0x324c2, 0, 0x26891c);
                                registers(Service::sh_add, activate(Through::launch, 0x2253040, "z2duB-hHQSM#B#C"),
                                          0x324d2, 0x27cd0, 0x26891c);
                                auto shader_state = [&](Service op, uint64_t pc, uint64_t ret, uint64_t thunk) {
                                    startup.main_call->frame_calls.push_back({
                                        op, pc, image.bias + ret, main_sp - 440, image.bias + 0x2d74368,
                                        image.bias + 0x2d76fc0, 0, image.bias + thunk});
                                };
                                shader_state(Service::prim, activate(Through::launch, 0x2252e60, "D9sr1xGUriE#B#C"),
                                             0x26893e, 0x22ce0);
                                auto append_context = [&](uint64_t caller, uint64_t pairs) {
                                    registers(Service::cx_copy, user_trap + 10, 0x32372, 0, caller, pairs);
                                    registers(Service::cx_add, user_trap + 162, 0x32382, 0x27d00, caller);
                                };
                                append_context(0x26894e, 2);
                                const auto config_indirect = activate(Through::launch, 0x2252c38, "hvUfkUIQcOE#B#C");
                                registers(Service::uc_indirect, config_indirect,
                                          0x3253f, 0x23280, 0x26895e);
                                registers(Service::uc_address, activate(Through::launch, 0x2252b58, "6lNcCp+fxi4#B#C"),
                                          0x325ed, 0x27d10, 0x26895e);
                                registers(Service::uc_copy, user_trap + 10, 0x32612, 0, 0x26895e, 3);
                                registers(Service::uc_add, activate(Through::launch, 0x2252c30, "vRoArM9zaIk#B#C"),
                                          0x32622, 0x27d30, 0x26895e);
                                shader_state(Service::interpolant, activate(Through::launch, 0x2252c68, "dbOlWdppb4o#B#C"),
                                             0x268980, 0x22c70);
                                append_context(0x268990, 32);
                                auto& frame = startup.main_call->frame_calls;
                                frame.push_back({Service::sh_direct, activate(Through::launch, 0x2252c48, "n2fD4A+pb+g#B#C"),
                                    image.bias + 0x22db2, main_sp - 216, image.bias + 0x2d74368,
                                    image.bias + 0x24793, image.bias + 0x1a49e, image.bias + 0x23010});
                                frame.push_back({Service::payload, activate(Through::launch, 0x2252ed8, "V++UgBtQhn0#B#C"),
                                    image.bias + 0x247a0, main_sp - 184, main_sp - 168,
                                    0, 0, image.bias + 0x27e00});
                                // The first PS bind reuses both existing register lists.
                                const auto pixel_sp = main_sp - 456;
                                const auto dcb = image.bias + 0x2d74368;
                                auto pixel_list = [&](bool cx, uint64_t caller, bool mapped = false) {
                                    frame.push_back({cx ? Service::cx_copy : Service::sh_copy, user_trap + 10,
                                        image.bias + (cx ? 0x32372 : 0x324c2), pixel_sp, mapped ? 32ull : 0ull,
                                        mapped ? pixel_sp + 72 : image.bias + 0x2d76fc8, image.bias + caller});
                                    frame.push_back({cx ? Service::cx_add : Service::sh_add,
                                        user_trap + (cx ? 162 : 168), image.bias + (cx ? 0x32382 : 0x324d2),
                                        pixel_sp, dcb, 0, image.bias + caller, image.bias + (cx ? 0x27d00 : 0x27cd0)});
                                };
                                pixel_list(true, 0x268710);
                                pixel_list(false, 0x268721);
                                frame.push_back({Service::interpolant, user_trap + 178, image.bias + 0x268766,
                                    pixel_sp + 64, dcb, image.bias + 0x2d76fc0, image.bias + 0x2d76fc8,
                                    image.bias + 0x22c70});
                                pixel_list(true, 0x268802, true);
                                append_post_pixel(frame, image.bias, main_sp);
                                append_pixel_rebind(startup.main_call->rebind_calls, image.bias, main_sp);
                                const auto guard_sp = main_sp - 0x898;
                                startup.main_call->update_calls = {
                                    {Service::guard_acquire, activate(Through::launch, 0x2253200, "3GPpjQdAMTw#D#E"),
                                     image.bias + 0x11f3f8, guard_sp, image.bias + 0x2d832c0},
                                    {Service::guard_release, activate(Through::launch, 0x2253208, "9rAeANT2tyE#D#E"),
                                     image.bias + 0x11f44d, guard_sp, image.bias + 0x2d832c0}};
                                const auto random = activate(Through::launch, 0x22531f0, "cpCOXWMgha0#D#E");
                                activate(Through::launch, 0x22531e8, "Q4rRL34CEeE#D#E");
                                activate(Through::launch, 0x22531e0, "-P6FNMzk2Kc#D#E");
                                auto& updates = startup.main_call->update_calls;
                                startup.main_call->embedded_shaders = embedded_sites(*engine, image.bias, main_sp);
                                const auto owner_sp = main_sp - 0x618;
                                PlatformCall owner_site{Service::register_owner,
                                    activate(Through::launch, 0x22529d0, "X-Nm5KLREeg#A#B"),
                                    image.bias + 0x3a00c, owner_sp, owner_sp + 20, image.bias + 0x21f33a0,
                                    0, image.bias + 0x22a70};
                                owner_site.callers = PlatformCall::Callers{owner_sp + 56, owner_sp + 72,
                                                                           image.bias + 0x39fb7, image.bias + 0x3d918};
                                updates.push_back(owner_site);
                                const auto sh_sp = main_sp - 0xd18;
                                auto compute = [&](Service op, uint64_t trap, uint64_t ret, uint64_t thunk) {
                                    PlatformCall site{op, trap, image.bias + ret, sh_sp + (op == Service::sh_upload ? 0 : 32),
                                                      dcb, image.bias + 0x404f1, image.bias + 0x405a4, image.bias + thunk};
                                    site.parent_return = image.bias + 0x3e4ed;
                                    updates.push_back(site);
                                };
                                compute(Service::sh_upload, user_trap + 180, 0x22db2, 0x23010);
                                updates.back().callers = PlatformCall::Callers{sh_sp + 24, sh_sp + 0xe8,
                                                                              image.bias + 0x3b37a, 0};
                                compute(Service::compute_list, activate(Through::launch, 0x2252ea0, "UZbQjYAwwXM#B#C"),
                                        0x3b3fc, 0x23030);
                                compute(Service::compute_dispatch, activate(Through::launch, 0x22530c0, "k3GhuSNmBLU#B#C"),
                                        0x3b41e, 0x22f70);
                                const SyncSites sync_sites(image.bias, dcb, activate);
                                const auto event_sp = main_sp - 0x558;
                                sync_sites.append(updates, event_sp, event_sp + 0xf8, 0x1cffe, 0x261efd);
                                const auto outer_sp = main_sp - 0x598;
                                sync_sites.append(startup.main_call->outer_sync, outer_sp, outer_sp + 0xf8,
                                                  0x1cffe, 0x2628fb);
                                const auto stream_sp = main_sp - 0x5e8;
                                sync_sites.append(updates, stream_sp, stream_sp + 0xf8, 0x1cffe, 0x2616d2);
                                sync_sites.append(startup.main_call->stream_surface_sync, stream_sp + 0x60,
                                                  stream_sp + 0xf8, 0x1c945, 0x26170e, true);
                                const auto stream_sample_sp = main_sp - 0x608;
                                sync_sites.append(updates, stream_sample_sp, stream_sample_sp + 0xb8,
                                                  0x1a2f0, 0x1a371, true, 0x2616ed);
                                const auto target_sp = main_sp - 0x5f8;
                                sync_sites.append(updates, target_sp, target_sp + 0x138, 0x1d527, 0x1c8c4);
                                startup.main_call->surface_passes = {
                                    {image.bias + 0x2621e1, image.bias + 0x2621f6},
                                    {image.bias + 0x2622b2, image.bias + 0x2622c7}};
                                startup.main_call->nested_surface = {
                                    main_sp - 0x5c8, image.bias + 0x261d85, image.bias + 0x262322,
                                    image.bias + 0x2d75b74, application_storage + 0x248110};
                                startup.main_call->post_clear_surface = {
                                    main_sp - 0x5c8, image.bias + 0x261d85, image.bias + 0x262ac2,
                                    image.bias + 0x2d76134, application_storage + 0x248110};
                                startup.main_call->after_static = startup.main_call->post_clear_surface;
                                startup.main_call->after_static.parent_resume = image.bias + 0x262b4e;
                                startup.main_call->after_inputs = startup.main_call->after_static;
                                startup.main_call->after_inputs.parent_resume = image.bias + 0x262c3a;
                                startup.main_call->after_inputs.target = image.bias + 0x2d7635c;
                                startup.main_call->samplers = {
                                    .inputs = {{0x690, 0x2d75c2c, 0x262b7b, 0}, {0x6a0, 0x2d75d9c, 0x262b96, 1},
                                               {0x6d0, 0x2d762a4, 0x262bb1, 2},
                                               {0x6e8, 0x2d7663c, 0x262bcc, 4}, {0x6d8, 0x2d76134, 0x262be7, 7},
                                               {0x698, 0x2d75ce4, 0x262c02, 8}, {0x6c0, 0x2d75fc4, 0x262c1d, 9}},
                                    .copy_index = 2, .queue = 0x2d74368, .packed_base = 0x2d74300,
                                    .surface_return = 0x261d85, .parent_return = 0x262b4e, .target = 0x2d76134,
                                    .target_slot = 0x6d8, .state_slot = 0xd30, .state = 0x2d77320,
                                    .writer_return = 0x256e3, .reserve_return = 0x1a33c, .acquire_return = 0x1a2f0,
                                    .sync_return = 0x1a371, .bind_return = 0x35ca, .outer_return = 0x263b32,
                                    .viewport_count = 11, .vertex_count = 144, .first_vertex = 2544};
                                startup.main_call->surface_template = image.bias + 0x226f0e0;
                                for (auto surface_sp : {main_sp - 0x598, startup.main_call->nested_surface.sp, stream_sp}) {
                                    for (const bool add : {false, true}) {
                                        PlatformCall site{add ? Service::cx_add : Service::cx_copy,
                                            user_trap + (add ? 162 : 10), image.bias + (add ? 0x32382 : 0x32372),
                                            surface_sp, 16, surface_sp + 72, image.bias + 0x267403,
                                            add ? image.bias + 0x27d00 : 0};
                                        site.callers = PlatformCall::Callers{surface_sp + 0x38, surface_sp + 0xd8,
                                                                             site.length, image.bias + 0x1c928};
                                        updates.push_back(site);
                                    }
                                }
                                sync_sites.append_surfaces(updates, main_sp, startup.main_call->nested_surface);
                                sync_sites.append_sampler(updates, main_sp);
                                const auto viewport_sp = main_sp - 0x598;
                                for (const bool add : {false, true}) {
                                    PlatformCall site{add ? Service::cx_add : Service::cx_copy,
                                        user_trap + (add ? 162 : 10), image.bias + (add ? 0x32382 : 0x32372),
                                        viewport_sp, 10, viewport_sp + 72, image.bias + 0x26a176,
                                        add ? image.bias + 0x27d00 : 0};
                                    site.callers = PlatformCall::Callers{viewport_sp + 56, viewport_sp + 184,
                                                                         site.length, image.bias + 0x1d11c};
                                    site.parent_return = image.bias + 0x261efd;
                                    updates.push_back(site);
                                    // The viewport below the outer flush shares the inner wrappers.
                                    site.rsp = outer_sp - 0x40;
                                    site.source = site.rsp + 72;
                                    site.callers->rbp = site.rsp + 56;
                                    site.callers->parent = site.rsp + 184;
                                    site.parent_return = image.bias + 0x2628fb;
                                    startup.main_call->outer_viewport[add] = site;
                                    site.rsp = stream_sp - 0x40;
                                    site.source = site.rsp + 72;
                                    site.callers->rbp = site.rsp + 56;
                                    site.callers->parent = site.rsp + 184;
                                    site.parent_return = image.bias + 0x2616d2;
                                    startup.main_call->stream_viewport[add] = site;
                                }
                                auto& viewport_restart = startup.main_call->viewport_restart;
                                viewport_restart = startup.main_call->outer_viewport.front();
                                viewport_restart.service = Service::cx_indirect;
                                viewport_restart.return_pc = image.bias + 0x3229f;
                                viewport_restart.trap_pc = context_indirect;
                                viewport_restart.options = image.bias + 0x23270;
                                viewport_restart.output = dcb;
                                viewport_restart.source = 0;
                                startup.main_call->viewport_template = image.bias + 0x226f210;
                                const auto primitive_sp = main_sp - 0x5a8;
                                for (auto writer_sp : {primitive_sp, main_sp - 0x558, main_sp - 0x588, main_sp - 0x578}) {
                                    updates.push_back({Service::sh_direct, user_trap + 180, image.bias + 0x22db2,
                                                       writer_sp, dcb, image.bias + 0x24793, image.bias, image.bias + 0x23010});
                                    updates.push_back({Service::payload, user_trap + 182, image.bias + 0x247a0,
                                                       writer_sp + 32, writer_sp + 48, dcb, image.bias, image.bias + 0x27e00});
                                }
                                startup.main_call->primitive_copy = PlatformCall{
                                    Service::copy, user_trap + 10, image.bias + 0x247f4, primitive_sp + 32, 0, 0, 48};
                                startup.main_call->tail_copy = PlatformCall{
                                    Service::copy, user_trap + 10, image.bias + 0x24958, primitive_sp + 64,
                                    services::DirectMemory::base + 0x3fcc00, services::DirectMemory::base + 0x3fce00, 512};
                                for (const auto reserve_sp : {main_sp - 0x5c8, main_sp - 0x5f8, main_sp - 0x5e8, main_sp - 0x5b8,
                                                              main_sp - 0x618}) {
                                    updates.push_back({Service::pixel_direct, user_trap + 180, image.bias + 0x22db2,
                                                       reserve_sp, dcb, image.bias + 0x24793, image.bias, image.bias + 0x23010});
                                    updates.push_back({Service::payload, user_trap + 182, image.bias + 0x247a0,
                                                       reserve_sp + 32, reserve_sp + 48, dcb, image.bias, image.bias + 0x27e00});
                                }
                                startup.main_call->uc_template = image.bias + 0x226ee18;
                                startup.main_call->topology_bias = image.bias;
                                auto primitive_sites = [&](auto& group, uint64_t uc_sp, PrimitiveCaller caller) {
                                    append_prim_update(group, image.bias, uc_sp, caller);
                                    append_uc_update(updates, image.bias, uc_sp, group.front().callers->parent_resume);
                                };
                                primitive_sites(startup.main_call->prim_update, main_sp - 0x6c8, PrimitiveCaller::state);
                                primitive_sites(startup.main_call->topology_update, main_sp - 0x6a8, PrimitiveCaller::topology);
                                primitive_sites(startup.main_call->nested_prim, main_sp - 0x6f8, PrimitiveCaller::state);
                                primitive_sites(startup.main_call->nested_topology, main_sp - 0x6d8, PrimitiveCaller::topology);
                                primitive_sites(startup.main_call->target_topology, main_sp - 0x698, PrimitiveCaller::target);
                                primitive_sites(startup.main_call->direct_topology, main_sp - 0x668, PrimitiveCaller::direct);
                                startup.main_call->nested_context = {
                                    main_sp - 0x5b8, image.bias + 0x261d95, image.bias + 0x2d773b0};
                                startup.main_call->context_return = image.bias + 0x261637;
                                startup.main_call->context_pairs = {
                                    {image.bias + 0x226eea0, image.bias + 0x266c99, image.bias + 0x1d3ac, false},
                                    {image.bias + 0x226ebb8, image.bias + 0x266be0, image.bias + 0x1d3c1, true}};
                                for (auto pair_sp : {main_sp - 0x588, startup.main_call->nested_context.sp, stream_sp + 16}) {
                                    for (const auto& pair : startup.main_call->context_pairs) {
                                        for (const bool add : {false, true}) {
                                            PlatformCall site{add ? Service::cx_add : Service::cx_copy,
                                                user_trap + (add ? 162 : 10), image.bias + (add ? 0x32382 : 0x32372),
                                                pair_sp, 1, pair_sp + 0x50, pair.wrapper, add ? image.bias + 0x27d00 : 0};
                                            site.callers = PlatformCall::Callers{pair_sp + 0x38, pair_sp + 0x68,
                                                                                 pair.wrapper, pair.caller};
                                            updates.push_back(site);
                                        }
                                    }
                                }
                                const auto post_sp = main_sp - 0x588;
                                auto state_pass = [&](uint32_t selector, uint64_t resume, uint64_t state,
                                                      uint64_t surface = 0, uint64_t target = 0, uint64_t slot = 0) {
                                    return MainCall::SurfacePass{
                                        image.bias + resume, surface ? image.bias + surface : 0,
                                        target ? image.bias + target : 0, slot,
                                        {post_sp, image.bias + resume, image.bias + state, selector}};
                                };
                                startup.main_call->post_pass =
                                    state_pass(0x20, 0x262334, 0x2d77338, 0x262349, 0x2d75c2c, 0x690);
                                startup.main_call->stream_pass = state_pass(0x28, 0x262381, 0x2d773f8);
                                startup.main_call->restored_pass =
                                    state_pass(0x20, 0x2623a1, 0x2d77338, 0x2623b6, 0x2d75ce4, 0x698);
                                startup.main_call->following_pass = state_pass(0x24, 0x2623c8, 0x2d77398);
                                startup.main_call->input_restore = state_pass(0x21, 0x262c64, 0x2d77350);
                                startup.main_call->after_stream = state_pass(0x16, 0x262c84, 0x2d77248);
                                auto& restore = startup.main_call->stream_restore;
                                restore = state_pass(0x20, 0x26172a, 0x2d77338);
                                restore.context.sp = stream_sp + 16;
                                sync_sites.append_cycle(*startup.main_call);
                                primitive_sites(startup.main_call->stream_prim, restore.context.sp - 0x140,
                                                PrimitiveCaller::state);
                                stream_topology_sites(*startup.main_call, image.bias);
                                append_rebind_group(startup.main_call->stream_rebind, image.bias,
                                                    restore.context.sp - 0x110);
                                restore.context.wrapper = {image.bias + 0x2d766f4, 0x6e0,
                                                           image.bias + 0x262d09, image.bias + 0x263b32};
                                sync_sites.register_post_pixel_sync(*startup.main_call,
                                    std::span<const uint8_t>(file).subspan(text.offset, text.filesz),
                                    first_worker_data - startup.main_call->nested_surface.storage);
                                sync_sites.register_post_sampler_uc(*startup.main_call,
                                    std::span<const uint8_t>(file).subspan(text.offset, text.filesz),
                                    allocator_site(image.bias, 0, 0).output);
                                startup.main_call->after_sample =
                                    state_pass(0x21, 0x262a32, 0x2d77350, 0x262a47, 0x2d75f0c, 0x6b0);
                                startup.main_call->after_clear =
                                    state_pass(0x21, 0x262a32, 0x2d77350, 0x262a7f, 0x2d76584, 0x680);
                                startup.main_call->after_tiles =
                                    state_pass(0x27, 0x26299d, 0x2d773e0, 0x2629b2, 0x2d75d9c, 0x6a0);
                                startup.main_call->after_six =
                                    state_pass(0x24, 0x262830, 0x2d77398, 0x26285d, 0x2d75fc4, 0x6c0);
                                startup.main_call->third_draw_passes = {
                                    state_pass(0x22, 0x2623e8, 0x2d77368),
                                    state_pass(0x23, 0x262408, 0x2d77380),
                                    state_pass(0x20, 0x262428, 0x2d77338, 0x26243d, 0x2d766f4, 0x6e0)};
                                startup.main_call->later_lines = state_pass(0x28, 0x26245d, 0x2d773f8);
                                startup.main_call->later_restore = state_pass(0x20, 0x26247d, 0x2d77338);
                                startup.main_call->repeated_lines = state_pass(0x28, 0x2624c6, 0x2d773f8);
                                startup.main_call->sampler_pass = state_pass(0x20, 0x262501, 0x2d77338,
                                                                                  0x2625c1, 0x2d762a4, 0x6d0);
                                startup.main_call->sampler_restore = {
                                    main_sp - 0x5c8, image.bias + 0x35ca, image.bias + 0x2624ef};
                                startup.main_call->compute_lines = state_pass(0x28, 0x2625d3, 0x2d773f8);
                                startup.main_call->compute_restore = state_pass(0x20, 0x2625f3, 0x2d77338);
                                startup.main_call->repeated_triangles = state_pass(0x20, 0x262613, 0x2d77338);
                                startup.main_call->direct_sample_return = image.bias + 0x262769;
                                startup.main_call->pixel_sampler = {
                                    main_sp - 0x5c8, image.bias + 0x35ca, image.bias + 0x26265c, 0x31};
                                startup.main_call->next_state = state_pass(0x31, 0x262633, 0x2d774d0,
                                                                                0x262682, 0x2d7663c, 0x6e8);
                                startup.main_call->pixel_restore = state_pass(0x20, 0x2626c1, 0x2d77338);
                                startup.main_call->pixel_follow = state_pass(0x32, 0x2626e1, 0x2d774e8);
                                startup.main_call->direct_samplers = {{
                                    {main_sp - 0x5c8, image.bias + 0x35ca, image.bias + 0x2626fc, 0x32},
                                    {main_sp - 0x5c8, image.bias + 0x35ca, image.bias + 0x262717, 0x32},
                                    {main_sp - 0x5c8, image.bias + 0x35ca, image.bias + 0x262732, 0x32}}};
                                const auto& first_pair = startup.main_call->context_pairs.front();
                                updates.push_back({Service::cx_indirect, context_indirect, image.bias + 0x3229f,
                                                   post_sp, dcb, 0, first_pair.wrapper, image.bias + 0x23270});
                                updates.back().callers = PlatformCall::Callers{
                                    post_sp + 0x38, post_sp + 0x68, first_pair.wrapper, first_pair.caller};
                                const auto split_sp = main_sp - 0x598;
                                updates.push_back({Service::cx_indirect, context_indirect, image.bias + 0x3229f,
                                                   split_sp, dcb, 0, image.bias + 0x267403, image.bias + 0x23270});
                                updates.back().callers = PlatformCall::Callers{
                                    split_sp + 0x38, split_sp + 0xd8, image.bias + 0x267403, image.bias + 0x1c928};
                                const auto split_callers = updates.back().callers;
                                auto& direct_surface = startup.main_call->direct_surface;
                                direct_surface = startup.main_call->nested_surface;
                                direct_surface.parent_resume = image.bias + 0x262786;
                                direct_surface.target = image.bias + 0x2d75d9c;
                                auto& sampled = startup.main_call->sampled_surface;
                                sampled = direct_surface;
                                sampled.parent_resume = image.bias + 0x2627bb;
                                sampled.target = startup.main_call->next_state.target;
                                startup.main_call->inputs_writer = {30, 0x25b76, 0x1d434};
                                startup.main_call->inputs_context = {
                                    startup.main_call->after_inputs.sp + 16, image.bias + 0x261d95,
                                    image.bias + 0x2d77248, 0x16, 0xc10};
                                startup.main_call->static_context = {
                                    startup.main_call->after_static.sp + 16, image.bias + 0x261d95,
                                    image.bias + 0x2d77320, 0x1f};
                                startup.main_call->post_clear_context = {
                                    startup.main_call->post_clear_surface.sp + 16, image.bias + 0x261d95,
                                    image.bias + 0x2d772f0, 0x1d};
                                startup.main_call->sampled_context = {
                                    sampled.sp + 16, image.bias + 0x261d95, image.bias + 0x2d77278, 0x18};
                                startup.main_call->direct_context = {
                                    direct_surface.sp + 16, image.bias + 0x261d95, image.bias + 0x2d77260, 0x17};
                                auto restart = updates.back();
                                restart.rsp = direct_surface.sp;
                                restart.callers->rbp = direct_surface.sp + 0x38;
                                restart.callers->parent = direct_surface.sp + 0xd8;
                                updates.push_back(restart);
                                updates.push_back({Service::cx_address, context_address, image.bias + 0x3234d,
                                                   split_sp, dcb, 0, image.bias + 0x267403, image.bias + 0x27ce0});
                                updates.back().callers = split_callers;
                                // The first rebind and primitive setup after the draw
                                // restart their own lists at the first unused pair.
                                const auto rebind_sp = main_sp - 0x698;
                                updates.push_back({Service::sh_indirect, shader_indirect, image.bias + 0x323ef,
                                                   rebind_sp, dcb, 0, image.bias + 0x268721, image.bias + 0x23260});
                                updates.back().callers = PlatformCall::Callers{
                                    rebind_sp + 0x38, rebind_sp + 0x178, image.bias + 0x268721, image.bias + 0x1d3ea};
                                const auto prim_sp = main_sp - 0x6c8;
                                auto nested_restart = updates.back();
                                nested_restart.rsp = prim_sp;
                                nested_restart.callers->rbp = prim_sp + 0x38;
                                nested_restart.callers->parent = prim_sp + 0x178;
                                updates.push_back(nested_restart);
                                for (bool address : {false, true}) {
                                    PlatformCall site{address ? Service::cx_address : Service::cx_indirect,
                                        address ? context_address : context_indirect,
                                        image.bias + (address ? 0x3234d : 0x3229f), prim_sp, dcb, 0,
                                        image.bias + 0x268802, image.bias + (address ? 0x27ce0 : 0x23270)};
                                    site.callers = PlatformCall::Callers{prim_sp + 0x38, prim_sp + 0x178,
                                                                        site.length, image.bias + 0x1d3ea};
                                    updates.push_back(site);
                                }
                                updates.push_back({Service::uc_indirect, config_indirect, image.bias + 0x3253f,
                                                   prim_sp, dcb, 0, image.bias + 0x2676ae, image.bias + 0x23280});
                                updates.back().callers = PlatformCall::Callers{
                                    prim_sp + 0x38, prim_sp + 0x1a8, image.bias + 0x2676ae, image.bias + 0x1d4b3};
                                auto nested_config = updates.back();
                                nested_config.rsp = main_sp - 0x6f8;
                                nested_config.callers->rbp = nested_config.rsp + 0x38;
                                nested_config.callers->parent = nested_config.rsp + 0x1a8;
                                updates.push_back(nested_config);
                                startup.main_call->stream_views = PlatformCall{
                                    Service::copy, user_trap + 10, image.bias + 0x24f1f, main_sp - 0x538,
                                    services::DirectMemory::base + 0x3fcc00, dcb - 68, 32,
                                    services::DirectMemory::base + stream_offset};
                                const auto vertex_sp = main_sp - 0x518;
                                startup.main_call->vertex_copy = PlatformCall{Service::copy, user_trap + 10,
                                    image.bias + 0x24f1f, vertex_sp, services::DirectMemory::base + 0x3fce00,
                                    dcb - 36, 32, static_address};
                                startup.main_call->vertex_copy->callers = PlatformCall::Callers{
                                    vertex_sp + 40, vertex_sp + 72, image.bias + 0x1c87c, image.bias + 0x261d9f};
                                startup.main_call->vertex_config_template = image.bias + 0x226ec80;
                                const auto config_sp = vertex_sp - 64;
                                for (bool add : {false, true}) {
                                    PlatformCall site{add ? Service::uc_add : Service::uc_copy,
                                        user_trap + (add ? 176 : 10), image.bias + (add ? 0x32622 : 0x32612),
                                        config_sp, 1, config_sp + 0x50, image.bias + 0x267780,
                                        add ? image.bias + 0x27d30 : 0};
                                    site.callers = PlatformCall::Callers{config_sp + 0x38, config_sp + 0x68,
                                                                         site.length, image.bias + 0x1c887};
                                    updates.push_back(site);
                                    auto direct = site;
                                    direct.rsp += 0x30;
                                    direct.source += 0x30;
                                    direct.callers->rbp += 0x30;
                                    direct.callers->parent += 0x30;
                                    updates.push_back(direct);
                                    const auto stream_sp = startup.main_call->stream_views->rsp - 64;
                                    site.rsp = stream_sp;
                                    site.source = stream_sp + 0x50;
                                    site.callers = PlatformCall::Callers{stream_sp + 0x38, stream_sp + 0x68,
                                                                         site.length, image.bias + 0x1a25b};
                                    updates.push_back(site);
                                    // The short outer writer installs the same stream without the nested target frame.
                                    site.rsp += 0x30;
                                    site.source += 0x30;
                                    site.callers->rbp += 0x30;
                                    site.callers->parent += 0x30;
                                    startup.main_call->outer_config[add] = site;
                                }
                                auto& config_restart = startup.main_call->outer_config_restart;
                                config_restart = startup.main_call->outer_config.front();
                                config_restart.service = Service::uc_indirect;
                                config_restart.trap_pc = config_indirect;
                                config_restart.return_pc = image.bias + 0x3253f;
                                config_restart.options = image.bias + 0x23280;
                                config_restart.output = dcb;
                                config_restart.source = 0;
                                const auto draw_sp = config_sp + 0x50;
                                updates.push_back({Service::draw_auto,
                                    activate(Through::launch, 0x2252f30, "Yw0jKSqop+E#B#C"),
                                    image.bias + 0x2677be, draw_sp, dcb, 0, 0, image.bias + 0x232d0});
                                updates.back().callers = PlatformCall::Callers{
                                    draw_sp + 24, draw_sp + 56, image.bias + 0x1c895, image.bias + 0x261d9f};
                                auto direct_draw = updates.back();
                                direct_draw.rsp += 0x30;
                                direct_draw.callers->rbp += 0x30;
                                direct_draw.callers->parent += 0x30;
                                direct_draw.callers->parent_resume = image.bias + 0x26273c;
                                updates.push_back(direct_draw);
                                const auto streamed_sp = startup.main_call->stream_views->rsp - 16;
                                const auto draw_trap = updates.back().trap_pc;
                                updates.push_back({Service::draw_auto, draw_trap, image.bias + 0x26785d,
                                                   streamed_sp, dcb, 0, 0, image.bias + 0x232d0});
                                updates.back().callers = PlatformCall::Callers{
                                    streamed_sp + 0x38, streamed_sp + 0x78, image.bias + 0x1a27a, image.bias + 0x261d56};
                                auto outer_draw = updates.back();
                                outer_draw.rsp += 0x30;
                                outer_draw.callers->rbp += 0x30;
                                outer_draw.callers->parent += 0x30;
                                outer_draw.callers->parent_resume = image.bias + 0x262935;
                                updates.push_back(outer_draw);
                                const auto copies = update_copy_sites(image.bias, main_sp);
                                updates.insert(updates.end(), copies.begin(), copies.end());
                                startup.main_call->stream_layout = {image.bias + 0x2272580, 0x8a0080};
                                startup.main_call->stream_upload = PlatformCall{Service::copy, user_trap + 10,
                                    image.bias + 0x167f, main_sp - 0x4c8, services::DirectMemory::base + stream_offset,
                                    image.bias + 0x2d77938, stream_size, image.bias + 0x2d77638};
                                startup.main_call->stream_upload->parent_return = image.bias + 0x100a38;
                                const auto buffer_sp = main_sp - 0x3d8;
                                for (const auto parent : {0x166493, 0x166520, 0x1665a7}) {
                                    PlatformCall buffer{Service::copy, user_trap + 10, image.bias + 0x1cfa5,
                                                        buffer_sp, 0, buffer_sp + 0x388, 16};
                                    buffer.parent_return = image.bias + parent;
                                    startup.main_call->update_buffers.push_back(buffer);
                                }
                                // The guest uploads one block and three adjacent 16-byte records.
                                auto buffer_record = [&](uint64_t parent, uint64_t offset, uint64_t bytes,
                                                         uint64_t slot, uint64_t descriptor) {
                                    constexpr auto state = application_storage + 0x248110;
                                    PlatformCall buffer{Service::copy, user_trap + 10, image.bias + 0x1cfa5,
                                                        main_sp - 0x488, 0, state + offset, bytes, state + slot};
                                    buffer.parent_return = image.bias + parent;
                                    buffer.image_descriptor = image.bias + descriptor;
                                    startup.main_call->update_buffers.push_back(buffer);
                                };
                                buffer_record(0x261e0f, 0, 0x5b0, 0x760, 0x2d74a58);
                                buffer_record(0x261e37, 0x5b0, 16, 0x778, 0x2d74a88);
                                buffer_record(0x261e5f, 0x5c0, 16, 0x780, 0x2d74a98);
                                buffer_record(0x261e87, 0x5d0, 16, 0x788, 0x2d74aa8);
                                const auto vibration_sp = main_sp - 0x3f8;
                                updates.push_back({Service::pad_vibration, activate(Through::launch, 0x22528c8, "yFVnOdGxvZY#M#N"),
                                                   image.bias + 0x197eb, vibration_sp, vibration_sp + 30});
                                const auto port = activate(Through::launch, 0x2252810, "WCayTgob7-o#G#H");
                                for (const auto depth : {0x428, 0x558}) {
                                    const auto sp = main_sp - depth;
                                    updates.push_back({Service::port_info, port, image.bias + 0x179b7,
                                                       sp, sp + 40, image.bias + 0x2271ce8});
                                }
                                updates.push_back({Service::random, random, image.bias + 0xfe577,
                                                   guard_sp - 48, guard_sp - 8});
                                updates.push_back({Service::random, random, image.bias + 0xfe2c2,
                                                   guard_sp - 32, guard_sp - 8});

                                const auto mix_sp = main_sp - 0x408;
                                startup.main_call->update_gains.push_back({Service::mixer_gain, user_trap + 30,
                                    image.bias + 0x184be, mix_sp, mix_sp + 32, image.bias + 0x17aef, 1,
                                    services::Ngs2::submixer_id + 2});
                                for (const auto depth : {0x448, 0x578, 0x5b8, 0x848}) {
                                    const auto sp = main_sp - depth;
                                    startup.main_call->update_gains.push_back({Service::sampler_gain, user_trap + 30,
                                        image.bias + 0x184be, sp, sp + 32, image.bias + 0x1794a, 1});
                                }
                                const auto block_sp = main_sp - 0x8a8;
                                startup.main_call->update_upload = {
                                    {Service::sampler_block, user_trap + 28, image.bias + 0x187b1,
                                     block_sp, block_sp + 48, 0, 0, block_sp + 152},
                                    {Service::sampler_play, user_trap + 30, image.bias + 0x17410,
                                     block_sp + 32, block_sp + 64, 0, 1}};
                                startup.main_call->update_upload[0].parent_return = image.bias + 0x17884;
                                startup.main_call->update_upload[1].parent_return = image.bias + 0x17898;
                                if (services::vorbis_available()) {
                                    // The one-shot caller obtains the complete interleaved stream,
                                    // queries the error and closes the decoder without another read.
                                    auto library = [&](uint64_t entry, uint64_t ret, uint64_t caller) {
                                        return SampleDecoder{image.bias + entry, image.bias + ret, image.bias + caller,
                                            image.bias + 0x274000, image.bias + 0x22145f8,
                                            [base = image.bias](cpu::Engine& cpu, uint64_t entry, uint64_t caller) {
                                                if (!((entry == base + 0xc520 && caller == base + 0x2ed6) ||
                                                      (entry == base + 0xcba0 && caller == base + 0x2f33))) return false;
                                                std::array<uint8_t, 0xccf7 - 0x5ea0> code{};
                                                std::array<uint8_t, 246> consumer{};
                                                cpu.read(base + 0x5ea0, code);
                                                cpu.read(base + 0x2ec2, consumer);
                                                return hash(code) == "b1b44358a476adadc1fb5c160416c0b2adce4b84b2cdc1200e8763790b4f38b0" &&
                                                       hash(consumer) == "31aaaad83572be0c9ec6d4702db5da672286531d506b73b2e902cedc98f576fb";
                                            }};
                                    };
                                    startup.main_call->decoder = std::array{
                                        library(0xc520, 0xc6c1, 0x2ed6), // open_memory
                                        library(0x6320, 0x636d, 0x2ee7), // get_info
                                        library(0x6370, 0x6391, 0x2ef0), // get_error
                                        library(0xbdf0, 0xc041, 0x2efc), // stream_length_in_samples
                                        library(0xcba0, 0xccf6, 0x2f33), // get_samples_short_interleaved
                                        library(0x6370, 0x6391, 0x2f84), // get_error
                                        library(0x5ea0, 0x5ed7, 0x2f9b)}; // close
                                }
                                startup.main_call->worker_delete = PlatformCall{Service::operator_delete,
                                    activate(Through::launch, 0x22532a8, "z+P+xCnWLBk#D#E"),
                                    image.bias + 0x16885b, 232, first_worker_data, image.bias + 0x159540, 16};
                                startup.main_call->worker_lock_depth = 632;
                                startup.main_call->sample_upload = {
                                    {Service::mutex_lock, activate(Through::launch, 0x2252850, "iS4aWbUonl0#D#E"),
                                     image.bias + 0x182e5, inner_frame - 184, image.bias + 0x22724f0},
                                    {Service::direct_allocate, user_trap + 76, image.bias + 0x16565,
                                     inner_frame - 264, inner_frame - 184, 65536, 65536},
                                    {Service::direct_label, user_trap + 78, image.bias + 0x165af,
                                     inner_frame - 264, inner_frame - 176, image.bias + 0x21f27bb, 32},
                                    {Service::cpu_map, user_trap + 80, image.bias + 0x165d3,
                                     inner_frame - 264, inner_frame - 192, 65536, 65536, inner_frame - 176},
                                    {Service::mutex_unlock, activate(Through::launch, 0x2252858, "gTuXQwP9rrs#D#E"),
                                     image.bias + 0x18315, inner_frame - 184, image.bias + 0x22724f0},
                                    {Service::sampler_block, user_trap + 28, image.bias + 0x187b1,
                                     inner_frame - 296, inner_frame - 248, 0x1048, 0, inner_frame - 144},
                                    {Service::sampler_play, user_trap + 30, image.bias + 0x17410,
                                     inner_frame - 264, inner_frame - 232, 0x1048, 1}};
                                startup.main_call->decoded_upload = {
                                    {Service::sampler_block, user_trap + 28, image.bias + 0x187b1,
                                     inner_frame - 232, inner_frame - 184, 0, 0, inner_frame - 80},
                                    {Service::sampler_play, user_trap + 30, image.bias + 0x17410,
                                     inner_frame - 200, inner_frame - 168, 0, 1}};
                                startup.main_call->join = PlatformCall{Service::thread_join,
                                    activate(Through::launch, 0x2253260, "YvmY5Jf0VYU#D#E"),
                                    image.bias + 0x16195d, inner_frame + 56, 0};
                                startup.main_call->worker_sort = PlatformCall{Service::sort_u32,
                                    activate(Through::launch, 0x22526b0, "AEJdIVZTEmo#D#E"),
                                    image.bias + 0x14761, 0, 0, image.bias + 0x15150};
                                startup.main_call->stack_sort = PlatformCall{Service::sort_u32,
                                    user_trap + 126, image.bias + 0x9750, 0, 0, image.bias + 0x14c80, 0, 1};
                                startup.main_call->unsigned_comparator = [](cpu::Engine& cpu, uint64_t pc,
                                                                           uint64_t text_end, bool low_half) {
                                    if (low_half) {
                                        std::array<uint8_t, 103> code{};
                                        if (pc >= text_end || code.size() > text_end - pc) return false;
                                        cpu.read(pc, code);
                                        return hash(code) == "19b7c9bf6296e8aebcb0f52b13f0bc788fec811dff073849999a8d7ee5cdf93b";
                                    }
                                    std::array<uint8_t, 85> code{};
                                    if (pc >= text_end || code.size() > text_end - pc) return false;
                                    cpu.read(pc, code);
                                    return hash(code) == "96a9c158c713105ab0b7f8b077f195da4f650a37d85a7eee44812f95127d9719";
                                };
                                activate(Through::launch, 0x22526c8, "JrwFIMzKNr0#D#E");
                                activate(Through::launch, 0x22526d0, "rtV7-jWC6Yg#D#E");
                                activate(Through::launch, 0x22526d8, "NVadfnzQhHQ#D#E");
                                activate(Through::launch, 0x22526e0, "9LCjpWyQ5Zc#D#E");
                                activate(Through::launch, 0x22526e8, "2WE3BTYVwKM#D#E");
                                activate(Through::launch, 0x22526f0, "H8ya2H00jbI#D#E");
                                activate(Through::launch, 0x22526a8, "DfivPArhucg#D#E");
                                activate(Through::launch, 0x2253278, "np6xXcXEnXE#D#E");
                                activate(Through::launch, 0x2252828, "88Vv-AzHVj8#D#E");
                                activate(Through::launch, 0x22532f0, "eS+MVq+Lltw#D#E");
                                constexpr std::array<uint64_t, services::float_math_imports.size()> float_slots{
                                    0x22531b8, 0x22531c0, 0x22531c8, 0x2253220, 0x2253258, 0x22532e8, 0x2253308,
                                    0x2253218
                                };
                                for (size_t i = 0; i < float_slots.size(); ++i)
                                    activate(Through::launch, float_slots[i],
                                             std::string(services::float_math_imports[i].nid) + "#D#E");
                                startup.main_call->gain = PlatformCall{Service::sampler_gain,
                                    user_trap + 30, image.bias + 0x184be, inner_frame - 200,
                                    inner_frame - 168, image.bias + 0x1794a, 1};
                                startup.main_call->post_join_gain = PlatformCall{Service::sampler_gain,
                                    user_trap + 30, image.bias + 0x184be, inner_frame - 136,
                                    inner_frame - 104, image.bias + 0x1794a, 1};
                                startup.main_call->nested_gain = nested_gain_site(image.bias, inner_frame);
                                startup.main_call->nested_mixer = nested_mixer_site(image.bias, inner_frame);
                                startup.main_call->mixer_gain = PlatformCall{Service::mixer_gain,
                                    user_trap + 30, image.bias + 0x184be, inner_frame - 88,
                                    inner_frame - 56, image.bias + 0x17aef, 1};
                                startup.main_call->master_gain = PlatformCall{Service::voice_control,
                                    user_trap + 28, image.bias + 0x186a6, inner_frame - 104,
                                    inner_frame - 72, 0x4000, services::Ngs2::mastering_voices};
                                startup.main_call->pitch = PlatformCall{Service::sampler_pitch,
                                    user_trap + 28, image.bias + 0x188cc, inner_frame - 136,
                                    inner_frame - 104};
                                startup.main_call->sampler_depths = {0, 32, 64, 128};
                                startup.main_call->update_sampler_depths = {0x230, 0x2b0};
                                startup.main_call->sampler_setup = {
                                    {Service::voice_handle, user_trap + 26, image.bias + 0x176b2,
                                     inner_frame - 56, image.bias + 0x2271ce8, 0, services::Ngs2::sampler_handle},
                                    {Service::voice_control, user_trap + 28, image.bias + 0x183c0,
                                     inner_frame - 152, inner_frame - 112, 0x1000},
                                    {Service::voice_run, user_trap + 30, image.bias + 0x1843a,
                                     inner_frame - 120, inner_frame - 88, 0x1000, 1},
                                    {Service::voice_control, user_trap + 28, image.bias + 0x174d7,
                                     inner_frame - 136, inner_frame - 96, 0x1000},
                                    {Service::voice_run, user_trap + 30, image.bias + 0x184be,
                                     inner_frame - 120, inner_frame - 88, 0x1000, 1}};
                                startup.main_call->shader_image_slot = inner_frame - 80;
                                startup.main_call->shader_upload = pixel_shader_sites(image.bias, inner_frame);
                                startup.main_call->continuation = LibcContinuation{
                                    image.bias, image.bias + image.module.segments.back().vaddr,
                                    top - stack_size, startup.entry.rsp - 48, image_data,
                                    allocator_site(image.bias, inner_frame - 88, services::Heap::capacity),
                                    PlatformCall{Service::reallocate, user_trap + 110, image.bias + 0x192e3f,
                                                 inner_frame - 1992, 0, 0, 16384},
                                    decoder_fill_run(image.bias, inner_frame), nested_depth,
                                    PlatformCall{Service::compare, user_trap + 90, image.bias + 0x1c580,
                                                 inner_frame - 328, image.bias + 0x21f13f2, image.bias + 0x21f3efe},
                                    PlatformCall{Service::copy, user_trap + 10, image.bias + 0x1cfa5,
                                                 inner_frame + 56, 0, 0, 65536}};
                                const auto& writable_bss = image.module.segments.at(3);
                                if (writable_bss.flags == 6) {
                                    auto& continuing = *startup.main_call->continuation;
                                    continuing.static_storage_begin = image.bias + writable_bss.vaddr + writable_bss.filesz;
                                    continuing.static_storage_end = image.bias + std::min(
                                        writable_bss.vaddr + writable_bss.memsz, image.module.segments.back().vaddr);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    prep.check();
    result.stage = "ready";
    require(!engine->began_execution(), "unexpected_dispatch");
    if (preparation_only(mode)) {
        result.reason = "prepared";
        return;
    }
    const auto* clockless_mode = std::getenv("PS5_EXPERIMENT_ARM_CLOCKLESS");
    const bool clockless = clockless_mode &&
        clockless_live_launch(clockless_mode, mode, prep.limits, cpu::arm_native_active(*engine));
    run_prepared(*engine, startup, result, prep.limits, clockless ? Clock::time_point::max() : prep.deadline);
    if (through == Through::launch)
        report.texture_source_released = result.verified_releases == 1 &&
            engine->gpu_readable(texture_address, texture_size);
    if (enter_main) {
        const auto frame = startup.entry.rsp - 56;
        const auto& regs = result.exit.state;
        const auto trap = startup.targets.find(result.exit.trap_pc);
        std::array<uint8_t, 40> params{}, expected{};
        expected.front() = expected.size();
        // Earlier groups stop at a mixture of already bound and deferred
        // services. From registration onwards, list each new import stop.
        const bool bound_after_registration = [&] {
            switch (through) {
            case Through::resource_entry:
            case Through::shader_code:
            case Through::callback_table:
            case Through::counter_frequency:
            case Through::application_storage:
            case Through::operator_new:
            case Through::thread_pad_construct:
            case Through::thread_pad_launch:
            case Through::thread_pad_release:
            case Through::image_header:
                return false;
            default:
                return through >= Through::video_buffers;
            }
        }();
        report.verified = result.dt_init_returned && result.main_entered &&
            result.constructors_returned == startup.dt_init->targets.size() &&
            result.reverb_queried == reverb && result.reverb_handle.has_value() == reverb_create &&
            result.rack_info_returned == rack_info && (master || result.voice_returns == (voices ? 5u + reverb_voice : unsigned(voice))) &&
            result.voice_playing == run && (master || result.voice_controls == (voices ? 5u + setup_reverb + parameters : unsigned(control))) &&
            result.submixer_queried == mix_query && result.submixer_handle.has_value() == mix_create &&
            result.sampler_queried == sampler && result.sampler_handle.has_value() == sampler_create &&
            result.allocation.has_value() == (allocate && (through < Through::reader_free || through >= Through::image_data)) && result.ngs2_handle.has_value() == create &&
            result.ngs2_loaded == module && result.ngs2_queried == query &&
            result.pad_info_returned == info && result.copied == copy &&
            result.pad_initialized == pad && result.initial_user.has_value() == initial &&
            result.pad_handle.has_value() == opened &&
            result.game_intent_returned == intent && result.user_service_priority.has_value() == user &&
            result.main_services + (through == Through::thread_pad_launch) == unsigned(2 + intent + 2 * video + user + startup.main_call->calls.size() + result.extra_fills + result.continued_libc_calls + result.continued_texture_calls + result.continued_shader_calls + result.continued_platform_calls) &&
            result.reason == ((query && !allocate) || (sampler && !sampler_alloc) || (sampler_create && !mix_create) || (control && through != Through::parameters && through < Through::outputs) ||
                              (through >= Through::attr_destroy && through <= Through::dialog_module &&
                               through != Through::save_zero) || through == Through::save_dialog ||
                              through == Through::save_unmount || through == Through::uds_module ||
                              through == Through::uds_initialize || through == Through::uds_register ||
                              through == Through::graphics_zero || through == Through::protect_write ||
                              (through >= Through::direct_map && through < Through::second_copy) ||
                              (through >= Through::max_name_length && through < Through::second_surface) ||
                              through == Through::video_attribute || bound_after_registration ? "service_boundary" : "unresolved_call") && trap != startup.targets.end() &&
            regs.rip == trap->first + 1 && result.video_out_handle.has_value() == video &&
            engine->memory().read(frame - 48, params) == cpu::CopyResult::ok && params == expected;
        if (report.verified && intent) {
            // Main stores the returned status before calling sceVideoOutOpen.
            std::array<uint8_t, 4> status{};
            report.verified = engine->memory().read(frame - 25100, status) == cpu::CopyResult::ok &&
                              std::bit_cast<uint32_t>(status) == 0;
        }
        const auto bias = plan.modules.front().bias;
        if (report.verified && video) {
            const auto priority = startup.main_call->video->priority_fill.destination;
            const auto inner_frame = priority + 12;
            std::array<uint8_t, 4> stored{}, value{};
            std::array<uint8_t, 8> forwarded{};
            report.verified = engine->memory().read(bias + 0x2d74200, stored) == cpu::CopyResult::ok &&
                result.video_out_handle == 1 && std::bit_cast<uint32_t>(stored) == *result.video_out_handle;
            // The Pad helper's local variables expire when it returns.
            if (!info) report.verified = report.verified && regs.rsp == inner_frame - 48 - 8 &&
                engine->memory().read(priority, value) == cpu::CopyResult::ok &&
                std::bit_cast<uint32_t>(value) == 700 &&
                engine->memory().read(inner_frame - 24, forwarded) == cpu::CopyResult::ok &&
                std::bit_cast<uint64_t>(forwarded) == *result.video_out_handle;
            auto word = [&](uint64_t address, uint32_t expected_value) {
                std::array<uint8_t, 4> data{};
                return engine->memory().read(address, data) == cpu::CopyResult::ok &&
                       std::bit_cast<uint32_t>(data) == expected_value;
            };
            if (user) report.verified = report.verified && result.user_service_priority == 700;
            if (initial) report.verified = report.verified && result.initial_user == 1 &&
                (info || (word(inner_frame - 16, 1) && word(inner_frame - 28, 0)));
            if (opened) report.verified = report.verified && result.pad_handle == 1 && word(bias + 0x2d74208, 1);
            if (info) {
                std::array<uint8_t, 28> record{};
                constexpr std::array<uint8_t, 28> expected_info{
                    0xa4, 0x70, 0x33, 0x42, 0x80, 7, 0x38, 4, 13, 13, 0, 1, 1};
                report.verified = report.verified &&
                    engine->memory().read(bias + 0x2d7420c, record) == cpu::CopyResult::ok && record == expected_info;
            }
            if (copy) {
                std::array<uint8_t, 152> source{}, destination{};
                const auto extra_stack = run ? 32 : parameters ? 64 : param_copy ? 144 : setup_reverb ? 208 :
                    reverb_voice ? 80 : voice && !control ? 64 : sampler_create && !mix ? 32 : 0;
                if (through >= Through::resource_fill) {
                    // The temporary table is out of scope. Verify the twelve
                    // initialized callbacks in the persistent copy.
                    constexpr std::array<uint64_t, 12> offsets{
                        0x195b0, 0x19620, 0x196c0, 0x19810, 0x19880, 0x19920,
                        0x19760, 0x199c0, 0x19a10, 0x19a70, 0x19b00, 0x19cc0};
                    report.verified = report.verified &&
                        engine->memory().read(bias + 0x2272600, destination) == cpu::CopyResult::ok;
                    const auto entries = std::bit_cast<std::array<uint64_t, 19>>(destination);
                    for (size_t i = 0; i < offsets.size(); ++i)
                        report.verified = report.verified && entries[i] == bias + offsets[i];
                } else {
                    report.verified = report.verified && (master || regs.rsp == inner_frame - 752 - 8 - extra_stack) &&
                        engine->memory().read(inner_frame + 512, source) == cpu::CopyResult::ok &&
                        engine->memory().read(bias + 0x2272600, destination) == cpu::CopyResult::ok &&
                        destination == source;
                }
                if (mix) {
                    constexpr auto size = services::Ngs2::submixer_buffer_size;
                    constexpr auto workspace = services::Heap::base + 0x11160;
                    std::array<uint8_t, 200> option{};
                    constexpr std::array<uint32_t, 50> expected_option = [] {
                        std::array<uint32_t, 50> values{};
                        values[0] = 200;
                        values[19] = 512;
                        values[20] = 5;
                        values[21] = values[22] = values[47] = 1;
                        values[23] = values[44] = values[46] = values[48] = 8;
                        values[24] = 10;
                        values[25] = 2;
                        values[45] = 4;
                        return values;
                    }();
                    report.verified = report.verified && result.ngs2_handle == 1 && result.sampler_handle == 2 &&
                        (master || result.allocation == (reverb_alloc ? services::Heap::base + 0x11270 : mix_alloc ? workspace : services::Heap::base + 0x100a0)) &&
                        (through >= Through::audio_zero || (engine->memory().read(inner_frame - 272, option) == cpu::CopyResult::ok &&
                        std::bit_cast<std::array<uint32_t, 50>>(option) == expected_option));
                    if (mix_query && !master) {
                        std::array<uint8_t, 56> context{};
                        const std::array<uint64_t, 7> layout{
                            reverb ? (reverb_alloc ? services::Heap::base + 0x11270 : 0) : (mix_alloc ? workspace : 0),
                            reverb ? services::Ngs2::reverb_buffer_size : size};
                        report.verified = report.verified && word(inner_frame - 708, 0) &&
                            engine->memory().read(inner_frame - 72, context) == cpu::CopyResult::ok &&
                            std::bit_cast<std::array<uint64_t, 7>>(context) == layout;
                    }
                    if (rack_info) {
                        report.verified = report.verified && result.submixer_handle == 3 &&
                            (through >= Through::audio_zero || (word(inner_frame - 504 + 164, 5) && word(inner_frame - 504 + 148, 8192)));
                        for (uint64_t i = 0; i < std::min(5u, result.voice_returns); ++i) {
                            std::array<uint8_t, 8> data{};
                            report.verified = report.verified &&
                                engine->memory().read(bias + 0x2272548 + 8 * i, data) == cpu::CopyResult::ok &&
                                std::bit_cast<uint64_t>(data) == 0x2000 + i;
                        }
                        if (master) {
                            report.verified = report.verified && mastering->verify(engine->memory(), result, through);
                            if (through > Through::outputs)
                                report.verified = report.verified &&
                                    verify_records(*engine, result, through, bias, inner_frame);
                        } else if (reverb) {
                            report.verified = report.verified && reverb_boundary(*engine, result, *trap->second,
                                through, bias, inner_frame);
                        } else if (voices) {
                            report.verified = report.verified && regs.rdi == 8193 && !regs.rsi &&
                                regs.rdx == inner_frame - 72 && result.slot == bias + 0x22527c0 &&
                                services::ngs2_rack_query_binding(*trap->second, trap->first) &&
                                result.target == "0eFLVCfWVds#G#H" && result.return_pc == bias + 0x16c7c;
                        } else if (voice && !control) {
                            std::array<uint8_t, 16> data{};
                            constexpr std::array<uint32_t, 4> words{16, 0x20000000, 2, 0};
                            report.verified = report.verified && regs.rdi == 0x2000 && regs.rsi == inner_frame - 792 &&
                                engine->memory().read(regs.rsi, data) == cpu::CopyResult::ok &&
                                std::bit_cast<std::array<uint32_t, 4>>(data) == words &&
                                result.slot == bias + 0x2252800 && trap->second->required.module == "libSceNgs2.prx" &&
                                result.target == "uu94irFOGpA#G#H" && result.return_pc == bias + 0x172be;
                        } else {
                            report.verified = report.verified && regs.rdi == 3 && regs.rsi == unsigned(control) &&
                                regs.rdx == bias + 0x2272548 + 8 * unsigned(control) &&
                                result.slot == bias + 0x22527d8 && trap->second->required.module == "libSceNgs2.prx" &&
                                result.target == "MwmHz8pAdAo#G#H" && result.return_pc == bias + 0x16bff;
                        }
                    } else if (mix_create) {
                        report.verified = report.verified && result.submixer_handle == 3 && regs.rdi == 3 &&
                            regs.rsi == inner_frame - 504 && regs.rdx == 232 && result.slot == bias + 0x22527d0 &&
                            trap->second->required.module == "libSceNgs2.prx" &&
                            result.target == "M4LYATRhRUE#G#H" && result.return_pc == bias + 0x16bba;
                    } else if (mix_alloc) {
                        report.verified = report.verified && regs.rdi == 1 && regs.rsi == 8192 &&
                            regs.rdx == inner_frame - 272 && regs.rcx == inner_frame - 72 && regs.r8 == bias + 0x2272510 &&
                            result.slot == bias + 0x22527c8 && services::ngs2_rack_create_binding(*trap->second, trap->first) &&
                            result.target == "cLV4aiT9JpA#G#H" && result.return_pc == bias + 0x16b8a;
                    } else if (mix_query) {
                        report.verified = report.verified && regs.rdi == size && result.slot == bias + 0x2252690 &&
                            services::malloc_binding(*trap->second, allocation_trap) &&
                            result.target == "gQX+4GDQjpM#D#E" && result.return_pc == bias + 0x16b4c;
                    } else {
                        report.verified = report.verified && regs.rdi == 8192 && regs.rsi == inner_frame - 272 &&
                            regs.rdx == inner_frame - 72 && result.slot == bias + 0x22527c0 &&
                            services::ngs2_rack_query_binding(*trap->second, trap->first) &&
                            result.target == "0eFLVCfWVds#G#H" && result.return_pc == bias + 0x16b2b;
                    }
                } else if (sampler) {
                    constexpr auto size = services::Ngs2::sampler_buffer_size;
                    constexpr auto workspace = services::Heap::base + 0x100a0;
                    std::array<uint8_t, 56> buffer{};
                    const std::array<uint64_t, 7> layout{sampler_alloc ? workspace : 0, size};
                    auto handle = [&](uint64_t address, uint64_t expected_handle) {
                        std::array<uint8_t, 8> data{};
                        return engine->memory().read(address, data) == cpu::CopyResult::ok &&
                            std::bit_cast<uint64_t>(data) == expected_handle;
                    };
                    report.verified = report.verified && result.ngs2_handle == 1 && handle(bias + 0x2272500, 1) &&
                        result.allocation == (sampler_alloc ? workspace : services::Heap::base) &&
                        engine->memory().read(inner_frame - 72, buffer) == cpu::CopyResult::ok &&
                        std::bit_cast<std::array<uint64_t, 7>>(buffer) == layout && word(inner_frame - 708, 0);
                    if (sampler_create) {
                        report.verified = report.verified && result.sampler_handle == 2 && handle(bias + 0x2272508, 2) &&
                            regs.rdi == inner_frame - 272 && regs.rsi == bias + 0x21f42b0 && regs.rdx == 200 &&
                            result.slot == bias + 0x2252680 && services::memcpy_binding(*trap->second, trap->first) &&
                            result.target == "Q3VBxCXhUHs#D#E" && result.return_pc == bias + 0x17268;
                    } else if (sampler_alloc) {
                        report.verified = report.verified && regs.rdi == 1 && regs.rsi == 4096 && !regs.rdx &&
                            regs.rcx == inner_frame - 72 && regs.r8 == bias + 0x2272508 &&
                            result.slot == bias + 0x22527c8 && trap->second->required.module == "libSceNgs2.prx" &&
                            result.target == "cLV4aiT9JpA#G#H" && result.return_pc == bias + 0x16ad0;
                    } else {
                        report.verified = report.verified && regs.rdi == size && result.slot == bias + 0x2252690 &&
                            services::malloc_binding(*trap->second, allocation_trap) &&
                            result.target == "gQX+4GDQjpM#D#E" && result.return_pc == bias + 0x16a95;
                    }
                } else if (allocate) {
                    std::array<uint8_t, 56> buffer{};
                    constexpr std::array<uint64_t, 7> layout{services::Heap::base, services::Ngs2::system_buffer_size};
                    report.verified = report.verified && result.allocation == services::Heap::base &&
                        engine->memory().read(inner_frame - 72, buffer) == cpu::CopyResult::ok &&
                        std::bit_cast<std::array<uint64_t, 7>>(buffer) == layout &&
                        trap->second->required.module == "libSceNgs2.prx";
                    if (create) {
                        std::array<uint8_t, 8> handle{};
                        report.verified = report.verified && result.ngs2_handle == 1 &&
                            engine->memory().read(bias + 0x2272500, handle) == cpu::CopyResult::ok &&
                            std::bit_cast<uint64_t>(handle) == 1 && word(inner_frame - 708, 0) &&
                            regs.rdi == 4096 && !regs.rsi && regs.rdx == inner_frame - 72 &&
                            result.slot == bias + 0x22527c0 && result.target == "0eFLVCfWVds#G#H" &&
                            result.return_pc == bias + 0x16a74;
                    } else {
                        report.verified = report.verified && !regs.rdi && regs.rsi == inner_frame - 72 &&
                            regs.rdx == bias + 0x2272500 && result.slot == bias + 0x22527b8 &&
                            result.target == "koBbCMvOKWw#G#H" && result.return_pc == bias + 0x16a4a;
                    }
                } else if (query) {
                    std::array<uint8_t, 56> buffer{};
                    constexpr auto size = services::Ngs2::system_buffer_size;
                    constexpr std::array<uint64_t, 7> layout{0, size};
                    report.verified = report.verified && regs.rdi == size && word(inner_frame - 708, 0) &&
                        engine->memory().read(inner_frame - 72, buffer) == cpu::CopyResult::ok &&
                        std::bit_cast<std::array<uint64_t, 7>>(buffer) == layout &&
                        result.slot == bias + 0x2252690 && trap->first == traps + 1 &&
                        services::libc_function_binding(*trap->second, traps + 1, "gQX+4GDQjpM") &&
                        result.target == "gQX+4GDQjpM#D#E" && result.return_pc == bias + 0x16a1b;
                } else if (module) {
                    report.verified = report.verified && !regs.rdi && regs.rsi == inner_frame - 72 &&
                        result.slot == bias + 0x22527b0 && trap->second->required.module == "libSceNgs2.prx" &&
                        result.target == "pgFAiLR5qT4#G#H" && result.return_pc == bias + 0x169fa;
                } else {
                    report.verified = report.verified && regs.rdi == 11 && result.slot == bias + 0x22526f8 &&
                        trap->second->required.module == "libSceSysmodule.prx" &&
                        result.target == "g8cM39EUZ6o#I#J" && result.return_pc == bias + 0x169df;
                }
            } else if (info) {
                report.verified = report.verified && regs.rsp == inner_frame + 8 &&
                    regs.rdi == bias + 0x2272600 && regs.rsi == inner_frame + 512 && regs.rdx == 152 &&
                    result.slot == bias + 0x2252680 && trap->second->required.module == "libc.prx" &&
                    result.target == "Q3VBxCXhUHs#D#E" && result.return_pc == bias + 0x119c;
            } else if (opened) {
                report.verified = report.verified && regs.rdi == 1 && regs.rsi == bias + 0x2d7420c &&
                    result.slot == bias + 0x22528e8 && trap->second->required.module == "libScePad.prx" &&
                    result.target == "gjP9-KQzoUk#M#N" && result.return_pc == bias + 0x19c0e;
            } else if (initial) {
                report.verified = report.verified && regs.rdi == 1 && !regs.rsi && !regs.rdx && !regs.rcx &&
                    result.slot == bias + 0x22528e0 && trap->second->required.module == "libScePad.prx" &&
                    result.target == "xk0AcarP3V4#M#N" && result.return_pc == bias + 0x19be0;
            } else if (pad) {
                report.verified = report.verified && !regs.rax && regs.rdi == inner_frame - 16 &&
                    result.slot == bias + 0x2252708 && trap->second->required.module == "libSceUserService.prx" &&
                    result.target == "CdWp0oHWGr0#E#F" && result.return_pc == bias + 0x19bbe;
            } else if (user) {
                // The guest compares EAX, then calls scePadInit without changing it.
                report.verified = report.verified && result.user_service_priority == 700 && !regs.rax &&
                    trap->second->target == bias + 0x22528d8 &&
                    trap->second->required.module == "libScePad.prx" &&
                    result.target == "hv1luiJrqQM#M#N" && result.return_pc == bias + 0x19bb5;
            } else {
                report.verified = report.verified && regs.rdi == priority &&
                    trap->second->target == bias + 0x22528d0 &&
                    trap->second->required.module == "libSceUserService.prx" &&
                    result.target == "j3YMu1MVNNo#E#F" && result.return_pc == bias + 0x19ba2;
            }
        } else if (report.verified && intent) {
            report.verified = trap->second->target == bias + 0x2252878 &&
                trap->second->required.module == "libSceVideoOut.prx" &&
                result.target == "Up36PTk687E#K#L" && result.return_pc == startup.main_call->address + 0x7e &&
                regs.rsp == frame - 25120 - 8 && regs.rdi == 255 && !regs.rsi && !regs.rdx && !regs.rcx;
        } else if (report.verified) {
            report.verified = regs.rsp == frame - 25120 - 8 && trap->second->target == bias + 0x2252870 &&
                result.target == "m87BHxt-H60#L#M" &&
                result.return_pc == startup.main_call->address + 0x54 && regs.rdi == frame - 48;
        }
        if (through != Through::launch && !report.verified &&
            (result.reason == "unresolved_call" || result.reason == "service_boundary"))
            result.reason = "unexpected_boundary";
        return;
    }
    if (initialize) {
        report.verified = result.executed && result.dt_init_entered && result.dt_init_returned &&
            result.reason == "dt_init_returned" && result.atexit_returns == 2 &&
            result.constructors_returned == startup.dt_init->targets.size() &&
            result.exit.state.rip == startup.dt_init->return_pc &&
            result.exit.state.rsp == startup.entry.rsp - 40;
        if (report.verified) result.stage = "dt_init";
        return;
    }
    if (registration) {
        report.verified = result.executed && result.init_env_returned && result.atexit_returns == 2 &&
            !result.callbacks_returned && result.reason == "before_dt_init" &&
            result.exit.reason == cpu::Reason::stopped &&
            result.exit.state.rip == startup.atexit->stop_pc &&
            result.exit.state.rsp == startup.entry.rsp - 40 && result.exit.state.rax == 0;
        if (report.verified) result.stage = "boundary";
        else if (result.reason == "before_dt_init") result.reason = "unexpected_boundary";
        return;
    }
    if (mode == LiveMode::init_env) {
        report.verified = result.executed && result.init_env_returned &&
            result.reason == "unresolved_call" && result.exit.trap_pc == call->first &&
            result.exit.state.rip == call->first + 1 && result.return_pc == next.resume_pc &&
            result.target == call->second->symbol && result.exit.state.rdi == callbacks + 1 &&
            result.exit.state.rsp == startup.entry.rsp - 48;
        if (!report.verified && result.reason == "unresolved_call")
            result.reason = "unexpected_boundary";
        return;
    }
    report.verified = result.executed && result.reason == "service_boundary" &&
        result.exit.trap_pc == first && result.exit.state.rip == first + 1 &&
        result.return_pc == prefix.resume_pc && result.target == startup.targets.at(first)->symbol;
    if (!report.verified && result.reason == "service_boundary")
        result.reason = "unexpected_boundary";
}
}

LiveReport live(const std::filesystem::path& source, LiveMode mode, Limits limits) {
    auto start = Clock::now();
    const auto limit = mode == LiveMode::launch && limits.dynamic_agc && limits.continue_submission
        ? milliseconds(8000) : milliseconds(5000);
    const Preparation prep{limits, start + std::clamp(limits.timeout, milliseconds::zero(), limit)};
    LiveReport report;
    auto& result = report.result;
    try {
        prep.check();
        content::ImageFile file(source);
        std::string before;
        auto image = file.read([&](const auto& bytes) { before = hash(bytes); });
        try {
            prep.check();
            require(before == "17d74b91f326a9e84ceb98f1d71020940da658ae3e545663508fb701498cfce3",
                    "unsupported_source");
            auto tree = content::image_tree(std::move(image));
            // A grouped checkpoint verifies each shorter prefix in a fresh
            // session before advancing. The whole operation shares the same
            // pinned image, dispatch allowance and absolute deadline.
            const auto count = live_option(mode).prefixes + 1;
            const auto stages = std::span(live_profile::ordered_modes).subspan(
                static_cast<size_t>(mode) + 1 - count, count);
            checkpoints(report, stages, limits.max_dispatches, [&](auto current, auto& next, auto budget) {
                auto remaining = limits;
                remaining.max_dispatches = budget;
                remaining.upload_slices = current == LiveMode::launch && count == 1;
                attempt(next, *tree, current, {remaining, prep.deadline});
            });
        } catch (const std::exception& error) {
            result.reason = error.what();
        }
        // Once pinned, always recheck after teardown, even on interruption.
        file.read([&](const auto& bytes) { report.unchanged = hash(bytes) == before; });
        require(report.unchanged.value_or(false), "source_changed");
        if (preparation_only(mode) && result.reason == "prepared") prep.check();
    } catch (const std::exception& error) {
        report.verified = false;
        result.reason = error.what();
    }
    result.elapsed_us = duration_cast<microseconds>(Clock::now() - start).count();
    return report;
}
}
