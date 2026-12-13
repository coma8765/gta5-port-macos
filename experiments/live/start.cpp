#include "live.hpp"
#include "mastering.hpp"
#include "records.hpp"
#include "services/atexit.hpp"
#include "backing.hpp"
#include "init.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/startup.hpp"
#include "ps5/content.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <bit>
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

std::string hash(const content::Bytes& bytes) {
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
    auto file = tree.read(result.module, 0, tree.stat(result.module).value().size);
    auto reader = [&](std::string_view name) -> std::optional<content::Bytes> {
        prep.check();
        if (name == result.module) return file;
        auto item = tree.stat(name);
        if (!item || item->directory) return std::nullopt;
        return tree.read(name, 0, item->size);
    };
    prep.check();
    const auto through = [&] {
        switch (mode) {
        case LiveMode::prepare_agc: case LiveMode::agc_init: return Through::agc_init;
        case LiveMode::graphics_zero: return Through::graphics_zero;
        case LiveMode::graphics_reset: return Through::graphics_reset;
        case LiveMode::protect_write: return Through::protect_write;
        case LiveMode::prepare_graphics: case LiveMode::protect_read: return Through::protect_read;
        case LiveMode::uds_module: return Through::uds_module;
        case LiveMode::uds_zero: return Through::uds_zero;
        case LiveMode::uds_initialize: return Through::uds_initialize;
        case LiveMode::prepare_universal: case LiveMode::uds_user: return Through::uds_user;
        case LiveMode::uds_context: return Through::uds_context;
        case LiveMode::uds_handle: return Through::uds_handle;
        case LiveMode::prepare_registration: case LiveMode::uds_register: return Through::uds_register;
        case LiveMode::save_mount: return Through::save_mount;
        case LiveMode::format: return Through::format;
        case LiveMode::save_stat: return Through::save_stat;
        case LiveMode::prepare_missing: case LiveMode::save_unmount: return Through::save_unmount;
        case LiveMode::dialog_module: return Through::dialog_module;
        case LiveMode::prepare_save_user: case LiveMode::save_user: return Through::save_user;
        case LiveMode::save_data: return Through::save_data;
        case LiveMode::common_dialog: return Through::common_dialog;
        case LiveMode::save_dialog: return Through::save_dialog;
        case LiveMode::prepare_dialogs: case LiveMode::mount_zero: return Through::mount_zero;
        case LiveMode::attr_init: return Through::attr_init;
        case LiveMode::attr_stack: return Through::attr_stack;
        case LiveMode::thread_create: return Through::thread_create;
        case LiveMode::prepare_threads: case LiveMode::attr_destroy: return Through::attr_destroy;
        case LiveMode::audio_zero: return Through::audio_zero;
        case LiveMode::audio_copy: return Through::audio_copy;
        case LiveMode::save_zero: return Through::save_zero;
        case LiveMode::prepare_records: case LiveMode::save_name: return Through::save_name;
        case LiveMode::master_copy: return Through::master_copy;
        case LiveMode::master_query: return Through::master_query;
        case LiveMode::master_alloc: return Through::master_alloc;
        case LiveMode::prepare_mastering: case LiveMode::master_create: return Through::master_create;
        case LiveMode::master_voices: return Through::master_voices;
        case LiveMode::first_route: return Through::first_route;
        case LiveMode::first_play: return Through::first_play;
        case LiveMode::prepare_routing: case LiveMode::routes: return Through::routes;
        case LiveMode::master_setup: return Through::master_setup;
        case LiveMode::output: return Through::output;
        case LiveMode::output_play: return Through::output_play;
        case LiveMode::prepare_outputs: case LiveMode::outputs: return Through::outputs;
        case LiveMode::prepare_run: case LiveMode::voice_run: return Through::voice_run;
        case LiveMode::reverb_setup: return Through::reverb_setup;
        case LiveMode::parameter_copy: return Through::parameter_copy;
        case LiveMode::parameters: return Through::parameters;
        case LiveMode::prepare_reverb: case LiveMode::reverb_voice: return Through::reverb_voice;
        case LiveMode::reverb_query: return Through::reverb_query;
        case LiveMode::reverb_allocate: return Through::reverb_allocate;
        case LiveMode::reverb_create: return Through::reverb_create;
        case LiveMode::rack_info: return Through::rack_info;
        case LiveMode::voice: return Through::voice;
        case LiveMode::control: return Through::control;
        case LiveMode::prepare_voices: case LiveMode::voices: return Through::voices;
        case LiveMode::mix_copy: return Through::mix_copy;
        case LiveMode::mix_query: return Through::mix_query;
        case LiveMode::mix_allocate: return Through::mix_allocate;
        case LiveMode::prepare_mix: case LiveMode::mix_create: return Through::mix_create;
        case LiveMode::sampler_query: return Through::sampler_query;
        case LiveMode::sampler_allocate: return Through::sampler_allocate;
        case LiveMode::prepare_sampler: case LiveMode::sampler_create: return Through::sampler_create;
        case LiveMode::prepare_allocate: case LiveMode::allocate: return Through::allocate;
        case LiveMode::prepare_create: case LiveMode::ngs2_create: return Through::ngs2_create;
        case LiveMode::prepare_module: case LiveMode::sysmodule: return Through::sysmodule;
        case LiveMode::prepare_query: case LiveMode::ngs2_query: return Through::ngs2_query;
        case LiveMode::prepare_info: case LiveMode::pad_info: return Through::pad_info;
        case LiveMode::prepare_copy: case LiveMode::copy: return Through::copy;
        case LiveMode::prepare_pad: case LiveMode::pad_init: return Through::pad_init;
        case LiveMode::prepare_initial: case LiveMode::initial_user: return Through::initial_user;
        case LiveMode::prepare_open: case LiveMode::pad_open: return Through::pad_open;
        case LiveMode::prepare_user: case LiveMode::user_service: return Through::user_service;
        case LiveMode::prepare_video: case LiveMode::video_out: return Through::video_out;
        case LiveMode::prepare_intent: case LiveMode::game_intent: return Through::game_intent;
        case LiveMode::prepare_main: case LiveMode::guest_main:
        case LiveMode::prepare_init: case LiveMode::dt_init: return Through::constructors;
        case LiveMode::prepare_atexit: case LiveMode::register_callbacks: return Through::callbacks;
        default: return Through::first_call;
        }
    }();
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
    const unsigned extra = pad + initial + opened + info + copy + module + query + create +
                           sampler + sampler_create + rack_info + voice + control + run +
                           std::ranges::count_if(adapters, [&](const Adapter& a) {
                               return a.since > Through::voice_run && a.since <= through;
                           });
    const bool user = through >= Through::user_service;
    const bool video = through >= Through::video_out;
    const bool intent = through >= Through::game_intent;
    const bool enter_main = intent || mode == LiveMode::prepare_main || mode == LiveMode::guest_main;
    const bool initialize = through >= Through::constructors;
    const bool registration = through >= Through::callbacks;
    auto plan = plan_typed(result.module, reader, profile(through));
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
    auto engine = cpu::unicorn();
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
    // No verified submission ABI yet. VideoOutOpen is not a graphics submit.
    prep.check();
    relocate(*engine, plan, startup, std::array<uint64_t, 2>{object, guard});
    prep.check();
    verify_eager_backing(plan, startup, allocate);
    if (allocate) engine->map(services::Heap::base, services::Heap::capacity, 6);
    for (const auto& [pc, binding] : startup.targets) {
        uint8_t opcode{};
        engine->read(pc, {&opcode, 1});
        require(opcode == 0xcc && binding->type == 7, "invalid_stop_trap");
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
    const unsigned expected_deferred = 403 - registration - 4 * initialize - intent - video - user - extra;
    require(report.relative == 2812 && report.eager == 5 && report.lazy == 406 &&
            report.deferred == expected_deferred &&
            startup.targets.at(first)->target == prefix.slot,
            "unexpected_binding_set");
    prep.check();
    engine->map(callbacks, page, 5);
    engine->write(callbacks, std::array<uint8_t, 2>{0xcc, 0xcc});
    const auto stack_size = (initialize ? 64 : 2) * page;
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
                        auto entry = std::ranges::find(adapters, step, &Adapter::since);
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
    run_prepared(*engine, startup, result, prep.limits, prep.deadline);
    if (enter_main) {
        const auto frame = startup.entry.rsp - 56;
        const auto& regs = result.exit.state;
        const auto trap = startup.targets.find(result.exit.trap_pc);
        std::array<uint8_t, 40> params{}, expected{};
        expected.front() = expected.size();
        report.verified = result.dt_init_returned && result.main_entered &&
            result.constructors_returned == startup.dt_init->targets.size() &&
            result.reverb_queried == reverb && result.reverb_handle.has_value() == reverb_create &&
            result.rack_info_returned == rack_info && (master || result.voice_returns == (voices ? 5u + reverb_voice : unsigned(voice))) &&
            result.voice_playing == run && (master || result.voice_controls == (voices ? 5u + setup_reverb + parameters : unsigned(control))) &&
            result.submixer_queried == mix_query && result.submixer_handle.has_value() == mix_create &&
            result.sampler_queried == sampler && result.sampler_handle.has_value() == sampler_create &&
            result.allocation.has_value() == allocate && result.ngs2_handle.has_value() == create &&
            result.ngs2_loaded == module && result.ngs2_queried == query &&
            result.pad_info_returned == info && result.copied == copy &&
            result.pad_initialized == pad && result.initial_user.has_value() == initial &&
            result.pad_handle.has_value() == opened &&
            result.game_intent_returned == intent && result.user_service_priority.has_value() == user &&
            result.main_services == unsigned(2 + intent + 2 * video + user + startup.main_call->calls.size()) &&
            result.reason == ((query && !allocate) || (sampler && !sampler_alloc) || (sampler_create && !mix_create) || (control && through != Through::parameters && through < Through::outputs) ||
                              (through >= Through::attr_destroy && through <= Through::dialog_module &&
                               through != Through::save_zero) || through == Through::save_dialog ||
                              through == Through::save_unmount || through == Through::uds_module ||
                              through == Through::uds_initialize || through == Through::uds_register ||
                              through == Through::graphics_zero || through == Through::protect_write ? "service_boundary" : "unresolved_call") && trap != startup.targets.end() &&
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
                report.verified = report.verified && (master || regs.rsp == inner_frame - 752 - 8 - extra_stack) &&
                    engine->memory().read(inner_frame + 512, source) == cpu::CopyResult::ok &&
                    engine->memory().read(bias + 0x2272600, destination) == cpu::CopyResult::ok &&
                    destination == source;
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
        if (!report.verified && (result.reason == "unresolved_call" || result.reason == "service_boundary"))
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
    const Preparation prep{limits, start + std::clamp(limits.timeout, milliseconds::zero(),
                                                       milliseconds(5000))};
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
            constexpr std::array sampler_steps{LiveMode::sampler_query, LiveMode::sampler_allocate,
                                                 LiveMode::sampler_create};
            constexpr std::array mix_steps{LiveMode::mix_copy, LiveMode::mix_query,
                                           LiveMode::mix_allocate, LiveMode::mix_create};
            constexpr std::array command_steps{LiveMode::reverb_setup, LiveMode::parameter_copy,
                                               LiveMode::parameters, LiveMode::voice_run};
            constexpr std::array reverb_steps{LiveMode::reverb_query, LiveMode::reverb_allocate,
                                              LiveMode::reverb_create, LiveMode::reverb_voice};
            constexpr std::array voice_steps{LiveMode::rack_info, LiveMode::voice, LiveMode::control, LiveMode::voices};
            constexpr std::array mastering_steps{LiveMode::master_copy, LiveMode::master_query, LiveMode::master_alloc, LiveMode::master_create};
            constexpr std::array routing_steps{LiveMode::master_voices, LiveMode::first_route, LiveMode::first_play, LiveMode::routes};
            constexpr std::array outputs_steps{LiveMode::master_setup, LiveMode::output, LiveMode::output_play, LiveMode::outputs};
            constexpr std::array threads_steps{LiveMode::attr_init, LiveMode::attr_stack, LiveMode::thread_create, LiveMode::attr_destroy};
            constexpr std::array records_steps{LiveMode::audio_zero, LiveMode::audio_copy, LiveMode::save_zero, LiveMode::save_name};
            constexpr std::array save_user_steps{LiveMode::dialog_module, LiveMode::save_user};
            constexpr std::array dialogs_steps{LiveMode::save_data, LiveMode::common_dialog, LiveMode::save_dialog, LiveMode::mount_zero};
            constexpr std::array missing_steps{LiveMode::save_mount, LiveMode::format, LiveMode::save_stat, LiveMode::save_unmount};
            constexpr std::array universal_steps{LiveMode::uds_module, LiveMode::uds_zero, LiveMode::uds_initialize, LiveMode::uds_user};
            constexpr std::array registration_steps{LiveMode::uds_context, LiveMode::uds_handle, LiveMode::uds_register};
            constexpr std::array graphics_steps{LiveMode::graphics_zero, LiveMode::graphics_reset, LiveMode::protect_write, LiveMode::protect_read};
            constexpr std::array agc_steps{LiveMode::agc_init};
            std::span<const LiveMode> stages{&mode, 1};
            for (std::span<const LiveMode> group : {std::span<const LiveMode>(sampler_steps),
                                                    std::span<const LiveMode>(mix_steps),
                                                    std::span<const LiveMode>(voice_steps),
                                                    std::span<const LiveMode>(reverb_steps),
                                                    std::span<const LiveMode>(command_steps),
                                                    std::span<const LiveMode>(agc_steps),
                                                    std::span<const LiveMode>(graphics_steps),
                                                    std::span<const LiveMode>(universal_steps),
                                                    std::span<const LiveMode>(registration_steps),
                                                    std::span<const LiveMode>(missing_steps),
                                                    std::span<const LiveMode>(save_user_steps),
                                                    std::span<const LiveMode>(dialogs_steps),
                                                    std::span<const LiveMode>(threads_steps),
                                                    std::span<const LiveMode>(records_steps),
                                                    std::span<const LiveMode>(mastering_steps),
                                                    std::span<const LiveMode>(routing_steps),
                                                    std::span<const LiveMode>(outputs_steps)}) {
                auto step = std::ranges::find(group, mode);
                if (step != group.end()) stages = group.first(step - group.begin() + 1);
            }
            checkpoints(report, stages, limits.max_dispatches, [&](auto current, auto& next, auto budget) {
                auto remaining = limits;
                remaining.max_dispatches = budget;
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
