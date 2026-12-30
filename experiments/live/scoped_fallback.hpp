#pragma once
#include "services/scoped_network.hpp"
#include "profile.hpp"
#include "scoped_index.hpp"
#include "scoped_registers.hpp"
#include "scoped_copy.hpp"
#include "scoped_flow.hpp"
#include "scoped_agc_atomic.hpp"
#include "scoped_info.hpp"
#include "scoped_jump.hpp"
#include "scoped_prim.hpp"
#include "scoped_interp.hpp"
#include "scoped_targets.hpp"

#include "scoped_submit.hpp"
#include "services/scoped_console.hpp"
#include "services/scoped_numbers.hpp"
#include "services/scoped_math.hpp"
#include "services/scoped_atomic.hpp"
#include "services/scoped_time.hpp"
#include "services/scoped_integer.hpp"
#include "services/scoped_split_math.hpp"
#include <bit>
#include "services/fallback_rtc.hpp"
#include "services/fallback_math.hpp"
#include "services/fallback_kernel.hpp"
#include "services/scoped_apr.hpp"
#include "services/scoped_thread_attrs.hpp"
#include "runtime/service_registry.hpp"
#include "services/fallback_libc.hpp"

namespace ps5::runtime::live_profile {
// Reserved within the scoped service page, outside the callback trampoline
// page. Each index has a stable address even when a primary export wins.
inline constexpr uint64_t fallback_base = traps + 2 * page + 0x800;
// AnyPS5 7251c7a8 libc/src/LocaleSupport.cpp:639-671,4973-4983.
// The guest indexes shorts from EOF (-1) through unsigned byte 255.
inline constexpr std::array<std::string_view, 3> locale_nids{
    "sUP1hBaouOw", "1uJgoVq3bQU", "rcQCUr0EaRU"
};
inline constexpr uint64_t locale_base = guard + page;
// One writable errno slot per registered context in a reserved session page.
// libkernel __error, ps5rs 6122a08e.
inline constexpr uint64_t scoped_errno_address = locale_base + page;
inline constexpr std::string_view scoped_errno_nid = "9BcDykPmo1I";
inline constexpr size_t locale_stride = 257 * 2;
inline constexpr std::string_view scoped_setlocale_nid = "PtsB1Q9wsFA";
inline constexpr uint64_t c_locale = locale_base + locale_stride * locale_nids.size();

// AnyPS5 7251c7a8 libc/src/StdioExtras.cpp:95. Guest C locale only.
// A query, an empty string or exactly "C" returns the same read-only name.
inline uint64_t scoped_setlocale(cpu::GuestMemory& memory, uint64_t name) {
    if (!name) return c_locale;
    std::array<uint8_t, 1> ch{};
    if (memory.read(name, ch) != cpu::CopyResult::ok) return 0;
    if (!ch[0]) return c_locale;
    if (ch[0] != 'C' || name == UINT64_MAX || memory.read(name + 1, ch) != cpu::CopyResult::ok)
        return 0;
    return ch[0] ? 0 : c_locale;
}

inline void map_locale_tables(cpu::Engine& engine) {
    std::array<uint16_t, 3 * 257> tables{};
    tables[257] = tables[514] = UINT16_MAX;
    for (unsigned c = 0; c <= 255; ++c) {
        const bool upper = c >= 'A' && c <= 'Z', lower = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        const bool hex = digit || (upper && c <= 'F') || (lower && c <= 'f');
        const bool punct = c > 32 && c < 127 && !upper && !lower && !digit;
        tables[c + 1] = (c < 32 || c == 127 ? 128 : 0) | (c == 32 ? 4 : 0) |
            (c >= 9 && c <= 13 ? 64 : 0) | (c == 9 ? 1024 : 0) |
            (upper ? 2 : 0) | (lower ? 16 : 0) | (digit ? 32 : 0) | (hex ? 1 : 0) | (punct ? 8 : 0);
        tables[258 + c] = uint16_t(upper ? c + 32 : c);
        tables[515 + c] = uint16_t(lower ? c - 32 : c);
    }
    static_assert(locale_base + sizeof(tables) == c_locale && sizeof(tables) + 2 <= page);
    engine.map(locale_base, page, 4);
    engine.write(c_locale, std::array<uint8_t, 2>{'C', 0});
    engine.write(locale_base, std::bit_cast<std::array<uint8_t, sizeof(tables)>>(tables));
}

// ps5rs 6122a08e libSceSystemService.txt. AnyPS5 7251c7a8,
// libSceSystemService/Export.cpp and SceTypes.hpp. Offline display and
// dialog stubs have no host UI, presentation or event side effects.
inline constexpr std::array<std::string_view, 4> scoped_system_nids{
    "1n37q1Bvc5Y", "656LMQSrg6U", "m5CYKX20wfg", "uaieF+glFPs"
};
// AnyPS5 7251c7a8 libSceSystemService/Export.cpp, ParamGetInt.
// This offline console uses English, UTC without DST and format defaults.
inline uint32_t scoped_system_param(cpu::GuestMemory& memory, uint32_t id, uint64_t output) {
    constexpr uint32_t invalid = 0x80a10003;
    constexpr std::array<uint32_t,12> settings{0,1,2,100,0x20202,0,0,100,0,100,0x20202,0};
    uint32_t value = 0;
    if (id == 1 || id == 400 || id == 209) value = 1;
    else if (id == 210) value = 71;
    else if (id >= 100 && id < 112) value = settings[id - 100];
    else if (!(id >= 2 && id <= 5) && !(id >= 200 && id <= 213) && id != 300)
        return invalid;
    if (!output || output > UINT64_MAX - 3 || memory.write(output, std::bit_cast<std::array<uint8_t,4>>(value)) != cpu::CopyResult::ok)
        return invalid;
    return 0;
}

inline uint64_t scoped_system(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    constexpr uint32_t parameter = 0x80a10003, no_event = 0x80a10004;
    const auto& [area, receive, init, launch] = scoped_system_nids;
    if (nid == receive) return no_event;
    if (nid == launch) return r.rdi ? 0 : parameter;
    auto copy = [&](const auto& bytes) {
        return r.rdi && r.rdi <= UINT64_MAX - (bytes.size() - 1) &&
               memory.write(r.rdi, bytes) == cpu::CopyResult::ok;
    };
    if (nid == area) {
        const std::array<uint32_t, 33> value{std::bit_cast<uint32_t>(1.f)};
        return copy(std::bit_cast<std::array<uint8_t, 132>>(value)) ? 0 : parameter;
    }
    if (nid == init) {
        const std::array<uint32_t, 16> value{64, 0, 0, UINT32_MAX};
        if (!copy(std::bit_cast<std::array<uint8_t, 64>>(value)))
            throw std::runtime_error("invalid_player_dialog_param");
        return r.rax;
    }
    throw std::runtime_error("unsupported_system_call");
}

struct FallbackOffer {
    std::string_view dependency, library, nid;
    bool file{}, scalar{};
};
// ps5rs 6122a08e libc.txt, double precision libc entry points.
inline constexpr std::array<std::string_view, 3> scoped_double_nids{
    "pKwslsMUmSk", "HUbZmOnT-Dg", "nlaojL9hDtA" // fmod, atan2, round
};
// libSceAgc DcbDmaData, DmaDataPatchSetDstAddressOrOffset and
// DmaDataPatchSetSrcAddressOrOffsetOrImmediate (ps5rs, 6122a08e).
inline constexpr std::array<std::string_view, 3> scoped_dma_nids{
    "WmAc2MEj6Io", "IxYiarKlXxM", "cdDRpqcFGbU"
};
// AnyPS5 libSceAgc Acb/{Memory,Sync}, DcbState/ContextState
// and DcbDraw/Instancing. Append only, preserving all earlier trap indices.
inline constexpr std::string_view acb_acquire_nid = "KT-hTp-Ch14", acb_write_nid = "eZ4+17OQz4Q",
    acb_dma_nid = "-RnpfpxIhec", acb_wait_nid = "htn36gPnBk4",
    context_state_nid = "qj7QZpgr9Uw", instances_nid = "tSBxhAPyytQ";
inline constexpr std::array scoped_record_nids{acb_acquire_nid, acb_write_nid, acb_dma_nid,
    acb_wait_nid, context_state_nid, instances_nid};
inline constexpr std::string_view acb_flip_nid = "ebixW91gpPw";
inline constexpr auto multi_submit_nids = std::span(services::auxiliary_submit_nids).subspan<2>();
inline constexpr auto fallback_offers = [] {
    using namespace services;
    std::array<FallbackOffer, fallback_libc_nids.size() + fallback_kernel_nids.size() + fallback_file_nids.size() + readonly_mutation_nids.size() + fallback_math_nids.size() + fallback_rtc_nids.size() + fallback_stdio_nids.size() + locale_nids.size() + scoped_fd_meta_nids.size() + scoped_position_nids.size() +
        scoped_console_nids.size() + scoped_numbers_nids.size() + scoped_kernel_attr_nids.size() + scoped_aio_nids.size() + scoped_apr_nids.size() + scoped_apr_submit_nids.size() + scoped_system_nids.size() + scoped_equeue_nids.size() + scoped_split_nids.size() + scoped_math_nids.size() + scoped_atomic_nids.size() + scoped_time_nids.size() + scoped_integer_nids.size() + scoped_double_nids.size() + scoped_dma_nids.size() + scoped_record_nids.size() +
        scoped_index_nids.size() + std::span(scoped_register_nids).subspan(1).size() + scoped_copy_nids.size() + scoped_flow_nids.size() + scoped_agc_atomic_nids.size() + scoped_info_nids.size() +
        scoped_driver_nids.size() + scoped_interp_nids.size() + scoped_target_nids.size() + scoped_resolver_nids.size() +
        multi_submit_nids.size() + agc_state_nids.size() + scoped_http_response_nids.size() + 14> out{};
    size_t i = 0;
    for (auto nid : fallback_libc_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : fallback_kernel_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : readonly_mutation_nids) out[i++] = {"libkernel.prx", "libkernel", nid, true};
    for (auto nid : fallback_file_nids) out[i++] = {"libkernel.prx", "libkernel", nid, true};
    for (auto nid : fallback_math_nids) out[i++] = {"libc.prx", "libc", nid, false, true};
    for (auto nid : fallback_rtc_nids) out[i++] = {"libSceRtc.prx", "libSceRtc", nid};
    out[i++] = {"libc.prx", "libc", srand_nid};
    for (auto nid : fallback_stdio_nids) out[i++] = {"libc.prx", "libc", nid, true};
    for (auto nid : locale_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_fd_meta_nids) out[i++] = {"libkernel.prx", "libkernel", nid, true};
    for (auto nid : scoped_position_nids) out[i++] = {"libc.prx", "libc", nid, true};
    for (auto nid : scoped_console_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_numbers_nids) out[i++] = {"libc.prx", "libc", nid};
    out[i++] = {"libkernel.prx", "libkernel", scoped_tid_nid};
    for (auto nid : scoped_kernel_attr_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : scoped_aio_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : scoped_apr_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    out[i++] = {"libkernel.prx", "libkernel", scoped_errno_nid};
    for (auto nid : {scoped_set_affinity, scoped_get_affinity})
        out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : scoped_system_nids) out[i++] = {"libSceSystemService.prx", "libSceSystemService", nid};
    for (auto nid : scoped_apr_submit_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : scoped_equeue_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : {wcstod_nid, wcstof_nid}) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_split_nids) out[i++] = {"libc.prx", "libc", nid};
    out[i++] = {"libc.prx", "libc", scoped_setlocale_nid};
    // Keep the original twelve math traps in place. Trap addresses depend on order.
    for (auto nid : std::span(scoped_math_nids).first(12)) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_atomic_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_time_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_integer_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : scoped_double_nids) out[i++] = {"libc.prx", "libc", nid};
    out[i++] = {"libSceAgcDriver.prx", "libSceAgcDriver", scoped_agc_add_eq_event_nid};
    out[i++] = {"libSceAgcDriver.prx", "libSceAgcDriver", submit_acb_nid};
    for (auto nid : scoped_dma_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_record_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_index_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : std::span(scoped_register_nids).subspan(1)) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_copy_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_flow_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_agc_atomic_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_info_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    out[i++] = {"libSceAgc.prx", "libSceAgc", acb_flip_nid};
    for (auto nid : scoped_driver_nids) out[i++] = {"libSceAgcDriver.prx", "libSceAgcDriver", nid};
    out[i++] = {"libSceAgcDriver.prx", "libSceAgcDriver", submit_agr_nid};
    out[i++] = {"libSceAgc.prx", "libSceAgc", scoped_prim_nids[1]};
    out[i++] = {"libc.prx", "libc", scoped_setjmp_nid};
    for (auto nid : scoped_interp_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_target_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : scoped_resolver_nids) out[i++] = {"libSceNet.prx", "libSceNet", nid};
    for (auto nid : std::span(scoped_math_nids).subspan(12)) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : agc_state_nids) out[i++] = {"libSceAgc.prx", "libSceAgc", nid};
    for (auto nid : multi_submit_nids) out[i++] = {"libSceAgcDriver.prx", "libSceAgcDriver", nid};
    for (auto nid : scoped_http_response_nids) out[i++] = {"libSceHttp.prx", "libSceHttp", nid};
    return out;
}();
inline constexpr uint64_t submit_acb_trap = fallback_base + 2 *
    (std::ranges::find(fallback_offers, submit_acb_nid, &FallbackOffer::nid) - fallback_offers.begin());
