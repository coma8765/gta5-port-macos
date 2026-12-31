#pragma once
#include "profile.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/service_registry.hpp"
#include "runtime/service_index.hpp"
#include "scoped_comparator.hpp"
#include "services/native_objects.hpp"
#include "services/scoped_cxx.hpp"

#include <array>

namespace ps5::runtime::live_profile {
// The guest loader, its callbacks and its handles live for one session. An
// image participates in dispatch during start/stop but is only discoverable
// by handle after all of its initializers have returned.
class ScopedPlugins : private ScopedComparator {
public:
    using Targets = std::map<uint64_t, const loader::Binding*>;
    // Modules in the same transaction can share a service trap, but
    // live slot checks must use the calling ELF's own import namespace.
    struct Dispatch {
        const loader::Plan& plan;
        size_t index;
        Targets targets;
        std::optional<ServiceRegistry> registry;
        size_t prior_stops{};
        const loader::Mapping& module() const { return plan.modules[index]; }
    };
    struct Image {
        loader::Plan plan;
        std::map<std::string, uint64_t, std::less<>> exports;
        std::map<std::string_view, Dispatch> dispatch;
        Targets targets;
        std::vector<Constructor> start, stop;
        std::vector<std::pair<uint64_t, uint64_t>> mappings;
        uint32_t references{};
        // A handle to a startup PRX borrows the session mapping. It owns
        // neither a dynamic dispatch table nor constructor/finalizer calls.
        const loader::Mapping* resident{};
        const loader::Mapping& module() const { return resident ? *resident : plan.modules.front(); }
    };
    static constexpr uint64_t stub = callbacks + 0x300;
    // DynamicLoader.cpp:274 (AnyPS5 7251c7a8) passes (size, data, nullptr).
    // Clear the loader's RDX data pointer before the module reads an entry override.
    static constexpr std::array<uint8_t, 2> clear_override{0x31, 0xd2}; // xor edx,edx
    static constexpr uint64_t trampoline = stub + clear_override.size();
    static constexpr uint64_t finished = stop(trampoline);
    struct Result { uint64_t event; uint32_t value; bool loading; };

    ScopedPlugins(cpu::Engine&, const content::Tree&, const loader::Plan&, const PreparedStartup&,
                  const services::NativeObjects&, ServiceRegistry&, ServiceIndex&, services::ScopedCxx&);
    static const loader::Mapping* resident_module(std::span<const loader::Mapping> libraries,
                                                  std::string_view path);
    Dispatch* executable(uint64_t pc);
    Dispatch* caller(unsigned thread, const cpu::Registers&, uint64_t pc);
    std::optional<uint32_t> request(std::string_view nid, unsigned thread, const cpu::Registers&,
                                    uint64_t caller, uint64_t bottom, uint64_t top, uint64_t event,
                                    bool startup_ready);
    std::optional<Result> resume(unsigned thread, const cpu::Registers&);
    bool pending(unsigned thread) const { return frame && frame->thread == thread; }
    bool loading() const { return frame && frame->loading; }
    bool used() const { return next != 1; }

private:
    struct Frame {
        uint32_t handle;
        unsigned thread;
        uint64_t event, sp, fs, caller, bytes, args, output;
        bool loading;
        std::span<const Constructor> calls;
        uint64_t compare{}, stub{ScopedPlugins::stub};
        uint32_t status{};
        bool retain{};
    };
    cpu::Engine& engine;
    const content::Tree& tree;
    const loader::Plan& base;
    const PreparedStartup& startup;
    const services::NativeObjects& objects;
    ServiceRegistry& providers;
    ServiceIndex& allowed;
    services::ScopedCxx& cxx;
    std::map<uint32_t, Image> images;
    std::optional<Frame> frame;
    uint32_t next{1};
    unsigned lookup_sequence{}; // zero when tracing is disabled
    std::map<uint64_t, size_t> extra_pages, extra_traps;

    void record(std::string_view nid, unsigned thread, uint64_t caller, uint64_t event,
                std::string_view module, uint32_t handle, std::string_view symbol,
                uint32_t result, bool ambiguous = false);
    void map(Image&, const NativeDependencies&);
    void install_traps(Image&, const Targets&);
    void release(uint32_t handle, bool rollback);
    void launch();
    Result finish();
};
}
