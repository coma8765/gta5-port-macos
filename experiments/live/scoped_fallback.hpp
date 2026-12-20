#pragma once
#include "profile.hpp"
#include "services/fallback_rtc.hpp"
#include "services/fallback_math.hpp"
#include "services/fallback_kernel.hpp"
#include "services/fallback_files.hpp"
#include "services/fallback_libc.hpp"

namespace ps5::runtime::live_profile {
// Reserved within the scoped service page, outside the callback trampoline
// page. Each index has a stable address even when a primary export wins.
inline constexpr uint64_t fallback_base = traps + 2 * page + 0x800;
struct FallbackOffer {
    std::string_view dependency, library, nid;
    bool file{}, scalar{};
};
inline constexpr auto fallback_offers = [] {
    using namespace services;
    std::array<FallbackOffer, fallback_libc_nids.size() + fallback_kernel_nids.size() + fallback_file_nids.size() + fallback_math_nids.size() + fallback_rtc_nids.size() + fallback_stdio_nids.size() + 1> out{};
    size_t i = 0;
    for (auto nid : fallback_libc_nids) out[i++] = {"libc.prx", "libc", nid};
    for (auto nid : fallback_kernel_nids) out[i++] = {"libkernel.prx", "libkernel", nid};
    for (auto nid : fallback_file_nids) out[i++] = {"libkernel.prx", "libkernel", nid, true};
    for (auto nid : fallback_math_nids) out[i++] = {"libc.prx", "libc", nid, false, true};
    for (auto nid : fallback_rtc_nids) out[i++] = {"libSceRtc.prx", "libSceRtc", nid};
    out[i++] = {"libc.prx", "libc", srand_nid};
    for (auto nid : fallback_stdio_nids) out[i++] = {"libc.prx", "libc", nid, true};
    return out;
}();
inline constexpr uint64_t fallback_end = fallback_base + 2 * fallback_offers.size();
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
inline uint64_t fallback_dispatch(services::FallbackKernel& kernel, cpu::GuestMemory& memory,
                                  uint64_t pc, const loader::Binding& b, const cpu::Registers& regs,
                                  services::FallbackFiles* files = nullptr,
                                  cpu::Engine* engine = nullptr, unsigned thread = 0,
                                  services::Random* random = nullptr) {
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
    if (f.library == "libSceRtc") return services::fallback_rtc(f.nid, memory, regs);
    if (f.nid == services::srand_nid) {
        if (!random) throw std::runtime_error("missing_fallback_context");
        random->seed(uint32_t(regs.rdi));
        return regs.rax; // void
    }
    if (f.scalar) {
        if (!engine || &engine->memory() != &memory) throw std::runtime_error("missing_fallback_context");
        engine->set_scalar_result(thread, services::fallback_math(f.nid, engine->scalar_args(thread)[0]));
        return regs.rax;
    }
    if (f.file) {
        if (!files) throw std::runtime_error("missing_fallback_files");
        return files->dispatch(f.nid, memory, regs);
    }
    if (f.library == "libc") return services::fallback_libc(f.nid, memory, regs);
    return kernel.dispatch(f.nid, memory, regs);
}
}