inline constexpr uint64_t fallback_end = fallback_base + 2 * fallback_offers.size();
inline constexpr uint64_t locale_first_trap = fallback_base + 2 *
    (std::ranges::find(fallback_offers, locale_nids.front(), &FallbackOffer::nid) - fallback_offers.begin());
static_assert(fallback_end <= traps + 3 * page);

// Apply once, after the entire primary catalog is installed. The loader
// still resolves scoped IDs, versions and symbol kinds. Never retry a
// rejected binding, replace a data/terminal export, or promote an offline DSO.
inline void offer_missing_calls(loader::LinkOptions& options) {
    if (!options.scoped_native) return;
    for (auto& dep : options.native_dependencies) {
        if (dep.startup != loader::NativeStartup::stateless || dep.abi != 0x209 ||
            dep.module_bits != 0x101 || dep.library_bits != 1) continue;
        for (size_t i = 0; i < fallback_offers.size(); ++i) {
            const auto& f = fallback_offers[i];
            if (dep.dependency != f.dependency || dep.module != f.library || dep.library != f.library ||
                std::ranges::find(dep.exports, f.nid, &loader::NativeExport::nid) != dep.exports.end())
                continue;
            dep.exports.push_back({std::string(f.nid), loader::SymbolKind::function, fallback_base + 2 * i});
        }
    }
}

