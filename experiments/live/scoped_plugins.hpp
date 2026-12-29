#pragma once
#include "profile.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/service_registry.hpp"
#include "runtime/thread_waits.hpp"
#include "scoped_comparator.hpp"
#include "services/native_objects.hpp"

namespace ps5::runtime::live_profile {
// The guest loader, its callbacks and its handles live for one session. An
// image participates in dispatch during start/stop but is only discoverable
// by handle after all of its initializers have returned.
class ScopedPlugins : private ScopedComparator {
public:
    struct Image {
        loader::Plan plan;
        std::map<std::string, uint64_t, std::less<>> exports;
        std::map<uint64_t, const loader::Binding*> targets;
        std::optional<ServiceRegistry> registry;
        std::vector<Constructor> start, stop;
        std::vector<std::pair<uint64_t, uint64_t>> mappings;
        uint32_t references{};
        const loader::Mapping& module() const { return plan.modules.front(); }
    };
    static constexpr uint64_t stub = callbacks + 0x300;
    static constexpr uint64_t finished = stop(stub);
    struct Result { uint64_t event; uint32_t value; bool loading; };

    ScopedPlugins(cpu::Engine&, const content::Tree&, const loader::Plan&, const PreparedStartup&,
                  const services::NativeObjects&, ServiceRegistry&, std::vector<Trap>&);
    Image* caller(unsigned thread, const cpu::Registers&, uint64_t pc);
    std::optional<uint32_t> request(std::string_view nid, unsigned thread, const cpu::Registers&,
                                    uint64_t caller, uint64_t bottom, uint64_t top, uint64_t event);
    std::optional<Result> resume(unsigned thread, const cpu::Registers&);
    bool pending(unsigned thread) const { return frame && frame->thread == thread; }
    bool used() const { return next != 1; }

private:
    // Guest slots between startup images and worker stacks. Reserve the
    // final page in each slot for per-image deferred import stops.
    static constexpr uint64_t first_slot = 1ull << 32, end_slot = 2ull << 32, stride = 64ull << 20;
    struct Frame {
        uint32_t handle;
        unsigned thread;
        uint64_t event, sp, fs, caller, bytes, args, output;
        bool loading;
        size_t index{};
        uint64_t compare{}, stub{ScopedPlugins::stub};
        uint32_t status{};
    };
    cpu::Engine& engine;
    const content::Tree& tree;
    const loader::Plan& base;
    const PreparedStartup& startup;
    const services::NativeObjects& objects;
    ServiceRegistry& providers;
    std::vector<Trap>& allowed;
    std::map<uint32_t, Image> images;
    std::optional<Frame> frame;
    uint32_t next{1};
    std::map<uint64_t, size_t> extra_pages, extra_traps;

    uint64_t slot() const;
    void map(Image&, std::span<const uint8_t>);
    void install_traps(Image&, const std::map<uint64_t, const loader::Binding*>&);
    void release(uint32_t handle);
    void launch();
    Result finish();
};
}