// Called only after the live dispatcher has checked both the slot and
// the guest return address. The trap index is the cached provider choice.
inline const FallbackOffer& checked_fallback_offer(uint64_t pc, const loader::Binding& b) {
    using namespace loader;
    if (pc < fallback_base || pc >= fallback_end || (pc & 1))
        throw std::runtime_error("invalid_fallback_trap");
    const auto& f = fallback_offers[(pc - fallback_base) / 2];
    const auto& id = b.required;
    if (b.deferred || b.decision != BindingDecision::bound || !b.selected ||
        b.selected->source != ProviderSource::runtime || b.selected->address != pc ||
        b.value != pc || b.addend || id.kind != SymbolKind::function ||
        id.module != f.dependency || id.version != "257/1" || id.abi != 0x209 ||
        id.identifier != b.symbol || b.symbol.size() != 15 || !b.symbol.starts_with(f.nid) ||
        b.symbol[11] != '#' || b.symbol[13] != '#')
        throw std::runtime_error("invalid_fallback_binding");
    const auto& provider = b.selected->identity;
    if (provider.identifier != id.identifier || provider.module != id.module ||
        provider.kind != id.kind || provider.version != id.version || provider.abi != id.abi)
        throw std::runtime_error("invalid_fallback_binding");
    return f;
}

inline void publish_scoped_scalar(cpu::Engine& engine, unsigned thread, float result,
                                  uint32_t error, uint64_t errno_address) {
    if (error && (!errno_address || errno_address > UINT64_MAX - 3 ||
        engine.memory().write(errno_address, std::bit_cast<std::array<uint8_t, 4>>(error)) != cpu::CopyResult::ok))
        throw std::runtime_error("scoped_errno_write_denied");
    engine.set_scalar_result(thread, result);
}

inline uint64_t fallback_dispatch(services::FallbackKernel& kernel, cpu::GuestMemory& memory,
                                  uint64_t pc, const loader::Binding& b, const cpu::Registers& regs,
                                  ServiceRegistry* registry = nullptr,
                                  cpu::Engine* engine = nullptr, unsigned thread = 0,
                                  services::Random* random = nullptr, uint64_t stdout_address = 0,
                                  services::ScopedThreadAttrs* attrs = nullptr,
                                  services::ScopedApr* apr = nullptr, services::ScopedEqueue* queues = nullptr,
                                  uint64_t errno_address = scoped_errno_address) {
    using namespace loader;
    const auto& f = checked_fallback_offer(pc, b);
    if (f.library == "libSceSystemService") return scoped_system(f.nid, memory, regs);
    if (f.nid == services::scoped_agc_add_eq_event_nid || std::ranges::count(services::scoped_driver_nids, f.nid) ||
        std::ranges::count(services::scoped_equeue_nids, f.nid)) {
        if (!queues) throw std::runtime_error("missing_fallback_context");
        return queues->dispatch(f.nid, memory, regs);
    }
    if (f.nid == scoped_errno_nid) return errno_address;
    if (std::ranges::count(services::scoped_apr_nids, f.nid) ||
        std::ranges::count(services::scoped_apr_submit_nids, f.nid)) {
        if (!apr) throw std::runtime_error("missing_fallback_context");
        const auto result = apr->dispatch(f.nid, memory, regs);
        if (result == UINT32_MAX && memory.write(errno_address,
            std::bit_cast<std::array<uint8_t, 4>>(apr->last_error())) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_errno_write_denied");
        return result;
    }
    if (std::ranges::count(services::scoped_kernel_attr_nids, f.nid)) {
        if (!attrs) throw std::runtime_error("missing_fallback_context");
        return attrs->dispatch_kernel(f.nid, memory, regs);
    }
    if (f.library == "libSceRtc") return services::fallback_rtc(f.nid, memory, regs);
    if (f.nid == scoped_setlocale_nid) return scoped_setlocale(memory, regs.rsi);
    if (const auto it = std::ranges::find(locale_nids, f.nid); it != locale_nids.end())
        return locale_base + size_t(it - locale_nids.begin()) * locale_stride + 2;
    if (std::ranges::count(services::scoped_console_nids, f.nid))
        return services::scoped_console(f.nid, memory, regs, stdout_address);
    if (std::ranges::count(services::scoped_atomic_nids, f.nid))
        return services::scoped_atomic(f.nid, memory, regs);
    if (std::ranges::count(services::scoped_math_nids, f.nid)) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        return services::scoped_math(f.nid, *engine, thread, regs);
    }
    if (std::ranges::count(services::scoped_time_nids, f.nid))
        return services::scoped_time(f.nid, memory, regs, errno_address);
    if (std::ranges::count(services::scoped_integer_nids, f.nid))
        return services::scoped_integer(f.nid, memory, regs, errno_address);
    if (std::ranges::count(scoped_double_nids, f.nid)) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        const auto [mod, angle, nearest] = scoped_double_nids;
        const auto x = engine->double_arg(thread);
        const auto y = f.nid == nearest ? 0.0 : engine->double_arg(thread, 1);
        if (!std::isfinite(x) || !std::isfinite(y) || (f.nid == mod && y == 0))
            throw std::runtime_error("unsupported_double_arguments");
        engine->set_double_result(thread, f.nid == mod ? std::fmod(x, y) :
            f.nid == angle ? std::atan2(x, y) : std::round(x));
        return regs.rax;
    }
    const auto& split = services::scoped_split_nids;
    if (auto it = std::ranges::find(split, f.nid); it != split.end()) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        // Pairs of double and float entry points share the same integer ABI.
        if ((it - split.begin()) % 2)
            engine->set_scalar_result(thread, services::scoped_split(f.nid, memory, regs, engine->scalar_args(thread)[0]));
        else
            engine->set_double_result(thread, services::scoped_split(f.nid, memory, regs, engine->double_arg(thread)));
        return regs.rax;
    }
    if (f.nid == services::wcstod_nid || f.nid == services::wcstof_nid) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        if (f.nid == services::wcstod_nid)
            engine->set_double_result(thread, services::scoped_wcstod(memory, regs));
        else engine->set_scalar_result(thread, services::scoped_wcstof(memory, regs));
        return regs.rax;
    }
    if (std::ranges::count(services::scoped_numbers_nids, f.nid))
        return services::scoped_numbers(f.nid, memory, regs);
    if (f.nid == services::srand_nid) {
        if (!random) throw std::runtime_error("missing_fallback_context");
        random->seed(uint32_t(regs.rdi));
        return regs.rax; // void
    }
    if (f.scalar) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        uint32_t error{};
        const auto result = services::fallback_math(f.nid, engine->scalar_args(thread)[0], &error);
        publish_scoped_scalar(*engine, thread, result, error, errno_address);
        return regs.rax;
    }
    if (f.file) {
        if (!registry) throw std::runtime_error("missing_fallback_files");
        return registry->invoke_file(pc, memory, regs);
    }
    if (f.library == "libc") return services::fallback_libc(f.nid, memory, regs);
    return kernel.dispatch(f.nid, memory, regs);
}
}
